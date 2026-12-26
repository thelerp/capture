#include "CaptureOverlayCanvas.hpp"

#include "lerp/kit/ShellControls.hpp"
#include <lerp/kit/UI.hpp>

#include <QCursor>
#include <QFont>
#include <QFontMetricsF>
#include <QHoverEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPen>
#include <QQuickWindow>

#include <algorithm>
#include <cmath>

using namespace lerp::kit;

namespace lerp::capture {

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

namespace {

QColor lerpColor(const QColor& a, const QColor& b, qreal t) {
  const qreal u = std::clamp<qreal>(t, 0.0, 1.0);
  return QColor::fromRgbF(a.redF() + (b.redF() - a.redF()) * u,
                          a.greenF() + (b.greenF() - a.greenF()) * u,
                          a.blueF() + (b.blueF() - a.blueF()) * u,
                          a.alphaF() + (b.alphaF() - a.alphaF()) * u);
}

FlexItem* makeRectLayer(QQuickItem* parent, qreal z) {
  return ui::HStack(parent).z(z).visible(false).get();
}

} // namespace

// Small painted badge strictly for the countdown circle + progress arc (88x88 px).
class CaptureOverlayCanvas::CountdownBadge final : public QQuickPaintedItem {
public:
  explicit CountdownBadge(QQuickItem* parent = nullptr) : QQuickPaintedItem(parent) {
    setAntialiasing(true);
    setRenderTarget(QQuickPaintedItem::Image);
    setFillColor(Qt::transparent);
    setSize(QSizeF(kCountdownDiameter, kCountdownDiameter));
    setZ(10.0);
    setVisible(false);
  }

  void setState(int sec, qreal ringT, bool recording) {
    m_sec = sec;
    m_ringT = ringT;
    m_recording = recording;
    update();
  }

  void paint(QPainter* p) override {
    if (!p || m_sec <= 0) return;
    p->setRenderHint(QPainter::Antialiasing, true);
    const QRectF circle(0.0, 0.0, width(), height());
    QColor bg = resolveColor(ColorRole::PopoverBg);
    bg.setAlpha(232);
    p->setPen(Qt::NoPen);
    p->setBrush(bg);
    p->drawEllipse(circle);

    const QRectF ringRect = circle.adjusted(4.0, 4.0, -4.0, -4.0);
    QColor track = resolveColor(ColorRole::BorderStrong);
    track.setAlpha(90);
    p->setBrush(Qt::NoBrush);
    p->setPen(QPen(track, 3.0, Qt::SolidLine, Qt::RoundCap));
    p->drawEllipse(ringRect);
    if (m_ringT > 0.001) {
      p->setPen(QPen(resolveColor(m_recording ? ColorRole::Danger : ColorRole::Accent),
                     3.0, Qt::SolidLine, Qt::RoundCap));
      p->drawArc(ringRect, 90 * 16, static_cast<int>(std::lround(360.0 * 16.0 * m_ringT)));
    }

    QFont cf(Theme::instance().fontFamily());
    cf.setPixelSize(Tokens::Type::Display);
    cf.setWeight(QFont::DemiBold);
    p->setFont(cf);
    p->setPen(resolveColor(ColorRole::Text));
    p->drawText(circle, Qt::AlignCenter, QString::number(m_sec));
  }

private:
  int m_sec = 0;
  qreal m_ringT = 0.0;
  bool m_recording = false;
};

// Small painted tooltip strictly for the color picker cursor swatch (~140x36 px).
class CaptureOverlayCanvas::ColorSwatchPill final : public QQuickPaintedItem {
public:
  explicit ColorSwatchPill(QQuickItem* parent = nullptr) : QQuickPaintedItem(parent) {
    setAntialiasing(true);
    setRenderTarget(QQuickPaintedItem::Image);
    setFillColor(Qt::transparent);
    setZ(15.0);
    setVisible(false);
  }

