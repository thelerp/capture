// Wayland zwlr_layer_shell_v1 screen capture overlay, video recorder, and annotation editor.

#include "CaptureApp.hpp"

#include "lerp/kit/AppEntry.hpp"
#include "lerp/kit/AppSettings.hpp"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonObject>
#include <QPointer>
#include <QProcess>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <string>
#include <thread>
#include <utility>

namespace {

void playCaptureSound() {
  const QString dataHome = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
  const QStringList candidates = {
      dataHome + QStringLiteral("/sounds/lerp/screen-capture.oga"),
      dataHome + QStringLiteral("/sounds/lerp/screen-capture.ogg"),
      dataHome + QStringLiteral("/sounds/lerp/screen-capture.wav"),
      dataHome + QStringLiteral("/sounds/lerp/camera-shutter.oga"),
      dataHome + QStringLiteral("/sounds/lerp/camera-shutter.ogg"),
      dataHome + QStringLiteral("/sounds/lerp/camera-shutter.wav"),
      QStringLiteral("/usr/share/sounds/freedesktop/stereo/screen-capture.oga"),
      QStringLiteral("/usr/share/sounds/freedesktop/stereo/camera-shutter.oga"),
  };
  for (const QString& path : candidates) {
    if (!QFileInfo::exists(path)) continue;
    if (!QStandardPaths::findExecutable(QStringLiteral("pw-play")).isEmpty()) {
      QProcess::startDetached(QStringLiteral("pw-play"), {path});
      return;
    }
    if (!QStandardPaths::findExecutable(QStringLiteral("paplay")).isEmpty()) {
      QProcess::startDetached(QStringLiteral("paplay"), {path});
      return;
    }
    break;
  }
  if (!QStandardPaths::findExecutable(QStringLiteral("canberra-gtk-play")).isEmpty()) {
    QProcess::startDetached(QStringLiteral("canberra-gtk-play"),
                            {QStringLiteral("-i"), QStringLiteral("screen-capture")});
  }
}

void copyTextToClipboard(const QString& text) {
  auto* proc = new QProcess();
  QObject::connect(proc, &QProcess::finished, proc, &QObject::deleteLater);
  QObject::connect(proc, &QProcess::errorOccurred, proc, &QObject::deleteLater);
  proc->start(QStringLiteral("wl-copy"), {});
  if (proc->waitForStarted(400)) {
    proc->write(text.toUtf8());
    proc->closeWriteChannel();
  } else {
    proc->deleteLater();
  }
}

void reportPortalScreenshot(const QString& reqId, bool accepted, const QString& uri) {
  if (reqId.isEmpty()) return;
  QStringList args{QStringLiteral("portal-screenshot"), reqId,
                   accepted ? QStringLiteral("1") : QStringLiteral("0")};
  if (accepted && !uri.isEmpty()) args << uri;
  QProcess::startDetached(QStringLiteral("lerp-shell-ctl"), args);
}

void reportPortalColor(const QString& reqId, bool accepted, double r, double g, double b) {
  if (reqId.isEmpty()) return;
  QProcess::startDetached(QStringLiteral("lerp-shell-ctl"),
                          {QStringLiteral("portal-color"), reqId,
                           accepted ? QStringLiteral("1") : QStringLiteral("0"),
                           QString::number(r, 'f', 6),
                           QString::number(g, 'f', 6),
                           QString::number(b, 'f', 6)});
}

} // namespace

