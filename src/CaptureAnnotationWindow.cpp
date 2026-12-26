// Post-capture annotation editor window, tool strip, stroke/color/backdrop controls, and export actions.

#include "CaptureApp.hpp"

#include <lerp/kit/UI.hpp>

#include <QFileInfo>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <functional>
#include <string>

namespace lerp::capture {

using namespace lerp::kit;

// Annotation editor window
void CaptureApp::openAnnotationEditor(const QImage& captured) {
  if (m_editorWin) {
    m_editorCanvas->setBaseImage(captured);
    m_editorWin->show();
    m_editorWin->raise();
    return;
  }

  const int maxW = std::clamp(static_cast<int>(std::round(m_mon.logicalW * 0.88)), 840, 1440);
  const int maxH = std::clamp(static_cast<int>(std::round(m_mon.logicalH * 0.88)), 580, 960);
  const int initW = std::clamp(captured.width() + 120, 860, maxW);
  const int initH = std::clamp(captured.height() + 200, 600, maxH);

  WindowConfig ecfg;
  ecfg.title = QStringLiteral("Annotate");
  ecfg.appId = QStringLiteral("org.lerp.Capture");
  ecfg.width = initW;
  ecfg.height = initH;
  ecfg.minWidth = 760;
  ecfg.minHeight = 520;
  ecfg.showHeader = false;
  ecfg.windowRadius = Tokens::Radius::Window;
  ecfg.frameBgRole = ColorRole::WindowBg;
  m_editorWin = new Window(ecfg);

  // 1. Top HeaderBar (borderless monochrome icons + centered WindowTitle + Copy/Save CTAs)
  auto* header = ui::HeaderBar()
      .attachTo(m_editorWin, /*showControls=*/true)
      .left(
          ui::Btn(IconId::RotateCcw)
              .iconSize(Tokens::Type::Body)
              .variant(ButtonVariant::Ghost)
              .controlHeight(Tokens::ControlSize::Sm)
              .onClick([this]() { if (m_editorCanvas) m_editorCanvas->undo(); })
              .ref(m_edUndoBtn),
          ui::Btn(IconId::RotateCw)
              .iconSize(Tokens::Type::Body)
              .variant(ButtonVariant::Ghost)
              .controlHeight(Tokens::ControlSize::Sm)
              .onClick([this]() { if (m_editorCanvas) m_editorCanvas->redo(); })
              .ref(m_edRedoBtn),
          ui::Btn(IconId::Trash)
              .iconSize(Tokens::Type::Body)
              .variant(ButtonVariant::Ghost)
              .controlHeight(Tokens::ControlSize::Sm)
              .onClick([this]() { if (m_editorCanvas) m_editorCanvas->deleteSelected(); })
              .ref(m_edDeleteBtn))
      .center(
          ui::WindowTitle(QStringLiteral("Annotate"))
              .align(FlexAlign::Center)
              .ref(m_edTitle))
      .right(
          ui::Btn(QStringLiteral("Copy"))
              .icon(IconId::Copy)
              .iconSize(Tokens::Type::Body)
              .font(Tokens::Type::BodySm, QFont::Medium)
              .variant(ButtonVariant::Subtle)
              .controlHeight(Tokens::ControlSize::Sm)
              .radius(Tokens::Radius::Md)
              .onClick([this]() { editorCopyToClipboard(); }),
          ui::Btn(IconId::Download)
              .iconSize(Tokens::Type::Body)
              .variant(ButtonVariant::Ghost)
              .controlHeight(Tokens::ControlSize::Sm)
              .onClick([this]() { editorSaveAsDialog(); }),
          ui::Btn(QStringLiteral("Save"))
              .icon(IconId::Save)
              .iconSize(Tokens::Type::Body)
              .font(Tokens::Type::BodySm, QFont::DemiBold)
              .variant(ButtonVariant::Primary)
              .controlHeight(Tokens::ControlSize::Sm)
              .radius(Tokens::Radius::Md)
              .onClick([this]() { editorQuickSave(); }))
      .get();
  m_editorWin->contentRoot()->addChild(header, 0.0);

  // 2. Borderless Tool Strip (all 11 AnnotationDocument tools using ButtonVariant::Ghost)
  struct ToolSpec {
    ToolKind kind;
    IconId icon;
    const char* label;
  };
  const std::array<ToolSpec, 11> tools = {{
      {ToolKind::Select,      IconId::Mouse,       "Select"},
      {ToolKind::Crop,        IconId::Maximize2,   "Crop"},
      {ToolKind::Arrow,       IconId::ArrowRight,  "Arrow"},
      {ToolKind::Rect,        IconId::Square,      "Rect"},
      {ToolKind::Ellipse,     IconId::CircleCheck, "Ellipse"},
      {ToolKind::Pen,         IconId::Sparkles,    "Pen"},
      {ToolKind::Highlighter, IconId::Sun,         "Highlight"},
      {ToolKind::Text,        IconId::Type,        "Text"},
      {ToolKind::Counter,     IconId::Hash,        "Step"},
      {ToolKind::Pixelate,    IconId::Grid,        "Pixelate"},
      {ToolKind::Blur,        IconId::Eye,         "Blur"},
  }};

  m_edToolBtns.clear();
  auto* toolBar = ui::HStack()
      .bg(ColorRole::SurfaceLow, Tokens::Radius::None)
      .padding(Tokens::Space::Xs, Tokens::Space::Md)
      .justify(FlexJustify::Center)
      .align(FlexAlign::Center)
      .children(
          ui::WrapBox()
              .spacing(Tokens::Space::Xs, Tokens::Space::Xs)
              .grow(1.0)
              .also([this, &tools](WrapBox* wrap) {
                for (const auto& t : tools) {
                  auto* btn = ui::Btn(QString::fromLatin1(t.label))
                      .icon(t.icon)
                      .iconSize(Tokens::Type::Body)
                      .font(Tokens::Type::Label, QFont::Medium)
                      .variant(ButtonVariant::Ghost)
                      .controlHeight(Tokens::ControlSize::Sm)
                      .radius(Tokens::Radius::Md)
                      .onClick([this, kind = t.kind]() {
                        if (m_editorCanvas) m_editorCanvas->setTool(kind);
                      })
                      .get();
                  wrap->addChild(btn);
                  m_edToolBtns.push_back({t.kind, btn});
                }
              }))
      .get();
  m_editorWin->contentRoot()->addChild(toolBar, 0.0);

  // 3. Lifted Borderless Canvas Workspace Sheet
  m_editorCanvas = new AnnotationEditorCanvas();
  m_editorCanvas->setOnStateChanged([this]() { syncEditorUiState(); });
  m_editorCanvas->setOnRequestTextInput([this](const QString& initial, std::function<void(const QString&)> onAccept) {
    if (!m_editorWin) return;
    InputDialogSpec spec;
    spec.title = initial.isEmpty() ? QStringLiteral("Add Text Callout") : QStringLiteral("Edit Text Callout");
    spec.subtitle = QStringLiteral("Enter label text to place on the screenshot.");
    spec.initialValue = initial;
    spec.placeholder = QStringLiteral("Type annotation text…");
    spec.confirmLabel = QStringLiteral("Apply");
    spec.cancelLabel = QStringLiteral("Cancel");
    spec.selectAllOnOpen = !initial.isEmpty();
    spec.onAccept = std::move(onAccept);
    showInputDialog(m_editorWin, spec);
  });

  auto* stageOuter = ui::VStack()
      .bg(ColorRole::WindowBg, Tokens::Radius::None)
      .padding(Tokens::Space::Sm, Tokens::Space::Md)
      .children(
          ui::VStack()
              .bg(ColorRole::SurfaceLow, Tokens::Radius::Card)
              .padding(Tokens::Space::Xs)
              .grow(1.0)
              .children(ui::Child(m_editorCanvas, 1.0)))
      .get();
  m_editorWin->contentRoot()->addChild(stageOuter, 1.0);

  // 4. Bottom Properties Bar (Ink Swatches, Stroke Width, Fill, Studio Backdrop, Export Format, Reset Crop)
  // Annotation ink palette (user content colors, fixed)
  const std::array<QColor, 7> inkPalette = {{
      QColor(239, 68, 68),   // Crimson
      QColor(245, 158, 11),  // Amber
      QColor(16, 185, 129),  // Emerald
      QColor(59, 130, 246),  // Sky
      QColor(139, 92, 246),  // Violet
      QColor(250, 250, 250), // Pure White
      QColor(24, 24, 27),    // Ink Black
  }};
  m_edSwatches.clear();

  auto* strokeSeg = new Segmented();
  strokeSeg->setOptions({QStringLiteral("S"), QStringLiteral("M"), QStringLiteral("L"), QStringLiteral("XL")});
  strokeSeg->setControlHeight(Tokens::ControlSize::Sm);
  strokeSeg->setImplicitWidth(kStrokeSegWidth);
  strokeSeg->setWidth(kStrokeSegWidth);
  strokeSeg->setSelectedIndex(1);
  strokeSeg->setOnChanged([this](int idx) {
    constexpr std::array<double, 4> widths = {2.0, 4.0, 8.0, 12.0};
    if (m_editorCanvas && idx >= 0 && idx < 4) {
      m_editorCanvas->setStrokeWidth(widths[static_cast<std::size_t>(idx)]);
    }
  });

  auto makePropSep = []() {
    return ui::Divider(true)
        .height(Tokens::Space::Xl)
        .opacity(Tokens::Opacity::MutedSep);
  };

  auto* propsBar = ui::HStack()
      .bg(ColorRole::SurfaceLow, Tokens::Radius::None)
      .padding(Tokens::Space::Sm, Tokens::Space::Md)
      .spacing(Tokens::Space::Md)
      .align(FlexAlign::Center)
      .justify(FlexJustify::Center)
      .children(
          ui::HStack()
              .spacing(Tokens::Space::Xs)
              .align(FlexAlign::Center)
              .also([this, &inkPalette](FlexItem* row) {
                for (const QColor& col : inkPalette) {
                  auto* sw = ui::Box()
                      .fixedSize(Tokens::ControlSize::Xs, Tokens::ControlSize::Xs)
                      .bg(col, Tokens::Radius::Pill)
                      .curve(CornerCurve::Circular)
                      .onClick([this, col]() {
                        if (m_editorCanvas) m_editorCanvas->setInkColor(col);
                        syncEditorSwatches();
                      })
                      .get();
                  row->addChild(sw, 0.0);
                  m_edSwatches.push_back({col, sw});
                }
              }),
          makePropSep(),
          ui::Child(strokeSeg, 0.0),
          ui::Check(QStringLiteral("Fill"))
              .checked(false)
              .onToggled([this](bool on) {
                if (m_editorCanvas) m_editorCanvas->setFilled(on);
              })
              .ref(m_edFillCheck),
          makePropSep(),
          ui::Text(QStringLiteral("Backdrop"))
              .fontSize(Tokens::Type::Label)
              .color(ColorRole::TextMuted),
          ui::Combo({
              QStringLiteral("None"),
              QStringLiteral("Obsidian"),
              QStringLiteral("Midnight"),
              QStringLiteral("Ocean"),
              QStringLiteral("Sunset"),
              QStringLiteral("Aurora"),
              QStringLiteral("Graphite"),
              QStringLiteral("Ivory"),
          })
              .controlHeight(Tokens::ControlSize::Sm)
              .fixedWidth(kBackdropComboWidth)
              .selectedIndex(0)
              .onChanged([this](int idx) {
                if (m_editorCanvas && idx >= 0 && idx <= static_cast<int>(BackdropPreset::Ivory)) {
                  m_editorCanvas->setBackdropPreset(static_cast<BackdropPreset>(idx));
                }
              }),
          ui::Combo({QStringLiteral("PNG"), QStringLiteral("WebP"), QStringLiteral("JPEG")})
              .controlHeight(Tokens::ControlSize::Sm)
              .fixedWidth(kFormatComboWidth)
              .selectedIndex(0)
              .onChanged([this](int idx) {
                if (idx == 0) m_edFormatExt = QStringLiteral("png");
                else if (idx == 1) m_edFormatExt = QStringLiteral("webp");
                else m_edFormatExt = QStringLiteral("jpg");
              }),
          ui::Btn(QStringLiteral("Reset Crop"))
              .font(Tokens::Type::Label, QFont::Medium)
              .variant(ButtonVariant::Ghost)
              .controlHeight(Tokens::ControlSize::Sm)
              .radius(Tokens::Radius::Md)
              .visible(false)
              .onClick([this]() { if (m_editorCanvas) m_editorCanvas->resetCrop(); })
              .ref(m_edResetCropBtn))
      .get();
  m_editorWin->contentRoot()->addChild(propsBar, 0.0);

  // Editor keyboard shortcuts
  m_editorWin->setKeyHandler([this](int key, Qt::KeyboardModifiers mods, const QString&) -> bool {
    if (!m_editorCanvas || !m_editorWin || m_editorWin->hasOverlay() || m_editorWin->hasPopupMenu()) {
      return false;
    }
    const bool ctrl = mods.testFlag(Qt::ControlModifier);
    const bool shift = mods.testFlag(Qt::ShiftModifier);
    if (ctrl && key == Qt::Key_Z) {
      if (shift) m_editorCanvas->redo();
      else m_editorCanvas->undo();
      return true;
    }
    if (ctrl && key == Qt::Key_Y) {
      m_editorCanvas->redo();
      return true;
    }
    if (ctrl && key == Qt::Key_C) {
      editorCopyToClipboard();
      return true;
    }
    if (ctrl && key == Qt::Key_S) {
      if (shift) editorSaveAsDialog();
      else editorQuickSave();
      return true;
    }
    if (key == Qt::Key_Delete || key == Qt::Key_Backspace) {
      return m_editorCanvas->deleteSelected();
    }
    if (key == Qt::Key_Escape) {
      if (m_editorCanvas->selectedIndex() >= 0) {
        m_editorCanvas->clearSelection();
        return true;
      }
      m_editorWin->close();
      return true;
    }
    if (!ctrl && !mods.testFlag(Qt::AltModifier)) {
      switch (key) {
        case Qt::Key_V: m_editorCanvas->setTool(ToolKind::Select); return true;
        case Qt::Key_C: m_editorCanvas->setTool(ToolKind::Crop); return true;
        case Qt::Key_A: m_editorCanvas->setTool(ToolKind::Arrow); return true;
        case Qt::Key_R: m_editorCanvas->setTool(ToolKind::Rect); return true;
        case Qt::Key_E: m_editorCanvas->setTool(ToolKind::Ellipse); return true;
        case Qt::Key_P: m_editorCanvas->setTool(ToolKind::Pen); return true;
        case Qt::Key_H: m_editorCanvas->setTool(ToolKind::Highlighter); return true;
        case Qt::Key_T: m_editorCanvas->setTool(ToolKind::Text); return true;
        case Qt::Key_N: m_editorCanvas->setTool(ToolKind::Counter); return true;
        case Qt::Key_X: m_editorCanvas->setTool(ToolKind::Pixelate); return true;
        case Qt::Key_B: m_editorCanvas->setTool(ToolKind::Blur); return true;
        default: break;
      }
    }
    return false;
  });

  connect(m_editorWin, &Window::closed, this, [this]() {
    m_editorWin = nullptr;
    m_editorCanvas = nullptr;
    if (!m_closingFromOverlay && m_win) {
      m_win->close();
    }
  });

  m_editorCanvas->setBaseImage(captured);
  m_editorCanvas->setTool(ToolKind::Arrow);
  syncEditorSwatches();
  syncEditorUiState();
  m_editorWin->show();
  if (!Theme::instance().reduceMotion() && m_editorWin->contentRoot()) {
    Motion::fadeIn(m_editorWin->contentRoot(), 210, 0.985);
  }
}

void CaptureApp::syncEditorSwatches() {
  if (!m_editorCanvas) return;
  const QColor active = m_editorCanvas->inkColor();
  for (const auto& entry : m_edSwatches) {
    if (entry.color == active) {
      entry.item->setBorder(ColorRole::Accent, Tokens::Border::Ring);
    } else {
      entry.item->setBorder(ColorRole::Transparent, 0.0);
    }
  }
}

void CaptureApp::syncEditorUiState() {
  if (!m_editorCanvas) return;
  const auto& doc = m_editorCanvas->document();
  const ToolKind activeTool = m_editorCanvas->tool();
  for (const auto& entry : m_edToolBtns) {
    entry.btn->setActive(entry.kind == activeTool);
  }
  if (m_edUndoBtn) m_edUndoBtn->setEnabled(doc.canUndo());
  if (m_edRedoBtn) m_edRedoBtn->setEnabled(doc.canRedo());
  if (m_edDeleteBtn) m_edDeleteBtn->setEnabled(m_editorCanvas->selectedIndex() >= 0);
  if (m_edResetCropBtn) m_edResetCropBtn->setVisibleInLayout(m_editorCanvas->hasCrop());

  if (m_edTitle) {
    const QSize outSz = m_editorCanvas->effectiveOutputSize();
    const std::size_t count = doc.items().size();
    const QString countStr = (count == 1)
        ? QStringLiteral("1 annotation")
        : QStringLiteral("%1 annotations").arg(count);
    m_edTitle->setSubtitle(QStringLiteral("%1 × %2 px · %3").arg(outSz.width()).arg(outSz.height()).arg(countStr));
    m_edTitle->setModified(count > 0 || m_editorCanvas->hasCrop() ||
                           m_editorCanvas->backdropConfig().preset != BackdropPreset::None);
  }
}

void CaptureApp::editorCopyToClipboard() {
  if (!m_editorCanvas || !m_editorWin) return;
  const QImage finalImg = m_editorCanvas->renderExportImage();
  std::string err;
  if (WaylandCapture::copyImageToClipboard(finalImg, &err)) {
    m_editorWin->showToast(QStringLiteral("Copied %1 × %2 image to clipboard")
                               .arg(finalImg.width())
                               .arg(finalImg.height()),
                           ToastTone::Success, 2200);
  } else {
    m_editorWin->showToast(err.empty() ? QStringLiteral("Clipboard copy failed") : QString::fromStdString(err),
                           ToastTone::Danger, 2800);
  }
}

void CaptureApp::editorQuickSave() {
  if (!m_editorCanvas || !m_editorWin) return;
  const QImage finalImg = m_editorCanvas->renderExportImage();
  const auto outPath = resolveSavePath(false, m_edFormatExt);
  std::string err;
  if (WaylandCapture::saveImage(finalImg, outPath, &err)) {
    if (m_copyClipboard) {
      WaylandCapture::copyImageToClipboard(finalImg, nullptr);
    }
    const QString fname = QString::fromStdString(outPath.filename().string());
    m_editorWin->showToast(QStringLiteral("Saved ") + fname, ToastTone::Success, 2600);
    sendDesktopNotification(QStringLiteral("Screenshot Saved"), fname);
  } else {
    m_editorWin->showToast(err.empty() ? QStringLiteral("Failed to save screenshot") : QString::fromStdString(err),
                           ToastTone::Danger, 3200);
  }
}

void CaptureApp::editorSaveAsDialog() {
  if (!m_editorCanvas || !m_editorWin) return;
  const auto defaultPath = resolveSavePath(false, m_edFormatExt);
  const QString folder = QString::fromStdString(defaultPath.parent_path().string());
  const QString fileName = QString::fromStdString(defaultPath.filename().string());

  FileChooserSpec spec;
  spec.mode = FileChooserMode::SaveFile;
  spec.title = QStringLiteral("Save Annotated Screenshot");
  spec.acceptLabel = QStringLiteral("Save");
  spec.currentFolder = folder;
  spec.currentName = fileName;
  spec.filters = {
      {QStringLiteral("PNG Image (*.png)"), {QStringLiteral("*.png")}},
      {QStringLiteral("WebP Image (*.webp)"), {QStringLiteral("*.webp")}},
      {QStringLiteral("JPEG Image (*.jpg, *.jpeg)"), {QStringLiteral("*.jpg"), QStringLiteral("*.jpeg")}},
  };
  spec.onAccept = [this](const QStringList& paths) {
    if (paths.isEmpty() || !m_editorCanvas || !m_editorWin) return;
    QString chosen = paths.front();
    if (QFileInfo(chosen).suffix().isEmpty()) {
      chosen += QLatin1Char('.') + m_edFormatExt;
    }
    const QImage finalImg = m_editorCanvas->renderExportImage();
    std::string err;
    if (WaylandCapture::saveImage(finalImg, std::filesystem::path(chosen.toStdString()), &err)) {
      const QString fname = QFileInfo(chosen).fileName();
      m_editorWin->showToast(QStringLiteral("Saved ") + fname, ToastTone::Success, 2600);
      sendDesktopNotification(QStringLiteral("Screenshot Saved"), fname);
    } else {
      m_editorWin->showToast(err.empty() ? QStringLiteral("Save failed") : QString::fromStdString(err),
                             ToastTone::Danger, 3200);
    }
  };
  showFileChooser(m_editorWin, spec);
}

} // namespace lerp::capture