  void setColorSample(const QColor& c, const QPointF& cursor, qreal boundsW, qreal boundsH) {
    if (!c.isValid()) {
      setVisible(false);
      return;
    }
    m_color = c;
    const QString hex = c.name(QColor::HexRgb).toUpper();
    const QString rgb = QStringLiteral("rgb(%1, %2, %3)").arg(c.red()).arg(c.green()).arg(c.blue());
    QFont hf(Theme::instance().fontFamily());
    hf.setPixelSize(Tokens::Type::Label);
    hf.setWeight(QFont::DemiBold);
    QFont rf(Theme::instance().fontFamily());
    rf.setPixelSize(Tokens::Type::Caption);
    const qreal sw = Tokens::ControlSize::Xs;
    const qreal tw = std::max(QFontMetricsF(hf).horizontalAdvance(hex), QFontMetricsF(rf).horizontalAdvance(rgb));
    const qreal pw = std::ceil(Tokens::Space::Md + sw + Tokens::Space::Sm + tw + Tokens::Space::Md + 2.0);
    const qreal ph = Tokens::ControlSize::Lg;
    setSize(QSizeF(pw, ph));
    qreal px = cursor.x() + Tokens::Space::Lg;
    qreal py = cursor.y() + Tokens::Space::Lg;
    if (px + pw + Tokens::Space::Md > boundsW) px = cursor.x() - pw - Tokens::Space::Lg;
    if (py + ph + Tokens::Space::Md > boundsH) py = cursor.y() - ph - Tokens::Space::Lg;
    px = std::clamp<qreal>(px, Tokens::Space::Md, std::max<qreal>(Tokens::Space::Md, boundsW - pw - Tokens::Space::Md));
    py = std::clamp<qreal>(py, Tokens::Space::Md, std::max<qreal>(Tokens::Space::Md, boundsH - ph - Tokens::Space::Md));
    setPosition(QPointF(px, py));
    setVisible(true);
    update();
  }

  void paint(QPainter* p) override {
    if (!p || !m_color.isValid()) return;
    p->setRenderHint(QPainter::Antialiasing, true);
    const QRectF pill(0.5, 0.5, width() - 1.0, height() - 1.0);
    QColor bg = resolveColor(ColorRole::PopoverBg);
    bg.setAlpha(236);
    p->setPen(QPen(resolveColor(ColorRole::Border), Tokens::Border::Hairline));
    p->setBrush(bg);
    p->drawRoundedRect(pill, Tokens::Radius::Lg, Tokens::Radius::Lg);

    const qreal sw = Tokens::ControlSize::Xs;
    const QRectF swR(Tokens::Space::Md, (height() - sw) * 0.5, sw, sw);
    p->setPen(QPen(resolveColor(ColorRole::Border), Tokens::Border::Hairline));
    p->setBrush(m_color);
    p->drawEllipse(swR);

    const qreal tx = swR.right() + Tokens::Space::Sm;
    const qreal tw = std::max<qreal>(1.0, width() - tx - Tokens::Space::Md);
    QFont hf(Theme::instance().fontFamily());
    hf.setPixelSize(Tokens::Type::Label);
    hf.setWeight(QFont::DemiBold);
    p->setFont(hf);
    p->setPen(resolveColor(ColorRole::Text));
    p->drawText(QRectF(tx, Tokens::Space::Xs, tw, height() * 0.5),
                Qt::AlignLeft | Qt::AlignVCenter, m_color.name(QColor::HexRgb).toUpper());

    QFont rf(Theme::instance().fontFamily());
    rf.setPixelSize(Tokens::Type::Caption);
    p->setFont(rf);
    p->setPen(resolveColor(ColorRole::TextMuted));
    p->drawText(QRectF(tx, height() * 0.48, tw, height() * 0.44),
                Qt::AlignLeft | Qt::AlignVCenter,
                QStringLiteral("rgb(%1, %2, %3)").arg(m_color.red()).arg(m_color.green()).arg(m_color.blue()));
  }

private:
  QColor m_color;
};

// ModeGlyphButton (tiny 42x36 painted icon button)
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
  const qreal target = active ? 1.0 : 0.0;
  if (Theme::instance().reduceMotion() || !window()) {
    Motion::stop(this, "mode_btn_active");
    m_activeT = target;
    update();
    return;
  }
  Motion::to(this, "mode_btn_active", m_activeT, target, 200, QEasingCurve::OutQuad,
             [](ModeGlyphButton* self, qreal v) {
               self->m_activeT = v;
               self->update();
             });
}

