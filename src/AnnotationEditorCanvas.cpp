#include "AnnotationEditorCanvas.hpp"
#include "CaptureOverlayCanvas.hpp"

#include <QCursor>
#include <QFont>
#include <QFontMetricsF>
#include <QHoverEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPen>

#include <algorithm>
#include <cmath>
#include <vector>

using namespace lerp::kit;

namespace lerpos::capture {

AnnotationEditorCanvas::AnnotationEditorCanvas(QQuickItem* parent)
    : QQuickPaintedItem(parent) {
  setAntialiasing(true);
  setRenderTarget(QQuickPaintedItem::Image);
  setFillColor(Qt::transparent);
  setAcceptedMouseButtons(Qt::LeftButton);
  setAcceptHoverEvents(true);
  connect(&Theme::instance(), &Theme::changed, this, [this]() { update(); });
}

void AnnotationEditorCanvas::setBaseImage(const QImage& img) {
  m_baseImage = img;
  m_doc.clear();
  m_cropRect = QRectF();
  m_selectedIndex = -1;
  m_dragging = false;
  m_movingSelected = false;
  invalidatePreview();
  notifyStateChanged();
}

void AnnotationEditorCanvas::setTool(ToolKind tool) {
  if (m_tool == tool) return;
  const bool wasCrop = (m_tool == ToolKind::Crop);
  const bool isCrop = (tool == ToolKind::Crop);
  m_tool = tool;
  if (tool != ToolKind::Select) {
    m_selectedIndex = -1;
  }
  if (wasCrop != isCrop) {
    invalidatePreview();
  }
  updateCursorForTool(QPointF(-1.0, -1.0));
  update();
  notifyStateChanged();
}

void AnnotationEditorCanvas::setInkColor(const QColor& color) {
  m_color = color;
  if (m_selectedIndex >= 0 && m_selectedIndex < static_cast<int>(m_doc.items().size())) {
    Annotation edited = m_doc.items()[static_cast<std::size_t>(m_selectedIndex)];
    if (edited.color != color) {
      edited.color = color;
      m_doc.replaceAt(m_selectedIndex, std::move(edited));
      invalidatePreview();
      notifyStateChanged();
    }
  }
}

void AnnotationEditorCanvas::setStrokeWidth(double widthPx) {
  m_strokeWidth = std::clamp(widthPx, 1.5, 24.0);
  if (m_selectedIndex >= 0 && m_selectedIndex < static_cast<int>(m_doc.items().size())) {
    Annotation edited = m_doc.items()[static_cast<std::size_t>(m_selectedIndex)];
    if (!qFuzzyCompare(edited.strokeWidth, m_strokeWidth)) {
      edited.strokeWidth = m_strokeWidth;
      m_doc.replaceAt(m_selectedIndex, std::move(edited));
      invalidatePreview();
      notifyStateChanged();
    }
  }
}

void AnnotationEditorCanvas::setFilled(bool filled) {
  m_filled = filled;
  if (m_selectedIndex >= 0 && m_selectedIndex < static_cast<int>(m_doc.items().size())) {
    Annotation edited = m_doc.items()[static_cast<std::size_t>(m_selectedIndex)];
    if ((edited.kind == ToolKind::Rect || edited.kind == ToolKind::Ellipse) && edited.filled != filled) {
      edited.filled = filled;
      m_doc.replaceAt(m_selectedIndex, std::move(edited));
      invalidatePreview();
      notifyStateChanged();
    }
  }
}

void AnnotationEditorCanvas::setBackdropPreset(BackdropPreset preset) {
  if (m_backdrop.preset == preset) return;
  m_backdrop.preset = preset;
  invalidatePreview();
  notifyStateChanged();
}

void AnnotationEditorCanvas::setBackdropConfig(const BackdropConfig& cfg) {
  m_backdrop = cfg;
  invalidatePreview();
  notifyStateChanged();
}

bool AnnotationEditorCanvas::undo() {
  if (!m_doc.undo()) return false;
  if (m_selectedIndex >= static_cast<int>(m_doc.items().size())) {
    m_selectedIndex = -1;
  }
  invalidatePreview();
  notifyStateChanged();
  return true;
}

bool AnnotationEditorCanvas::redo() {
  if (!m_doc.redo()) return false;
  if (m_selectedIndex >= static_cast<int>(m_doc.items().size())) {
    m_selectedIndex = -1;
  }
  invalidatePreview();
  notifyStateChanged();
  return true;
}

bool AnnotationEditorCanvas::deleteSelected() {
  if (m_selectedIndex < 0 || m_selectedIndex >= static_cast<int>(m_doc.items().size())) return false;
  if (!m_doc.removeAt(m_selectedIndex)) return false;
  m_selectedIndex = -1;
  invalidatePreview();
  notifyStateChanged();
  return true;
}

void AnnotationEditorCanvas::clearSelection() {
  if (m_selectedIndex < 0) return;
  m_selectedIndex = -1;
  invalidatePreview();
  notifyStateChanged();
}

void AnnotationEditorCanvas::resetCrop() {
  if (!hasCrop()) return;
  m_cropRect = QRectF();
  m_draftCrop = QRectF();
  invalidatePreview();
  notifyStateChanged();
}

QImage AnnotationEditorCanvas::renderExportImage() const {
  return AnnotationDocument::renderComposite(m_baseImage, m_cropRect, m_doc.items(), m_backdrop, -1);
}

QSize AnnotationEditorCanvas::effectiveOutputSize() const {
  if (m_baseImage.isNull()) return {};
  int w = m_baseImage.width();
  int h = m_baseImage.height();
  if (hasCrop()) {
    const QRect cr = m_cropRect.toAlignedRect().intersected(m_baseImage.rect());
    if (cr.width() >= 4 && cr.height() >= 4) {
      w = cr.width();
      h = cr.height();
    }
  }
  if (m_backdrop.preset != BackdropPreset::None) {
    const double scaleRef = std::clamp(static_cast<double>(std::min(w, h)) / 800.0, 0.55, 2.4);
    const int pad = std::max(0, static_cast<int>(std::lround(m_backdrop.paddingPx * scaleRef)));
    w += pad * 2;
    h += pad * 2;
  }
  return QSize(w, h);
}

void AnnotationEditorCanvas::invalidatePreview() {
  m_previewDirty = true;
  update();
}

void AnnotationEditorCanvas::ensurePreview() const {
  if (!m_previewDirty || m_baseImage.isNull()) return;
  m_previewDirty = false;

  std::vector<Annotation> previewItems = m_doc.items();
  if (m_dragging) {
    if (m_movingSelected && m_selectedIndex >= 0 && m_selectedIndex < static_cast<int>(previewItems.size())) {
      previewItems[static_cast<std::size_t>(m_selectedIndex)] = m_draftAnn;
    } else if (!m_movingSelected && m_tool != ToolKind::Crop && m_tool != ToolKind::Select &&
               m_tool != ToolKind::Pixelate && m_tool != ToolKind::Blur) {
      previewItems.push_back(m_draftAnn);
    }
  }

  // While using the Crop tool, display the full uncropped image without backdrop so the user
  // can see and adjust the full frame before cropping.
  const bool cropView = (m_tool == ToolKind::Crop);
  const QRectF previewCrop = cropView ? QRectF() : m_cropRect;
  const BackdropConfig previewBg = cropView ? BackdropConfig{} : m_backdrop;
  const int hiIdx = cropView ? -1 : m_selectedIndex;

  m_cachedPreview = AnnotationDocument::renderComposite(
      m_baseImage, previewCrop, previewItems, previewBg, hiIdx);
}

AnnotationEditorCanvas::ViewportMapping AnnotationEditorCanvas::computeMapping() const {
  ViewportMapping map;
  if (m_baseImage.isNull() || width() <= 8.0 || height() <= 8.0) return map;

  const bool cropView = (m_tool == ToolKind::Crop);
  QRect activeRect = m_baseImage.rect();
  if (!cropView && hasCrop()) {
    const QRect cr = m_cropRect.toAlignedRect().intersected(m_baseImage.rect());
    if (cr.width() >= 4 && cr.height() >= 4) activeRect = cr;
  }

  int pad = 0;
  if (!cropView && m_backdrop.preset != BackdropPreset::None) {
    const double scaleRef =
        std::clamp(static_cast<double>(std::min(activeRect.width(), activeRect.height())) / 800.0, 0.55, 2.4);
    pad = std::max(0, static_cast<int>(std::lround(m_backdrop.paddingPx * scaleRef)));
  }

  const double compW = static_cast<double>(activeRect.width() + pad * 2);
  const double compH = static_cast<double>(activeRect.height() + pad * 2);
  const qreal margin = Tokens::Space::Lg;
  const qreal availW = std::max<qreal>(32.0, width() - margin * 2.0);
  const qreal availH = std::max<qreal>(32.0, height() - margin * 2.0);
  const double scale = std::min(availW / compW, availH / compH);

  const qreal destW = compW * scale;
  const qreal destH = compH * scale;
  const qreal destX = (width() - destW) * 0.5;
  const qreal destY = (height() - destH) * 0.5;

  map.compDestRect = QRectF(destX, destY, destW, destH);
  map.shotDestRect = QRectF(destX + pad * scale, destY + pad * scale,
                            activeRect.width() * scale, activeRect.height() * scale);
  map.cropOrigin = QPointF(activeRect.left(), activeRect.top());
  map.scale = scale;
  return map;
}

QPointF AnnotationEditorCanvas::canvasToImage(const QPointF& pt) const {
  const auto map = computeMapping();
  if (map.scale <= 1e-6) return {};
  return map.cropOrigin + (pt - map.shotDestRect.topLeft()) / map.scale;
}

QPointF AnnotationEditorCanvas::imageToCanvas(const QPointF& pt) const {
  const auto map = computeMapping();
  return map.shotDestRect.topLeft() + (pt - map.cropOrigin) * map.scale;
}

QPointF AnnotationEditorCanvas::clampImagePoint(const QPointF& pt) const {
  if (m_baseImage.isNull()) return pt;
  return QPointF(std::clamp<qreal>(pt.x(), 0.0, static_cast<qreal>(m_baseImage.width())),
                 std::clamp<qreal>(pt.y(), 0.0, static_cast<qreal>(m_baseImage.height())));
}

int AnnotationEditorCanvas::hitTestAnnotation(const QPointF& imgPt) const {
  const auto map = computeMapping();
  const double tol = std::max(8.0, 12.0 / std::max(0.1, map.scale));
  const auto& items = m_doc.items();
  for (int i = static_cast<int>(items.size()) - 1; i >= 0; --i) {
    if (items[static_cast<std::size_t>(i)].hitTest(imgPt, tol)) {
      return i;
    }
  }
  return -1;
}

void AnnotationEditorCanvas::paint(QPainter* p) {
  if (!p) return;
  p->setRenderHint(QPainter::Antialiasing, true);
  p->setRenderHint(QPainter::SmoothPixmapTransform, true);

  const qreal dpr = effectiveDpr(this);
  if (m_baseImage.isNull()) return;

  ensurePreview();
  const auto map = computeMapping();
  const QRectF dest = snapPhysRect(map.compDestRect, dpr);

  // Subtle surface elevation behind the artwork (no outline borders!)
  if (m_backdrop.preset == BackdropPreset::None || m_tool == ToolKind::Crop) {
    p->setPen(Qt::NoPen);
    p->setBrush(resolveColor(ColorRole::SurfaceSunken));
    p->drawRoundedRect(dest.adjusted(-Tokens::Space::Xs, -Tokens::Space::Xs, Tokens::Space::Xs, Tokens::Space::Xs),
                       Tokens::Radius::Md, Tokens::Radius::Md);
  }

  p->drawImage(dest, m_cachedPreview);

  // Live redaction marquee during Pixelate / Blur drag (keeps 60fps smooth even on 4K frames)
  if (m_dragging && !m_movingSelected && (m_tool == ToolKind::Pixelate || m_tool == ToolKind::Blur)) {
    const QRectF imgR = QRectF(m_dragStartImg, m_dragCurrImg).normalized();
    const QRectF cR(imageToCanvas(imgR.topLeft()), imageToCanvas(imgR.bottomRight()));
    QColor fill = resolveColor(ColorRole::Accent);
    fill.setAlpha(42);
    p->setBrush(fill);
    QPen pen(resolveColor(ColorRole::Accent), Tokens::Border::Focus, Qt::DashLine);
    p->setPen(pen);
    p->drawRoundedRect(cR, Tokens::Radius::Xs, Tokens::Radius::Xs);
  }

  // Interactive Crop overlay when Crop tool is active
  if (m_tool == ToolKind::Crop) {
    const QRectF activeCropImg = (m_dragging && m_draftCrop.isValid()) ? m_draftCrop.normalized() : m_cropRect.normalized();
    if (activeCropImg.isValid() && activeCropImg.width() >= 4.0 && activeCropImg.height() >= 4.0) {
      const QRectF cropCanvas = snapPhysRect(
          QRectF(imageToCanvas(activeCropImg.topLeft()), imageToCanvas(activeCropImg.bottomRight()))
              .intersected(dest),
          dpr);
      QPainterPath mask;
      mask.addRect(dest);
      mask.addRect(cropCanvas);
      mask.setFillRule(Qt::OddEvenFill);
      p->fillPath(mask, resolveColor(ColorRole::Scrim));

      p->setBrush(Qt::NoBrush);
      p->setPen(QPen(resolveColor(ColorRole::Accent), Tokens::Border::Ring));
      p->drawRect(cropCanvas);

      // Dimension pill
      const QString dim = QStringLiteral("%1 × %2")
          .arg(static_cast<int>(std::round(activeCropImg.width())))
          .arg(static_cast<int>(std::round(activeCropImg.height())));
      QFont f(Theme::instance().fontFamily());
      f.setPixelSize(Tokens::Type::Caption);
      f.setWeight(QFont::Medium);
      const QFontMetricsF fm(f);
      const qreal pw = fm.horizontalAdvance(dim) + Tokens::Space::Lg;
      const qreal ph = Tokens::ControlSize::Xs;
      const QRectF pill(
          std::clamp<qreal>(cropCanvas.left(), dest.left(), std::max(dest.left(), dest.right() - pw)),
          std::max<qreal>(Tokens::Space::Xs, cropCanvas.top() - ph - Tokens::Space::Xs),
          pw, ph);
      p->setPen(Qt::NoPen);
      p->setBrush(resolveColor(ColorRole::PopoverBg));
      p->drawRoundedRect(pill, pill.height() * 0.5, pill.height() * 0.5);
      p->setFont(f);
      p->setPen(resolveColor(ColorRole::Text));
      p->drawText(pill, Qt::AlignCenter, dim);
    }
  }
}

void AnnotationEditorCanvas::itemChange(ItemChange change, const ItemChangeData& value) {
  QQuickPaintedItem::itemChange(change, value);
  if (change == ItemDevicePixelRatioHasChanged || change == ItemSceneChange) update();
}

void AnnotationEditorCanvas::geometryChange(const QRectF& newGeo, const QRectF& oldGeo) {
  QQuickPaintedItem::geometryChange(newGeo, oldGeo);
  update();
}

void AnnotationEditorCanvas::updateCursorForTool(const QPointF& canvasPos) {
  if (m_tool == ToolKind::Select) {
    if (canvasPos.x() >= 0.0) {
      const int hit = hitTestAnnotation(canvasToImage(canvasPos));
      setCursor(hit >= 0 ? Qt::OpenHandCursor : Qt::ArrowCursor);
    } else {
      setCursor(Qt::ArrowCursor);
    }
  } else if (m_tool == ToolKind::Text) {
    setCursor(Qt::IBeamCursor);
  } else {
    setCursor(Qt::CrossCursor);
  }
}

void AnnotationEditorCanvas::hoverMoveEvent(QHoverEvent* ev) {
  if (!ev) return;
  updateCursorForTool(ev->position());
}

void AnnotationEditorCanvas::mousePressEvent(QMouseEvent* ev) {
  if (!ev || ev->button() != Qt::LeftButton || m_baseImage.isNull()) return;
  ev->accept();

  const QPointF imgPt = clampImagePoint(canvasToImage(ev->position()));
  m_dragStartImg = imgPt;
  m_dragCurrImg = imgPt;

  if (m_tool == ToolKind::Select) {
    const int hit = hitTestAnnotation(imgPt);
    m_selectedIndex = hit;
    if (hit >= 0) {
      m_dragging = true;
      m_movingSelected = true;
      m_movedDuringDrag = false;
      m_moveOrigAnn = m_doc.items()[static_cast<std::size_t>(hit)];
      m_draftAnn = m_moveOrigAnn;
      setCursor(Qt::ClosedHandCursor);
    }
    invalidatePreview();
    notifyStateChanged();
    return;
  }

  if (m_tool == ToolKind::Counter) {
    Annotation ann;
    ann.kind = ToolKind::Counter;
    ann.p1 = imgPt;
    ann.p2 = imgPt;
    ann.color = m_color;
    ann.strokeWidth = m_strokeWidth;
    ann.counterNumber = m_doc.nextCounterNumber();
    m_doc.push(std::move(ann));
    invalidatePreview();
    notifyStateChanged();
    return;
  }

  if (m_tool == ToolKind::Text) {
    if (m_onRequestText) {
      const QColor ink = m_color;
      const double sw = m_strokeWidth;
      m_onRequestText(QString(), [this, imgPt, ink, sw](const QString& entered) {
        const QString trimmed = entered.trimmed();
        if (trimmed.isEmpty()) return;
        Annotation ann;
        ann.kind = ToolKind::Text;
        ann.p1 = imgPt;
        ann.p2 = imgPt;
        ann.color = ink;
        ann.strokeWidth = sw;
        ann.text = trimmed;
        m_doc.push(std::move(ann));
        invalidatePreview();
        notifyStateChanged();
      });
    }
    return;
  }

  if (m_tool == ToolKind::Crop) {
    m_dragging = true;
    m_movingSelected = false;
    m_draftCrop = QRectF(imgPt, imgPt);
    update();
    return;
  }

  // Vector / Redaction drag tools
  m_dragging = true;
  m_movingSelected = false;
  m_draftAnn = Annotation{};
  m_draftAnn.kind = m_tool;
  m_draftAnn.p1 = imgPt;
  m_draftAnn.p2 = imgPt;
  m_draftAnn.color = m_color;
  m_draftAnn.strokeWidth = m_strokeWidth;
  m_draftAnn.filled = m_filled;
  if (m_tool == ToolKind::Pen || m_tool == ToolKind::Highlighter) {
    m_draftAnn.points.push_back(imgPt);
  }
  invalidatePreview();
}

void AnnotationEditorCanvas::mouseMoveEvent(QMouseEvent* ev) {
  if (!ev || !m_dragging) return;
  const QPointF imgPt = clampImagePoint(canvasToImage(ev->position()));
  m_dragCurrImg = imgPt;

  if (m_movingSelected) {
    const QPointF delta = imgPt - m_dragStartImg;
    if (std::hypot(delta.x(), delta.y()) >= 1.5) {
      m_movedDuringDrag = true;
      m_draftAnn = m_moveOrigAnn;
      m_draftAnn.translate(delta);
      invalidatePreview();
    }
    return;
  }

  if (m_tool == ToolKind::Crop) {
    m_draftCrop = QRectF(m_dragStartImg, imgPt).normalized();
    update();
    return;
  }

  if (m_tool == ToolKind::Pixelate || m_tool == ToolKind::Blur) {
    m_draftAnn.p2 = imgPt;
    update(); // Fast marquee update without re-blurring on every mouse event
    return;
  }

  if (m_tool == ToolKind::Pen || m_tool == ToolKind::Highlighter) {
    if (m_draftAnn.points.empty() ||
        std::hypot(imgPt.x() - m_draftAnn.points.back().x(), imgPt.y() - m_draftAnn.points.back().y()) >= 2.0) {
      m_draftAnn.points.push_back(imgPt);
      m_draftAnn.p2 = imgPt;
      invalidatePreview();
    }
    return;
  }

  m_draftAnn.p2 = imgPt;
  invalidatePreview();
}

void AnnotationEditorCanvas::mouseReleaseEvent(QMouseEvent* ev) {
  if (!ev || !m_dragging) return;
  const QPointF imgPt = clampImagePoint(canvasToImage(ev->position()));
  m_dragCurrImg = imgPt;
  m_dragging = false;

  if (m_movingSelected) {
    m_movingSelected = false;
    setCursor(Qt::OpenHandCursor);
    if (m_movedDuringDrag && m_selectedIndex >= 0 && m_selectedIndex < static_cast<int>(m_doc.items().size())) {
      m_doc.replaceAt(m_selectedIndex, m_draftAnn);
      invalidatePreview();
      notifyStateChanged();
    }
    return;
  }

  if (m_tool == ToolKind::Crop) {
    const QRectF cr = QRectF(m_dragStartImg, imgPt).normalized();
    m_draftCrop = QRectF();
    if (cr.width() >= 16.0 && cr.height() >= 16.0) {
      m_cropRect = cr;
      invalidatePreview();
      notifyStateChanged();
    } else {
      update();
    }
    return;
  }

  m_draftAnn.p2 = imgPt;
  bool shouldCommit = false;
  if (m_tool == ToolKind::Pen || m_tool == ToolKind::Highlighter) {
    if (m_draftAnn.points.size() < 2) m_draftAnn.points.push_back(imgPt + QPointF(1.0, 0.0));
    shouldCommit = m_draftAnn.points.size() >= 2;
  } else {
    const double span = std::hypot(m_draftAnn.p2.x() - m_draftAnn.p1.x(), m_draftAnn.p2.y() - m_draftAnn.p1.y());
    shouldCommit = (span >= 4.0);
  }

  if (shouldCommit) {
    m_doc.push(std::move(m_draftAnn));
    notifyStateChanged();
  }
  invalidatePreview();
}

void AnnotationEditorCanvas::mouseDoubleClickEvent(QMouseEvent* ev) {
  if (!ev || ev->button() != Qt::LeftButton || m_tool != ToolKind::Select) return;
  const QPointF imgPt = clampImagePoint(canvasToImage(ev->position()));
  const int hit = hitTestAnnotation(imgPt);
  if (hit < 0 || hit >= static_cast<int>(m_doc.items().size())) return;
  const auto& ann = m_doc.items()[static_cast<std::size_t>(hit)];
  if (ann.kind == ToolKind::Text && m_onRequestText) {
    m_selectedIndex = hit;
    m_onRequestText(ann.text, [this, hit](const QString& updated) {
      if (hit < 0 || hit >= static_cast<int>(m_doc.items().size())) return;
      const QString trimmed = updated.trimmed();
      if (trimmed.isEmpty()) return;
      Annotation edited = m_doc.items()[static_cast<std::size_t>(hit)];
      edited.text = trimmed;
      m_doc.replaceAt(hit, std::move(edited));
      invalidatePreview();
      notifyStateChanged();
    });
  }
}

void AnnotationEditorCanvas::notifyStateChanged() {
  if (m_onStateChanged) m_onStateChanged();
}

} // namespace lerpos::capture
