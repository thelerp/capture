#include "CaptureCore.h"

#include <QBuffer>
#include <QClipboard>
#include <QDateTime>
#include <QDir>
#include <QFont>
#include <QFontMetricsF>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLinearGradient>
#include <QPainter>
#include <QPainterPath>
#include <QRadialGradient>
#include <QThread>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace lerp::capture {

namespace {

constexpr std::size_t kMaxUndoSnapshots = 128;

void ignoreSigpipeOnce() {
  static std::once_flag flag;
  std::call_once(flag, []() {
    struct sigaction oldSa{};
    if (::sigaction(SIGPIPE, nullptr, &oldSa) == 0 && oldSa.sa_handler == SIG_DFL) {
      struct sigaction sa{};
      sa.sa_handler = SIG_IGN;
      sigemptyset(&sa.sa_mask);
      ::sigaction(SIGPIPE, &sa, nullptr);
    }
  });
}

void setNonBlocking(int fd) {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags >= 0) {
    (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  }
}

inline bool isWouldBlock(int err) noexcept {
#if EAGAIN == EWOULDBLOCK
  return err == EAGAIN;
#else
  return err == EAGAIN || err == EWOULDBLOCK;
#endif
}

bool isExecutableFile(const std::string& path) {
  struct stat st{};
  return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && ::access(path.c_str(), X_OK) == 0;
}

QFont defaultSansFont() {
  QFont f;
  f.setStyleHint(QFont::SansSerif);
  return f;
}

struct SubprocessResult {
  int exitCode = -1;
  std::vector<std::uint8_t> stdoutData;
  std::string stderrText;
};

// Safe fork+execv runner (zero shell interpolation) with concurrent poll() across
// stdin, stdout, and stderr to eliminate dual-pipe deadlocks and SIGPIPE crashes.
SubprocessResult runProcess(const std::string& binPath,
                            const std::vector<std::string>& args,
                            const std::uint8_t* stdinData = nullptr,
                            std::size_t stdinSize = 0,
                            std::size_t maxStdoutBytes = 64ULL * 1024ULL * 1024ULL) {
  ignoreSigpipeOnce();

  SubprocessResult res;
  int outPipe[2] = {-1, -1};
  int errPipe[2] = {-1, -1};
  int inPipe[2] = {-1, -1};

  if (::pipe(outPipe) != 0) return res;
  if (::pipe(errPipe) != 0) {
    ::close(outPipe[0]);
    ::close(outPipe[1]);
    return res;
  }
  if (stdinData && stdinSize > 0) {
    if (::pipe(inPipe) != 0) {
      ::close(outPipe[0]);
      ::close(outPipe[1]);
      ::close(errPipe[0]);
      ::close(errPipe[1]);
      return res;
    }
  }

  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(outPipe[0]);
    ::close(outPipe[1]);
    ::close(errPipe[0]);
    ::close(errPipe[1]);
    if (inPipe[0] >= 0) {
      ::close(inPipe[0]);
      ::close(inPipe[1]);
    }
    return res;
  }

  if (pid == 0) {
    if (inPipe[0] >= 0) {
      ::dup2(inPipe[0], STDIN_FILENO);
      ::close(inPipe[0]);
      ::close(inPipe[1]);
    } else {
      const int dn = ::open("/dev/null", O_RDONLY);
      if (dn >= 0) {
        ::dup2(dn, STDIN_FILENO);
        ::close(dn);
      }
    }
    ::dup2(outPipe[1], STDOUT_FILENO);
    ::dup2(errPipe[1], STDERR_FILENO);
    ::close(outPipe[0]);
    ::close(outPipe[1]);
    ::close(errPipe[0]);
    ::close(errPipe[1]);

    std::vector<std::string> owned = args;
    std::string binOwned = binPath;
    std::vector<char*> argv;
    argv.reserve(owned.size() + 2);
    argv.push_back(binOwned.data());
    for (auto& s : owned) argv.push_back(s.data());
    argv.push_back(nullptr);
    ::execv(binPath.c_str(), argv.data());
    ::_exit(127);
  }

  ::close(outPipe[1]);
  ::close(errPipe[1]);
  int outFd = outPipe[0];
  int errFd = errPipe[0];
  int inFd = -1;
  if (inPipe[0] >= 0) {
    ::close(inPipe[0]);
    inFd = inPipe[1];
    setNonBlocking(inFd);
  }
  setNonBlocking(outFd);
  setNonBlocking(errFd);

  std::size_t inWritten = 0;
  std::array<std::uint8_t, 32768> buf{};

  while (inFd >= 0 || outFd >= 0 || errFd >= 0) {
    std::array<struct pollfd, 3> pfds{};
    nfds_t nfds = 0;
    int inIdx = -1, outIdx = -1, errIdx = -1;

    if (inFd >= 0) {
      inIdx = static_cast<int>(nfds);
      pfds[nfds++] = {inFd, POLLOUT, 0};
    }
    if (outFd >= 0) {
      outIdx = static_cast<int>(nfds);
      pfds[nfds++] = {outFd, POLLIN, 0};
    }
    if (errFd >= 0) {
      errIdx = static_cast<int>(nfds);
      pfds[nfds++] = {errFd, POLLIN, 0};
    }

    const int rc = ::poll(pfds.data(), nfds, -1);
    if (rc < 0) {
      if (errno == EINTR) continue;
      break;
    }

    if (inIdx >= 0 && pfds[static_cast<std::size_t>(inIdx)].revents != 0) {
      const short ev = pfds[static_cast<std::size_t>(inIdx)].revents;
      if (ev & (POLLERR | POLLHUP | POLLNVAL)) {
        ::close(inFd);
        inFd = -1;
      } else if (ev & POLLOUT) {
        while (inWritten < stdinSize) {
          const ssize_t n = ::write(inFd, stdinData + inWritten, stdinSize - inWritten);
          if (n > 0) {
            inWritten += static_cast<std::size_t>(n);
          } else if (n < 0 && errno == EINTR) {
            continue;
          } else if (n < 0 && isWouldBlock(errno)) {
            break;
          } else {
            ::close(inFd);
            inFd = -1;
            break;
          }
        }
        if (inFd >= 0 && inWritten >= stdinSize) {
          ::close(inFd);
          inFd = -1;
        }
      }
    }

    if (outIdx >= 0 && pfds[static_cast<std::size_t>(outIdx)].revents != 0) {
      for (;;) {
        const ssize_t n = ::read(outFd, buf.data(), buf.size());
        if (n > 0) {
          if (res.stdoutData.size() < maxStdoutBytes) {
            const std::size_t take = std::min<std::size_t>(
                static_cast<std::size_t>(n), maxStdoutBytes - res.stdoutData.size());
            res.stdoutData.insert(res.stdoutData.end(), buf.data(), buf.data() + take);
          }
        } else if (n == 0) {
          ::close(outFd);
          outFd = -1;
          break;
        } else if (errno == EINTR) {
          continue;
        } else if (isWouldBlock(errno)) {
          break;
        } else {
          ::close(outFd);
          outFd = -1;
          break;
        }
      }
    }

    if (errIdx >= 0 && pfds[static_cast<std::size_t>(errIdx)].revents != 0) {
      for (;;) {
        const ssize_t n = ::read(errFd, buf.data(), buf.size());
        if (n > 0) {
          if (res.stderrText.size() < 32768) {
            const std::size_t take = std::min<std::size_t>(
                static_cast<std::size_t>(n), 32768 - res.stderrText.size());
            res.stderrText.append(reinterpret_cast<const char*>(buf.data()), take);
          }
        } else if (n == 0) {
          ::close(errFd);
          errFd = -1;
          break;
        } else if (errno == EINTR) {
          continue;
        } else if (isWouldBlock(errno)) {
          break;
        } else {
          ::close(errFd);
          errFd = -1;
          break;
        }
      }
    }
  }

  if (inFd >= 0) ::close(inFd);
  if (outFd >= 0) ::close(outFd);
  if (errFd >= 0) ::close(errFd);