namespace lerp::capture {

using namespace lerp::kit;

void sendDesktopNotification(const QString& title, const QString& body) {
  QProcess::startDetached(QStringLiteral("notify-send"),
                          {QStringLiteral("-a"), QStringLiteral("Lerp Capture"),
                           QStringLiteral("--"), title, body});
}

CaptureApp::CaptureApp(int argc, char* argv[], bool pluginMode)
    : m_pluginMode(pluginMode)
    , m_disp(std::make_shared<UiDispatcher<CaptureApp>>(this))
    , m_recorder(std::make_shared<ScreenRecorder>()) {
  loadPrefs();
  parseArgs(argc, argv);

  // Grab monitor list, active Hyprland windows, AND instant frozen screen frame
  // BEFORE creating our overlay window so tooltips/menus stay frozen and our own UI
  // never appears in the captured frame (zero compositor fade-out race!).
  m_monitors = WaylandCapture::listMonitors();
  if (!m_monitors.empty()) {
    auto it = std::find_if(m_monitors.begin(), m_monitors.end(),
                           [](const MonitorInfo& m) { return m.focused; });
    m_mon = (it != m_monitors.end()) ? *it : m_monitors.front();
  } else {
    m_mon.logicalW = 1920;
    m_mon.logicalH = 1080;
    m_mon.width = 1920;
    m_mon.height = 1080;
    m_mon.scale = 1.0;
  }

  m_windows = WaylandCapture::listWindows();
  const QRect monBounds(m_mon.x, m_mon.y, m_mon.logicalW, m_mon.logicalH);
  const int activeWs = m_mon.activeWorkspaceId;
  std::erase_if(m_windows, [activeWs, &monBounds](const WindowTarget& w) {
    if (w.appClass == "org.lerp.Capture" || w.title == "Capture") return true;
    if (activeWs != 0 && w.workspace != activeWs) return true;
    const QRect wr(w.x, w.y, w.width, w.height);
    return !wr.intersects(monBounds);
  });

  if (m_editImagePath.isEmpty()) {
    m_frozenFrame = WaylandCapture::captureFullScreen(m_mon.name, m_includeCursor, nullptr);
    m_frozenFrameHasCursor = m_includeCursor;
  }

  WindowConfig cfg;
  cfg.title = QStringLiteral("Capture");
  cfg.appId = QStringLiteral("org.lerp.Capture");
  cfg.width = std::max(640, m_mon.logicalW);
  cfg.height = std::max(400, m_mon.logicalH);
  cfg.minWidth = 220;
  cfg.minHeight = static_cast<int>(Tokens::ControlSize::ToolbarBtn);
  cfg.windowRadius = Tokens::Radius::None;
  cfg.frameless = true;
  cfg.showHeader = false;
  cfg.showMinimize = false;
  cfg.showMaximize = false;
  cfg.frameBgRole = ColorRole::Transparent;
  cfg.layerShell.enabled = true;
  cfg.layerShell.layerNamespace = QStringLiteral("lerp-screenshot");
  cfg.layerShell.screenName = QString::fromStdString(m_mon.name);
  cfg.layerShell.layer = LayerPlane::Overlay;
  cfg.layerShell.anchorTop = true;
  cfg.layerShell.anchorBottom = true;
  cfg.layerShell.anchorLeft = true;
  cfg.layerShell.anchorRight = true;
  cfg.layerShell.exclusiveZone = -1;
  cfg.layerShell.keyboard = LayerKeyboard::Exclusive;
  m_win = new Window(cfg);
  if (m_pluginMode) setParent(m_win);

  buildOverlayUi();
  buildRecordingPillUi();
  installShortcuts();

  if (m_rememberSelection && m_savedSelection.isValid()) {
    m_canvas->setSelectionRect(m_savedSelection);
  }
  setMode(m_mode);
  if (m_colorMode) {
    m_canvas->setColorPickerMode(true);
    m_canvas->setOnColorPicked([this](const QColor& c) { onColorPicked(c); });
  }
  if (m_colorMode || m_immediateCapture || !m_editImagePath.isEmpty()) {
    hideOverlayChromeImmediately();
  }

  m_countdownTimer = new QTimer(this);
  m_countdownTimer->setInterval(1000);
  connect(m_countdownTimer, &QTimer::timeout, this, [this]() { onCountdownTick(); });

  m_recTimer = new QTimer(this);
  m_recTimer->setInterval(250);
  connect(m_recTimer, &QTimer::timeout, this, [this]() { onRecTimerTick(); });

  // Defer close while an active recording is flushing its MP4 moov atom so output is never corrupted
  m_win->setCloseHandler([this]() -> bool {
    if (m_stoppingRecording && !m_stopCompleted) {
      return false;
    }
    if (m_recorder && m_recorder->isRecording() && !m_stoppingRecording) {
      stopRecordingAndExit();
      return false;
    }
    return true;
  });

  connect(m_win, &Window::closed, this, [this]() {
    if (m_recTimer) m_recTimer->stop();
    if (m_countdownTimer) m_countdownTimer->stop();
    stopRecDotPulse();
    savePrefs();
    if (!m_portalDelivered) {
      if (!m_portalScreenshotId.isEmpty()) {
        m_portalDelivered = true;
        reportPortalScreenshot(m_portalScreenshotId, false, {});
      } else if (!m_portalColorId.isEmpty()) {
        m_portalDelivered = true;
        reportPortalColor(m_portalColorId, false, 0.0, 0.0, 0.0);
      }
    }
    m_disp->shutdown();
    if (m_editorWin) {
      m_closingFromOverlay = true;
      m_editorWin->close();
      m_editorWin->deleteLater();
      m_editorWin = nullptr;
    }
    joinWorkerThreads();
    if (m_recorder && m_recorder->isRecording()) {
      std::string err;
      m_recorder->stop(&err);
    }
  });

  // Optional immediate capture (--immediate with --screen / --window) or direct edit (--edit <path>)
  if (!m_editImagePath.isEmpty()) {
    QTimer::singleShot(0, m_win, [self = QPointer<CaptureApp>(this)]() {
      auto* raw = self.data();
      if (!raw || !raw->m_win) return;
      QImage loaded(raw->m_editImagePath);
      if (loaded.isNull()) {
        sendDesktopNotification(QStringLiteral("Open Failed"),
                                QStringLiteral("Could not load image: ") + raw->m_editImagePath);
        raw->m_win->close();
        return;
      }
      raw->m_win->hide();
      raw->openAnnotationEditor(loaded);
    });
  } else if (m_immediateCapture && !m_colorMode) {
    QTimer::singleShot(0, m_win, [self = QPointer<CaptureApp>(this)]() {
      auto* raw = self.data();
      if (!raw || !raw->m_win) return;
      raw->executeCaptureOrRecord();
    });
  } else if (!m_win->isLayerShell()) {
    QTimer::singleShot(0, m_win, [self = QPointer<CaptureApp>(this)]() {
      auto* raw = self.data();
      if (raw && raw->m_win && !raw->m_recordingUiActive && !raw->m_editorWin) {
        raw->m_win->showFullScreen();
        raw->positionFloatingControls();
      }
    });
  }
}

CaptureApp::~CaptureApp() {
  if (m_recTimer) m_recTimer->stop();
  if (m_countdownTimer) m_countdownTimer->stop();
  stopRecDotPulse();
  m_disp->shutdown();
  if (m_editorWin) {
    m_closingFromOverlay = true;
    delete m_editorWin;
    m_editorWin = nullptr;
  }
  // Always join worker threads and finish MP4 moov flush before exiting!
  joinWorkerThreads();
  if (m_recorder && m_recorder->isRecording()) {
    std::string err;
    m_recorder->stop(&err);
  }
  if (!m_pluginMode) {
    delete m_win;
    m_win = nullptr;
  }
}

void CaptureApp::joinWorkerThreads() {
  if (m_recStartThread.joinable()) m_recStartThread.join();
  if (m_recStopThread.joinable()) m_recStopThread.join();
  if (m_shotThread.joinable()) m_shotThread.join();
}

void CaptureApp::parseArgs(int argc, char* argv[]) {
  for (int i = 1; i < argc; ++i) {
    if (!argv[i]) continue;
    const QString a = QString::fromLocal8Bit(argv[i]);
    if (a == QLatin1String("--screen") || a == QLatin1String("screen")) m_mode = CaptureMode::ShotScreen;
    else if (a == QLatin1String("--window") || a == QLatin1String("window")) m_mode = CaptureMode::ShotWindow;
    else if (a == QLatin1String("--region") || a == QLatin1String("region")) m_mode = CaptureMode::ShotRegion;
    else if (a == QLatin1String("--record") || a == QLatin1String("record")) m_mode = CaptureMode::RecordScreen;
    else if (a == QLatin1String("--record-region") || a == QLatin1String("record-region")) m_mode = CaptureMode::RecordRegion;
    else if (a == QLatin1String("--annotate")) m_openEditorAfterCapture = true;
    else if (a == QLatin1String("--immediate")) m_immediateCapture = true;
    else if (a == QLatin1String("--ocr") || a == QLatin1String("ocr")) { m_postAction = PostAction::Ocr; m_mode = CaptureMode::ShotRegion; }
    else if (a == QLatin1String("--qr") || a == QLatin1String("qr")) { m_postAction = PostAction::Qr; m_mode = CaptureMode::ShotRegion; }
    else if (a == QLatin1String("--color") || a == QLatin1String("color")) { m_colorMode = true; m_mode = CaptureMode::ShotRegion; }
    else if (a == QLatin1String("--portal-screenshot") && i + 1 < argc && argv[i + 1]) {
      m_portalScreenshotId = QString::fromLocal8Bit(argv[++i]);
      m_mode = CaptureMode::ShotRegion;
    } else if (a == QLatin1String("--portal-color") && i + 1 < argc && argv[i + 1]) {
      m_portalColorId = QString::fromLocal8Bit(argv[++i]);
      m_colorMode = true;
      m_mode = CaptureMode::ShotRegion;
    } else if (a == QLatin1String("--edit") && i + 1 < argc && argv[i + 1]) {
      m_editImagePath = QString::fromLocal8Bit(argv[++i]);
    }
  }
}

void CaptureApp::onColorPicked(const QColor& c) {
  if (!c.isValid()) return;
  if (!m_portalColorId.isEmpty()) {
    m_portalDelivered = true;
    reportPortalColor(m_portalColorId, true, c.redF(), c.greenF(), c.blueF());
  } else {
    const QString hex = c.name(QColor::HexRgb).toUpper();
    copyTextToClipboard(hex);
    sendDesktopNotification(QStringLiteral("Color Copied"), hex);
  }
  if (m_win) m_win->close();
}

void CaptureApp::runOcrOrQr(const QImage& img, bool isQr) {
  const QString tmpDir = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
  const QString baseDir = tmpDir.isEmpty() ? QDir::tempPath() : tmpDir;
  const QString tmpPath = baseDir + QStringLiteral("/lerp-capture-%1.png")
                                        .arg(QDateTime::currentMSecsSinceEpoch());
  if (img.isNull() || !img.save(tmpPath, "PNG")) {
    sendDesktopNotification(isQr ? QStringLiteral("QR Scanner") : QStringLiteral("Screen OCR"),
                            QStringLiteral("Failed to capture region."));
    if (m_win) m_win->close();
    return;
  }
  if (m_shotThread.joinable()) m_shotThread.join();
  auto disp = m_disp;
  m_shotThread = std::thread([disp = std::move(disp), tmpPath, isQr]() {
    QProcess proc;
    if (isQr) {
      proc.start(QStringLiteral("zbarimg"), {QStringLiteral("--quiet"), QStringLiteral("--raw"), tmpPath});
    } else {
      proc.start(QStringLiteral("tesseract"), {tmpPath, QStringLiteral("stdout")});
    }
    const bool started = proc.waitForStarted(2000);
    QString text;
    if (started && proc.waitForFinished(15000)) {
      text = QString::fromUtf8(proc.readAllStandardOutput()).trimmed();
    }
    QFile::remove(tmpPath);
    UiDispatcher<CaptureApp>::post(disp, [disp, started, text, isQr]() {
      if (!started) {
        sendDesktopNotification(isQr ? QStringLiteral("QR Scanner") : QStringLiteral("Screen OCR"),
                                isQr ? QStringLiteral("zbarimg is not installed")
                                     : QStringLiteral("tesseract is not installed"));
      } else if (text.isEmpty()) {
        sendDesktopNotification(isQr ? QStringLiteral("QR Scanner") : QStringLiteral("Screen OCR"),
                                isQr ? QStringLiteral("No QR code found in selection")
                                     : QStringLiteral("No text recognized in selection"));
      } else {
        copyTextToClipboard(text);
        sendDesktopNotification(isQr ? QStringLiteral("QR Code Copied") : QStringLiteral("Copied Text (OCR)"),
                                text.left(120));
      }
      if (auto* raw = disp ? disp->owner.data() : nullptr) {
        raw->m_captureBusy = false;
        if (raw->m_win) raw->m_win->close();
      }
    });
  });
}

void CaptureApp::loadPrefs() {
  lerp::kit::AppSettings prefs(QStringLiteral("capture"));
  const QJsonObject o = prefs.root();
  if (o.isEmpty()) return;
  m_saveTarget = static_cast<SaveTarget>(std::clamp(o.value(QStringLiteral("saveTarget")).toInt(0), 0, 3));
  m_timerSec = o.value(QStringLiteral("timerSec")).toInt(0);
  m_includeCursor = o.value(QStringLiteral("includeCursor")).toBool(false);
  m_copyClipboard = o.value(QStringLiteral("copyClipboard")).toBool(true);
  m_rememberSelection = o.value(QStringLiteral("rememberSelection")).toBool(true);
  m_openEditorAfterCapture = o.value(QStringLiteral("openEditorAfterCapture")).toBool(false);
  m_recCodec = static_cast<RecordCodec>(std::clamp(o.value(QStringLiteral("codec")).toInt(0), 0, 3));
  m_recFps = std::clamp(o.value(QStringLiteral("fps")).toInt(60), 15, 120);
  m_recSysAudio = o.value(QStringLiteral("sysAudio")).toBool(true);
  m_recMic = o.value(QStringLiteral("micAudio")).toBool(false);
  const QJsonObject sr = o.value(QStringLiteral("selection")).toObject();
  if (sr.contains(QStringLiteral("w")) && sr.value(QStringLiteral("w")).toDouble() >= kMinSelSpan) {
    m_savedSelection = QRectF(sr.value(QStringLiteral("x")).toDouble(),
                              sr.value(QStringLiteral("y")).toDouble(),
                              sr.value(QStringLiteral("w")).toDouble(),
                              sr.value(QStringLiteral("h")).toDouble());
  }
}

void CaptureApp::savePrefs() const {
  QJsonObject o;
  o.insert(QStringLiteral("saveTarget"), static_cast<int>(m_saveTarget));
  o.insert(QStringLiteral("timerSec"), m_timerSec);
  o.insert(QStringLiteral("includeCursor"), m_includeCursor);
  o.insert(QStringLiteral("copyClipboard"), m_copyClipboard);
  o.insert(QStringLiteral("rememberSelection"), m_rememberSelection);
  o.insert(QStringLiteral("openEditorAfterCapture"), m_openEditorAfterCapture);
  o.insert(QStringLiteral("codec"), static_cast<int>(m_recCodec));
  o.insert(QStringLiteral("fps"), m_recFps);
  o.insert(QStringLiteral("sysAudio"), m_recSysAudio);
  o.insert(QStringLiteral("micAudio"), m_recMic);
  if (m_canvas && m_canvas->selectionRect().isValid()) {
    const QRectF r = m_canvas->selectionRect();
    QJsonObject sr;
    sr.insert(QStringLiteral("x"), r.x());
    sr.insert(QStringLiteral("y"), r.y());
    sr.insert(QStringLiteral("w"), r.width());
    sr.insert(QStringLiteral("h"), r.height());
    o.insert(QStringLiteral("selection"), sr);
  }
  lerp::kit::AppSettings prefs(QStringLiteral("capture"));
  prefs.setRoot(o);
  (void)prefs.flush();
}

std::filesystem::path CaptureApp::resolveSavePath(bool isVideo, const QString& extOverride) const {
  if (!isVideo && extOverride.isEmpty() && m_saveTarget == SaveTarget::ClipboardOnly) return {};
  const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
  const QString ext = !extOverride.isEmpty()
      ? extOverride
      : (isVideo ? (m_recCodec == RecordCodec::Gif ? QStringLiteral("gif") : QStringLiteral("mp4"))
                 : QStringLiteral("png"));
  const QString name = (isVideo ? QStringLiteral("Recording-") : QStringLiteral("Screenshot-")) +
                       stamp + QLatin1Char('.') + ext;

  QString dir;
  switch (m_saveTarget) {
    case SaveTarget::Desktop:
      dir = QStandardPaths::writableLocation(QStandardPaths::DesktopLocation);
      break;
    case SaveTarget::Downloads:
      dir = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
      break;
    case SaveTarget::Screenshots:
    case SaveTarget::ClipboardOnly:
    default: {
      const QString pics = QStandardPaths::writableLocation(
          isVideo ? QStandardPaths::MoviesLocation : QStandardPaths::PicturesLocation);
      dir = pics + (isVideo ? QStringLiteral("/Recordings") : QStringLiteral("/Screenshots"));
      break;
    }
  }
  if (dir.isEmpty()) dir = QDir::homePath();
  QDir().mkpath(dir);
  return std::filesystem::path(QString(dir + QLatin1Char('/') + name).toStdString());
}

RegionRect CaptureApp::logicalRectToWaylandRegion(const QRectF& localRect) const {
  RegionRect r;
  r.x = m_mon.x + static_cast<int>(std::round(localRect.left()));
  r.y = m_mon.y + static_cast<int>(std::round(localRect.top()));
  r.width = std::max(2, static_cast<int>(std::round(localRect.width())));
  r.height = std::max(2, static_cast<int>(std::round(localRect.height())));
  return r;
}

QImage CaptureApp::cropFromFrozenFrame(CaptureMode mode, const QRectF& localSelRect,
                                       const std::optional<WindowTarget>& winTarget) const {
  if (m_frozenFrame.isNull()) return {};
  if (mode == CaptureMode::ShotScreen) return m_frozenFrame.copy();

  const double sx = static_cast<double>(m_frozenFrame.width()) / std::max(1, m_mon.logicalW);
  const double sy = static_cast<double>(m_frozenFrame.height()) / std::max(1, m_mon.logicalH);

  QRectF localRect = localSelRect;
  if (mode == CaptureMode::ShotWindow && winTarget.has_value()) {
    localRect = QRectF(winTarget->x - m_mon.x, winTarget->y - m_mon.y, winTarget->width, winTarget->height);
  }

  const int px = static_cast<int>(std::floor(localRect.left() * sx));
  const int py = static_cast<int>(std::floor(localRect.top() * sy));
  const int pw = std::max(2, static_cast<int>(std::round(localRect.width() * sx)));
  const int ph = std::max(2, static_cast<int>(std::round(localRect.height() * sy)));
  const QRect cropRect = QRect(px, py, pw, ph).intersected(m_frozenFrame.rect());
  if (cropRect.width() < 2 || cropRect.height() < 2) return {};
  return m_frozenFrame.copy(cropRect);
}

void CaptureApp::triggerPrimaryAction(bool forceAnnotate) {
  if (m_captureBusy) return;
  m_pendingAnnotate = forceAnnotate;
  savePrefs();
  hideOverlayChromeImmediately();
  if (!m_forceCopyOnly && m_timerSec > 0 && !m_countdownTimer->isActive()) {
    m_countdownRemaining = m_timerSec;
    m_canvas->setCountdown(m_countdownRemaining);
    m_countdownTimer->start();
    return;
  }
  executeCaptureOrRecord();
}

void CaptureApp::executeCaptureOrRecord() {
  if (m_captureBusy) return;
  hideOverlayChromeImmediately();
  if (isRecordMode(m_mode)) {
    startRecording();
    return;
  }

  m_captureBusy = true;
  const bool forceCopyOnly = std::exchange(m_forceCopyOnly, false);
  const bool openEditor = !forceCopyOnly && (m_pendingAnnotate || m_openEditorAfterCapture)
      && m_postAction == PostAction::Normal && m_portalScreenshotId.isEmpty();
  m_pendingAnnotate = false;
  const bool wantCopy = forceCopyOnly
      || (m_portalScreenshotId.isEmpty() && (m_copyClipboard || m_saveTarget == SaveTarget::ClipboardOnly));
  std::filesystem::path outPath;
  if (!m_portalScreenshotId.isEmpty()) {
    QString rt = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if (rt.isEmpty()) rt = QDir::tempPath();
    const QString dir = rt + QStringLiteral("/lerp-screenshots");
    QDir().mkpath(dir);
    const QString name = QStringLiteral("portal-%1.png").arg(QDateTime::currentMSecsSinceEpoch());
    outPath = std::filesystem::path(QString(dir + QLatin1Char('/') + name).toStdString());
  } else if (!forceCopyOnly) {
    outPath = resolveSavePath(false);
  }

  const CaptureMode mode = m_mode;
  const std::string monName = m_mon.name;
  const bool incCursor = m_includeCursor;
  auto winTarget = m_canvas->activeWindowTarget();
  if (mode == CaptureMode::ShotWindow && !winTarget.has_value() && !m_windows.empty()) {
    winTarget = m_windows.front();
  }
  const QRectF localSel = m_canvas->selectionRect();
  const RegionRect region = (mode == CaptureMode::ShotWindow && winTarget.has_value())
      ? RegionRect{winTarget->x, winTarget->y, winTarget->width, winTarget->height}
      : logicalRectToWaylandRegion(localSel);

  // Fast zero-delay path: crop directly from our instant frozen screen frame when no timer delay
  // was requested (or Ctrl+C forced immediate copy) and cursor setting matches the frozen frame.
  const bool canUseFrozen = ((forceCopyOnly || m_timerSec == 0) && !m_frozenFrame.isNull()
                             && m_frozenFrameHasCursor == incCursor);

  if (canUseFrozen) {
    const QImage img = cropFromFrozenFrame(mode, localSel, winTarget);
    auto finishFrozen = [self = QPointer<CaptureApp>(this), img, wantCopy, outPath, openEditor]() {
      auto* raw = self.data();
      if (!raw) return;
      raw->hideOverlayChromeImmediately();
      if (raw->m_overlayStage) raw->m_overlayStage->setVisible(false);
      if (raw->m_win) raw->m_win->hide();

      if (raw->m_postAction == PostAction::Ocr || raw->m_postAction == PostAction::Qr) {
        raw->runOcrOrQr(img, raw->m_postAction == PostAction::Qr);
        return;
      }
      if (openEditor) {
        raw->m_captureBusy = false;
        if (img.isNull()) {
          raw->onScreenshotFinished(false, 0, 0, false, false, outPath, "Could not crop frozen screen frame", {});
          return;
        }
        raw->openAnnotationEditor(img);
        return;
      }

      if (raw->m_shotThread.joinable()) raw->m_shotThread.join();
      auto disp = raw->m_disp;
      raw->m_shotThread = std::thread([disp = std::move(disp), img, wantCopy, outPath]() {
        std::string copyErr;
        std::string saveErr;
        const bool ok = !img.isNull();
        const bool copied = (ok && wantCopy) ? WaylandCapture::copyImageToClipboard(img, &copyErr) : false;
        const bool saved = (ok && !outPath.empty()) ? WaylandCapture::saveImage(img, outPath, &saveErr) : false;
        const int imgW = img.width();
        const int imgH = img.height();
        UiDispatcher<CaptureApp>::post(disp, [disp, ok, imgW, imgH, copied, saved, outPath, saveErr]() {
          if (auto* app = disp ? disp->owner.data() : nullptr) {
            app->onScreenshotFinished(ok, imgW, imgH, copied, saved, outPath, {}, saveErr);
          }
        });
      });
    };

    // Exact GNOME ScreenshotUI._onCaptureButtonClicked() behavior: no flashspot — just close()
    // with a single calm 200ms OutQuad opacity fade on overlay, toolbar, and tooltip together.
    if (m_postAction == PostAction::Normal) playCaptureSound();
    if (!m_immediateCapture && m_canvas && m_win && m_win->isVisible() && !Theme::instance().reduceMotion()) {
      fadeChromeTo(m_toolbar, 0.0, 200);
      fadeChromeTo(m_tipPill, 0.0, 200);
      m_canvas->playCaptureDismiss(std::move(finishFrozen));
    } else {
      hideOverlayChromeImmediately();
      finishFrozen();
    }
    return;
  }

  if (m_postAction == PostAction::Normal) playCaptureSound();
  hideOverlayChromeImmediately();
  if (m_overlayStage) m_overlayStage->setVisible(false);
  m_win->hide();

  // Delayed or live re-capture path (timer delay > 0 or cursor toggle changed)
  QTimer::singleShot(160, this, [self = QPointer<CaptureApp>(this), mode, monName, incCursor, region,
                                wantCopy, outPath, openEditor]() {
    auto* raw = self.data();
    if (!raw) return;
    if (raw->m_shotThread.joinable()) raw->m_shotThread.join();
    auto disp = raw->m_disp;
    raw->m_shotThread = std::thread([disp = std::move(disp), mode, monName, incCursor, region,
                                      wantCopy, outPath, openEditor]() {
      std::string capErr;
      QImage img;
      if (mode == CaptureMode::ShotScreen) {
        img = WaylandCapture::captureFullScreen(monName, incCursor, &capErr);
      } else {
        img = WaylandCapture::captureRegion(region, incCursor, &capErr);
      }

      if (openEditor) {
        UiDispatcher<CaptureApp>::post(disp, [disp, img, capErr]() {
          auto* app = disp ? disp->owner.data() : nullptr;
          if (!app) return;
          app->m_captureBusy = false;
          if (img.isNull()) {
            app->onScreenshotFinished(false, 0, 0, false, false, {}, capErr, {});
            return;
          }
          app->openAnnotationEditor(img);
        });
        return;
      }

      std::string copyErr;
      std::string saveErr;
      const bool copied = (!img.isNull() && wantCopy)
          ? WaylandCapture::copyImageToClipboard(img, &copyErr)
          : false;
      const bool saved = (!img.isNull() && !outPath.empty())
          ? WaylandCapture::saveImage(img, outPath, &saveErr)
          : false;
      const int imgW = img.width();
      const int imgH = img.height();
      const bool ok = !img.isNull();

      UiDispatcher<CaptureApp>::post(disp, [disp, ok, imgW, imgH, copied, saved, outPath, capErr, saveErr]() {
        if (auto* app = disp ? disp->owner.data() : nullptr) {
          app->onScreenshotFinished(ok, imgW, imgH, copied, saved, outPath, capErr, saveErr);
        }
      });
    });
  });
}

void CaptureApp::onScreenshotFinished(bool capturedOk, int imgW, int imgH, bool copied, bool saved,
                                      const std::filesystem::path& outPath,
                                      const std::string& capErr, const std::string& saveErr) {
  m_captureBusy = false;
  if (!m_portalScreenshotId.isEmpty()) {
    m_portalDelivered = true;
    const bool ok = capturedOk && saved && !outPath.empty();
    const QString uri = ok ? QUrl::fromLocalFile(QString::fromStdString(outPath.string())).toString() : QString();
    reportPortalScreenshot(m_portalScreenshotId, ok, uri);
    if (m_win) m_win->close();
    return;
  }
  if (!capturedOk) {
    const QString msg = capErr.empty()
        ? QStringLiteral("Could not capture image.")
        : QString::fromStdString(capErr);
    sendDesktopNotification(QStringLiteral("Capture Failed"), msg);
    if (m_win && m_win->isVisible()) {
      m_win->showToast(msg, ToastTone::Danger, 2800);
    } else if (m_win) {
      m_win->close();
    }
    return;
  }

  const bool saveFailed = (!outPath.empty() && !saved);
  if (saveFailed) {
    const QString errMsg = saveErr.empty()
        ? QStringLiteral("Failed to save screenshot to disk.")
        : QString::fromStdString(saveErr);
    sendDesktopNotification(QStringLiteral("Screenshot Save Failed"), errMsg);
    if (m_win && m_win->isVisible()) {
      m_win->showToast(errMsg, ToastTone::Danger, 3200);
      return;
    }
  } else if (saved && copied) {
    sendDesktopNotification(QStringLiteral("Screenshot Saved & Copied"),
                            QString::fromStdString(outPath.filename().string()));
  } else if (saved) {
    sendDesktopNotification(QStringLiteral("Screenshot Saved"),
                            QString::fromStdString(outPath.filename().string()));
  } else if (copied) {
    sendDesktopNotification(QStringLiteral("Screenshot Copied"),
                            QStringLiteral("%1 × %2 PNG copied to clipboard").arg(imgW).arg(imgH));
  }
  if (m_win) m_win->close();
}

} // namespace lerp::capture

LERPKIT_APP_ENTRY("capture", "org.lerp.Capture", "Capture", lerp::capture::CaptureApp)
