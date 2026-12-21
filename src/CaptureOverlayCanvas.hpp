#pragma once

#include "CaptureCore.h"
#include "lerp/kit/LerpKit.hpp"

#include <QImage>
#include <QPointF>
#include <QQuickPaintedItem>
#include <QRectF>
#include <QString>

#include <array>
#include <functional>
#include <optional>
#include <vector>

class QHoverEvent;
class QMouseEvent;
class QPainter;

namespace lerpos::capture {

// Domain-specific overlay geometry constants
inline constexpr qreal kModeBtnWidth = 42.0;
inline constexpr qreal kHandleRadius = 4.2;
inline constexpr qreal kHandleHitRadiusSq = 144.0; // 12 dp hit radius
inline constexpr qreal kMinSelSpan = 24.0;
inline constexpr qreal kCountdownDiameter = 88.0;

enum class CaptureMode {
  ShotScreen = 0,
  ShotWindow,
  ShotRegion,
  RecordScreen,
  RecordRegion,
};

enum class SaveTarget {
  Screenshots = 0,
  Desktop,
  Downloads,
  ClipboardOnly,
};

constexpr bool isRecordMode(CaptureMode m) noexcept {
  return m == CaptureMode::RecordScreen || m == CaptureMode::RecordRegion;
}

QString modeLabel(CaptureMode m);
qreal effectiveDpr(const QQuickItem* item) noexcept;
qreal snapPhys(qreal v, qreal dpr) noexcept;
QRectF snapPhysRect(const QRectF& r, qreal dpr) noexcept;

// Crisp HiDPI Vector Mode Glyph Button
class ModeGlyphButton final : public QQuickPaintedItem {
public:
  explicit ModeGlyphButton(CaptureMode mode, QQuickItem* parent = nullptr);

  void setActive(bool active);
  void setOnClick(std::function<void()> cb) { m_onClick = std::move(cb); }
  void setOnHover(std::function<void(bool)> cb) { m_onHover = std::move(cb); }

  void paint(QPainter* p) override;

protected:
  void itemChange(ItemChange change, const ItemChangeData& value) override;
  void hoverEnterEvent(QHoverEvent*) override;
  void hoverLeaveEvent(QHoverEvent*) override;
  void mousePressEvent(QMouseEvent* ev) override;

private:
  CaptureMode m_mode;
  bool m_active = false;
  bool m_hovered = false;
  std::function<void()> m_onClick;
  std::function<void(bool)> m_onHover;
};

// Transparent Fullscreen Selection Overlay (Draws scrim, marquee, handles & badges)
class CaptureOverlayCanvas final : public QQuickPaintedItem {
public:
  explicit CaptureOverlayCanvas(QQuickItem* parent = nullptr);

  void setMonitor(const MonitorInfo& mon);
  void setWindows(const std::vector<WindowTarget>& wins);
  void setFrozenFrame(const QImage& frame);
  void setMode(CaptureMode mode);
  void setSelectionRect(const QRectF& r);
  void setCountdown(int sec);

  [[nodiscard]] QRectF selectionRect() const noexcept { return m_selRect; }
  [[nodiscard]] std::optional<WindowTarget> activeWindowTarget() const;

  void setOnDoubleClickCapture(std::function<void()> cb) { m_onDoubleClick = std::move(cb); }
  void setOnWindowPicked(std::function<void()> cb) { m_onWindowPicked = std::move(cb); }
  void setOnSelectionChanged(std::function<void(const QRectF&)> cb) { m_onSelChanged = std::move(cb); }

  void paint(QPainter* p) override;

protected:
  void itemChange(ItemChange change, const ItemChangeData& value) override;
  void geometryChange(const QRectF& newGeo, const QRectF& oldGeo) override;
  void hoverMoveEvent(QHoverEvent* ev) override;
  void mousePressEvent(QMouseEvent* ev) override;
  void mouseMoveEvent(QMouseEvent* ev) override;
  void mouseReleaseEvent(QMouseEvent*) override;
  void mouseDoubleClickEvent(QMouseEvent* ev) override;

private:
  enum class DragKind { None, Move, Resize, NewRect };

  QRectF defaultSelectionRect() const;
  void resetDefaultSelection();
  QPointF clampPoint(const QPointF& pt) const;
  QRectF clampRectToBounds(const QRectF& r) const;
  QRectF windowRectLocal(const WindowTarget& w) const;
  int hitTestWindow(const QPointF& pt) const;
  static std::array<QPointF, 8> handleCenters(const QRectF& r);
  static int hitTestHandle(const QPointF& pt, const QRectF& r);
  QRectF applyHandleResize(QRectF r, int h, const QPointF& pt) const;
  void updateCursorForPos(const QPointF& pt);

  MonitorInfo m_mon;
  std::vector<WindowTarget> m_windows;
  QImage m_frozenFrame;
  int m_hoveredWinIdx = -1;
  int m_selectedWinIdx = -1;
  CaptureMode m_mode = CaptureMode::ShotRegion;
  QRectF m_selRect;
  DragKind m_dragKind = DragKind::None;
  int m_dragHandle = -1;
  QPointF m_dragStart;
  QRectF m_dragOrigRect;
  QPointF m_lastHoverPos;
  int m_countdownSec = 0;
  std::function<void()> m_onDoubleClick;
  std::function<void()> m_onWindowPicked;
  std::function<void(const QRectF&)> m_onSelChanged;
};

} // namespace lerpos::capture