void ModeGlyphButton::paint(QPainter* p) {
  if (!p) return;
  p->setRenderHint(QPainter::Antialiasing, true);

  const qreal dpr = effectiveDpr(this);
  const qreal pad = snapPhys(Tokens::Border::Hairline, dpr);
  const QRectF bounds = snapPhysRect(QRectF(pad, pad, width() - pad * 2.0, height() - pad * 2.0), dpr);
  const qreal pillR = bounds.height() * 0.5;
  if (m_hoverT > 0.005) {
    QColor hCol = resolveColor(ColorRole::HoverOverlay);
    hCol.setAlphaF(hCol.alphaF() * m_hoverT * (1.0 - m_activeT));
    p->setPen(Qt::NoPen);
    p->setBrush(hCol);
    p->drawRoundedRect(bounds, pillR, pillR);
  }
  if (m_activeT > 0.005) {
    QColor aCol = resolveColor(ColorRole::SurfaceHigh);
    aCol.setAlphaF(aCol.alphaF() * m_activeT);
    p->setPen(Qt::NoPen);
    p->setBrush(aCol);
    p->drawRoundedRect(bounds, pillR, pillR);
  }

  const QColor fg = lerpColor(resolveColor(ColorRole::TextSecondary), resolveColor(ColorRole::Text), m_activeT);
  const QColor bgCut = lerpColor(resolveColor(ColorRole::PopoverBg), resolveColor(ColorRole::SurfaceHigh), m_activeT);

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
  if (Theme::instance().reduceMotion() || !window()) {
    m_hoverT = 1.0;
    update();
  } else {
    Motion::to(this, "mode_btn_hover", m_hoverT, 1.0, 200, QEasingCurve::OutQuad,
               [](ModeGlyphButton* self, qreal v) {
                 self->m_hoverT = v;
                 self->update();
               });
  }
  if (m_onHover) m_onHover(true);
}

void ModeGlyphButton::hoverLeaveEvent(QHoverEvent*) {
  m_hovered = false;
  if (Theme::instance().reduceMotion() || !window()) {
    m_hoverT = 0.0;
    update();
  } else {
    Motion::to(this, "mode_btn_hover", m_hoverT, 0.0, 200, QEasingCurve::OutQuad,
               [](ModeGlyphButton* self, qreal v) {
                 self->m_hoverT = v;
                 self->update();
               });
  }
  if (m_onHover) m_onHover(false);
}

void ModeGlyphButton::mousePressEvent(QMouseEvent* ev) {
  if (ev && ev->button() == Qt::LeftButton) {
    ev->accept();
    if (m_onClick) m_onClick();
  }
}