  int status = 0;
  while (::waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR) break;
  }
  if (WIFEXITED(status)) {
    res.exitCode = WEXITSTATUS(status);
  }
  return res;
}

std::string trimStr(std::string s) {
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
  std::size_t i = 0;
  while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i;
  return s.substr(i);
}

std::string readMemfdTail(int fd, std::size_t maxBytes = 4096) {
  if (fd < 0) return {};
  if (::lseek(fd, 0, SEEK_SET) < 0) return {};
  std::string out;
  std::array<char, 1024> buf{};
  while (out.size() < maxBytes) {
    const ssize_t n = ::read(fd, buf.data(), std::min(buf.size(), maxBytes - out.size()));
    if (n <= 0) break;
    out.append(buf.data(), static_cast<std::size_t>(n));
  }
  return trimStr(std::move(out));
}

double distPointToSegment(const QPointF& p, const QPointF& a, const QPointF& b) {
  const QPointF ab = b - a;
  const double lenSq = ab.x() * ab.x() + ab.y() * ab.y();
  if (lenSq < 1e-6) return std::hypot(p.x() - a.x(), p.y() - a.y());
  const double t = std::clamp(((p.x() - a.x()) * ab.x() + (p.y() - a.y()) * ab.y()) / lenSq, 0.0, 1.0);
  const QPointF proj = a + ab * t;
  return std::hypot(p.x() - proj.x(), p.y() - proj.y());
}

