#pragma once

#include "CaptureCore.h"
#include "lerp/kit/LerpKit.hpp"

#include <QColor>
#include <QImage>
#include <QPointF>
#include <QQuickPaintedItem>
#include <QRectF>
#include <QString>

#include <functional>

class QHoverEvent;
class QMouseEvent;
class QPainter;

namespace lerpos::capture {

// Pure C++23 interactive HiDPI canvas for AnnotationDocument editing.
// Supports Select/Move, Crop, Arrow, Rect, Ellipse, Pen, Highlighter, Text, Counter,
// Pixelate, Blur, live Studio Backdrop preview, and full snapshot Undo/Redo.
class AnnotationEditorCanvas final : public QQuickPaintedItem {
public:
  explicit AnnotationEditorCanvas(QQuickItem* parent = nullptr);

  void setBaseImage(const QImage& img);
  void setTool(ToolKind tool);
  void setInkColor(const QColor& color);
  void setStrokeWidth(double widthPx);
  void setFilled(bool filled);
  void setBackdropPreset(BackdropPreset preset);
  void setBackdropConfig(const BackdropConfig& cfg);

  [[nodiscard]] ToolKind tool() const noexcept { return m_tool; }
  [[nodiscard]] const QColor& inkColor() const noexcept { return m_color; }
  [[nodiscard]] double strokeWidth() const noexcept { return m_strokeWidth; }
  [[nodiscard]] bool filled() const noexcept { return m_filled; }
  [[nodiscard]] const BackdropConfig& backdropConfig() const noexcept { return m_backdrop; }
  [[nodiscard]] bool hasCrop() const noexcept { return m_cropRect.isValid() && m_cropRect.width() >= 4.0 && m_cropRect.height() >= 4.0; }
  [[nodiscard]] int selectedIndex() const noexcept { return m_selectedIndex; }
  [[nodiscard]] const AnnotationDocument& document() const noexcept { return m_doc; }

  bool undo();
  bool redo();
  bool deleteSelected();
  void clearSelection();
  void resetCrop();

  [[nodiscard]] QImage renderExportImage() const;
  [[nodiscard]] QSize effectiveOutputSize() const;

  void setOnStateChanged(std::function<void()> cb) { m_onStateChanged = std::move(cb); }
  void setOnRequestTextInput(
      std::function<void(const QString& initialText, std::function<void(const QString&)> onAccept)> cb) {
    m_onRequestText = std::move(cb);
  }

  void paint(QPainter* p) override;

protected:
  void itemChange(ItemChange change, const ItemChangeData& value) override;
  void geometryChange(const QRectF& newGeo, const QRectF& oldGeo) override;
  void hoverMoveEvent(QHoverEvent* ev) override;
  void mousePressEvent(QMouseEvent* ev) override;
  void mouseMoveEvent(QMouseEvent* ev) override;
  void mouseReleaseEvent(QMouseEvent* ev) override;
  void mouseDoubleClickEvent(QMouseEvent* ev) override;

private:
  struct ViewportMapping {
    QRectF compDestRect; // Destination rect of full composited image (including backdrop padding)
    QRectF shotDestRect; // Destination rect of the active screenshot area
    QPointF cropOrigin;  // Top-left in baseImage coordinates
    double scale = 1.0;  // canvas pixels per image pixel
  };

  void invalidatePreview();
  void ensurePreview() const;
  ViewportMapping computeMapping() const;
  QPointF canvasToImage(const QPointF& pt) const;
  QPointF imageToCanvas(const QPointF& pt) const;
  QPointF clampImagePoint(const QPointF& pt) const;
  int hitTestAnnotation(const QPointF& imgPt) const;
  void updateCursorForTool(const QPointF& canvasPos);
  void notifyStateChanged();

  QImage m_baseImage;
  AnnotationDocument m_doc;
  QRectF m_cropRect;
  BackdropConfig m_backdrop;

  ToolKind m_tool = ToolKind::Arrow;
  QColor m_color{239, 68, 68};
  double m_strokeWidth = 4.0;
  bool m_filled = false;
  int m_selectedIndex = -1;

  // Interactive drag state
  bool m_dragging = false;
  bool m_movingSelected = false;
  bool m_movedDuringDrag = false;
  QPointF m_dragStartImg;
  QPointF m_dragCurrImg;
  Annotation m_draftAnn;
  Annotation m_moveOrigAnn;
  QRectF m_draftCrop;

  mutable bool m_previewDirty = true;
  mutable QImage m_cachedPreview;

  std::function<void()> m_onStateChanged;
  std::function<void(const QString&, std::function<void(const QString&)>)> m_onRequestText;
};

} // namespace lerpos::capture