// CaptureOverlayCanvas (pure GPU scene-graph rects + single-upload frozen ImageItem)
CaptureOverlayCanvas::CaptureOverlayCanvas(QQuickItem* parent)
    : QQuickItem(parent) {
  setAcceptedMouseButtons(Qt::LeftButton);
  setAcceptHoverEvents(true);

  m_frozenItem = ui::Img()
      .z(0.0)
      .fillMode(ImageItem::FillMode::Stretch)
      .visible(false)
      .mount(this);

  m_overlayLayer = new QQuickItem(this);
  m_overlayLayer->setZ(1.0);
  m_overlayLayer->setOpacity(0.0);

  m_scrimTop = makeRectLayer(m_overlayLayer, 1.0);
  m_scrimBottom = makeRectLayer(m_overlayLayer, 1.0);
  m_scrimLeft = makeRectLayer(m_overlayLayer, 1.0);
  m_scrimRight = makeRectLayer(m_overlayLayer, 1.0);

  m_selBorder = makeRectLayer(m_overlayLayer, 2.0);
  for (auto*& h : m_handles) {
    h = ui::HStack(m_overlayLayer)
        .z(3.0)
        .visible(false)
        .curve(CornerCurve::Circular)
        .size(kHandleRadius * 2.0, kHandleRadius * 2.0)
        .get();
  }

  m_dimPill = ui::HStack(m_overlayLayer)
      .z(3.0)
      .visible(false)
      .curve(CornerCurve::Circular)
      .align(FlexAlign::Center)
      .justify(FlexJustify::Center)
      .padding(0.0, Tokens::Space::Sm)
      .minWidth(64.0)
      .fixedHeight(Tokens::ControlSize::Xs)
      .fitContent()
      .children(
          ui::Text()
              .font(Tokens::Type::Caption, QFont::Medium)
              .color(ColorRole::Text)
              .ref(m_dimLabel))
      .get();

  m_winBox = makeRectLayer(m_overlayLayer, 2.0);
  m_winPill = ui::HStack(m_overlayLayer)
      .z(3.0)
      .visible(false)
      .curve(CornerCurve::Circular)
      .align(FlexAlign::Center)
      .justify(FlexJustify::Center)
      .padding(0.0, Tokens::Space::Md)
      .minWidth(72.0)
      .fixedHeight(Tokens::ControlSize::Sm)
      .fitContent()
      .children(
          ui::Text()
              .font(Tokens::Type::Label, QFont::Medium)
              .color(ColorRole::Text)
              .elide(TextElide::Right)
              .maxLines(1)
              .ref(m_winLabel))
      .get();

  m_screenBorder = makeRectLayer(m_overlayLayer, 2.0);

  m_countdownBadge = new CountdownBadge(this);
  m_colorPill = new ColorSwatchPill(this);

  syncTheme();
  connect(&Theme::instance(), &Theme::changed, this, [this]() {
    syncTheme();
    syncVisuals();
  });
}

void CaptureOverlayCanvas::syncTheme() {
  const QColor scrim = resolveColor(ColorRole::Scrim);
  const QColor accent = resolveColor(ColorRole::Accent);
  QColor pillBg = resolveColor(ColorRole::PopoverBg);
  pillBg.setAlpha(228);

  for (FlexItem* s : {m_scrimTop, m_scrimBottom, m_scrimLeft, m_scrimRight}) {
    s->setCustomBackground(scrim, 0.0);
  }
  m_selBorder->setCustomBackground(Qt::transparent, 0.0);
  m_selBorder->setCustomBorder(QColor(255, 255, 255, 240), Tokens::Border::Focus);
  for (FlexItem* h : m_handles) {
    h->setCustomBackground(QColor(255, 255, 255, 250), kHandleRadius);
    h->setCustomBorder(scrim, Tokens::Border::Hairline);
  }
  m_dimPill->setCustomBackground(pillBg, Tokens::ControlSize::Xs * 0.5);
  m_winPill->setCustomBackground(pillBg, Tokens::ControlSize::Sm * 0.5);

  QColor winFill = accent;
  winFill.setAlphaF(0.18);
  m_winBox->setCustomBackground(winFill, Tokens::Radius::Lg);
  m_winBox->setCustomBorder(accent, Tokens::Border::Ring);

  m_screenBorder->setCustomBackground(Qt::transparent, 0.0);
  m_screenBorder->setCustomBorder(
      isRecordMode(m_mode) ? resolveColor(ColorRole::Danger) : QColor(255, 255, 255, 230),
      Tokens::Border::Ring);
}

void CaptureOverlayCanvas::syncFrozenVisibility() {
  if (m_frozenItem) {
    m_frozenItem->setVisible(!isRecordMode(m_mode) && m_frozenItem->hasImage());
  }
}

void CaptureOverlayCanvas::setMonitor(const MonitorInfo& mon) {
  m_mon = mon;
  syncVisuals();
}