void drawTaperedArrow(QPainter& p, const QPointF& a, const QPointF& b, const QColor& col, double width) {
  const double dx = b.x() - a.x();
  const double dy = b.y() - a.y();
  const double len = std::hypot(dx, dy);
  if (len < 2.0) return;

  const double ux = dx / len;
  const double uy = dy / len;
  const double px = -uy;
  const double py = ux;

  const double headLen = std::clamp(width * 4.2, 14.0, std::min(44.0, len * 0.65));
  const double headHalfW = std::clamp(width * 2.1, 7.0, 22.0);
  const double tailHalfW = std::max(1.2, width * 0.35);
  const double neckHalfW = std::max(2.0, width * 0.65);

  const QPointF neck(b.x() - ux * headLen * 0.82, b.y() - uy * headLen * 0.82);
  const QPointF wingBase(b.x() - ux * headLen, b.y() - uy * headLen);

  QPainterPath path;
  path.moveTo(a.x() + px * tailHalfW, a.y() + py * tailHalfW);
  path.lineTo(neck.x() + px * neckHalfW, neck.y() + py * neckHalfW);
  path.lineTo(wingBase.x() + px * headHalfW, wingBase.y() + py * headHalfW);
  path.lineTo(b);
  path.lineTo(wingBase.x() - px * headHalfW, wingBase.y() - py * headHalfW);
  path.lineTo(neck.x() - px * neckHalfW, neck.y() - py * neckHalfW);
  path.lineTo(a.x() - px * tailHalfW, a.y() - py * tailHalfW);
  path.closeSubpath();

  p.save();
  p.setPen(QPen(QColor(0, 0, 0, 120), 1.5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
  p.setBrush(col);
  p.drawPath(path);
  p.restore();
}

void drawSmoothPolyline(QPainter& p, const std::vector<QPointF>& pts, const QColor& col, double width, bool highlighter) {
  if (pts.size() < 2) return;
  QPainterPath path;
  path.moveTo(pts.front());
  for (std::size_t i = 1; i + 1 < pts.size(); ++i) {
    const QPointF mid = (pts[i] + pts[i + 1]) * 0.5;
    path.quadTo(pts[i], mid);
  }
  path.lineTo(pts.back());

  p.save();
  QColor c = col;
  if (highlighter) c.setAlpha(108);
  QPen pen(c, highlighter ? std::max(16.0, width * 4.0) : width, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
  p.setPen(pen);
  p.setBrush(Qt::NoBrush);
  p.drawPath(path);
  p.restore();
}

void drawTextCallout(QPainter& p, const Annotation& ann) {
  if (ann.text.isEmpty()) return;
  p.save();
  QFont f = defaultSansFont();
  f.setPixelSize(static_cast<int>(std::clamp(std::lround(13.0 + ann.strokeWidth * 1.8), 14L, 38L)));
  f.setWeight(QFont::DemiBold);
  p.setFont(f);

  const QFontMetricsF fm(f);
  const QRectF textR = fm.boundingRect(QRectF(0, 0, 640, 400), Qt::AlignLeft | Qt::TextWordWrap, ann.text);
  const qreal padX = 11.0;
  const qreal padY = 6.0;
  const QRectF pill(ann.p1.x(), ann.p1.y(), textR.width() + padX * 2.0, textR.height() + padY * 2.0);

  p.setBrush(QColor(14, 14, 18, 224));
  p.setPen(QPen(ann.color, 1.5));
  p.drawRoundedRect(pill, 8.0, 8.0);

  p.setPen(ann.color.lightness() < 90 ? QColor(248, 248, 250) : ann.color);
  p.drawText(pill.adjusted(padX, padY, -padX, -padY), Qt::AlignLeft | Qt::AlignVCenter | Qt::TextWordWrap, ann.text);
  p.restore();
}

void drawCounterBadge(QPainter& p, const Annotation& ann) {
  p.save();
  const qreal radius = std::clamp(13.0 + ann.strokeWidth * 0.9, 14.0, 24.0);
  p.setPen(QPen(QColor(0, 0, 0, 140), 2.5));
  p.setBrush(ann.color);
  p.drawEllipse(ann.p1, radius, radius);

  p.setPen(QPen(QColor(255, 255, 255, 190), 1.5));
  p.setBrush(Qt::NoBrush);
  p.drawEllipse(ann.p1, radius - 0.5, radius - 0.5);

  QFont f = defaultSansFont();
  f.setPixelSize(static_cast<int>(std::lround(radius * 1.1)));
  f.setWeight(QFont::Bold);
  p.setFont(f);
  p.setPen(ann.color.lightness() > 195 ? QColor(16, 16, 20) : QColor(255, 255, 255));
  p.drawText(QRectF(ann.p1.x() - radius, ann.p1.y() - radius, radius * 2.0, radius * 2.0),
             Qt::AlignCenter, QString::number(ann.counterNumber));
  p.restore();
}

std::string gsrCodecName(RecordCodec codec) {
  switch (codec) {
    case RecordCodec::H264Nvenc: return "h264";
    case RecordCodec::HevcNvenc: return "hevc";
    case RecordCodec::Av1Nvenc:  return "av1";
    case RecordCodec::Gif:       return "h264";
  }
  return "h264";
}

} // namespace

// RegionRect
RegionRect RegionRect::evenAligned() const noexcept {
  if (!valid()) return RegionRect{x, y, 0, 0};
  return RegionRect{
      x,
      y,
      std::max(2, width & ~1),
      std::max(2, height & ~1),
  };
}

std::string RegionRect::toGrimGeom() const {
  char buf[96];
  std::snprintf(buf, sizeof(buf), "%d,%d %dx%d", x, y, width, height);
  return std::string(buf);
}

std::string RegionRect::toGsrRegion() const {
  char buf[96];
  std::snprintf(buf, sizeof(buf), "%dx%d+%d+%d", width, height, x, y);
  return std::string(buf);
}

// Annotation Geometry & Hit-Testing
QRectF Annotation::boundingBox() const {
  if (kind == ToolKind::Pen || kind == ToolKind::Highlighter) {
    if (points.empty()) return QRectF(p1, p2).normalized();
    qreal minX = points.front().x(), maxX = minX;
    qreal minY = points.front().y(), maxY = minY;
    for (const auto& pt : points) {
      minX = std::min(minX, pt.x());
      maxX = std::max(maxX, pt.x());
      minY = std::min(minY, pt.y());
      maxY = std::max(maxY, pt.y());
    }
    const qreal pad = std::max<qreal>(8.0, strokeWidth * 2.0);
    return QRectF(minX - pad, minY - pad, (maxX - minX) + pad * 2.0, (maxY - minY) + pad * 2.0);
  }
  if (kind == ToolKind::Counter) {
    const qreal r = std::clamp(13.0 + strokeWidth * 0.9, 14.0, 24.0) + 4.0;
    return QRectF(p1.x() - r, p1.y() - r, r * 2.0, r * 2.0);
  }
  if (kind == ToolKind::Text) {
    QFont f = defaultSansFont();
    f.setPixelSize(static_cast<int>(std::clamp(std::lround(13.0 + strokeWidth * 1.8), 14L, 38L)));
    f.setWeight(QFont::DemiBold);
    const QRectF r = QFontMetricsF(f).boundingRect(QRectF(0, 0, 640, 400), Qt::AlignLeft | Qt::TextWordWrap,
                                                   text.isEmpty() ? QStringLiteral("Text") : text);
    return QRectF(p1.x(), p1.y(), r.width() + 22.0, r.height() + 12.0);
  }
  return QRectF(p1, p2).normalized();
}

bool Annotation::hitTest(const QPointF& pt, double tolerance) const {
  if (kind == ToolKind::Arrow) {
    return distPointToSegment(pt, p1, p2) <= std::max(tolerance, strokeWidth * 2.2);
  }
  if (kind == ToolKind::Pen || kind == ToolKind::Highlighter) {
    const double tol = std::max(tolerance, kind == ToolKind::Highlighter ? strokeWidth * 2.5 : strokeWidth * 1.5);
    for (std::size_t i = 1; i < points.size(); ++i) {
      if (distPointToSegment(pt, points[i - 1], points[i]) <= tol) return true;
    }
    return false;
  }
  return boundingBox().adjusted(-tolerance * 0.5, -tolerance * 0.5, tolerance * 0.5, tolerance * 0.5).contains(pt);
}

void Annotation::translate(const QPointF& delta) {
  p1 += delta;
  p2 += delta;
  for (auto& pt : points) pt += delta;
}

// AnnotationDocument (Full Snapshot Undo/Redo)
void AnnotationDocument::saveUndoSnapshot() {
  if (m_undoStack.size() >= kMaxUndoSnapshots) {
    m_undoStack.erase(m_undoStack.begin());
  }
  m_undoStack.push_back(m_items);
  m_redoStack.clear();
}

void AnnotationDocument::clear() {
  m_items.clear();
  m_undoStack.clear();
  m_redoStack.clear();
}

void AnnotationDocument::push(Annotation ann) {
  saveUndoSnapshot();
  m_items.push_back(std::move(ann));
}

bool AnnotationDocument::removeAt(int index) {
  if (index < 0 || index >= static_cast<int>(m_items.size())) return false;
  saveUndoSnapshot();
  m_items.erase(m_items.begin() + index);
  return true;
}

bool AnnotationDocument::replaceAt(int index, Annotation ann) {
  if (index < 0 || index >= static_cast<int>(m_items.size())) return false;
  saveUndoSnapshot();
  m_items[static_cast<std::size_t>(index)] = std::move(ann);
  return true;
}

bool AnnotationDocument::undo() {
  if (m_undoStack.empty()) return false;
  m_redoStack.push_back(std::move(m_items));
  m_items = std::move(m_undoStack.back());
  m_undoStack.pop_back();
  return true;
}

bool AnnotationDocument::redo() {
  if (m_redoStack.empty()) return false;
  m_undoStack.push_back(std::move(m_items));
  m_items = std::move(m_redoStack.back());
  m_redoStack.pop_back();
  return true;
}

int AnnotationDocument::nextCounterNumber() const noexcept {
  int maxNum = 0;
  for (const auto& a : m_items) {
    if (a.kind == ToolKind::Counter) maxNum = std::max(maxNum, a.counterNumber);
  }
  return maxNum + 1;
}

void AnnotationDocument::applyPixelate(QImage& img, const QRect& region, int blockSize) {
  if (img.isNull()) return;
  if (img.format() != QImage::Format_ARGB32_Premultiplied) {
    img = img.convertToFormat(QImage::Format_ARGB32_Premultiplied);
  }
  const QRect r = region.intersected(img.rect());
  if (r.isEmpty()) return;
  const int bs = std::clamp(blockSize, 4, 64);

  for (int by = r.top(); by <= r.bottom(); by += bs) {
    const int yEnd = std::min(r.bottom() + 1, by + bs);
    for (int bx = r.left(); bx <= r.right(); bx += bs) {
      const int xEnd = std::min(r.right() + 1, bx + bs);
      std::uint64_t sa = 0, sr = 0, sg = 0, sb = 0, cnt = 0;
      for (int y = by; y < yEnd; ++y) {
        const auto* row = reinterpret_cast<const std::uint32_t*>(img.constScanLine(y));
        for (int x = bx; x < xEnd; ++x) {
          const std::uint32_t px = row[x];
          sa += (px >> 24) & 0xFFu;
          sr += (px >> 16) & 0xFFu;
          sg += (px >> 8) & 0xFFu;
          sb += px & 0xFFu;
          ++cnt;
        }
      }
      if (cnt == 0) continue;
      const std::uint32_t avgA = static_cast<std::uint32_t>(sa / cnt);
      const std::uint32_t avgR = std::min(avgA, static_cast<std::uint32_t>(sr / cnt));
      const std::uint32_t avgG = std::min(avgA, static_cast<std::uint32_t>(sg / cnt));
      const std::uint32_t avgB = std::min(avgA, static_cast<std::uint32_t>(sb / cnt));
      const std::uint32_t avg = (avgA << 24) | (avgR << 16) | (avgG << 8) | avgB;
      for (int y = by; y < yEnd; ++y) {
        auto* row = reinterpret_cast<std::uint32_t*>(img.scanLine(y));
        for (int x = bx; x < xEnd; ++x) row[x] = avg;
      }
    }
  }
}

void AnnotationDocument::applyBlur(QImage& img, const QRect& region, int radius) {
  if (img.isNull()) return;
  if (img.format() != QImage::Format_ARGB32_Premultiplied) {
    img = img.convertToFormat(QImage::Format_ARGB32_Premultiplied);
  }
  const QRect r = region.intersected(img.rect());
  if (r.width() < 2 || r.height() < 2) return;
  const int rad = std::clamp(radius, 1, 64);
  const int rw = r.width();
  const int rh = r.height();
  const std::uint32_t win = static_cast<std::uint32_t>(rad * 2 + 1);

  // Fast O(W * H) 3-pass separable sliding-window box blur (C^2 Gaussian approximation),
  // preserving all 4 premultiplied ARGB channels cleanly.
  std::vector<std::uint32_t> bufA(static_cast<std::size_t>(rw) * static_cast<std::size_t>(rh));
  std::vector<std::uint32_t> bufB(bufA.size());

  for (int y = 0; y < rh; ++y) {
    const auto* src = reinterpret_cast<const std::uint32_t*>(img.constScanLine(r.top() + y)) + r.left();
    std::memcpy(bufA.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(rw),
                src, static_cast<std::size_t>(rw) * sizeof(std::uint32_t));
  }

  for (int pass = 0; pass < 3; ++pass) {
    // Horizontal sliding window
    for (int y = 0; y < rh; ++y) {
      const auto* src = bufA.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(rw);
      auto* dst = bufB.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(rw);

      const std::uint32_t firstPx = src[0];
      std::uint32_t sa = ((firstPx >> 24) & 0xFFu) * static_cast<std::uint32_t>(rad + 1);
      std::uint32_t sr = ((firstPx >> 16) & 0xFFu) * static_cast<std::uint32_t>(rad + 1);
      std::uint32_t sg = ((firstPx >> 8) & 0xFFu) * static_cast<std::uint32_t>(rad + 1);
      std::uint32_t sb = (firstPx & 0xFFu) * static_cast<std::uint32_t>(rad + 1);

      for (int k = 1; k <= rad; ++k) {
        const std::uint32_t px = src[std::min(k, rw - 1)];
        sa += (px >> 24) & 0xFFu;
        sr += (px >> 16) & 0xFFu;
        sg += (px >> 8) & 0xFFu;
        sb += px & 0xFFu;
      }

      for (int x = 0; x < rw; ++x) {
        const std::uint32_t outA = sa / win;
        const std::uint32_t outR = std::min(outA, sr / win);
        const std::uint32_t outG = std::min(outA, sg / win);
        const std::uint32_t outB = std::min(outA, sb / win);
        dst[x] = (outA << 24) | (outR << 16) | (outG << 8) | outB;

        const std::uint32_t outPx = src[std::max(0, x - rad)];
        const std::uint32_t inPx = src[std::min(rw - 1, x + rad + 1)];
        sa = sa + ((inPx >> 24) & 0xFFu) - ((outPx >> 24) & 0xFFu);
        sr = sr + ((inPx >> 16) & 0xFFu) - ((outPx >> 16) & 0xFFu);
        sg = sg + ((inPx >> 8) & 0xFFu) - ((outPx >> 8) & 0xFFu);
        sb = sb + (inPx & 0xFFu) - (outPx & 0xFFu);
      }
    }

    // Vertical sliding window
    const std::size_t stride = static_cast<std::size_t>(rw);
    for (int x = 0; x < rw; ++x) {
      const std::size_t col = static_cast<std::size_t>(x);
      const std::uint32_t firstPx = bufB[col];
      std::uint32_t sa = ((firstPx >> 24) & 0xFFu) * static_cast<std::uint32_t>(rad + 1);
      std::uint32_t sr = ((firstPx >> 16) & 0xFFu) * static_cast<std::uint32_t>(rad + 1);
      std::uint32_t sg = ((firstPx >> 8) & 0xFFu) * static_cast<std::uint32_t>(rad + 1);
      std::uint32_t sb = (firstPx & 0xFFu) * static_cast<std::uint32_t>(rad + 1);

      for (int k = 1; k <= rad; ++k) {
        const std::uint32_t px = bufB[static_cast<std::size_t>(std::min(k, rh - 1)) * stride + col];
        sa += (px >> 24) & 0xFFu;
        sr += (px >> 16) & 0xFFu;
        sg += (px >> 8) & 0xFFu;
        sb += px & 0xFFu;
      }

      for (int y = 0; y < rh; ++y) {
        const std::uint32_t outA = sa / win;
        const std::uint32_t outR = std::min(outA, sr / win);
        const std::uint32_t outG = std::min(outA, sg / win);
        const std::uint32_t outB = std::min(outA, sb / win);
        bufA[static_cast<std::size_t>(y) * stride + col] = (outA << 24) | (outR << 16) | (outG << 8) | outB;

        const std::uint32_t outPx = bufB[static_cast<std::size_t>(std::max(0, y - rad)) * stride + col];
        const std::uint32_t inPx = bufB[static_cast<std::size_t>(std::min(rh - 1, y + rad + 1)) * stride + col];
        sa = sa + ((inPx >> 24) & 0xFFu) - ((outPx >> 24) & 0xFFu);
        sr = sr + ((inPx >> 16) & 0xFFu) - ((outPx >> 16) & 0xFFu);
        sg = sg + ((inPx >> 8) & 0xFFu) - ((outPx >> 8) & 0xFFu);
        sb = sb + (inPx & 0xFFu) - (outPx & 0xFFu);
      }
    }
  }

  for (int y = 0; y < rh; ++y) {
    auto* dst = reinterpret_cast<std::uint32_t*>(img.scanLine(r.top() + y)) + r.left();
    std::memcpy(dst, bufA.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(rw),
                static_cast<std::size_t>(rw) * sizeof(std::uint32_t));
  }
}

QImage AnnotationDocument::renderComposite(
    const QImage& baseImage,
    const QRectF& cropRect,
    const std::vector<Annotation>& items,
    bool studioBackdrop,
    int highlightSelectedIndex) {
  BackdropConfig cfg;
  cfg.preset = studioBackdrop ? BackdropPreset::Obsidian : BackdropPreset::None;
  return renderComposite(baseImage, cropRect, items, cfg, highlightSelectedIndex);
}

QImage AnnotationDocument::renderComposite(
    const QImage& baseImage,
    const QRectF& cropRect,
    const std::vector<Annotation>& items,
    const BackdropConfig& backdrop,
    int highlightSelectedIndex) {
  if (baseImage.isNull()) return {};

  QImage work = (baseImage.format() == QImage::Format_ARGB32_Premultiplied)
      ? baseImage.copy()
      : baseImage.convertToFormat(QImage::Format_ARGB32_Premultiplied);

  // 1. Apply irreversible pixel-level privacy redactions first (in base image space)
  for (const auto& ann : items) {
    if (ann.kind == ToolKind::Pixelate) {
      applyPixelate(work, ann.boundingBox().toAlignedRect(), std::max(10, static_cast<int>(ann.strokeWidth * 3.0)));
    } else if (ann.kind == ToolKind::Blur) {
      applyBlur(work, ann.boundingBox().toAlignedRect(), std::max(8, static_cast<int>(ann.strokeWidth * 2.5)));
    }
  }

  // 2. Render vector annotations cleanly onto work image
  {
    QPainter p(&work);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);

    for (int i = 0; i < static_cast<int>(items.size()); ++i) {
      const auto& ann = items[static_cast<std::size_t>(i)];
      switch (ann.kind) {
        case ToolKind::Arrow:
          drawTaperedArrow(p, ann.p1, ann.p2, ann.color, ann.strokeWidth);
          break;
        case ToolKind::Rect: {
          const QRectF r = QRectF(ann.p1, ann.p2).normalized();
          p.setPen(QPen(ann.color, ann.strokeWidth, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
          QColor fill = ann.color;
          fill.setAlpha(ann.filled ? 46 : 0);
          p.setBrush(ann.filled ? QBrush(fill) : Qt::NoBrush);
          p.drawRoundedRect(r, 4.0, 4.0);
          break;
        }
        case ToolKind::Ellipse: {
          const QRectF r = QRectF(ann.p1, ann.p2).normalized();
          p.setPen(QPen(ann.color, ann.strokeWidth));
          QColor fill = ann.color;
          fill.setAlpha(ann.filled ? 46 : 0);
          p.setBrush(ann.filled ? QBrush(fill) : Qt::NoBrush);
          p.drawEllipse(r);
          break;
        }
        case ToolKind::Pen:
          drawSmoothPolyline(p, ann.points, ann.color, ann.strokeWidth, false);
          break;
        case ToolKind::Highlighter:
          drawSmoothPolyline(p, ann.points, ann.color, ann.strokeWidth, true);
          break;
        case ToolKind::Text:
          drawTextCallout(p, ann);
          break;
        case ToolKind::Counter:
          drawCounterBadge(p, ann);
          break;
        default:
          break;
      }

      if (i == highlightSelectedIndex) {
        const QRectF bb = ann.boundingBox().adjusted(-4.0, -4.0, 4.0, 4.0);
        p.setPen(QPen(QColor(59, 130, 246, 220), 1.5, Qt::DashLine));
        p.setBrush(Qt::NoBrush);
        p.drawRoundedRect(bb, 6.0, 6.0);
      }
    }
  }

  // 3. Apply crop if specified and valid
  if (cropRect.isValid() && cropRect.width() >= 4.0 && cropRect.height() >= 4.0) {
    const QRect cr = cropRect.toAlignedRect().intersected(work.rect());
    if (cr.width() >= 4 && cr.height() >= 4 && cr != work.rect()) {
      work = work.copy(cr);
    }
  }

  // 4. Optional Studio Backdrop with smooth blurred drop shadow
  if (backdrop.preset != BackdropPreset::None) {
    const double scaleRef = std::clamp(static_cast<double>(std::min(work.width(), work.height())) / 800.0, 0.55, 2.4);
    const int pad = std::max(0, static_cast<int>(std::lround(backdrop.paddingPx * scaleRef)));
    const double radius = std::max(0.0, backdrop.cornerRadiusPx * scaleRef);

    QImage framed(work.width() + pad * 2, work.height() + pad * 2, QImage::Format_ARGB32_Premultiplied);
    QPainter p(&framed);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::SmoothPixmapTransform, true);

    QLinearGradient bg(0.0, 0.0, framed.width(), framed.height());
    switch (backdrop.preset) {
      case BackdropPreset::Obsidian:
        bg.setColorAt(0.0, QColor(24, 26, 36));
        bg.setColorAt(0.5, QColor(13, 14, 19));
        bg.setColorAt(1.0, QColor(28, 32, 46));
        break;
      case BackdropPreset::Midnight:
        bg.setColorAt(0.0, QColor(15, 23, 52));
        bg.setColorAt(0.5, QColor(24, 52, 118));
        bg.setColorAt(1.0, QColor(10, 18, 40));
        break;
      case BackdropPreset::Ocean:
        bg.setColorAt(0.0, QColor(14, 116, 144));
        bg.setColorAt(0.5, QColor(37, 99, 235));
        bg.setColorAt(1.0, QColor(30, 58, 138));
        break;
      case BackdropPreset::Sunset:
        bg.setColorAt(0.0, QColor(244, 114, 182));
        bg.setColorAt(0.5, QColor(251, 146, 60));
        bg.setColorAt(1.0, QColor(99, 102, 241));
        break;
      case BackdropPreset::Aurora:
        bg.setColorAt(0.0, QColor(16, 185, 129));
        bg.setColorAt(0.5, QColor(6, 182, 212));
        bg.setColorAt(1.0, QColor(37, 99, 235));
        break;
      case BackdropPreset::Graphite:
        bg.setColorAt(0.0, QColor(42, 44, 52));
        bg.setColorAt(1.0, QColor(22, 23, 28));
        break;
      case BackdropPreset::Ivory:
        bg.setColorAt(0.0, QColor(244, 245, 248));
        bg.setColorAt(1.0, QColor(226, 229, 236));
        break;
      case BackdropPreset::None:
        break;
    }
    p.fillRect(framed.rect(), bg);

    // Subtle radial bloom for mesh depth
    if (backdrop.preset != BackdropPreset::Graphite && backdrop.preset != BackdropPreset::Ivory) {
      QRadialGradient glow(framed.width() * 0.25, framed.height() * 0.18, std::max(framed.width(), framed.height()) * 0.65);
      glow.setColorAt(0.0, QColor(255, 255, 255, 28));
      glow.setColorAt(1.0, QColor(255, 255, 255, 0));
      p.fillRect(framed.rect(), glow);
    }

    const QRectF shotR(pad, pad, work.width(), work.height());
    if (backdrop.shadowStrength > 0 && pad > 0) {
      const int blurRad = std::clamp(
          static_cast<int>(std::lround((backdrop.shadowStrength == 2 ? 18.0 : 10.0) * scaleRef)),
          2, std::max(2, pad));
      const qreal yOffset = (backdrop.shadowStrength == 2 ? 12.0 : 6.0) * scaleRef;
      const int shadowAlpha = (backdrop.shadowStrength == 2) ? 155 : 92;

      QImage shadowLayer(framed.size(), QImage::Format_ARGB32_Premultiplied);
      shadowLayer.fill(Qt::transparent);
      {
        QPainter sp(&shadowLayer);
        sp.setRenderHint(QPainter::Antialiasing, true);
        sp.setPen(Qt::NoPen);
        sp.setBrush(QColor(0, 0, 0, shadowAlpha));
        sp.drawRoundedRect(shotR.translated(0.0, yOffset), radius, radius);
      }
      applyBlur(shadowLayer, shadowLayer.rect(), blurRad);
      p.drawImage(0, 0, shadowLayer);
    }

    QPainterPath clip;
    clip.addRoundedRect(shotR, radius, radius);
    p.save();
    p.setClipPath(clip);
    p.drawImage(shotR.topLeft(), work);
    p.restore();

    const bool lightBg = (backdrop.preset == BackdropPreset::Ivory);
    p.setPen(QPen(lightBg ? QColor(0, 0, 0, 26) : QColor(255, 255, 255, 42), std::max(1.0, scaleRef)));
    p.setBrush(Qt::NoBrush);
    p.drawRoundedRect(shotR, radius, radius);
    return framed;
  }

  return work;
}

// WaylandCapture Implementation
std::string WaylandCapture::findExecutable(const char* name) {
  if (!name || name[0] == '\0') return {};
  const std::string target(name);
  if (target.find('/') != std::string::npos) {
    return isExecutableFile(target) ? target : std::string{};
  }

  if (const char* pathEnv = std::getenv("PATH"); pathEnv && pathEnv[0] != '\0') {
    std::string_view sv(pathEnv);
    std::size_t start = 0;
    while (start <= sv.size()) {
      const std::size_t colon = sv.find(':', start);
      const std::string_view part = (colon == std::string_view::npos)
          ? sv.substr(start)
          : sv.substr(start, colon - start);
      if (!part.empty()) {
        std::string full(part);
        if (full.back() != '/') full.push_back('/');
        full += target;
        if (isExecutableFile(full)) return full;
      }
      if (colon == std::string_view::npos) break;
      start = colon + 1;
    }
  }

  const std::array<const char*, 3> fallbackDirs = {"/usr/local/bin/", "/usr/bin/", "/bin/"};
  for (const char* d : fallbackDirs) {
    const std::string full = std::string(d) + target;
    if (isExecutableFile(full)) return full;
  }
  return {};
}

std::vector<MonitorInfo> WaylandCapture::parseMonitorsJson(const QByteArray& json) {
  std::vector<MonitorInfo> out;
  const auto doc = QJsonDocument::fromJson(json);
  if (!doc.isArray()) return out;

  for (const auto& val : doc.array()) {
    const auto o = val.toObject();
    MonitorInfo m;
    m.name = o.value(QStringLiteral("name")).toString().toStdString();
    m.x = o.value(QStringLiteral("x")).toInt();
    m.y = o.value(QStringLiteral("y")).toInt();
    m.width = o.value(QStringLiteral("width")).toInt();
    m.height = o.value(QStringLiteral("height")).toInt();
    m.scale = std::max(0.5, o.value(QStringLiteral("scale")).toDouble(1.0));
    m.refreshHz = o.value(QStringLiteral("refreshRate")).toDouble(60.0);
    m.transform = o.value(QStringLiteral("transform")).toInt(0);
    // Hyprland wl_output transform 1 (90°), 3 (270°), 5 (flipped-90°), 7 (flipped-270°) swap W & H
    const bool rotated = (m.transform == 1 || m.transform == 3 || m.transform == 5 || m.transform == 7);
    const int effW = rotated ? m.height : m.width;
    const int effH = rotated ? m.width : m.height;
    m.logicalW = static_cast<int>(std::lround(static_cast<double>(effW) / m.scale));
    m.logicalH = static_cast<int>(std::lround(static_cast<double>(effH) / m.scale));
    m.focused = o.value(QStringLiteral("focused")).toBool(false);
    m.activeWorkspaceId = o.value(QStringLiteral("activeWorkspace")).toObject().value(QStringLiteral("id")).toInt(0);
    if (!m.name.empty()) out.push_back(std::move(m));
  }
  return out;
}

std::vector<MonitorInfo> WaylandCapture::listMonitors() {
  const std::string hypr = findExecutable("hyprctl");
  if (hypr.empty()) return {};

  const auto res = runProcess(hypr, {"monitors", "-j"}, nullptr, 0, 256 * 1024);
  if (res.exitCode != 0 || res.stdoutData.empty()) return {};

  return parseMonitorsJson(QByteArray(
      reinterpret_cast<const char*>(res.stdoutData.data()),
      static_cast<qsizetype>(res.stdoutData.size())));
}

std::vector<WindowTarget> WaylandCapture::listWindows() {
  std::vector<WindowTarget> out;
  const std::string hypr = findExecutable("hyprctl");
  if (hypr.empty()) return out;

  const auto res = runProcess(hypr, {"clients", "-j"}, nullptr, 0, 512 * 1024);
  if (res.exitCode != 0 || res.stdoutData.empty()) return out;

  const auto doc = QJsonDocument::fromJson(
      QByteArray(reinterpret_cast<const char*>(res.stdoutData.data()), static_cast<qsizetype>(res.stdoutData.size())));
  if (!doc.isArray()) return out;

  for (const auto& val : doc.array()) {
    const auto o = val.toObject();
    if (!o.value(QStringLiteral("mapped")).toBool(true)) continue;
    const auto at = o.value(QStringLiteral("at")).toArray();
    const auto sz = o.value(QStringLiteral("size")).toArray();
    if (at.size() < 2 || sz.size() < 2) continue;

    WindowTarget wt;
    wt.address = o.value(QStringLiteral("address")).toString().toStdString();
    wt.appClass = o.value(QStringLiteral("class")).toString().toStdString();
    wt.title = o.value(QStringLiteral("title")).toString().toStdString();
    wt.x = at[0].toInt();
    wt.y = at[1].toInt();
    wt.width = sz[0].toInt();
    wt.height = sz[1].toInt();
    wt.workspace = o.value(QStringLiteral("workspace")).toObject().value(QStringLiteral("id")).toInt();
    if (wt.width > 10 && wt.height > 10 && wt.appClass != "org.lerp.Capture") {
      out.push_back(std::move(wt));
    }
  }
  return out;
}

std::string WaylandCapture::defaultAudioSinkMonitor() {
  const std::string pactl = findExecutable("pactl");
  if (pactl.empty()) return {};
  const auto res = runProcess(pactl, {"get-default-sink"}, nullptr, 0, 4096);
  if (res.exitCode != 0 || res.stdoutData.empty()) return {};
  const std::string sink = trimStr(std::string(res.stdoutData.begin(), res.stdoutData.end()));
  return sink.empty() ? std::string{} : (sink + ".monitor");
}

std::string WaylandCapture::defaultAudioMicSource() {
  const std::string pactl = findExecutable("pactl");
  if (pactl.empty()) return {};
  const auto res = runProcess(pactl, {"get-default-source"}, nullptr, 0, 4096);
  if (res.exitCode != 0 || res.stdoutData.empty()) return {};
  return trimStr(std::string(res.stdoutData.begin(), res.stdoutData.end()));
}

QImage WaylandCapture::captureFullScreen(const std::string& monitorName, bool includeCursor, std::string* errorOut) {
  const std::string grim = findExecutable("grim");
  if (grim.empty()) {
    if (errorOut) *errorOut = "grim not found in PATH";
    return {};
  }
  // Uncompressed PPM gives fastest zero-compression pipe directly into QImage
  std::vector<std::string> args = {"-t", "ppm"};
  if (includeCursor) args.push_back("-c");
  if (!monitorName.empty()) {
    args.push_back("-o");
    args.push_back(monitorName);
  }
  args.push_back("-");

  const auto res = runProcess(grim, args, nullptr, 0, 128ULL * 1024ULL * 1024ULL);
  if (res.exitCode != 0 || res.stdoutData.empty()) {
    if (errorOut) *errorOut = res.stderrText.empty() ? "grim capture failed" : trimStr(res.stderrText);
    return {};
  }
  QImage img;
  img.loadFromData(res.stdoutData.data(), static_cast<int>(res.stdoutData.size()), "PPM");
  if (img.isNull() && errorOut) *errorOut = "Failed to decode captured frame";
  return img;
}

QImage WaylandCapture::captureRegion(const RegionRect& region, bool includeCursor, std::string* errorOut) {
  if (!region.valid()) {
    if (errorOut) *errorOut = "Invalid capture region";
    return {};
  }
  const std::string grim = findExecutable("grim");
  if (grim.empty()) {
    if (errorOut) *errorOut = "grim not found in PATH";
    return {};
  }
  std::vector<std::string> args = {"-t", "ppm"};
  if (includeCursor) args.push_back("-c");
  args.push_back("-g");
  args.push_back(region.toGrimGeom());
  args.push_back("-");

  const auto res = runProcess(grim, args, nullptr, 0, 128ULL * 1024ULL * 1024ULL);
  if (res.exitCode != 0 || res.stdoutData.empty()) {
    if (errorOut) *errorOut = res.stderrText.empty() ? "grim region capture failed" : trimStr(res.stderrText);
    return {};
  }
  QImage img;
  img.loadFromData(res.stdoutData.data(), static_cast<int>(res.stdoutData.size()), "PPM");
  if (img.isNull() && errorOut) *errorOut = "Failed to decode captured region";
  return img;
}

std::optional<RegionRect> WaylandCapture::selectRegionInteractive(std::string* errorOut) {
  const std::string slurp = findExecutable("slurp");
  if (slurp.empty()) {
    if (errorOut) *errorOut = "slurp not found in PATH";
    return std::nullopt;
  }
  const auto res = runProcess(slurp, {"-b", "0A0A0A99", "-c", "3B82F6FF", "-w", "2", "-d"}, nullptr, 0, 4096);
  if (res.exitCode != 0 || res.stdoutData.empty()) {
    if (errorOut) *errorOut = "Selection cancelled";
    return std::nullopt;
  }
  const std::string geom = trimStr(std::string(res.stdoutData.begin(), res.stdoutData.end()));
  RegionRect r;
  if (std::sscanf(geom.c_str(), "%d,%d %dx%d", &r.x, &r.y, &r.width, &r.height) == 4 && r.valid()) {
    return r;
  }
  if (errorOut) *errorOut = "Invalid slurp geometry: " + geom;
  return std::nullopt;
}

bool WaylandCapture::copyImageToClipboard(const QImage& image, std::string* errorOut) {
  if (image.isNull()) {
    if (errorOut) *errorOut = "Nothing to copy";
    return false;
  }

  const bool onGuiThread =
      (QGuiApplication::instance() != nullptr &&
       QThread::currentThread() == QGuiApplication::instance()->thread());
  const bool offscreenPlatform =
      (QGuiApplication::instance() != nullptr &&
       QGuiApplication::platformName() == QLatin1String("offscreen"));

  const std::string wlCopy = offscreenPlatform ? std::string{} : findExecutable("wl-copy");
  if (wlCopy.empty()) {
    if (onGuiThread && QGuiApplication::clipboard()) {
      QGuiApplication::clipboard()->setImage(image);
      return true;
    }
    if (errorOut) *errorOut = "wl-copy not found in PATH";
    return false;
  }

  QByteArray pngBytes;
  QBuffer buf(&pngBytes);
  buf.open(QIODevice::WriteOnly);
  if (!image.save(&buf, "PNG")) {
    if (errorOut) *errorOut = "Failed to encode PNG for clipboard";
    return false;
  }

  // Double-fork daemonized wl-copy so clipboard persists after app exit AND
  // the intermediate child is reaped immediately (zero zombies in lerpkit-pool!).
  ignoreSigpipeOnce();
  int inPipe[2] = {-1, -1};
  if (::pipe(inPipe) != 0) {
    if (errorOut) *errorOut = "Failed to create clipboard pipe";
    return false;
  }

  const pid_t mid = ::fork();
  if (mid < 0) {
    ::close(inPipe[0]);
    ::close(inPipe[1]);
    if (errorOut) *errorOut = "Failed to fork clipboard helper";
    return false;
  }
  if (mid == 0) {
    ::setsid();
    const pid_t grand = ::fork();
    if (grand < 0) ::_exit(1);
    if (grand > 0) ::_exit(0); // Reaped immediately by parent -> grandchild reparented to init

    ::dup2(inPipe[0], STDIN_FILENO);
    ::close(inPipe[0]);
    ::close(inPipe[1]);
    const int dn = ::open("/dev/null", O_WRONLY);
    if (dn >= 0) {
      ::dup2(dn, STDOUT_FILENO);
      ::dup2(dn, STDERR_FILENO);
      ::close(dn);
    }
    char* argv[] = {const_cast<char*>(wlCopy.c_str()),
                    const_cast<char*>("--type"),
                    const_cast<char*>("image/png"),
                    nullptr};
    ::execv(wlCopy.c_str(), argv);
    ::_exit(127);
  }

  ::close(inPipe[0]);
  int midStatus = 0;
  while (::waitpid(mid, &midStatus, 0) < 0) {
    if (errno != EINTR) break;
  }

  std::size_t off = 0;
  const std::size_t total = static_cast<std::size_t>(pngBytes.size());
  while (off < total) {
    const ssize_t n = ::write(inPipe[1], pngBytes.constData() + off, total - off);
    if (n > 0) {
      off += static_cast<std::size_t>(n);
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      break;
    }
  }
  ::close(inPipe[1]);

  if (off != total) {
    if (onGuiThread && QGuiApplication::clipboard()) {
      QGuiApplication::clipboard()->setImage(image);
      return true;
    }
    if (errorOut) *errorOut = "Clipboard write failed";
    return false;
  }
  return true;
}

std::filesystem::path WaylandCapture::defaultScreenshotPath(const std::string& ext) {
  const QString dir = QDir::homePath() + QStringLiteral("/Pictures/Screenshots");
  std::error_code ec;
  std::filesystem::create_directories(dir.toStdString(), ec);
  const QString ts = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd_HH-mm-ss"));
  return std::filesystem::path(dir.toStdString()) / ("Screenshot_" + ts.toStdString() + "." + ext);
}

std::filesystem::path WaylandCapture::defaultRecordingPath(const std::string& ext) {
  const QString dir = QDir::homePath() + QStringLiteral("/Videos/Recordings");
  std::error_code ec;
  std::filesystem::create_directories(dir.toStdString(), ec);
  const QString ts = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd_HH-mm-ss"));
  return std::filesystem::path(dir.toStdString()) / ("Recording_" + ts.toStdString() + "." + ext);
}

bool WaylandCapture::saveImage(const QImage& image, const std::filesystem::path& path, std::string* errorOut) {
  if (image.isNull()) {
    if (errorOut) *errorOut = "No image to save";
    return false;
  }
  std::error_code ec;
  if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);

  const std::string ext = [&]() {
    std::string e = path.extension().string();
    std::transform(e.begin(), e.end(), e.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return e;
  }();
  int quality = -1;
  if (ext == ".jpg" || ext == ".jpeg") quality = 92;
  else if (ext == ".webp") quality = 90;

  if (!image.save(QString::fromStdString(path.string()), nullptr, quality)) {
    if (errorOut) *errorOut = "Failed to save image to " + path.string();
    return false;
  }
  return true;
}

// ScreenRecorder (gpu-screen-recorder primary, wf-recorder clean fallback)
ScreenRecorder::~ScreenRecorder() {
  if (isRecording()) stop(nullptr);
}

std::vector<std::string> ScreenRecorder::buildGsrArgs(const RecordOptions& opts,
                                                      const std::filesystem::path& rawOutputPath) {
  std::vector<std::string> args;
  if (opts.region.valid()) {
    const RegionRect aligned = opts.region.evenAligned();
    args.push_back("-w");
    args.push_back("region");
    args.push_back("-region");
    args.push_back(aligned.toGsrRegion());
  } else {
    args.push_back("-w");
    args.push_back(opts.monitorName.empty() ? "screen" : opts.monitorName);
  }

  args.push_back("-c");
  args.push_back("mp4");
  args.push_back("-f");
  args.push_back(std::to_string(std::clamp(opts.fps, 15, 120)));
  args.push_back("-k");
  args.push_back(gsrCodecName(opts.codec));
  args.push_back("-q");
  args.push_back("very_high");
  args.push_back("-cursor");
  args.push_back(opts.showCursor ? "yes" : "no");
  args.push_back("-fallback-cpu-encoding");
  args.push_back("yes");
  args.push_back("-v");
  args.push_back("no");

  if (opts.codec != RecordCodec::Gif) {
    if (opts.recordSystemAudio && opts.recordMic) {
      args.push_back("-a");
      args.push_back("default_output|default_input");
    } else if (opts.recordSystemAudio) {
      args.push_back("-a");
      args.push_back("default_output");
    } else if (opts.recordMic) {
      args.push_back("-a");
      args.push_back("default_input");
    }
  }

  args.push_back("-o");
  args.push_back(rawOutputPath.string());
  return args;
}

std::vector<std::string> ScreenRecorder::buildWfRecorderArgs(const RecordOptions& opts,
                                                             const std::filesystem::path& rawOutputPath,
                                                             const std::string& codecName,
                                                             bool useYuv420,
                                                             const std::string& audioDevice) {
  std::vector<std::string> a;
  if (opts.region.valid()) {
    const RegionRect aligned = opts.region.evenAligned();
    a.push_back("-g");
    a.push_back(aligned.toGrimGeom());
  } else if (!opts.monitorName.empty()) {
    a.push_back("-o");
    a.push_back(opts.monitorName);
  }
  a.push_back("-r");
  a.push_back(std::to_string(std::clamp(opts.fps, 15, 120)));
  a.push_back("-c");
  a.push_back(codecName);
  if (useYuv420) {
    a.push_back("-x");
    a.push_back("yuv420p");
  }
  if (codecName == "libx264") {
    a.push_back("-p");
    a.push_back("preset=ultrafast");
    a.push_back("-p");
    a.push_back("crf=20");
  }
  // Note: wf-recorder does not expose a CLI cursor visibility flag (compositor-controlled).
  if (opts.codec != RecordCodec::Gif && (opts.recordSystemAudio || opts.recordMic)) {
    if (!audioDevice.empty()) {
      a.push_back("-a" + audioDevice);
    } else {
      a.push_back("-a");
    }
  }
  a.push_back("-y");
  a.push_back("-f");
  a.push_back(rawOutputPath.string());
  return a;
}

bool ScreenRecorder::start(const RecordOptions& opts, std::string* errorOut) {
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    if (m_pid > 0) {
      if (errorOut) *errorOut = "Recording already in progress";
      return false;
    }
  }

  const bool convertToGif = (opts.codec == RecordCodec::Gif);
  const std::filesystem::path finalPath = opts.outputPath.empty()
      ? WaylandCapture::defaultRecordingPath(convertToGif ? "gif" : "mp4")
      : opts.outputPath;
  const std::filesystem::path rawPath = convertToGif
      ? (finalPath.parent_path() / (finalPath.stem().string() + "_raw.mp4"))
      : finalPath;

  std::error_code ec;
  if (rawPath.has_parent_path()) {
    std::filesystem::create_directories(rawPath.parent_path(), ec);
  }

  auto spawnRecorder = [](const std::string& binPath,
                          const std::vector<std::string>& args,
                          int& stderrMemFdOut) -> pid_t {
    stderrMemFdOut = ::memfd_create("lerp-rec-stderr", MFD_CLOEXEC);
    const pid_t pid = ::fork();
    if (pid < 0) {
      if (stderrMemFdOut >= 0) {
        ::close(stderrMemFdOut);
        stderrMemFdOut = -1;
      }
      return -1;
    }
    if (pid == 0) {
      const int dn = ::open("/dev/null", O_RDWR);
      if (dn >= 0) {
        ::dup2(dn, STDIN_FILENO);
        ::dup2(dn, STDOUT_FILENO);
        if (stderrMemFdOut < 0) ::dup2(dn, STDERR_FILENO);
        ::close(dn);
      }
      if (stderrMemFdOut >= 0) {
        ::dup2(stderrMemFdOut, STDERR_FILENO); // dup2 clears CLOEXEC on STDERR_FILENO
        ::close(stderrMemFdOut);
      }
      std::vector<std::string> owned = args;
      std::string binOwned = binPath;
      std::vector<char*> argv;
      argv.reserve(owned.size() + 2);
      argv.push_back(binOwned.data());
      for (auto& s : owned) argv.push_back(s.data());
      argv.push_back(nullptr);
      ::execv(binPath.c_str(), argv.data());
      ::_exit(127);
    }
    return pid;
  };

  auto checkStartup = [](pid_t pid, int stderrFd, int waitMs, std::string& errTextOut) -> bool {
    std::this_thread::sleep_for(std::chrono::milliseconds(waitMs));
    int st = 0;
    if (::waitpid(pid, &st, WNOHANG) == pid) {
      errTextOut = readMemfdTail(stderrFd);
      if (stderrFd >= 0) ::close(stderrFd);
      return false;
    }
    if (stderrFd >= 0) ::close(stderrFd);
    return true;
  };

  // Primary engine: gpu-screen-recorder (zero-copy Wayland GPU encoding + multi-track audio + cursor toggle)
  const std::string gsr = WaylandCapture::findExecutable("gpu-screen-recorder");
  std::string gsrErr;
  if (!gsr.empty()) {
    int errFd = -1;
    pid_t pid = spawnRecorder(gsr, buildGsrArgs(opts, rawPath), errFd);
    if (pid > 0) {
      if (checkStartup(pid, errFd, 350, gsrErr)) {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_pid = pid;
        m_convertToGif = convertToGif;
        m_rawRecordPath = rawPath;
        m_finalOutputPath = finalPath;
        m_engineLabel = "Wayland · gpu-screen-recorder (" + gsrCodecName(opts.codec) + ")";
        return true;
      }
      // If HEVC/AV1 failed to initialize on current GPU, retry once with H.264 (+ CPU fallback enabled)
      if (opts.codec == RecordCodec::HevcNvenc || opts.codec == RecordCodec::Av1Nvenc) {
        RecordOptions fallbackOpts = opts;
        fallbackOpts.codec = RecordCodec::H264Nvenc;
        int fbErrFd = -1;
        pid = spawnRecorder(gsr, buildGsrArgs(fallbackOpts, rawPath), fbErrFd);
        std::string fbErr;
        if (pid > 0 && checkStartup(pid, fbErrFd, 350, fbErr)) {
          std::lock_guard<std::mutex> lk(m_mutex);
          m_pid = pid;
          m_convertToGif = convertToGif;
          m_rawRecordPath = rawPath;
          m_finalOutputPath = finalPath;
          m_engineLabel = "Wayland · gpu-screen-recorder (h264 fallback)";
          return true;
        }
        if (!fbErr.empty()) gsrErr = fbErr;
      }
    } else {
      gsrErr = "Failed to launch gpu-screen-recorder";
    }
  }

  // Fallback engine: wf-recorder (used when gpu-screen-recorder is unavailable or fails to start)
  const std::string wf = WaylandCapture::findExecutable("wf-recorder");
  if (wf.empty()) {
    if (errorOut) {
      *errorOut = !gsrErr.empty()
          ? gsrErr
          : "Neither gpu-screen-recorder nor wf-recorder found in PATH";
    }
    return false;
  }

  std::string audioDev;
  if (!convertToGif && (opts.recordSystemAudio || opts.recordMic)) {
    audioDev = opts.recordSystemAudio ? WaylandCapture::defaultAudioSinkMonitor()
                                      : WaylandCapture::defaultAudioMicSource();
  }

  std::string primaryCodec = "h264_nvenc";
  if (opts.codec == RecordCodec::HevcNvenc) primaryCodec = "hevc_nvenc";
  else if (opts.codec == RecordCodec::Av1Nvenc) primaryCodec = "av1_nvenc";

  int errFd = -1;
  pid_t pid = spawnRecorder(wf, buildWfRecorderArgs(opts, rawPath, primaryCodec, true, audioDev), errFd);
  if (pid <= 0) {
    if (errorOut) *errorOut = "Failed to start wf-recorder";
    return false;
  }

  std::string wfErr;
  std::string label = "Wayland · wf-recorder (" + primaryCodec + ")";
  if (!checkStartup(pid, errFd, 350, wfErr)) {
    // Hardware encoder exited immediately -> fall back to libx264 ultrafast
    int fbErrFd = -1;
    pid = spawnRecorder(wf, buildWfRecorderArgs(opts, rawPath, "libx264", true, audioDev), fbErrFd);
    if (pid <= 0) {
      if (errorOut) *errorOut = wfErr.empty() ? "Failed to start wf-recorder fallback" : wfErr;
      return false;
    }
    std::string fbErr;
    if (!checkStartup(pid, fbErrFd, 250, fbErr)) {
      if (errorOut) {
        *errorOut = !fbErr.empty() ? fbErr : (!wfErr.empty() ? wfErr : "wf-recorder failed to initialize");
      }
      return false;
    }
    label = "Wayland · wf-recorder (libx264 CPU Fallback)";
  }

  std::lock_guard<std::mutex> lk(m_mutex);
  m_pid = pid;
  m_convertToGif = convertToGif;
  m_rawRecordPath = rawPath;
  m_finalOutputPath = finalPath;
  m_engineLabel = std::move(label);
  return true;
}

bool ScreenRecorder::stop(std::string* errorOut) {
  pid_t pid = -1;
  bool convertToGif = false;
  std::filesystem::path rawPath;
  std::filesystem::path finalPath;
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    if (m_pid <= 0) return false;
    pid = m_pid;
    m_pid = -1;
    convertToGif = m_convertToGif;
    rawPath = m_rawRecordPath;
    finalPath = m_finalOutputPath;
  }

  // Send SIGINT so gpu-screen-recorder / wf-recorder flushes frames and writes MP4 moov atom cleanly!
  ::kill(pid, SIGINT);
  bool exited = false;
  for (int i = 0; i < 100; ++i) {
    int st = 0;
    const pid_t r = ::waitpid(pid, &st, WNOHANG);
    if (r == pid || (r < 0 && errno == ECHILD)) {
      exited = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  if (!exited) {
    ::kill(pid, SIGTERM);
    int st = 0;
    while (::waitpid(pid, &st, 0) < 0) {
      if (errno != EINTR) break;
    }
  }

  if (convertToGif && std::filesystem::exists(rawPath)) {
    const std::string ffmpeg = WaylandCapture::findExecutable("ffmpeg");
    if (!ffmpeg.empty()) {
      const auto res = runProcess(
          ffmpeg,
          {"-y", "-i", rawPath.string(),
           "-vf", "fps=15,scale='min(1280,iw)':-1:flags=lanczos,split[s0][s1];[s0]palettegen[p];[s1][p]paletteuse",
           finalPath.string()},
          nullptr, 0, 65536);
      if (res.exitCode == 0) {
        std::error_code ec;
        std::filesystem::remove(rawPath, ec);
      } else {
        if (errorOut) {
          *errorOut = res.stderrText.empty()
              ? "GIF conversion failed; raw MP4 kept"
              : ("GIF conversion failed: " + trimStr(res.stderrText));
        }
        std::lock_guard<std::mutex> lk(m_mutex);
        m_finalOutputPath = rawPath;
        finalPath = rawPath;
      }
    }
  }

  if (!std::filesystem::exists(finalPath)) {
    if (errorOut) *errorOut = "Recording file was not created";
    return false;
  }
  return true;
}

bool ScreenRecorder::isRecording() const noexcept {
  std::lock_guard<std::mutex> lk(m_mutex);
  return m_pid > 0;
}

bool ScreenRecorder::isProcessAlive() const {
  std::lock_guard<std::mutex> lk(m_mutex);
  if (m_pid <= 0) return false;
  int st = 0;
  const pid_t r = ::waitpid(m_pid, &st, WNOHANG);
  if (r == 0) return true;
  // Child exited/crashed (reaped!) or ECHILD - mark dead immediately so timer stops ticking
  m_pid = -1;
  return false;
}

std::filesystem::path ScreenRecorder::outputPath() const {
  std::lock_guard<std::mutex> lk(m_mutex);
  return m_finalOutputPath;
}

std::string ScreenRecorder::activeEngineLabel() const {
  std::lock_guard<std::mutex> lk(m_mutex);
  return m_engineLabel;
}

std::uint64_t ScreenRecorder::currentFileSizeBytes() const {
  std::filesystem::path raw;
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    raw = m_rawRecordPath;
  }
  std::error_code ec;
  const auto sz = std::filesystem::file_size(raw, ec);
  return ec ? 0 : static_cast<std::uint64_t>(sz);
}

} // namespace lerp::capture
