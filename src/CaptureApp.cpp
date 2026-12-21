// Pure C++23 Lerp Capture: Wayland zwlr_layer_shell_v1 fullscreen overlay
// with instant frozen screen capture, gpu-screen-recorder zero-copy video recording,
// and an integrated non-destructive LerpKit Annotation Editor.
// Built on liblerpkit using LerpKit Tokens & ColorRole.

#include "AnnotationEditorCanvas.hpp"
#include "CaptureCore.h"
#include "CaptureOverlayCanvas.hpp"
#include "lerp/kit/AppEntry.hpp"
#include "lerp/kit/LerpKit.hpp"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QProcess>
#include <QStandardPaths>
#include <QTimer>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace lerp::kit;
using namespace lerpos::capture;

constexpr qreal kOptionsMenuWidth = 252.0;
constexpr qreal kStrokeSegWidth = 148.0;
constexpr qreal kBackdropComboWidth = 122.0;
constexpr qreal kFormatComboWidth = 86.0;

QString formatElapsed(int sec) {
  const int m = std::max(0, sec) / 60;
  const int s = std::max(0, sec) % 60;
  return QStringLiteral("%1:%2").arg(m, 2, 10, QLatin1Char('0')).arg(s, 2, 10, QLatin1Char('0'));
}

void sendDesktopNotification(const QString& title, const QString& body) {
  QProcess::startDetached(QStringLiteral("notify-send"),
                          {QStringLiteral("-a"), QStringLiteral("Lerp Capture"),
                           QStringLiteral("--"), title, body});
}

// Main Floating Overlay Capture & Annotation Editor Controller
class CaptureApp final : public QObject {
public:
  CaptureApp(int argc, char* argv[], bool pluginMode)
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

