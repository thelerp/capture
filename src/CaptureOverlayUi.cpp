// Selection overlay UI, floating toolbar, tooltip pill, options menu, and keyboard handling.

#include "CaptureApp.hpp"

#include <lerp/kit/UI.hpp>

#include <QEvent>
#include <QMouseEvent>
#include <QPointer>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <functional>
#include <vector>

namespace lerp::capture {

using namespace lerp::kit;

bool CaptureApp::eventFilter(QObject* obj, QEvent* ev) {
  if (obj == m_canvas && ev && !m_colorMode && !m_captureBusy && !m_recordingUiActive && m_countdownRemaining <= 0) {
    if (m_mode == CaptureMode::ShotRegion || m_mode == CaptureMode::RecordRegion) {
      if (ev->type() == QEvent::MouseButtonPress) {
        auto* me = static_cast<QMouseEvent*>(ev);
        if (me->button() == Qt::LeftButton) {
          m_canvasDragging = true;
          m_dragPressPos = me->position();
        }
      } else if (ev->type() == QEvent::MouseMove) {
        auto* me = static_cast<QMouseEvent*>(ev);
        if (m_canvasDragging && (me->buttons() & Qt::LeftButton)) {
          if (!m_chromeHiddenForDrag &&
              (me->position() - m_dragPressPos).manhattanLength() >= Tokens::Space::Xs) {
            m_chromeHiddenForDrag = true;
            hideOverlayChromeAnimated();
          }
        }
      } else if (ev->type() == QEvent::MouseButtonRelease) {
        auto* me = static_cast<QMouseEvent*>(ev);
        if (me->button() == Qt::LeftButton && m_canvasDragging) {
          m_canvasDragging = false;
          if (m_chromeHiddenForDrag) {
            m_chromeHiddenForDrag = false;
            showOverlayChrome(true);
          }
        }
      }
    }
  }
  return QObject::eventFilter(obj, ev);
}

void CaptureApp::fadeChromeTo(QQuickItem* item, qreal targetOp, int durationMs) {
  if (!item || !item->isVisible()) return;
  Motion::toOpacity(item, targetOp, durationMs, QEasingCurve::OutQuad);
}

void CaptureApp::closeOverlayAnimated() {
  if (m_closingAnimated || !m_win) return;
  if (Theme::instance().reduceMotion() || m_colorMode || m_recordingUiActive || !m_win->isVisible()) {
    m_win->close();
    return;
  }
  m_closingAnimated = true;
  fadeChromeTo(m_toolbar, 0.0, 200);
  fadeChromeTo(m_tipPill, 0.0, 200);
  QPointer<CaptureApp> self(this);
  if (m_canvas) {
    m_canvas->playCaptureDismiss([self]() {
      if (auto* raw = self.data(); raw && raw->m_win) raw->m_win->close();
    });
  } else {
    m_win->close();
  }
}

void CaptureApp::hideOverlayChromeImmediately() {
  if (m_toolbar) {
    Motion::stop(m_toolbar, "motion_fade_in");
    Motion::stop(m_toolbar, "motion_fade_vis");
    Motion::stop(m_toolbar, "motion_opacity");
    m_toolbar->setOpacity(0.0);
    m_toolbar->setScale(1.0);
    m_toolbar->setVisible(false);
  }
  if (m_tipPill) {
    Motion::stop(m_tipPill, "motion_fade_in");
    Motion::stop(m_tipPill, "motion_fade_vis");
    Motion::stop(m_tipPill, "motion_opacity");
    m_tipPill->setOpacity(0.0);
    m_tipPill->setScale(1.0);
    m_tipPill->setVisible(false);
  }
}

void CaptureApp::hideOverlayChromeAnimated() {
  // Match GNOME Shell screenshot.js: dim panel to opacity 100/255 (~0.39) during drag, 200ms OutQuad.
  if (Theme::instance().reduceMotion()) return;
  fadeChromeTo(m_toolbar, 100.0 / 255.0, 200);
  fadeChromeTo(m_tipPill, 100.0 / 255.0, 200);
}

void CaptureApp::showOverlayChrome(bool animated) {
  if (m_colorMode || m_immediateCapture || !m_editImagePath.isEmpty() ||
      m_captureBusy || m_recordingUiActive || m_countdownRemaining > 0) {
    return;
  }
  // Match GNOME Shell screenshot.js: pure opacity fade (0 -> 1 or 0.39 -> 1), 200ms OutQuad.
  auto fadeIn = [](QQuickItem* item, qreal restY, bool anim, int durationMs) {
    if (!item) return;
    Motion::stop(item, "motion_fade_in");
    Motion::stop(item, "motion_fade_vis");
    Motion::stop(item, "motion_opacity");
    item->setY(restY);
    item->setScale(1.0);
    if (!anim || Theme::instance().reduceMotion()) {
      item->setOpacity(1.0);
      item->setVisible(true);
      return;
    }
    if (!item->isVisible()) item->setOpacity(0.0);
    item->setVisible(true);
    Motion::toOpacity(item, 1.0, durationMs, QEasingCurve::OutQuad);
  };
  fadeIn(m_toolbar, m_toolbarRestY, animated, 200);
  fadeIn(m_tipPill, m_tipRestY, animated, 150);
}

void CaptureApp::buildOverlayUi() {
  m_overlayStage = ui::VStack()
      .bg(ColorRole::Transparent, Tokens::Radius::None)
      .get();
  m_win->contentRoot()->addChild(m_overlayStage, 1.0);

  // Interactive overlay canvas (renders frozen frame in screenshot modes, live desktop in record modes)
  m_canvas = new CaptureOverlayCanvas(m_overlayStage);
  m_canvas->setZ(1.0);
  m_canvas->setMonitor(m_mon);
  m_canvas->setWindows(m_windows);
  m_canvas->setFrozenFrame(m_frozenFrame);
  m_canvas->setOnDoubleClickCapture([this]() { triggerPrimaryAction(false); });
  m_canvas->setOnWindowPicked([this]() { triggerPrimaryAction(false); });
  m_canvas->setOnSelectionChanged([this](const QRectF& r) { m_savedSelection = r; });
  m_canvas->installEventFilter(this);

  // Hover/Active Mode Tooltip Pill (floating capsule above toolbar)
  m_tipPill = ui::HStack(m_overlayStage)
      .bg(ColorRole::PopoverBg, Tokens::Radius::Pill)
      .curve(CornerCurve::Circular)
      .padding(Tokens::Space::Xs, Tokens::Space::Md)
      .align(FlexAlign::Center)
      .minWidth(96.0)
      .minHeight(Tokens::ControlSize::Xs)
      .fitContent()
      .z(30.0)
      .opacity(0.0)
      .children(
          ui::Text()
              .font(Tokens::Type::Label, QFont::Medium)
              .color(ColorRole::Text)
              .ref(m_tipLbl))
      .get();

  // Floating Bottom Pill Toolbar
  auto makeToolbarSep = []() {
    return ui::HStack()
        .padding(Tokens::Space::None, Tokens::Space::Xs)
        .align(FlexAlign::Center)
        .children(
            ui::Divider(true)
                .height(Tokens::Space::Xl)
                .opacity(Tokens::Opacity::MutedSep));
  };

  auto makeModeBtn = [this](CaptureMode m) {
    auto* b = new ModeGlyphButton(m);
    b->setOnClick([this, m]() { setMode(m); });
    b->setOnHover([this, m](bool hovered) {
      m_hoveredMode = hovered ? std::optional<CaptureMode>(m) : std::nullopt;
      syncTooltip();
    });
    m_modeBtns.push_back({m, b});
    return ui::Child(b, 0.0);
  };

  const qreal innerPillR = Tokens::Radius::concentric(Tokens::Radius::Pill, Tokens::Space::Sm);
  m_toolbar = ui::HStack(m_overlayStage)
      .bg(ColorRole::PopoverBg, Tokens::Radius::Pill)
      .curve(CornerCurve::Circular)
      .padding(Tokens::Space::Sm, Tokens::Space::Md)
      .spacing(Tokens::Space::Xs)
      .align(FlexAlign::Center)
      .minWidth(360.0)
      .minHeight(Tokens::ControlSize::RowSpacious)
      .fitContent()
      .z(30.0)
      .opacity(0.0)
      .children(
          ui::Btn(IconId::X)
              .iconSize(Tokens::Type::Body)
              .variant(ButtonVariant::Subtle)
              .controlHeight(Tokens::ControlSize::Sm)
              .circular(true)
              .onClick([this]() { closeOverlayAnimated(); }),
          makeToolbarSep(),
          makeModeBtn(CaptureMode::ShotScreen),
          makeModeBtn(CaptureMode::ShotWindow),
          makeModeBtn(CaptureMode::ShotRegion),
          makeToolbarSep(),
          makeModeBtn(CaptureMode::RecordScreen),
          makeModeBtn(CaptureMode::RecordRegion),
          makeToolbarSep(),
          ui::Btn(QStringLiteral("Options"))
              .icon(IconId::Sliders)
              .iconSize(Tokens::Type::Body)
              .font(Tokens::Type::BodySm, QFont::Medium)
              .variant(ButtonVariant::Ghost)
              .radius(innerPillR)
              .controlHeight(Tokens::ControlSize::Lg)
              .also([](Button* b) { b->setCornerCurve(CornerCurve::Circular); })
              .onClick([this]() { openOptionsMenu(); })
              .ref(m_optionsBtn),
          ui::Btn(QStringLiteral("Annotate"))
              .icon(IconId::Palette)
              .iconSize(Tokens::Type::Body)
              .font(Tokens::Type::BodySm, QFont::Medium)
              .variant(ButtonVariant::Subtle)
              .radius(innerPillR)
              .controlHeight(Tokens::ControlSize::Lg)
              .also([](Button* b) { b->setCornerCurve(CornerCurve::Circular); })
              .onClick([this]() { triggerPrimaryAction(true); })
              .ref(m_annotateBtn),
          ui::Btn(QStringLiteral("Capture"))
              .font(Tokens::Type::BodySm, QFont::DemiBold)
              .variant(ButtonVariant::Primary)
              .radius(innerPillR)
              .controlHeight(Tokens::ControlSize::Lg)
              .also([](Button* b) { b->setCornerCurve(CornerCurve::Circular); })
              .onClick([this]() { triggerPrimaryAction(false); })
              .ref(m_actionBtn))
      .get();

  connect(m_overlayStage, &QQuickItem::widthChanged, this, [this]() { positionFloatingControls(); });
  connect(m_overlayStage, &QQuickItem::heightChanged, this, [this]() { positionFloatingControls(); });
}

void CaptureApp::installShortcuts() {
  m_win->setKeyHandler([this](int key, Qt::KeyboardModifiers mods, const QString&) -> bool {
    if (m_recordingUiActive) {
      if (key == Qt::Key_Escape || key == Qt::Key_Return || key == Qt::Key_Enter ||
          key == Qt::Key_Space ||
          (key == Qt::Key_S && mods.testFlag(Qt::ControlModifier))) {
        stopRecordingAndExit();
        return true;
      }
      return false;
    }
    if (key == Qt::Key_Escape) {
      if (m_countdownTimer->isActive()) {
        m_countdownTimer->stop();
        m_countdownRemaining = 0;
        m_canvas->setCountdown(0);
        showOverlayChrome(true);
        return true;
      }
      closeOverlayAnimated();
      return true;
    }
    if (key == Qt::Key_C && mods.testFlag(Qt::ControlModifier) &&
        !isRecordMode(m_mode) && !m_countdownTimer->isActive()) {
      m_forceCopyOnly = true;
      triggerPrimaryAction(false);
      return true;
    }
    if ((key == Qt::Key_Return || key == Qt::Key_Enter) && !m_countdownTimer->isActive()) {
      triggerPrimaryAction(mods.testFlag(Qt::ShiftModifier));
      return true;
    }
    if (key == Qt::Key_E && !isRecordMode(m_mode) && !m_countdownTimer->isActive()) {
      triggerPrimaryAction(true);
      return true;
    }
    if (key == Qt::Key_1) { setMode(CaptureMode::ShotScreen); return true; }
    if (key == Qt::Key_2) { setMode(CaptureMode::ShotWindow); return true; }
    if (key == Qt::Key_3) { setMode(CaptureMode::ShotRegion); return true; }
    if (key == Qt::Key_4) { setMode(CaptureMode::RecordScreen); return true; }
    if (key == Qt::Key_5) { setMode(CaptureMode::RecordRegion); return true; }
    return false;
  });
}

void CaptureApp::setMode(CaptureMode mode) {
  const bool prevRec = isRecordMode(m_mode);
  const bool nowRec = isRecordMode(mode);
  m_mode = mode;
  for (const auto& entry : m_modeBtns) {
    entry.btn->setActive(entry.mode == mode);
  }
  m_canvas->setMode(mode);
  if (m_annotateBtn) m_annotateBtn->setVisibleInLayout(!nowRec);
  m_actionBtn->setText(nowRec ? QStringLiteral("Record") : QStringLiteral("Capture"));
  if (prevRec != nowRec) {
    positionToolbar();
  }
  syncTooltip();
}

void CaptureApp::syncTooltip() {
  if (!m_tipLbl || !m_tipPill) return;
  const CaptureMode shown = m_hoveredMode.value_or(m_mode);
  m_tipLbl->setText(modeLabel(shown));
  positionTooltip();
}

void CaptureApp::positionToolbar() {
  if (!m_overlayStage || !m_toolbar) return;
  const qreal sw = m_overlayStage->width();
  const qreal sh = m_overlayStage->height();
  if (sw <= 0.0 || sh <= 0.0) return;

  const QSizeF sz = m_toolbar->fitContentNow();
  const qreal tw = std::max<qreal>(360.0, sz.width());
  const qreal th = std::max<qreal>(Tokens::ControlSize::RowSpacious, sz.height());
  const qreal tx = std::round((sw - tw) * 0.5);
  const qreal bottomOffset = (sh >= 800.0) ? 92.0 : Tokens::Space::Hero;
  m_toolbarRestY = std::round(sh - th - bottomOffset);
  m_toolbar->setPosition(QPointF(tx, m_toolbarRestY));
  if (!qFuzzyCompare(m_toolbar->width(), tw) || !qFuzzyCompare(m_toolbar->height(), th)) {
    m_toolbar->setSize(QSizeF(tw, th));
    m_toolbar->relayout(true);
  }
}

void CaptureApp::positionTooltip() {
  if (!m_overlayStage || !m_toolbar || !m_tipPill) return;
  const qreal sw = m_overlayStage->width();
  const qreal sh = m_overlayStage->height();
  if (sw <= 0.0 || sh <= 0.0) return;

  const QSizeF sz = m_tipPill->fitContentNow();
  const qreal pw = std::max<qreal>(96.0, sz.width());
  const qreal ph = std::max<qreal>(Tokens::ControlSize::Xs, sz.height());
  const qreal px = std::round((sw - pw) * 0.5);
  m_tipRestY = std::round(m_toolbarRestY - ph - Tokens::Space::Sm);
  m_tipPill->setPosition(QPointF(px, m_tipRestY));
  if (!qFuzzyCompare(m_tipPill->width(), pw) || !qFuzzyCompare(m_tipPill->height(), ph)) {
    m_tipPill->setSize(QSizeF(pw, ph));
    m_tipPill->relayout(true);
  }
}

void CaptureApp::positionFloatingControls() {
  if (!m_overlayStage) return;
  const qreal sw = m_overlayStage->width();
  const qreal sh = m_overlayStage->height();
  if (sw <= 0.0 || sh <= 0.0) return;

  if (m_canvas) {
    m_canvas->setPosition(QPointF(0.0, 0.0));
    m_canvas->setSize(QSizeF(sw, sh));
  }
  positionToolbar();
  positionTooltip();
  if (!m_introAnimated && !m_recordingUiActive && !m_captureBusy &&
      !m_colorMode && !m_immediateCapture && m_editImagePath.isEmpty() && !m_chromeHiddenForDrag) {
    if (m_canvas) m_canvas->playIntro();
    showOverlayChrome(true);
    m_introAnimated = true;
  }
}

void CaptureApp::openOptionsMenu() {
  // Mode-aware Options menu so it fits comfortably even at <=720p logical heights (e.g. 1080p @ 1.5x).
  std::vector<MenuItem> items;
  auto addRadio = [this, &items](const QString& label, IconId icon, bool checked, std::function<void()> onPick) {
    items.push_back({label, {}, icon, checked, false, true, false,
                     [this, fn = std::move(onPick)]() { fn(); savePrefs(); }});
  };
  auto addToggle = [this, &items](const QString& label, IconId icon, bool& flag) {
    items.push_back({label, {}, icon, flag, false, true, false,
                     [this, &flag]() { flag = !flag; savePrefs(); }});
  };

  if (!isRecordMode(m_mode)) {
    // Screenshot Options (12 rows + 2 separators = ~416px)
    addRadio(QStringLiteral("Save to Screenshots"), IconId::Folder, m_saveTarget == SaveTarget::Screenshots,
             [this]() { m_saveTarget = SaveTarget::Screenshots; });
    addRadio(QStringLiteral("Save to Desktop"), IconId::Monitor, m_saveTarget == SaveTarget::Desktop,
             [this]() { m_saveTarget = SaveTarget::Desktop; });
    addRadio(QStringLiteral("Save to Downloads"), IconId::Download, m_saveTarget == SaveTarget::Downloads,
             [this]() { m_saveTarget = SaveTarget::Downloads; });
    addRadio(QStringLiteral("Clipboard Only"), IconId::Copy, m_saveTarget == SaveTarget::ClipboardOnly,
             [this]() { m_saveTarget = SaveTarget::ClipboardOnly; });
    items.push_back(MenuItem::makeSeparator());

    addRadio(QStringLiteral("Timer: None"), IconId::Clock, m_timerSec == 0, [this]() { m_timerSec = 0; });
    addRadio(QStringLiteral("Timer: 3 Seconds"), IconId::Clock, m_timerSec == 3, [this]() { m_timerSec = 3; });
    addRadio(QStringLiteral("Timer: 5 Seconds"), IconId::Clock, m_timerSec == 5, [this]() { m_timerSec = 5; });
    addRadio(QStringLiteral("Timer: 10 Seconds"), IconId::Clock, m_timerSec == 10, [this]() { m_timerSec = 10; });
    items.push_back(MenuItem::makeSeparator());

    addToggle(QStringLiteral("Open Editor After Capture"), IconId::Palette, m_openEditorAfterCapture);
    addToggle(QStringLiteral("Include Mouse Pointer"), IconId::Mouse, m_includeCursor);
    addToggle(QStringLiteral("Copy to Clipboard"), IconId::Copy, m_copyClipboard);
    addToggle(QStringLiteral("Remember Last Selection"), IconId::Layers, m_rememberSelection);
  } else {
    // Recording Options (14 rows + 4 separators = ~502px, fits on 720p)
    addRadio(QStringLiteral("Save to Recordings"), IconId::Folder,
             m_saveTarget == SaveTarget::Screenshots || m_saveTarget == SaveTarget::ClipboardOnly,
             [this]() { m_saveTarget = SaveTarget::Screenshots; });
    addRadio(QStringLiteral("Save to Desktop"), IconId::Monitor, m_saveTarget == SaveTarget::Desktop,
             [this]() { m_saveTarget = SaveTarget::Desktop; });
    addRadio(QStringLiteral("Save to Downloads"), IconId::Download, m_saveTarget == SaveTarget::Downloads,
             [this]() { m_saveTarget = SaveTarget::Downloads; });
    items.push_back(MenuItem::makeSeparator());

    // Independent audio track toggles (supports System Audio + Mic simultaneously in gpu-screen-recorder!)
    addToggle(QStringLiteral("Record System Audio"), IconId::Volume, m_recSysAudio);
    addToggle(QStringLiteral("Record Microphone"), IconId::Mic, m_recMic);
    items.push_back(MenuItem::makeSeparator());

    addRadio(QStringLiteral("Codec: H.264 (GPU)"), IconId::Video, m_recCodec == RecordCodec::H264Nvenc,
             [this]() { m_recCodec = RecordCodec::H264Nvenc; });
    addRadio(QStringLiteral("Codec: HEVC (GPU)"), IconId::Video, m_recCodec == RecordCodec::HevcNvenc,
             [this]() { m_recCodec = RecordCodec::HevcNvenc; });
    addRadio(QStringLiteral("Codec: AV1 (GPU)"), IconId::Video, m_recCodec == RecordCodec::Av1Nvenc,
             [this]() { m_recCodec = RecordCodec::Av1Nvenc; });
    addRadio(QStringLiteral("Codec: Animated GIF"), IconId::Film, m_recCodec == RecordCodec::Gif,
             [this]() { m_recCodec = RecordCodec::Gif; });
    items.push_back(MenuItem::makeSeparator());

    addRadio(QStringLiteral("Frame Rate: 30 FPS"), IconId::Film, m_recFps == 30, [this]() { m_recFps = 30; });
    addRadio(QStringLiteral("Frame Rate: 60 FPS"), IconId::Film, m_recFps == 60, [this]() { m_recFps = 60; });
    addRadio(QStringLiteral("Frame Rate: 120 FPS"), IconId::Film, m_recFps == 120, [this]() { m_recFps = 120; });
    items.push_back(MenuItem::makeSeparator());

    addToggle(QStringLiteral("Include Mouse Pointer"), IconId::Mouse, m_includeCursor);
    const QString timerCycleLbl = (m_timerSec == 0)
        ? QStringLiteral("Countdown: None (click to set)")
        : QStringLiteral("Countdown: %1s (click to cycle)").arg(m_timerSec);
    items.push_back({timerCycleLbl, {}, IconId::Clock, m_timerSec > 0, false, true, false, [this]() {
                       if (m_timerSec == 0) m_timerSec = 3;
                       else if (m_timerSec == 3) m_timerSec = 5;
                       else if (m_timerSec == 5) m_timerSec = 10;
                       else m_timerSec = 0;
                       savePrefs();
                     }});
  }

  // Compute exact ContextMenu height (matches Controls.cpp: pad 6*2, row 30, sep 9, spacing 2)
  int rowCount = 0;
  int sepCount = 0;
  for (const auto& it : items) {
    if (it.separator) ++sepCount;
    else ++rowCount;
  }
  const int totalCount = rowCount + sepCount;
  const qreal exactMenuH = 12.0 + rowCount * 30.0 + sepCount * 9.0 +
                           std::max(0, totalCount - 1) * 2.0;

  // Anchor cleanly above the floating toolbar with zero overlap
  const QPointF btnTopLeft = m_optionsBtn->mapToScene(QPointF(0.0, 0.0));
  const qreal toolbarTopY = m_toolbar->mapToScene(QPointF(0.0, 0.0)).y();
  const qreal maxX = std::max<qreal>(Tokens::Space::Md,
                                     static_cast<qreal>(m_win->width()) - kOptionsMenuWidth - Tokens::Space::Md);
  const QPointF pos(std::clamp<qreal>(btnTopLeft.x() - 60.0, Tokens::Space::Md, maxX),
                    std::max<qreal>(Tokens::Space::Md, toolbarTopY - exactMenuH - Tokens::Space::Sm));
  showContextMenu(m_win, pos, items, kOptionsMenuWidth);
}

void CaptureApp::onCountdownTick() {
  --m_countdownRemaining;
  if (m_countdownRemaining <= 0) {
    m_countdownTimer->stop();
    m_canvas->setCountdown(0);
    executeCaptureOrRecord();
  } else {
    m_canvas->setCountdown(m_countdownRemaining);
  }
}

} // namespace lerp::capture
