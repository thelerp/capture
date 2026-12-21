#include "CaptureOverlayCanvas.hpp"

#include <QCursor>
#include <QFont>
#include <QFontMetricsF>
#include <QHoverEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QQuickWindow>

#include <algorithm>
#include <cmath>

using namespace lerp::kit;

namespace lerpos::capture {

QString modeLabel(CaptureMode m) {
  switch (m) {
    case CaptureMode::ShotScreen:   return QStringLiteral("Capture Entire Screen");
    case CaptureMode::ShotWindow:   return QStringLiteral("Capture Selected Window");
    case CaptureMode::ShotRegion:   return QStringLiteral("Capture Selected Portion");
    case CaptureMode::RecordScreen: return QStringLiteral("Record Entire Screen");
    case CaptureMode::RecordRegion: return QStringLiteral("Record Selected Portion");
  }
  return QStringLiteral("Capture");
}

qreal effectiveDpr(const QQuickItem* item) noexcept {
  if (item && item->window()) {
    const qreal dpr = item->window()->effectiveDevicePixelRatio();
    if (dpr > 0.0) return dpr;
  }
  return 1.0;
}

qreal snapPhys(qreal v, qreal dpr) noexcept {
  return std::round(v * dpr) / dpr;
}

QRectF snapPhysRect(const QRectF& r, qreal dpr) noexcept {
  const qreal x0 = snapPhys(r.left(), dpr);
  const qreal y0 = snapPhys(r.top(), dpr);
  const qreal x1 = snapPhys(r.right(), dpr);
  const qreal y1 = snapPhys(r.bottom(), dpr);
  return QRectF(x0, y0, std::max<qreal>(0.0, x1 - x0), std::max<qreal>(0.0, y1 - y0));
}

// ModeGlyphButton
ModeGlyphButton::ModeGlyphButton(CaptureMode mode, QQuickItem* parent)
    : QQuickPaintedItem(parent), m_mode(mode) {
  setAntialiasing(true);
  setRenderTarget(QQuickPaintedItem::Image);
  setFillColor(Qt::transparent);
  setAcceptedMouseButtons(Qt::LeftButton);
  setAcceptHoverEvents(true);
  setCursor(Qt::PointingHandCursor);
  setImplicitWidth(kModeBtnWidth);
  setImplicitHeight(Tokens::ControlSize::Lg);
  setWidth(kModeBtnWidth);
  setHeight(Tokens::ControlSize::Lg);
  connect(&Theme::instance(), &Theme::changed, this, [this]() { update(); });
}

void ModeGlyphButton::setActive(bool active) {
  if (m_active == active) return;
  m_active = active;
  update();
}

void ModeGlyphButton::paint(QPainter* p) {
  if (!p) return;
  p->setRenderHint(QPainter::Antialiasing, true);

  const qreal dpr = effectiveDpr(this);
  const qreal pad = snapPhys(Tokens::Border::Hairline, dpr);
  const QRectF bounds = snapPhysRect(QRectF(pad, pad, width() - pad * 2.0, height() - pad * 2.0), dpr);
  const qreal pillR = bounds.height() * 0.5;
  if (m_active) {
    p->setPen(Qt::NoPen);
    p->setBrush(resolveColor(ColorRole::SurfaceHigh));
    p->drawRoundedRect(bounds, pillR, pillR);
  } else if (m_hovered) {
    p->setPen(Qt::NoPen);
    p->setBrush(resolveColor(ColorRole::HoverOverlay));
    p->drawRoundedRect(bounds, pillR, pillR);
  }

  const QColor fg = m_active ? resolveColor(ColorRole::Text) : resolveColor(ColorRole::TextSecondary);
  const QColor bgCut = m_active ? resolveColor(ColorRole::SurfaceHigh) : resolveColor(ColorRole::PopoverBg);

  const qreal cx = snapPhys(width() * 0.5, dpr);
  const qreal cy = snapPhys(height() * 0.5, dpr);
  const qreal halfPx = 0.5 / dpr;
  const QRectF box = snapPhysRect(QRectF(cx - 10.5, cy - 8.0, 21.0, 16.0), dpr)
                         .adjusted(halfPx, halfPx, -halfPx, -halfPx);

  QPen stroke(fg, Tokens::Border::Focus, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
  p->setBrush(Qt::NoBrush);

  switch (m_mode) {
    case CaptureMode::ShotScreen:
    case CaptureMode::RecordScreen: {
      p->setPen(stroke);
      p->drawRoundedRect(box, Tokens::Space::Xxs + 0.5, Tokens::Space::Xxs + 0.5);
      const qreal barY = snapPhys(box.top() + Tokens::Space::Xs, dpr) + halfPx;
      p->drawLine(QPointF(box.left() + 0.5, barY), QPointF(box.right() - 0.5, barY));
      p->setPen(Qt::NoPen);
      p->setBrush(fg);
      const QRectF dock = snapPhysRect(QRectF(cx - 4.5, box.bottom() - Tokens::Space::Xs, 9.0, Tokens::Space::Xxs), dpr);
      p->drawRoundedRect(dock, dock.height() * 0.5, dock.height() * 0.5);
      break;
    }
    case CaptureMode::ShotWindow: {
      p->setPen(stroke);
      p->drawRoundedRect(box, Tokens::Space::Xxs + 0.5, Tokens::Space::Xxs + 0.5);
      p->setPen(Qt::NoPen);
      p->setBrush(fg);
      const qreal dotY = snapPhys(box.top() + Tokens::Space::Xs, dpr);
      for (int i = 0; i < 3; ++i) {
        p->drawEllipse(QPointF(snapPhys(box.left() + 3.6 + i * 2.8, dpr), dotY), 0.9, 0.9);
      }
      break;
    }
    case CaptureMode::ShotRegion:
    case CaptureMode::RecordRegion: {
      QPen dashed(fg, Tokens::Border::Focus, Qt::CustomDashLine, Qt::RoundCap, Qt::RoundJoin);
      dashed.setDashPattern({2.6, 2.4});
      p->setPen(dashed);
      p->drawRoundedRect(box, Tokens::Space::Xxs, Tokens::Space::Xxs);
      break;
    }
  }

  // Record dot badge in bottom-right corner for recording modes
  if (isRecordMode(m_mode)) {
    const QPointF badgeCenter(snapPhys(box.right() - 0.5, dpr), snapPhys(box.bottom() - 0.5, dpr));
    p->setPen(Qt::NoPen);
    p->setBrush(bgCut);
    p->drawEllipse(badgeCenter, 5.2, 5.2);
    p->setPen(QPen(fg, 1.35));
    p->setBrush(Qt::NoBrush);
    p->drawEllipse(badgeCenter, 4.1, 4.1);
    p->setPen(Qt::NoPen);
    p->setBrush(m_active ? resolveColor(ColorRole::Danger) : fg);
    p->drawEllipse(badgeCenter, 2.1, 2.1);
  }
}

void ModeGlyphButton::itemChange(ItemChange change, const ItemChangeData& value) {
  QQuickPaintedItem::itemChange(change, value);
  if (change == ItemDevicePixelRatioHasChanged || change == ItemSceneChange) update();
}

void ModeGlyphButton::hoverEnterEvent(QHoverEvent*) {
  m_hovered = true;
  update();
  if (m_onHover) m_onHover(true);
}

void ModeGlyphButton::hoverLeaveEvent(QHoverEvent*) {
  m_hovered = false;
  update();
  if (m_onHover) m_onHover(false);
}

void ModeGlyphButton::mousePressEvent(QMouseEvent* ev) {
  if (ev && ev->button() == Qt::LeftButton) {
    ev->accept();
    if (m_onClick) m_onClick();
  }
}

// CaptureOverlayCanvas
CaptureOverlayCanvas::CaptureOverlayCanvas(QQuickItem* parent)
    : QQuickPaintedItem(parent) {
  setAntialiasing(true);
  setRenderTarget(QQuickPaintedItem::Image);
  setFillColor(Qt::transparent);
  setOpaquePainting(false);
  setAcceptedMouseButtons(Qt::LeftButton);
  setAcceptHoverEvents(true);
  connect(&Theme::instance(), &Theme::changed, this, [this]() { update(); });
}

void CaptureOverlayCanvas::setMonitor(const MonitorInfo& mon) {
  m_mon = mon;
  update();
}

void CaptureOverlayCanvas::setWindows(const std::vector<WindowTarget>& wins) {
  m_windows = wins;
  m_hoveredWinIdx = -1;
  m_selectedWinIdx = wins.empty() ? -1 : 0;
  update();
}

void CaptureOverlayCanvas::setFrozenFrame(const QImage& frame) {
  m_frozenFrame = frame;
  setOpaquePainting(!isRecordMode(m_mode) && !m_frozenFrame.isNull());
  update();
}

void CaptureOverlayCanvas::setMode(CaptureMode mode) {
  m_mode = mode;
  setOpaquePainting(!isRecordMode(m_mode) && !m_frozenFrame.isNull());
  if ((mode == CaptureMode::ShotRegion || mode == CaptureMode::RecordRegion) && !m_selRect.isValid()) {
    resetDefaultSelection();
  }
  updateCursorForPos(m_lastHoverPos);
  update();
}

void CaptureOverlayCanvas::setSelectionRect(const QRectF& r) {
  m_selRect = clampRectToBounds(r);
  update();
}

void CaptureOverlayCanvas::setCountdown(int sec) {
  m_countdownSec = sec;
  update();
}

std::optional<WindowTarget> CaptureOverlayCanvas::activeWindowTarget() const {
  const int idx = (m_selectedWinIdx >= 0 && m_selectedWinIdx < static_cast<int>(m_windows.size()))
      ? m_selectedWinIdx
      : m_hoveredWinIdx;
  if (idx >= 0 && idx < static_cast<int>(m_windows.size())) return m_windows[static_cast<std::size_t>(idx)];
  return std::nullopt;
}

void CaptureOverlayCanvas::paint(QPainter* p) {
  if (!p) return;
  p->setRenderHint(QPainter::Antialiasing, true);

  const qreal dpr = effectiveDpr(this);
  const qreal halfPx = 0.5 / dpr;
  const QRectF full(0.0, 0.0, width(), height());

  // Render crisp frozen screenshot background for screenshot modes (keeps hover menus & tooltips frozen,
  // eliminates race with compositor layer fade-out).
  if (!isRecordMode(m_mode) && !m_frozenFrame.isNull()) {
    p->save();
    p->setRenderHint(QPainter::SmoothPixmapTransform, true);
    p->drawImage(full, m_frozenFrame);
    p->restore();
  }

  const QColor scrimColor = resolveColor(ColorRole::Scrim);
  const QColor accent = resolveColor(ColorRole::Accent);

  if (m_mode == CaptureMode::ShotRegion || m_mode == CaptureMode::RecordRegion) {
    if (!m_selRect.isValid() && width() > 64.0 && height() > 64.0) {
      resetDefaultSelection();
    }
    const QRectF sr = snapPhysRect(m_selRect.normalized(), dpr);
    // Dim everything OUTSIDE the selection marquee
    QPainterPath mask;
    mask.addRect(full);
    mask.addRect(sr);
    mask.setFillRule(Qt::OddEvenFill);
    p->fillPath(mask, scrimColor);

    // Crisp dashed selection border (dark backing + white dashes) snapped to physical pixels
    const QRectF strokeR = sr.adjusted(halfPx, halfPx, -halfPx, -halfPx);
    p->setBrush(Qt::NoBrush);
    p->setPen(QPen(scrimColor, Tokens::Border::Focus, Qt::SolidLine));
    p->drawRect(strokeR);
    QPen dashPen(QColor(255, 255, 255, 235), 1.35, Qt::CustomDashLine);
    dashPen.setDashPattern({4.0, 3.0});
    p->setPen(dashPen);
    p->drawRect(strokeR);

    // 8 crisp white circular handles (4 corners + 4 midpoints)
    if (m_countdownSec <= 0) {
      for (const QPointF& h : handleCenters(sr)) {
        const QPointF snappedH(snapPhys(h.x(), dpr), snapPhys(h.y(), dpr));
        p->setPen(QPen(scrimColor, Tokens::Border::Hairline));
        p->setBrush(QColor(255, 255, 255, 248));
        p->drawEllipse(snappedH, kHandleRadius, kHandleRadius);
      }

      // Borderless tonal dimension readout pill above top-left corner
      const QString dimText = QStringLiteral("%1 × %2")
          .arg(static_cast<int>(std::round(sr.width())))
          .arg(static_cast<int>(std::round(sr.height())));
      QFont f(Theme::instance().fontFamily());
      f.setPixelSize(Tokens::Type::Caption);
      f.setWeight(QFont::Medium);
      const QFontMetricsF fm(f);
      const qreal pw = snapPhys(fm.horizontalAdvance(dimText) + Tokens::Space::Lg, dpr);
      const qreal ph = Tokens::ControlSize::Xs;
      qreal px = sr.left();
      qreal py = sr.top() - ph - Tokens::Space::Sm;
      if (py < Tokens::Space::Md) py = sr.top() + Tokens::Space::Sm;
      px = std::clamp<qreal>(px, Tokens::Space::Md, std::max<qreal>(Tokens::Space::Md, width() - pw - Tokens::Space::Md));
      const QRectF pill = snapPhysRect(QRectF(px, py, pw, ph), dpr);
      QColor pillBg = resolveColor(ColorRole::PopoverBg);
      pillBg.setAlpha(224);
      p->setPen(Qt::NoPen);
      p->setBrush(pillBg);
      p->drawRoundedRect(pill, pill.height() * 0.5, pill.height() * 0.5);
      p->setFont(f);
      p->setPen(resolveColor(ColorRole::Text));
      p->drawText(pill, Qt::AlignCenter, dimText);
    }
  } else if (m_mode == CaptureMode::ShotWindow) {
    const int idx = (m_hoveredWinIdx >= 0) ? m_hoveredWinIdx : m_selectedWinIdx;
    if (idx >= 0 && idx < static_cast<int>(m_windows.size())) {
      const auto& w = m_windows[static_cast<std::size_t>(idx)];
      const QRectF wr = snapPhysRect(windowRectLocal(w).intersected(full), dpr);
      QPainterPath mask;
      mask.addRect(full);
      mask.addRoundedRect(wr, Tokens::Radius::Lg, Tokens::Radius::Lg);
      mask.setFillRule(Qt::OddEvenFill);
      p->fillPath(mask, scrimColor);

      p->setBrush(Qt::NoBrush);
      p->setPen(QPen(accent, Tokens::Border::Ring));
      const qreal inset = snapPhys(Tokens::Border::Hairline, dpr);
      p->drawRoundedRect(wr.adjusted(inset, inset, -inset, -inset), Tokens::Radius::Lg, Tokens::Radius::Lg);

      if (m_countdownSec <= 0) {
        const QString label = QString::fromStdString(w.title.empty() ? w.appClass : w.title);
        QFont f(Theme::instance().fontFamily());
        f.setPixelSize(Tokens::Type::Label);
        f.setWeight(QFont::Medium);
        const QFontMetricsF fm(f);
        const QString elided = fm.elidedText(label, Qt::ElideRight, 320.0);
        const qreal pw = snapPhys(fm.horizontalAdvance(elided) + Tokens::Space::Xl, dpr);
        const qreal ph = Tokens::ControlSize::Sm;
        const qreal maxX = std::max<qreal>(Tokens::Space::Md, width() - pw - Tokens::Space::Md);
        const qreal maxY = std::max<qreal>(Tokens::Space::Md, height() - ph - Tokens::Space::Hero * 3.0);
        const QRectF pill = snapPhysRect(
            QRectF(std::clamp<qreal>(wr.center().x() - pw * 0.5, Tokens::Space::Md, maxX),
                   std::clamp<qreal>(wr.top() + Tokens::Space::Md, Tokens::Space::Md, maxY),
                   pw, ph),
            dpr);
        QColor pillBg = resolveColor(ColorRole::PopoverBg);
        pillBg.setAlpha(232);
        p->setPen(Qt::NoPen);
        p->setBrush(pillBg);
        p->drawRoundedRect(pill, pill.height() * 0.5, pill.height() * 0.5);
        p->setFont(f);
        p->setPen(resolveColor(ColorRole::Text));
        p->drawText(pill, Qt::AlignCenter, elided);
      }
    } else {
      QColor softScrim = scrimColor;
      softScrim.setAlpha(std::max(1, scrimColor.alpha() / 2));
      p->fillRect(full, softScrim);
    }
  } else {
    // Entire Screen (ShotScreen / RecordScreen): subtle luminous accent border frame
    p->setBrush(Qt::NoBrush);
    QColor edge = (m_mode == CaptureMode::RecordScreen) ? resolveColor(ColorRole::Danger) : accent;
    edge.setAlpha(180);
    p->setPen(QPen(edge, Tokens::Border::Ring + Tokens::Border::Hairline));
    const qreal inset = snapPhys(Tokens::Border::Focus, dpr);
    p->drawRect(full.adjusted(inset, inset, -inset, -inset));
  }

  // Borderless countdown badge centered inside target
  if (m_countdownSec > 0) {
    const QPointF center = (m_mode == CaptureMode::ShotRegion || m_mode == CaptureMode::RecordRegion)
        ? m_selRect.center()
        : full.center();
    const qreal half = kCountdownDiameter * 0.5;
    const QRectF circle = snapPhysRect(
        QRectF(center.x() - half, center.y() - half, kCountdownDiameter, kCountdownDiameter), dpr);
    QColor bg = resolveColor(ColorRole::PopoverBg);
    bg.setAlpha(230);
    p->setPen(Qt::NoPen);
    p->setBrush(bg);
    p->drawEllipse(circle);
    QFont cf(Theme::instance().fontFamily());
    cf.setPixelSize(Tokens::Type::Display);
    cf.setWeight(QFont::DemiBold);
    p->setFont(cf);
    p->setPen(resolveColor(ColorRole::Text));
    p->drawText(circle, Qt::AlignCenter, QString::number(m_countdownSec));
  }
}

void CaptureOverlayCanvas::itemChange(ItemChange change, const ItemChangeData& value) {
  QQuickPaintedItem::itemChange(change, value);
  if (change == ItemDevicePixelRatioHasChanged || change == ItemSceneChange) update();
}

void CaptureOverlayCanvas::geometryChange(const QRectF& newGeo, const QRectF& oldGeo) {
  QQuickPaintedItem::geometryChange(newGeo, oldGeo);
  if (newGeo.width() > 64.0 && newGeo.height() > 64.0) {
    if (!m_selRect.isValid()) {
      resetDefaultSelection();
    } else {
      m_selRect = clampRectToBounds(m_selRect);
    }
  }
  update();
}

void CaptureOverlayCanvas::hoverMoveEvent(QHoverEvent* ev) {
  if (!ev) return;
  m_lastHoverPos = ev->position();
  if (m_mode == CaptureMode::ShotWindow) {
    const int hit = hitTestWindow(m_lastHoverPos);
    if (hit != m_hoveredWinIdx) {
      m_hoveredWinIdx = hit;
      update();
    }
    setCursor(hit >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
    return;
  }
  updateCursorForPos(m_lastHoverPos);
}

void CaptureOverlayCanvas::mousePressEvent(QMouseEvent* ev) {
  if (!ev || ev->button() != Qt::LeftButton || m_countdownSec > 0) return;
  const QPointF pt = ev->position();
  if (m_mode == CaptureMode::ShotWindow) {
    const int hit = hitTestWindow(pt);
    if (hit >= 0) {
      m_selectedWinIdx = hit;
      m_hoveredWinIdx = hit;
      update();
      if (m_onWindowPicked) m_onWindowPicked();
    }
    ev->accept();
    return;
  }
  if (m_mode != CaptureMode::ShotRegion && m_mode != CaptureMode::RecordRegion) {
    ev->accept();
    return;
  }

  m_dragStart = pt;
  m_dragOrigRect = m_selRect;
  m_dragHandle = hitTestHandle(pt, m_selRect);
  if (m_dragHandle >= 0) {
    m_dragKind = DragKind::Resize;
  } else if (m_selRect.contains(pt)) {
    m_dragKind = DragKind::Move;
  } else {
    m_dragKind = DragKind::NewRect;
    m_selRect = QRectF(pt, pt);
  }
  ev->accept();
  update();
}

void CaptureOverlayCanvas::mouseMoveEvent(QMouseEvent* ev) {
  if (!ev || m_dragKind == DragKind::None) return;
  const QPointF pt = clampPoint(ev->position());
  if (m_dragKind == DragKind::Move) {
    QRectF r = m_dragOrigRect.translated(pt - m_dragStart);
    if (r.left() < 0.0) r.moveLeft(0.0);
    if (r.top() < 0.0) r.moveTop(0.0);
    if (r.right() > width()) r.moveRight(width());
    if (r.bottom() > height()) r.moveBottom(height());
    m_selRect = r;
  } else if (m_dragKind == DragKind::NewRect) {
    m_selRect = QRectF(m_dragStart, pt).normalized();
  } else if (m_dragKind == DragKind::Resize) {
    m_selRect = applyHandleResize(m_dragOrigRect, m_dragHandle, pt);
  }
  if (m_onSelChanged) m_onSelChanged(m_selRect);
  update();
}

void CaptureOverlayCanvas::mouseReleaseEvent(QMouseEvent*) {
  if (m_dragKind == DragKind::NewRect && (m_selRect.width() < Tokens::Space::Lg || m_selRect.height() < Tokens::Space::Lg)) {
    m_selRect = m_dragOrigRect.isValid() ? m_dragOrigRect : defaultSelectionRect();
  }
  m_dragKind = DragKind::None;
  m_dragHandle = -1;
  if (m_onSelChanged) m_onSelChanged(m_selRect);
  update();
}

void CaptureOverlayCanvas::mouseDoubleClickEvent(QMouseEvent* ev) {
  if (!ev || ev->button() != Qt::LeftButton) return;
  if ((m_mode == CaptureMode::ShotRegion || m_mode == CaptureMode::RecordRegion) &&
      m_selRect.contains(ev->position()) && m_onDoubleClick) {
    m_onDoubleClick();
  }
}

QRectF CaptureOverlayCanvas::defaultSelectionRect() const {
  const qreal w = std::max<qreal>(240.0, width() * 0.56);
  const qreal h = std::max<qreal>(180.0, height() * 0.54);
  return QRectF((width() - w) * 0.5, std::max<qreal>(Tokens::ControlSize::HeroBtn, (height() - h) * 0.44), w, h);
}

void CaptureOverlayCanvas::resetDefaultSelection() {
  if (width() > 64.0 && height() > 64.0) m_selRect = defaultSelectionRect();
}

QPointF CaptureOverlayCanvas::clampPoint(const QPointF& pt) const {
  return QPointF(std::clamp<qreal>(pt.x(), 0.0, std::max<qreal>(1.0, width())),
                 std::clamp<qreal>(pt.y(), 0.0, std::max<qreal>(1.0, height())));
}

QRectF CaptureOverlayCanvas::clampRectToBounds(const QRectF& r) const {
  if (width() <= Tokens::Space::Hero || height() <= Tokens::Space::Hero) return r;
  QRectF out = r.normalized();
  out.setLeft(std::clamp<qreal>(out.left(), 0.0, width() - kMinSelSpan));
  out.setTop(std::clamp<qreal>(out.top(), 0.0, height() - kMinSelSpan));
  out.setRight(std::clamp<qreal>(out.right(), out.left() + kMinSelSpan, width()));
  out.setBottom(std::clamp<qreal>(out.bottom(), out.top() + kMinSelSpan, height()));
  return out;
}

QRectF CaptureOverlayCanvas::windowRectLocal(const WindowTarget& w) const {
  return QRectF(w.x - m_mon.x, w.y - m_mon.y, w.width, w.height);
}

int CaptureOverlayCanvas::hitTestWindow(const QPointF& pt) const {
  for (int i = 0; i < static_cast<int>(m_windows.size()); ++i) {
    if (windowRectLocal(m_windows[static_cast<std::size_t>(i)]).contains(pt)) return i;
  }
  return -1;
}

// 0:TL 1:T 2:TR 3:R 4:BR 5:B 6:BL 7:L
std::array<QPointF, 8> CaptureOverlayCanvas::handleCenters(const QRectF& r) {
  return {
      r.topLeft(),
      QPointF(r.center().x(), r.top()),
      r.topRight(),
      QPointF(r.right(), r.center().y()),
      r.bottomRight(),
      QPointF(r.center().x(), r.bottom()),
      r.bottomLeft(),
      QPointF(r.left(), r.center().y()),
  };
}

int CaptureOverlayCanvas::hitTestHandle(const QPointF& pt, const QRectF& r) {
  const auto pts = handleCenters(r);
  for (int i = 0; i < 8; ++i) {
    const QPointF d = pt - pts[static_cast<std::size_t>(i)];
    if (d.x() * d.x() + d.y() * d.y() <= kHandleHitRadiusSq) return i;
  }
  return -1;
}

QRectF CaptureOverlayCanvas::applyHandleResize(QRectF r, int h, const QPointF& pt) const {
  if (h == 0 || h == 6 || h == 7) r.setLeft(std::min(pt.x(), r.right() - kMinSelSpan));
  if (h == 2 || h == 3 || h == 4) r.setRight(std::max(pt.x(), r.left() + kMinSelSpan));
  if (h == 0 || h == 1 || h == 2) r.setTop(std::min(pt.y(), r.bottom() - kMinSelSpan));
  if (h == 4 || h == 5 || h == 6) r.setBottom(std::max(pt.y(), r.top() + kMinSelSpan));
  return r;
}

void CaptureOverlayCanvas::updateCursorForPos(const QPointF& pt) {
  if (m_mode == CaptureMode::ShotScreen || m_mode == CaptureMode::RecordScreen) {
    setCursor(Qt::ArrowCursor);
    return;
  }
  if (m_mode == CaptureMode::ShotWindow) {
    setCursor(hitTestWindow(pt) >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
    return;
  }
  const int h = hitTestHandle(pt, m_selRect);
  switch (h) {
    case 0: case 4: setCursor(Qt::SizeFDiagCursor); return;
    case 2: case 6: setCursor(Qt::SizeBDiagCursor); return;
    case 1: case 5: setCursor(Qt::SizeVerCursor); return;
    case 3: case 7: setCursor(Qt::SizeHorCursor); return;
    default: break;
  }
  setCursor(m_selRect.contains(pt) ? Qt::SizeAllCursor : Qt::CrossCursor);
}

} // namespace lerpos::capture