void CaptureOverlayCanvas::setWindows(const std::vector<WindowTarget>& wins) {
  m_windows = wins;
  m_hoveredWinIdx = -1;
  m_selectedWinIdx = wins.empty() ? -1 : 0;
  syncVisuals();
}

void CaptureOverlayCanvas::setFrozenFrame(const QImage& frame) {
  m_frozenFrame = frame;
  if (m_frozenItem) {
    m_frozenItem->setImage(frame);
    m_frozenItem->setSize(QSizeF(width(), height()));
  }
  syncFrozenVisibility();
}

void CaptureOverlayCanvas::setMode(CaptureMode mode) {
  const bool changed = (m_mode != mode);
  m_mode = mode;
  syncFrozenVisibility();
  syncTheme();
  if ((mode == CaptureMode::ShotRegion || mode == CaptureMode::RecordRegion) && !m_selRect.isValid()) {
    resetDefaultSelection();
  }
  updateCursorForPos(m_lastHoverPos);
  syncVisuals();
  if (changed && !Theme::instance().reduceMotion() && window() && m_overlayLayer) {
    m_overlayLayer->setOpacity(0.35);
    Motion::toOpacity(m_overlayLayer, 1.0, 200, QEasingCurve::OutQuad);
  }
}

void CaptureOverlayCanvas::setSelectionRect(const QRectF& r) {
  m_selRect = clampRectToBounds(r);
  syncVisuals();
}

void CaptureOverlayCanvas::playIntro() {
  if (!m_overlayLayer) return;
  Motion::stop(m_overlayLayer, "motion_opacity");
  if (Theme::instance().reduceMotion()) {
    m_overlayLayer->setOpacity(1.0);
    return;
  }
  // GNOME screenshot.js open(): opacity 0 -> 1, 200ms OutQuad (pure GPU composite).
  m_overlayLayer->setOpacity(0.0);
  Motion::toOpacity(m_overlayLayer, 1.0, 200, QEasingCurve::OutQuad);
}

void CaptureOverlayCanvas::playCaptureDismiss(std::function<void()> onDone) {
  if (!m_overlayLayer || Theme::instance().reduceMotion()) {
    if (m_overlayLayer) {
      Motion::stop(m_overlayLayer, "motion_opacity");
      m_overlayLayer->setOpacity(0.0);
    }
    if (onDone) onDone();
    return;
  }
  // GNOME screenshot.js close(): opacity 1 -> 0, 200ms OutQuad (pure GPU composite).
  Motion::toOpacity(m_overlayLayer, 0.0, 200, QEasingCurve::OutQuad, std::move(onDone));
}

void CaptureOverlayCanvas::setCountdown(int sec) {
  const bool ticked = (sec > 0 && sec != m_countdownSec);
  m_countdownSec = sec;
  Motion::stop(m_countdownBadge, "countdown_ring");
  if (sec <= 0) {
    if (m_countdownBadge) m_countdownBadge->setVisible(false);
    syncVisuals();
    return;
  }
  syncVisuals();
  if (!m_countdownBadge) return;
  if (Theme::instance().reduceMotion() || !window()) {
    m_countdownBadge->setState(sec, 1.0, isRecordMode(m_mode));
    return;
  }
  if (ticked) {
    const bool rec = isRecordMode(m_mode);
    m_countdownBadge->setState(sec, 1.0, rec);
    Motion::to(m_countdownBadge, "countdown_ring", 1.0, 0.0, 980, QEasingCurve::Linear,
               [sec, rec](CountdownBadge* badge, qreal v) {
                 badge->setState(sec, v, rec);
               });
  }
}

void CaptureOverlayCanvas::setColorPickerMode(bool enabled) {
  if (m_colorPickerMode == enabled) return;
  m_colorPickerMode = enabled;
  if (enabled) setCursor(Qt::CrossCursor);
  syncVisuals();
}

