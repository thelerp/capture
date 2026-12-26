#pragma once

#include "AnnotationEditorCanvas.hpp"
#include "CaptureCore.h"
#include "CaptureOverlayCanvas.hpp"
#include "lerp/kit/LerpKit.hpp"

#include <QColor>
#include <QImage>
#include <QObject>
#include <QPointF>
#include <QRectF>
#include <QString>

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

class QEvent;
class QQuickItem;
class QTimer;

namespace lerp::capture {

inline constexpr qreal kOptionsMenuWidth = 252.0;
inline constexpr qreal kStrokeSegWidth = 148.0;
inline constexpr qreal kBackdropComboWidth = 122.0;
inline constexpr qreal kFormatComboWidth = 86.0;

void sendDesktopNotification(const QString& title, const QString& body);

// Main Floating Overlay Capture & Annotation Editor Controller
class CaptureApp final : public QObject {
public:
  CaptureApp(int argc, char* argv[], bool pluginMode);
  ~CaptureApp() override;

  [[nodiscard]] lerp::kit::Window* window() const noexcept { return m_win; }

protected:
  bool eventFilter(QObject* obj, QEvent* ev) override;

private:
  // Overlay UI & interactions (CaptureOverlayUi.cpp)
  static void fadeChromeTo(QQuickItem* item, qreal targetOp, int durationMs = 200);
  void closeOverlayAnimated();
  void hideOverlayChromeImmediately();
  void hideOverlayChromeAnimated();
  void showOverlayChrome(bool animated);
  void buildOverlayUi();
  void installShortcuts();
  void setMode(CaptureMode mode);
  void syncTooltip();
  void positionToolbar();
  void positionTooltip();
  void positionFloatingControls();
  void openOptionsMenu();
  void onCountdownTick();

  // Recording status pill & recorder lifecycle (CaptureRecordingPill.cpp)
  void buildRecordingPillUi();
  void startRecording();
  void startRecDotPulse(bool fadeDown);
  void stopRecDotPulse();
  void onRecTimerTick();
  void stopRecordingAndExit();

  // Annotation editor window (CaptureAnnotationWindow.cpp)
  void openAnnotationEditor(const QImage& captured);
  void syncEditorSwatches();
  void syncEditorUiState();
  void editorCopyToClipboard();
  void editorQuickSave();
  void editorSaveAsDialog();

  // Core coordinator & capture orchestration (CaptureApp.cpp)
  void joinWorkerThreads();
  void parseArgs(int argc, char* argv[]);
  void onColorPicked(const QColor& c);
  void runOcrOrQr(const QImage& img, bool isQr);
  void loadPrefs();
  void savePrefs() const;
  std::filesystem::path resolveSavePath(bool isVideo, const QString& extOverride = {}) const;
  RegionRect logicalRectToWaylandRegion(const QRectF& localRect) const;
  QImage cropFromFrozenFrame(CaptureMode mode, const QRectF& localSelRect,
                             const std::optional<WindowTarget>& winTarget) const;
  void triggerPrimaryAction(bool forceAnnotate);
  void executeCaptureOrRecord();
  void onScreenshotFinished(bool capturedOk, int imgW, int imgH, bool copied, bool saved,
                            const std::filesystem::path& outPath,
                            const std::string& capErr, const std::string& saveErr);

  struct ModeEntry {
    CaptureMode mode;
    ModeGlyphButton* btn = nullptr;
  };

  struct EditorToolEntry {
    ToolKind kind;
    lerp::kit::Button* btn = nullptr;
  };

  struct SwatchEntry {
    QColor color;
    lerp::kit::FlexItem* item = nullptr;
  };

  enum class PostAction { Normal, Ocr, Qr };

  bool m_pluginMode = false;
  bool m_captureBusy = false;
  bool m_stoppingRecording = false;
  bool m_stopCompleted = false;
  bool m_introAnimated = false;
  bool m_pendingAnnotate = false;
  bool m_forceCopyOnly = false;
  bool m_closingFromOverlay = false;
  bool m_closingAnimated = false;
  bool m_immediateCapture = false;
  bool m_colorMode = false;
  bool m_portalDelivered = false;
  bool m_canvasDragging = false;
  bool m_chromeHiddenForDrag = false;
  QPointF m_dragPressPos;
  qreal m_toolbarRestY = 0.0;
  qreal m_tipRestY = 0.0;
  PostAction m_postAction = PostAction::Normal;
  QString m_portalScreenshotId;
  QString m_portalColorId;
  std::shared_ptr<lerp::kit::UiDispatcher<CaptureApp>> m_disp;
  lerp::kit::Window* m_win = nullptr;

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

  lerp::kit::FlexItem* m_overlayStage = nullptr;
  CaptureOverlayCanvas* m_canvas = nullptr;
  lerp::kit::FlexItem* m_tipPill = nullptr;
  lerp::kit::Label* m_tipLbl = nullptr;
  lerp::kit::FlexItem* m_toolbar = nullptr;
  std::vector<ModeEntry> m_modeBtns;
  lerp::kit::Button* m_optionsBtn = nullptr;
  lerp::kit::Button* m_annotateBtn = nullptr;
  lerp::kit::Button* m_actionBtn = nullptr;

  bool m_recordingUiActive = false;
  lerp::kit::FlexItem* m_recPill = nullptr;
  lerp::kit::FlexItem* m_recDot = nullptr;
  lerp::kit::Label* m_recTimeLbl = nullptr;
  lerp::kit::Button* m_stopBtn = nullptr;
  qint64 m_recStartMs = 0;
  QTimer* m_recTimer = nullptr;

  // Annotation Editor state
  lerp::kit::Window* m_editorWin = nullptr;
  AnnotationEditorCanvas* m_editorCanvas = nullptr;
  lerp::kit::WindowTitle* m_edTitle = nullptr;
  lerp::kit::Button* m_edUndoBtn = nullptr;
  lerp::kit::Button* m_edRedoBtn = nullptr;
  lerp::kit::Button* m_edDeleteBtn = nullptr;
  lerp::kit::Button* m_edResetCropBtn = nullptr;
  lerp::kit::CheckBox* m_edFillCheck = nullptr;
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

} // namespace lerp::capture