    // Optional direct edit mode: --edit <image-path>
    if (!m_editImagePath.isEmpty()) {
      QTimer::singleShot(0, m_win, [self = QPointer<CaptureApp>(this)]() {
        if (!self || !self->m_win) return;
        QImage loaded(self->m_editImagePath);
        if (loaded.isNull()) {
          sendDesktopNotification(QStringLiteral("Open Failed"),
                                  QStringLiteral("Could not load image: ") + self->m_editImagePath);
          self->m_win->close();
          return;
        }
        self->m_win->hide();
        self->openAnnotationEditor(loaded);
      });
    } else if (!m_win->isLayerShell()) {
      QTimer::singleShot(0, m_win, [self = QPointer<CaptureApp>(this)]() {
        if (self && self->m_win && !self->m_recordingUiActive && !self->m_editorWin) {
          self->m_win->showFullScreen();
          self->positionFloatingControls();
        }
      });
    }
  }

  ~CaptureApp() override {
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

  [[nodiscard]] Window* window() const noexcept { return m_win; }

private:
  void joinWorkerThreads() {
    if (m_recStartThread.joinable()) m_recStartThread.join();
    if (m_recStopThread.joinable()) m_recStopThread.join();
    if (m_shotThread.joinable()) m_shotThread.join();
  }

  void parseArgs(int argc, char* argv[]) {
    for (int i = 1; i < argc; ++i) {
      if (!argv[i]) continue;
      const QString a = QString::fromLocal8Bit(argv[i]);
      if (a == QLatin1String("--screen")) m_mode = CaptureMode::ShotScreen;
      else if (a == QLatin1String("--window")) m_mode = CaptureMode::ShotWindow;
      else if (a == QLatin1String("--region")) m_mode = CaptureMode::ShotRegion;
      else if (a == QLatin1String("--record")) m_mode = CaptureMode::RecordScreen;
      else if (a == QLatin1String("--record-region")) m_mode = CaptureMode::RecordRegion;
      else if (a == QLatin1String("--annotate")) m_openEditorAfterCapture = true;
      else if (a == QLatin1String("--edit") && i + 1 < argc && argv[i + 1]) {
        m_editImagePath = QString::fromLocal8Bit(argv[++i]);
      }
    }
  }

  static QString prefsPath() {
    const QString cfgDir = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation);
    return (cfgDir.isEmpty() ? (QDir::homePath() + QStringLiteral("/.config")) : cfgDir) +
           QStringLiteral("/lerp/capture.json");
  }

  void loadPrefs() {
    QFile f(prefsPath());
    if (!f.open(QIODevice::ReadOnly)) return;
    const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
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

  void savePrefs() const {
    const QString p = prefsPath();
    QDir().mkpath(QFileInfo(p).absolutePath());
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
    QFile f(p);
    if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
      f.write(QJsonDocument(o).toJson(QJsonDocument::Indented));
    }
  }

  void buildOverlayUi() {
    m_overlayStage = new FlexItem(FlexDirection::Column);
    m_overlayStage->setBackground(ColorRole::Transparent, Tokens::Radius::None);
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

    // Hover/Active Mode Tooltip Pill (floating capsule above toolbar)
    m_tipPill = new FlexItem(FlexDirection::Row, m_overlayStage);
    m_tipPill->setBackground(ColorRole::PopoverBg, Tokens::Radius::Pill);
    m_tipPill->setCornerCurve(CornerCurve::Circular);
    m_tipPill->setPadding(Tokens::Space::Xs, Tokens::Space::Md);
    m_tipPill->setAlign(FlexAlign::Center);
    m_tipPill->setZ(30.0);
    m_tipPill->setOpacity(0.0);

    m_tipLbl = new Label();
    m_tipLbl->setFontSize(Tokens::Type::Label);
    m_tipLbl->setFontWeight(QFont::Medium);
    m_tipLbl->setColorRole(ColorRole::Text);
    m_tipPill->addChild(m_tipLbl, 0.0);

    // Floating Bottom Pill Toolbar
    m_toolbar = new FlexItem(FlexDirection::Row, m_overlayStage);
    m_toolbar->setBackground(ColorRole::PopoverBg, Tokens::Radius::Pill);
    m_toolbar->setCornerCurve(CornerCurve::Circular);
    m_toolbar->setPadding(Tokens::Space::Sm, Tokens::Space::Md);
    m_toolbar->setSpacing(Tokens::Space::Xs);
    m_toolbar->setAlign(FlexAlign::Center);
    m_toolbar->setZ(30.0);
    m_toolbar->setOpacity(0.0);

    auto* closeBtn = makeIconButton(IconId::X, [this]() { m_win->close(); },
                                    Tokens::ControlSize::Sm, Tokens::Type::Body, ButtonVariant::Subtle, true);
    m_toolbar->addChild(closeBtn, 0.0);

    auto addToolbarSep = [this]() {
      auto* sepWrap = new FlexItem(FlexDirection::Row);
      sepWrap->setPadding(Tokens::Space::None, Tokens::Space::Xs);
      sepWrap->setAlign(FlexAlign::Center);
      auto* d = new Divider(true);
      d->setImplicitHeight(Tokens::Space::Xl);
      d->setHeight(Tokens::Space::Xl);
      d->setOpacity(Tokens::Opacity::MutedSep);
      sepWrap->addChild(d, 0.0);
      m_toolbar->addChild(sepWrap, 0.0);
    };

    auto addModeBtn = [this](CaptureMode m) {
      auto* b = new ModeGlyphButton(m);
      b->setOnClick([this, m]() { setMode(m); });
      b->setOnHover([this, m](bool hovered) {
        m_hoveredMode = hovered ? std::optional<CaptureMode>(m) : std::nullopt;
        syncTooltip();
      });
      m_modeBtns.push_back({m, b});
      m_toolbar->addChild(b, 0.0);
    };

    addToolbarSep();
    addModeBtn(CaptureMode::ShotScreen);
    addModeBtn(CaptureMode::ShotWindow);
    addModeBtn(CaptureMode::ShotRegion);
    addToolbarSep();
    addModeBtn(CaptureMode::RecordScreen);
    addModeBtn(CaptureMode::RecordRegion);
    addToolbarSep();

    // Options popup menu button (borderless Ghost)
    m_optionsBtn = new Button();
    m_optionsBtn->setText(QStringLiteral("Options"));
    m_optionsBtn->setIcon(IconId::Sliders);
    m_optionsBtn->setIconSize(Tokens::Type::Body);
    m_optionsBtn->setFontSize(Tokens::Type::BodySm);
    m_optionsBtn->setFontWeight(QFont::Medium);
    m_optionsBtn->setVariant(ButtonVariant::Ghost);
    m_optionsBtn->setRadius(Tokens::Radius::concentric(Tokens::Radius::Pill, Tokens::Space::Sm));
    m_optionsBtn->setCornerCurve(CornerCurve::Circular);
    m_optionsBtn->setControlHeight(Tokens::ControlSize::Lg);
    m_optionsBtn->setOnClick([this]() { openOptionsMenu(); });
    m_toolbar->addChild(m_optionsBtn, 0.0);

    // Annotate action button (captures & opens Annotation Editor immediately; screenshot modes only)
    m_annotateBtn = new Button();
    m_annotateBtn->setText(QStringLiteral("Annotate"));
    m_annotateBtn->setIcon(IconId::Palette);
    m_annotateBtn->setIconSize(Tokens::Type::Body);
    m_annotateBtn->setFontSize(Tokens::Type::BodySm);
    m_annotateBtn->setFontWeight(QFont::Medium);
    m_annotateBtn->setVariant(ButtonVariant::Subtle);
    m_annotateBtn->setRadius(Tokens::Radius::concentric(Tokens::Radius::Pill, Tokens::Space::Sm));
    m_annotateBtn->setCornerCurve(CornerCurve::Circular);
    m_annotateBtn->setControlHeight(Tokens::ControlSize::Lg);
    m_annotateBtn->setOnClick([this]() { triggerPrimaryAction(true); });
    m_toolbar->addChild(m_annotateBtn, 0.0);

    // Primary Capture / Record CTA button
    m_actionBtn = new Button();
    m_actionBtn->setText(QStringLiteral("Capture"));
    m_actionBtn->setFontSize(Tokens::Type::BodySm);
    m_actionBtn->setFontWeight(QFont::DemiBold);
    m_actionBtn->setVariant(ButtonVariant::Primary);
    m_actionBtn->setRadius(Tokens::Radius::concentric(Tokens::Radius::Pill, Tokens::Space::Sm));
    m_actionBtn->setCornerCurve(CornerCurve::Circular);
    m_actionBtn->setControlHeight(Tokens::ControlSize::Lg);
    m_actionBtn->setOnClick([this]() { triggerPrimaryAction(false); });
    m_toolbar->addChild(m_actionBtn, 0.0);

    connect(m_overlayStage, &QQuickItem::widthChanged, this, [this]() { positionFloatingControls(); });
    connect(m_overlayStage, &QQuickItem::heightChanged, this, [this]() { positionFloatingControls(); });
  }

  void buildRecordingPillUi() {
    // Compact floating pill shown ONLY while actively recording
    m_recPill = new FlexItem(FlexDirection::Row);
    m_recPill->setBackground(ColorRole::PopoverBg, Tokens::Radius::Pill);
    m_recPill->setCornerCurve(CornerCurve::Circular);
    m_recPill->setPadding(Tokens::Space::Sm, Tokens::Space::Md);
    m_recPill->setSpacing(Tokens::Space::Sm);
    m_recPill->setAlign(FlexAlign::Center);
    m_recPill->setVisibleInLayout(false);
    // Only attach window drag on non-layer-shell fallback (avoids interfering with Stop button / double-click maximize)
    if (!m_win->isLayerShell()) {
      m_win->attachDragArea(m_recPill);
    }

    m_recDot = new FlexItem(FlexDirection::Row);
    m_recDot->setFixedWidth(Tokens::Radius::Lg);
    m_recDot->setFixedHeight(Tokens::Radius::Lg);
    m_recDot->setBackground(ColorRole::Danger, Tokens::Radius::Pill);
    m_recPill->addChild(m_recDot, 0.0);

    m_recTimeLbl = new Label();
    m_recTimeLbl->setText(QStringLiteral("00:00"));
    m_recTimeLbl->setFontSize(Tokens::Type::Body);
    m_recTimeLbl->setFontWeight(QFont::DemiBold);
    m_recTimeLbl->setColorRole(ColorRole::Text);
    m_recPill->addChild(m_recTimeLbl, 1.0);

    m_stopBtn = new Button();
    m_stopBtn->setText(QStringLiteral("Stop"));
    m_stopBtn->setIcon(IconId::Square);
    m_stopBtn->setIconSize(Tokens::Type::Label);
    m_stopBtn->setFontSize(Tokens::Type::BodySm);
    m_stopBtn->setFontWeight(QFont::DemiBold);
    m_stopBtn->setVariant(ButtonVariant::Danger);
    m_stopBtn->setRadius(Tokens::Radius::concentric(Tokens::Radius::Pill, Tokens::Space::Sm));
    m_stopBtn->setCornerCurve(CornerCurve::Circular);
    m_stopBtn->setControlHeight(Tokens::ControlSize::Md);
    m_stopBtn->setOnClick([this]() { stopRecordingAndExit(); });
    m_recPill->addChild(m_stopBtn, 0.0);

    m_win->contentRoot()->addChild(m_recPill, 1.0);
  }

  void installShortcuts() {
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
          Motion::fadeVisible(m_toolbar, true, 145, 0.96);
          Motion::fadeVisible(m_tipPill, true, 145, 0.96);
          return true;
        }
        m_win->close();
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

  void setMode(CaptureMode mode) {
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

  void syncTooltip() {
    if (!m_tipLbl || !m_tipPill) return;
    const CaptureMode shown = m_hoveredMode.value_or(m_mode);
    m_tipLbl->setText(modeLabel(shown));
    positionTooltip();
  }

  void positionToolbar() {
    if (!m_overlayStage || !m_toolbar) return;
    const qreal sw = m_overlayStage->width();
    const qreal sh = m_overlayStage->height();
    if (sw <= 0.0 || sh <= 0.0) return;

    m_toolbar->relayout(true);
    const qreal tw = std::max<qreal>(360.0, m_toolbar->implicitWidth());
    const qreal th = std::max<qreal>(Tokens::ControlSize::RowSpacious, m_toolbar->implicitHeight());
    const qreal tx = std::round((sw - tw) * 0.5);
    const qreal bottomOffset = (sh >= 800.0) ? 92.0 : Tokens::Space::Hero;
    const qreal ty = std::round(sh - th - bottomOffset);
    m_toolbar->setPosition(QPointF(tx, ty));
    if (!qFuzzyCompare(m_toolbar->width(), tw) || !qFuzzyCompare(m_toolbar->height(), th)) {
      m_toolbar->setSize(QSizeF(tw, th));
      m_toolbar->relayout(true);
    }
  }

  void positionTooltip() {
    if (!m_overlayStage || !m_toolbar || !m_tipPill) return;
    const qreal sw = m_overlayStage->width();
    const qreal sh = m_overlayStage->height();
    if (sw <= 0.0 || sh <= 0.0) return;

    m_tipPill->relayout(true);
    const qreal pw = std::max<qreal>(96.0, m_tipPill->implicitWidth());
    const qreal ph = std::max<qreal>(Tokens::ControlSize::Xs, m_tipPill->implicitHeight());
    const qreal px = std::round((sw - pw) * 0.5);
    const qreal py = std::round(m_toolbar->y() - ph - Tokens::Space::Sm);
    m_tipPill->setPosition(QPointF(px, py));
    if (!qFuzzyCompare(m_tipPill->width(), pw) || !qFuzzyCompare(m_tipPill->height(), ph)) {
      m_tipPill->setSize(QSizeF(pw, ph));
      m_tipPill->relayout(true);
    }
  }

  void positionFloatingControls() {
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
    if (!m_introAnimated && !m_recordingUiActive) {
      m_introAnimated = true;
      Motion::fadeIn(m_toolbar, 170, 0.96);
      Motion::fadeIn(m_tipPill, 170, 0.96);
    }
  }

  void openOptionsMenu() {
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

  std::filesystem::path resolveSavePath(bool isVideo, const QString& extOverride = {}) const {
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
    return std::filesystem::path((dir + QLatin1Char('/') + name).toStdString());
  }

  RegionRect logicalRectToWaylandRegion(const QRectF& localRect) const {
    RegionRect r;
    r.x = m_mon.x + static_cast<int>(std::round(localRect.left()));
    r.y = m_mon.y + static_cast<int>(std::round(localRect.top()));
    r.width = std::max(2, static_cast<int>(std::round(localRect.width())));
    r.height = std::max(2, static_cast<int>(std::round(localRect.height())));
    return r;
  }

  QImage cropFromFrozenFrame(CaptureMode mode, const QRectF& localSelRect,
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

  void triggerPrimaryAction(bool forceAnnotate) {
    if (m_captureBusy) return;
    m_pendingAnnotate = forceAnnotate;
    savePrefs();
    if (m_timerSec > 0 && !m_countdownTimer->isActive()) {
      m_countdownRemaining = m_timerSec;
      Motion::fadeVisible(m_toolbar, false, 145, 0.96);
      Motion::fadeVisible(m_tipPill, false, 145, 0.96);
      m_canvas->setCountdown(m_countdownRemaining);
      m_countdownTimer->start();
      return;
    }
    executeCaptureOrRecord();
  }

  void onCountdownTick() {
    --m_countdownRemaining;
    if (m_countdownRemaining <= 0) {
      m_countdownTimer->stop();
      m_canvas->setCountdown(0);
      executeCaptureOrRecord();
    } else {
      m_canvas->setCountdown(m_countdownRemaining);
    }
  }

  void executeCaptureOrRecord() {
    if (m_captureBusy) return;
    if (isRecordMode(m_mode)) {
      startRecording();
      return;
    }

    m_captureBusy = true;
    const bool openEditor = m_pendingAnnotate || m_openEditorAfterCapture;
    m_pendingAnnotate = false;
    const bool wantCopy = (m_copyClipboard || m_saveTarget == SaveTarget::ClipboardOnly);
    const auto outPath = resolveSavePath(false);

    const CaptureMode mode = m_mode;
    const std::string monName = m_mon.name;
    const bool incCursor = m_includeCursor;
    const auto winTarget = m_canvas->activeWindowTarget();
    const QRectF localSel = m_canvas->selectionRect();
    const RegionRect region = (mode == CaptureMode::ShotWindow && winTarget.has_value())
        ? RegionRect{winTarget->x, winTarget->y, winTarget->width, winTarget->height}
        : logicalRectToWaylandRegion(localSel);

    // Fast zero-delay path: crop directly from our instant frozen screen frame when no timer delay
    // was requested and cursor setting matches the frozen frame!
    const bool canUseFrozen = (m_timerSec == 0 && !m_frozenFrame.isNull() && m_frozenFrameHasCursor == incCursor);
    m_win->hide();

    if (canUseFrozen) {
      const QImage img = cropFromFrozenFrame(mode, localSel, winTarget);
      if (openEditor) {
        m_captureBusy = false;
        if (img.isNull()) {
          onScreenshotFinished(false, 0, 0, false, false, outPath, "Could not crop frozen screen frame", {});
          return;
        }
        openAnnotationEditor(img);
        return;
      }

      if (m_shotThread.joinable()) m_shotThread.join();
      auto disp = m_disp;
      m_shotThread = std::thread([disp = std::move(disp), img, wantCopy, outPath]() {
        std::string copyErr;
        std::string saveErr;
        const bool ok = !img.isNull();
        const bool copied = (ok && wantCopy) ? WaylandCapture::copyImageToClipboard(img, &copyErr) : false;
        const bool saved = (ok && !outPath.empty()) ? WaylandCapture::saveImage(img, outPath, &saveErr) : false;
        const int imgW = img.width();
        const int imgH = img.height();
        UiDispatcher<CaptureApp>::post(disp, [disp, ok, imgW, imgH, copied, saved, outPath, saveErr]() {
          if (disp && disp->owner) {
            disp->owner->onScreenshotFinished(ok, imgW, imgH, copied, saved, outPath, {}, saveErr);
          }
        });
      });
      return;
    }

    // Delayed or live re-capture path (timer delay > 0 or cursor toggle changed)
    QTimer::singleShot(80, this, [self = QPointer<CaptureApp>(this), mode, monName, incCursor, region,
                                  wantCopy, outPath, openEditor]() {
      if (!self) return;
      if (self->m_shotThread.joinable()) self->m_shotThread.join();
      auto disp = self->m_disp;
      self->m_shotThread = std::thread([disp = std::move(disp), mode, monName, incCursor, region,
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
            if (!disp || !disp->owner) return;
            disp->owner->m_captureBusy = false;
            if (img.isNull()) {
              disp->owner->onScreenshotFinished(false, 0, 0, false, false, {}, capErr, {});
              return;
            }
            disp->owner->openAnnotationEditor(img);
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
          if (disp && disp->owner) {
            disp->owner->onScreenshotFinished(ok, imgW, imgH, copied, saved, outPath, capErr, saveErr);
          }
        });
      });
    });
  }

  void onScreenshotFinished(bool capturedOk, int imgW, int imgH, bool copied, bool saved,
                            const std::filesystem::path& outPath,
                            const std::string& capErr, const std::string& saveErr) {
    m_captureBusy = false;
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

  // Pure C++23 LerpKit Annotation Editor Window
  void openAnnotationEditor(const QImage& captured) {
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
    auto* header = new HeaderBar();
    header->attachToWindow(m_editorWin, /*showWindowControls=*/true);

    m_edUndoBtn = makeIconButton(IconId::RotateCcw, [this]() {
      if (m_editorCanvas) m_editorCanvas->undo();
    }, Tokens::ControlSize::Sm, Tokens::Type::Body, ButtonVariant::Ghost, false);
    m_edRedoBtn = makeIconButton(IconId::RotateCw, [this]() {
      if (m_editorCanvas) m_editorCanvas->redo();
    }, Tokens::ControlSize::Sm, Tokens::Type::Body, ButtonVariant::Ghost, false);
    m_edDeleteBtn = makeIconButton(IconId::Trash, [this]() {
      if (m_editorCanvas) m_editorCanvas->deleteSelected();
    }, Tokens::ControlSize::Sm, Tokens::Type::Body, ButtonVariant::Ghost, false);
    header->left()->addChild(m_edUndoBtn, 0.0);
    header->left()->addChild(m_edRedoBtn, 0.0);
    header->left()->addChild(m_edDeleteBtn, 0.0);

    m_edTitle = new WindowTitle();
    m_edTitle->setTitle(QStringLiteral("Annotate"));
    m_edTitle->setAlign(FlexAlign::Center);
    header->center()->addChild(m_edTitle, 0.0);

    auto* copyBtn = new Button();
    copyBtn->setText(QStringLiteral("Copy"));
    copyBtn->setIcon(IconId::Copy);
    copyBtn->setIconSize(Tokens::Type::Body);
    copyBtn->setFontSize(Tokens::Type::BodySm);
    copyBtn->setFontWeight(QFont::Medium);
    copyBtn->setVariant(ButtonVariant::Subtle);
    copyBtn->setControlHeight(Tokens::ControlSize::Sm);
    copyBtn->setRadius(Tokens::Radius::Md);
    copyBtn->setOnClick([this]() { editorCopyToClipboard(); });
    header->right()->addChild(copyBtn, 0.0);

    auto* saveAsBtn = makeIconButton(IconId::Download, [this]() { editorSaveAsDialog(); },
                                     Tokens::ControlSize::Sm, Tokens::Type::Body, ButtonVariant::Ghost, false);
    header->right()->addChild(saveAsBtn, 0.0);

    auto* saveBtn = new Button();
    saveBtn->setText(QStringLiteral("Save"));
    saveBtn->setIcon(IconId::Save);
    saveBtn->setIconSize(Tokens::Type::Body);
    saveBtn->setFontSize(Tokens::Type::BodySm);
    saveBtn->setFontWeight(QFont::DemiBold);
    saveBtn->setVariant(ButtonVariant::Primary);
    saveBtn->setControlHeight(Tokens::ControlSize::Sm);
    saveBtn->setRadius(Tokens::Radius::Md);
    saveBtn->setOnClick([this]() { editorQuickSave(); });
    header->right()->addChild(saveBtn, 0.0);

    m_editorWin->contentRoot()->addChild(header, 0.0);

    // 2. Borderless Tool Strip (all 11 AnnotationDocument tools using ButtonVariant::Ghost)
    auto* toolBar = new FlexItem(FlexDirection::Row);
    toolBar->setBackground(ColorRole::SurfaceLow, Tokens::Radius::None);
    toolBar->setPadding(Tokens::Space::Xs, Tokens::Space::Md);
    toolBar->setJustify(FlexJustify::Center);
    toolBar->setAlign(FlexAlign::Center);

    auto* toolWrap = new WrapBox();
    toolWrap->setSpacing(Tokens::Space::Xs, Tokens::Space::Xs);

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
    for (const auto& t : tools) {
      auto* btn = new Button();
      btn->setText(QString::fromLatin1(t.label));
      btn->setIcon(t.icon);
      btn->setIconSize(Tokens::Type::Body);
      btn->setFontSize(Tokens::Type::Label);
      btn->setFontWeight(QFont::Medium);
      btn->setVariant(ButtonVariant::Ghost);
      btn->setControlHeight(Tokens::ControlSize::Sm);
      btn->setRadius(Tokens::Radius::Md);
      btn->setOnClick([this, kind = t.kind]() {
        if (m_editorCanvas) m_editorCanvas->setTool(kind);
      });
      toolWrap->addChild(btn);
      m_edToolBtns.push_back({t.kind, btn});
    }
    toolBar->addChild(toolWrap, 1.0);
    m_editorWin->contentRoot()->addChild(toolBar, 0.0);

    // 3. Lifted Borderless Canvas Workspace Sheet
    auto* stageOuter = new FlexItem(FlexDirection::Column);
    stageOuter->setBackground(ColorRole::WindowBg, Tokens::Radius::None);
    stageOuter->setPadding(Tokens::Space::Sm, Tokens::Space::Md);

    auto* stageSheet = new FlexItem(FlexDirection::Column);
    stageSheet->setBackground(ColorRole::SurfaceLow, Tokens::Radius::Card);
    stageSheet->setPadding(Tokens::Space::Xs);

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
    stageSheet->addChild(m_editorCanvas, 1.0);
    stageOuter->addChild(stageSheet, 1.0);
    m_editorWin->contentRoot()->addChild(stageOuter, 1.0);

    // 4. Bottom Properties Bar (Ink Swatches, Stroke Width, Fill, Studio Backdrop, Export Format, Reset Crop)
    auto* propsBar = new FlexItem(FlexDirection::Row);
    propsBar->setBackground(ColorRole::SurfaceLow, Tokens::Radius::None);
    propsBar->setPadding(Tokens::Space::Sm, Tokens::Space::Md);
    propsBar->setSpacing(Tokens::Space::Md);
    propsBar->setAlign(FlexAlign::Center);
    propsBar->setJustify(FlexJustify::Center);

    // Domain-data annotation ink color swatches (allowed by lerpkit-ui Rule 3)
    auto* swatchRow = new FlexItem(FlexDirection::Row);
    swatchRow->setSpacing(Tokens::Space::Xs);
    swatchRow->setAlign(FlexAlign::Center);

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
    for (const QColor& col : inkPalette) {
      auto* sw = new FlexItem(FlexDirection::Row);
      sw->setFixedWidth(Tokens::ControlSize::Xs);
      sw->setFixedHeight(Tokens::ControlSize::Xs);
      sw->setCustomBackground(col, Tokens::Radius::Pill);
      sw->setCornerCurve(CornerCurve::Circular);
      sw->setOnClick([this, col]() {
        if (m_editorCanvas) m_editorCanvas->setInkColor(col);
        syncEditorSwatches();
      });
      swatchRow->addChild(sw, 0.0);
      m_edSwatches.push_back({col, sw});
    }
    propsBar->addChild(swatchRow, 0.0);

    auto addPropSep = [propsBar]() {
      auto* d = new Divider(true);
      d->setImplicitHeight(Tokens::Space::Xl);
      d->setHeight(Tokens::Space::Xl);
      d->setOpacity(Tokens::Opacity::MutedSep);
      propsBar->addChild(d, 0.0);
    };

    addPropSep();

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
    propsBar->addChild(strokeSeg, 0.0);

    m_edFillCheck = new CheckBox();
    m_edFillCheck->setText(QStringLiteral("Fill"));
    m_edFillCheck->setChecked(false);
    m_edFillCheck->setOnToggled([this](bool on) {
      if (m_editorCanvas) m_editorCanvas->setFilled(on);
    });
    propsBar->addChild(m_edFillCheck, 0.0);

    addPropSep();

    auto* bgLbl = new Label();
    bgLbl->setText(QStringLiteral("Backdrop"));
    bgLbl->setFontSize(Tokens::Type::Label);
    bgLbl->setColorRole(ColorRole::TextMuted);
    propsBar->addChild(bgLbl, 0.0);

    auto* bgCombo = new ComboBox();
    bgCombo->setOptions({
        QStringLiteral("None"),
        QStringLiteral("Obsidian"),
        QStringLiteral("Midnight"),
        QStringLiteral("Ocean"),
        QStringLiteral("Sunset"),
        QStringLiteral("Aurora"),
        QStringLiteral("Graphite"),
        QStringLiteral("Ivory"),
    });
    bgCombo->setControlHeight(Tokens::ControlSize::Sm);
    bgCombo->setFixedWidth(kBackdropComboWidth);
    bgCombo->setSelectedIndex(0);
    bgCombo->setOnChanged([this](int idx) {
      if (m_editorCanvas && idx >= 0 && idx <= static_cast<int>(BackdropPreset::Ivory)) {
        m_editorCanvas->setBackdropPreset(static_cast<BackdropPreset>(idx));
      }
    });
    propsBar->addChild(bgCombo, 0.0);

    auto* fmtCombo = new ComboBox();
    fmtCombo->setOptions({QStringLiteral("PNG"), QStringLiteral("WebP"), QStringLiteral("JPEG")});
    fmtCombo->setControlHeight(Tokens::ControlSize::Sm);
    fmtCombo->setFixedWidth(kFormatComboWidth);
    fmtCombo->setSelectedIndex(0);
    fmtCombo->setOnChanged([this](int idx) {
      if (idx == 0) m_edFormatExt = QStringLiteral("png");
      else if (idx == 1) m_edFormatExt = QStringLiteral("webp");
      else m_edFormatExt = QStringLiteral("jpg");
    });
    propsBar->addChild(fmtCombo, 0.0);

    m_edResetCropBtn = new Button();
    m_edResetCropBtn->setText(QStringLiteral("Reset Crop"));
    m_edResetCropBtn->setFontSize(Tokens::Type::Label);
    m_edResetCropBtn->setVariant(ButtonVariant::Ghost);
    m_edResetCropBtn->setControlHeight(Tokens::ControlSize::Sm);
    m_edResetCropBtn->setRadius(Tokens::Radius::Md);
    m_edResetCropBtn->setVisibleInLayout(false);
    m_edResetCropBtn->setOnClick([this]() {
      if (m_editorCanvas) m_editorCanvas->resetCrop();
    });
    propsBar->addChild(m_edResetCropBtn, 0.0);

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
  }

  void syncEditorSwatches() {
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

  void syncEditorUiState() {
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

  void editorCopyToClipboard() {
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

  void editorQuickSave() {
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

  void editorSaveAsDialog() {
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

  // Video Recording (gpu-screen-recorder primary, wf-recorder fallback)
  void startRecording() {
    RecordOptions opts;
    opts.monitorName = m_mon.name;
    if (m_mode == CaptureMode::RecordRegion) {
      opts.region = logicalRectToWaylandRegion(m_canvas->selectionRect()).evenAligned();
    }
    opts.codec = m_recCodec;
    opts.fps = m_recFps;
    opts.recordSystemAudio = m_recSysAudio;
    opts.recordMic = m_recMic;
    opts.showCursor = m_includeCursor;
    opts.outputPath = resolveSavePath(true);

    // Switch from full-screen selection overlay to compact top-center floating Stop pill
    m_captureBusy = true;
    m_recordingUiActive = true;
    m_overlayStage->setVisibleInLayout(false);
    m_recPill->setVisibleInLayout(true);
    m_recTimeLbl->setText(QStringLiteral("00:00"));
    m_win->setMinimumSize(QSize(244, static_cast<int>(Tokens::ControlSize::Header)));
    m_win->setMaximumSize(QSize(300, static_cast<int>(Tokens::ControlSize::HeaderTall)));
    if (m_win->isLayerShell()) {
      LayerShellConfig pillLs;
      pillLs.enabled = true;
      pillLs.layerNamespace = QStringLiteral("lerp-screenshot-status");
      pillLs.screenName = QString::fromStdString(m_mon.name);
      pillLs.layer = LayerPlane::Overlay;
      pillLs.anchorTop = true;
      pillLs.anchorBottom = false;
      pillLs.anchorLeft = false;
      pillLs.anchorRight = false;
      pillLs.marginTop = 44;
      pillLs.exclusiveZone = 0;
      pillLs.keyboard = LayerKeyboard::OnDemand;
      pillLs.explicitSize = QSize(256, 48);
      m_win->setLayerShell(pillLs);
    } else {
      m_win->showNormal();
      m_win->resize(256, 48);
    }
    m_win->relayoutIfDirty(true);

    if (m_recStartThread.joinable()) m_recStartThread.join();
    auto disp = m_disp;
    auto rec = m_recorder;
    m_recStartThread = std::thread([disp = std::move(disp), rec = std::move(rec), opts = std::move(opts)]() {
      std::string err;
      const bool started = rec->start(opts, &err);
      UiDispatcher<CaptureApp>::post(disp, [disp, started, err]() {
        if (!disp || !disp->owner) return;
        CaptureApp* self = disp->owner;
        self->m_captureBusy = false;
        if (!started) {
          self->m_recordingUiActive = false;
          const QString msg = err.empty()
              ? QStringLiteral("Could not start screen recorder.")
              : QString::fromStdString(err);
          sendDesktopNotification(QStringLiteral("Recording Failed"), msg);
          if (self->m_win) self->m_win->close();
          return;
        }
        self->m_recStartMs = QDateTime::currentMSecsSinceEpoch();
        self->m_recTimeLbl->setText(QStringLiteral("00:00"));
        self->m_recTimer->start();
        self->startRecDotPulse(true);
      });
    });
  }

  void startRecDotPulse(bool fadeDown) {
    if (!m_recDot || !m_recordingUiActive || !m_recDot->window() || Theme::instance().reduceMotion()) {
      if (m_recDot) m_recDot->setOpacity(1.0);
      return;
    }
    const qreal fromOp = fadeDown ? 1.0 : 0.28;
    const qreal toOp = fadeDown ? 0.28 : 1.0;
    QPointer<CaptureApp> self(this);
    QPointer<FlexItem> dot(m_recDot);
    Motion::animateScalar(
        m_recDot, "rec_dot_pulse", fromOp, toOp, 650, QEasingCurve::InOutSine,
        [dot](qreal v) {
          if (dot) dot->setOpacity(v);
        },
        [self, nextDown = !fadeDown]() {
          if (self && self->m_recordingUiActive && self->m_recorder && self->m_recorder->isRecording()) {
            self->startRecDotPulse(nextDown);
          }
        });
  }

  void stopRecDotPulse() {
    if (!m_recDot) return;
    Motion::stop(m_recDot, "rec_dot_pulse");
    m_recDot->setOpacity(1.0);
  }

  void onRecTimerTick() {
    if (!m_recorder || !m_recorder->isRecording()) return;
    const int sec = static_cast<int>((QDateTime::currentMSecsSinceEpoch() - m_recStartMs) / 1000);
    m_recTimeLbl->setText(formatElapsed(sec));
    if (!m_recorder->isProcessAlive()) {
      m_recTimer->stop();
      stopRecDotPulse();
      m_recordingUiActive = false;
      sendDesktopNotification(QStringLiteral("Recording Stopped"),
                              QStringLiteral("Recorder process exited unexpectedly."));
      if (m_win) m_win->close();
    }
  }

  void stopRecordingAndExit() {
    if (m_stoppingRecording) return;
    m_stoppingRecording = true;
    m_stopCompleted = false;
    if (m_recTimer) m_recTimer->stop();
    stopRecDotPulse();
    if (m_stopBtn) m_stopBtn->setEnabled(false);
    if (m_recTimeLbl) m_recTimeLbl->setText(QStringLiteral("Saving…"));

    if (m_recStartThread.joinable()) m_recStartThread.join();
    if (m_recStopThread.joinable()) m_recStopThread.join();
    auto disp = m_disp;
    auto rec = m_recorder;
    m_recStopThread = std::thread([disp = std::move(disp), rec = std::move(rec)]() {
      std::string err;
      const auto out = rec->outputPath();
      const bool ok = rec->stop(&err);
      const auto finalOut = rec->outputPath().empty() ? out : rec->outputPath();
      UiDispatcher<CaptureApp>::post(disp, [disp, ok, finalOut, err]() {
        if (ok && !finalOut.empty()) {
          sendDesktopNotification(QStringLiteral("Recording Saved"),
                                  QString::fromStdString(finalOut.filename().string()));
        } else if (!err.empty()) {
          sendDesktopNotification(QStringLiteral("Recording Error"), QString::fromStdString(err));
        }
        if (disp && disp->owner) {
          disp->owner->m_stopCompleted = true;
          disp->owner->m_recordingUiActive = false;
          if (disp->owner->m_win) disp->owner->m_win->close();
        }
      });
    });
  }

  struct ModeEntry {
    CaptureMode mode;
    ModeGlyphButton* btn = nullptr;
  };

  struct EditorToolEntry {
    ToolKind kind;
    Button* btn = nullptr;
  };

  struct SwatchEntry {
    QColor color;
    FlexItem* item = nullptr;
  };

  bool m_pluginMode = false;
  bool m_captureBusy = false;
  bool m_stoppingRecording = false;
  bool m_stopCompleted = false;
  bool m_introAnimated = false;
  bool m_pendingAnnotate = false;
  bool m_closingFromOverlay = false;
  std::shared_ptr<UiDispatcher<CaptureApp>> m_disp;
  Window* m_win = nullptr;

  std::vector<MonitorInfo> m_monitors;
  MonitorInfo m_mon;
  std::vector<WindowTarget> m_windows;
  QImage m_frozenFrame;
  bool m_frozenFrameHasCursor = false;
  QString m_editImagePath;

  CaptureMode m_mode = CaptureMode::ShotRegion;
  std::optional<CaptureMode> m_hoveredMode;
  SaveTarget m_saveTarget = SaveTarget::Screenshots;
  int m_timerSec = 0;
  bool m_includeCursor = false;
  bool m_copyClipboard = true;
  bool m_rememberSelection = true;
  bool m_openEditorAfterCapture = false;
  RecordCodec m_recCodec = RecordCodec::H264Nvenc;
  int m_recFps = 60;
  bool m_recSysAudio = true;
  bool m_recMic = false;
  QRectF m_savedSelection;

  FlexItem* m_overlayStage = nullptr;
  CaptureOverlayCanvas* m_canvas = nullptr;
  FlexItem* m_tipPill = nullptr;
  Label* m_tipLbl = nullptr;
  FlexItem* m_toolbar = nullptr;
  std::vector<ModeEntry> m_modeBtns;
  Button* m_optionsBtn = nullptr;
  Button* m_annotateBtn = nullptr;
  Button* m_actionBtn = nullptr;

  bool m_recordingUiActive = false;
  FlexItem* m_recPill = nullptr;
  FlexItem* m_recDot = nullptr;
  Label* m_recTimeLbl = nullptr;
  Button* m_stopBtn = nullptr;
  qint64 m_recStartMs = 0;
  QTimer* m_recTimer = nullptr;

  // Annotation Editor state
  Window* m_editorWin = nullptr;
  AnnotationEditorCanvas* m_editorCanvas = nullptr;
  WindowTitle* m_edTitle = nullptr;
  Button* m_edUndoBtn = nullptr;
  Button* m_edRedoBtn = nullptr;
  Button* m_edDeleteBtn = nullptr;
  Button* m_edResetCropBtn = nullptr;
  CheckBox* m_edFillCheck = nullptr;
  std::vector<EditorToolEntry> m_edToolBtns;
  std::vector<SwatchEntry> m_edSwatches;
  QString m_edFormatExt = QStringLiteral("png");

  int m_countdownRemaining = 0;
  QTimer* m_countdownTimer = nullptr;
  std::shared_ptr<ScreenRecorder> m_recorder;
  std::thread m_recStartThread;
  std::thread m_recStopThread;
  std::thread m_shotThread;
};

} // namespace

LERPKIT_APP_ENTRY("capture", "org.lerp.Capture", "Capture", CaptureApp)