std::optional<WindowTarget> CaptureOverlayCanvas::activeWindowTarget() const {
  const int idx = (m_selectedWinIdx >= 0 && m_selectedWinIdx < static_cast<int>(m_windows.size()))
      ? m_selectedWinIdx
      : m_hoveredWinIdx;
  if (idx >= 0 && idx < static_cast<int>(m_windows.size())) return m_windows[static_cast<std::size_t>(idx)];
  return std::nullopt;
}

void CaptureOverlayCanvas::updateCutoutScrim(const QRectF& hole, qreal dpr) {
  const qreal w = width();
  const qreal h = height();
  const QRectF s = snapPhysRect(hole.intersected(QRectF(0.0, 0.0, w, h)), dpr);

  m_scrimTop->setPosition(QPointF(0.0, 0.0));
  m_scrimTop->setSize(QSizeF(w, std::max<qreal>(0.0, s.top())));
  m_scrimTop->setVisible(s.top() > 0.0);

  m_scrimBottom->setPosition(QPointF(0.0, s.bottom()));
  m_scrimBottom->setSize(QSizeF(w, std::max<qreal>(0.0, h - s.bottom())));
  m_scrimBottom->setVisible(h - s.bottom() > 0.0);

  m_scrimLeft->setPosition(QPointF(0.0, s.top()));
  m_scrimLeft->setSize(QSizeF(std::max<qreal>(0.0, s.left()), s.height()));
  m_scrimLeft->setVisible(s.left() > 0.0 && s.height() > 0.0);

  m_scrimRight->setPosition(QPointF(s.right(), s.top()));
  m_scrimRight->setSize(QSizeF(std::max<qreal>(0.0, w - s.right()), s.height()));
  m_scrimRight->setVisible(w - s.right() > 0.0 && s.height() > 0.0);
}

void CaptureOverlayCanvas::syncVisuals() {
  const qreal w = width();
  const qreal h = height();
  if (w <= 0.0 || h <= 0.0) return;

  const qreal dpr = effectiveDpr(this);
  if (m_frozenItem) m_frozenItem->setSize(QSizeF(w, h));
  if (m_overlayLayer) m_overlayLayer->setSize(QSizeF(w, h));

  auto hideAll = [this]() {
    for (FlexItem* r : {m_scrimTop, m_scrimBottom, m_scrimLeft, m_scrimRight,
                        m_selBorder, m_dimPill, m_winBox, m_winPill, m_screenBorder}) {
      r->setVisible(false);
    }
    for (FlexItem* handle : m_handles) handle->setVisible(false);
  };
  hideAll();

  if (m_colorPickerMode) {
    if (m_colorPill && m_hasHover && m_sampledColor.isValid()) {
      m_colorPill->setColorSample(m_sampledColor, m_lastHoverPos, w, h);
    } else if (m_colorPill) {
      m_colorPill->setVisible(false);
    }
    return;
  }
  if (m_colorPill) m_colorPill->setVisible(false);

  if (m_mode == CaptureMode::ShotRegion || m_mode == CaptureMode::RecordRegion) {
    if (!m_selRect.isValid() && w > 64.0 && h > 64.0) resetDefaultSelection();
    const QRectF sr = snapPhysRect(m_selRect.normalized(), dpr);
    updateCutoutScrim(sr, dpr);

    m_selBorder->setPosition(sr.topLeft());
    m_selBorder->setSize(sr.size());
    m_selBorder->setVisible(true);

    if (m_countdownSec <= 0) {
      const auto centers = handleCenters(sr);
      for (int i = 0; i < 8; ++i) {
        const QPointF c = centers[static_cast<std::size_t>(i)];
        m_handles[static_cast<std::size_t>(i)]->setPosition(
            QPointF(snapPhys(c.x() - kHandleRadius, dpr), snapPhys(c.y() - kHandleRadius, dpr)));
        m_handles[static_cast<std::size_t>(i)]->setVisible(true);
      }

      const QString dimText = QStringLiteral("%1 × %2")
          .arg(static_cast<int>(std::round(sr.width())))
          .arg(static_cast<int>(std::round(sr.height())));
      m_dimLabel->setText(dimText);
      const QSizeF sz = m_dimPill->fitContentNow();
      const qreal pw = std::max<qreal>(64.0, sz.width());
      const qreal ph = Tokens::ControlSize::Xs;
      qreal px = sr.left();
      qreal py = sr.top() - ph - Tokens::Space::Sm;
      if (py < Tokens::Space::Md) py = sr.top() + Tokens::Space::Sm;
      px = std::clamp<qreal>(px, Tokens::Space::Md, std::max<qreal>(Tokens::Space::Md, w - pw - Tokens::Space::Md));
      m_dimPill->setPosition(QPointF(snapPhys(px, dpr), snapPhys(py, dpr)));
      if (!qFuzzyCompare(m_dimPill->width(), pw) || !qFuzzyCompare(m_dimPill->height(), ph)) {
        m_dimPill->setSize(QSizeF(pw, ph));
        m_dimPill->relayout(true);
      }
      m_dimPill->setVisible(true);
    }
  } else if (m_mode == CaptureMode::ShotWindow) {
    const int idx = (m_hoveredWinIdx >= 0) ? m_hoveredWinIdx : m_selectedWinIdx;
    if (idx >= 0 && idx < static_cast<int>(m_windows.size())) {
      const auto& win = m_windows[static_cast<std::size_t>(idx)];
      const QRectF wr = snapPhysRect(windowRectLocal(win).intersected(QRectF(0.0, 0.0, w, h)), dpr);
      updateCutoutScrim(wr, dpr);

      m_winBox->setPosition(wr.topLeft());
      m_winBox->setSize(wr.size());
      m_winBox->setVisible(true);

      if (m_countdownSec <= 0) {
        const QString title = QString::fromStdString(win.title.empty() ? win.appClass : win.title);
        QFont f(Theme::instance().fontFamily());
        f.setPixelSize(Tokens::Type::Label);
        f.setWeight(QFont::Medium);
        const QString elided = QFontMetricsF(f).elidedText(title, Qt::ElideRight, 320.0);
        m_winLabel->setText(elided);
        const QSizeF sz = m_winPill->fitContentNow();
        const qreal pw = std::clamp<qreal>(sz.width(), 72.0, 344.0);
        const qreal ph = Tokens::ControlSize::Sm;
        const qreal maxX = std::max<qreal>(Tokens::Space::Md, w - pw - Tokens::Space::Md);
        const qreal maxY = std::max<qreal>(Tokens::Space::Md, h - ph - Tokens::Space::Hero * 3.0);
        m_winPill->setPosition(QPointF(
            snapPhys(std::clamp<qreal>(wr.center().x() - pw * 0.5, Tokens::Space::Md, maxX), dpr),
            snapPhys(std::clamp<qreal>(wr.top() + Tokens::Space::Md, Tokens::Space::Md, maxY), dpr)));
        if (!qFuzzyCompare(m_winPill->width(), pw) || !qFuzzyCompare(m_winPill->height(), ph)) {
          m_winPill->setSize(QSizeF(pw, ph));
          m_winPill->relayout(true);
        }
        m_winPill->setVisible(true);
      }
    } else {
      m_scrimTop->setPosition(QPointF(0.0, 0.0));
      m_scrimTop->setSize(QSizeF(w, h));
      m_scrimTop->setVisible(true);
    }
  } else {
    m_screenBorder->setPosition(QPointF(0.0, 0.0));
    m_screenBorder->setSize(QSizeF(w, h));
    m_screenBorder->setVisible(true);
  }

  if (m_countdownBadge) {
    if (m_countdownSec > 0) {
      const QPointF center = (m_mode == CaptureMode::ShotRegion || m_mode == CaptureMode::RecordRegion)
          ? m_selRect.center()
          : QPointF(w * 0.5, h * 0.5);
      m_countdownBadge->setPosition(QPointF(center.x() - kCountdownDiameter * 0.5,
                                            center.y() - kCountdownDiameter * 0.5));
      m_countdownBadge->setVisible(true);
    } else {
      m_countdownBadge->setVisible(false);
    }
  }
}

void CaptureOverlayCanvas::itemChange(ItemChange change, const ItemChangeData& value) {
  QQuickItem::itemChange(change, value);
  if (change == ItemDevicePixelRatioHasChanged || change == ItemSceneChange) syncVisuals();
}

void CaptureOverlayCanvas::geometryChange(const QRectF& newGeo, const QRectF& oldGeo) {
  QQuickItem::geometryChange(newGeo, oldGeo);
  if (newGeo.width() > 64.0 && newGeo.height() > 64.0) {
    if (!m_selRect.isValid()) resetDefaultSelection();
    else m_selRect = clampRectToBounds(m_selRect);
  }
  syncVisuals();
}

void CaptureOverlayCanvas::hoverMoveEvent(QHoverEvent* ev) {
  if (!ev) return;
  m_lastHoverPos = ev->position();
  m_hasHover = true;
  if (m_colorPickerMode) {
    setCursor(Qt::CrossCursor);
    if (!m_frozenFrame.isNull() && width() > 0.0 && height() > 0.0) {
      const int ix = std::clamp(static_cast<int>(std::lround(m_lastHoverPos.x() * m_frozenFrame.width() / width())),
                                0, m_frozenFrame.width() - 1);
      const int iy = std::clamp(static_cast<int>(std::lround(m_lastHoverPos.y() * m_frozenFrame.height() / height())),
                                0, m_frozenFrame.height() - 1);
      m_sampledColor = m_frozenFrame.pixelColor(ix, iy);
    }
    syncVisuals();
    return;
  }
  if (m_mode == CaptureMode::ShotWindow) {
    const int hit = hitTestWindow(m_lastHoverPos);
    if (hit != m_hoveredWinIdx) {
      m_hoveredWinIdx = hit;
      syncVisuals();
    }
    setCursor(hit >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
    return;
  }
  updateCursorForPos(m_lastHoverPos);
}

void CaptureOverlayCanvas::mousePressEvent(QMouseEvent* ev) {
  if (!ev || ev->button() != Qt::LeftButton || m_countdownSec > 0) return;
  const QPointF pt = ev->position();
  if (m_colorPickerMode) {
    if (!m_frozenFrame.isNull() && width() > 0.0 && height() > 0.0) {
      const int ix = std::clamp(static_cast<int>(std::lround(pt.x() * m_frozenFrame.width() / width())),
                                0, m_frozenFrame.width() - 1);
      const int iy = std::clamp(static_cast<int>(std::lround(pt.y() * m_frozenFrame.height() / height())),
                                0, m_frozenFrame.height() - 1);
      m_sampledColor = m_frozenFrame.pixelColor(ix, iy);
      if (m_onColorPicked) m_onColorPicked(m_sampledColor);
    }
    ev->accept();
    return;
  }
  if (m_mode == CaptureMode::ShotWindow) {
    const int hit = hitTestWindow(pt);
    if (hit >= 0) {
      m_selectedWinIdx = hit;
      m_hoveredWinIdx = hit;
      syncVisuals();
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
  m_dragKind = (m_dragHandle >= 0) ? DragKind::Resize
      : (m_selRect.contains(pt) ? DragKind::Move : DragKind::NewRect);
  if (m_dragKind == DragKind::NewRect) m_selRect = QRectF(pt, pt);
  ev->accept();
  syncVisuals();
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
  syncVisuals();
}

void CaptureOverlayCanvas::mouseReleaseEvent(QMouseEvent*) {
  if (m_dragKind == DragKind::NewRect && (m_selRect.width() < Tokens::Space::Lg || m_selRect.height() < Tokens::Space::Lg)) {
    m_selRect = m_dragOrigRect.isValid() ? m_dragOrigRect : defaultSelectionRect();
  }
  m_dragKind = DragKind::None;
  m_dragHandle = -1;
  if (m_onSelChanged) m_onSelChanged(m_selRect);
  syncVisuals();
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

} // namespace lerp::capture
