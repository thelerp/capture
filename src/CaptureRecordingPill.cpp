// Compact floating recording status pill, elapsed timer formatting, and recorder lifecycle.

#include "CaptureApp.hpp"

#include <lerp/kit/UI.hpp>

#include <QDateTime>
#include <QPointer>
#include <QTimer>

#include <algorithm>
#include <string>
#include <thread>

namespace {

QString formatElapsed(int sec) {
  const int m = std::max(0, sec) / 60;
  const int s = std::max(0, sec) % 60;
  return QStringLiteral("%1:%2").arg(m, 2, 10, QLatin1Char('0')).arg(s, 2, 10, QLatin1Char('0'));
}

} // namespace

namespace lerp::capture {

using namespace lerp::kit;

void CaptureApp::buildRecordingPillUi() {
  // Compact floating pill shown ONLY while actively recording
  const qreal innerPillR = Tokens::Radius::concentric(Tokens::Radius::Pill, Tokens::Space::Sm);
  m_recPill = ui::HStack()
      .bg(ColorRole::PopoverBg, Tokens::Radius::Pill)
      .curve(CornerCurve::Circular)
      .padding(Tokens::Space::Sm, Tokens::Space::Md)
      .spacing(Tokens::Space::Sm)
      .align(FlexAlign::Center)
      .also([](FlexItem* p) { p->setTransformOrigin(QQuickItem::Top); })
      .visible(false)
      .children(
          ui::Box()
              .fixedSize(Tokens::Radius::Lg, Tokens::Radius::Lg)
              .bg(ColorRole::Danger, Tokens::Radius::Pill)
              .ref(m_recDot),
          ui::Text(QStringLiteral("00:00"))
              .font(Tokens::Type::Body, QFont::DemiBold)
              .color(ColorRole::Text)
              .grow(1.0)
              .ref(m_recTimeLbl),
          ui::Btn(QStringLiteral("Stop"))
              .icon(IconId::Square)
              .iconSize(Tokens::Type::Label)
              .font(Tokens::Type::BodySm, QFont::DemiBold)
              .variant(ButtonVariant::Danger)
              .radius(innerPillR)
              .controlHeight(Tokens::ControlSize::Md)
              .also([](Button* b) { b->setCornerCurve(CornerCurve::Circular); })
              .onClick([this]() { stopRecordingAndExit(); })
              .ref(m_stopBtn))
      .get();
  // Only attach window drag on non-layer-shell fallback (avoids interfering with Stop button / double-click maximize)
  if (!m_win->isLayerShell()) {
    m_win->attachDragArea(m_recPill);
  }

  m_win->contentRoot()->addChild(m_recPill, 1.0);
}

// Video Recording (gpu-screen-recorder primary, wf-recorder fallback)
void CaptureApp::startRecording() {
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
  hideOverlayChromeImmediately();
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
  if (!Theme::instance().reduceMotion() && m_recPill) {
    Motion::fadeIn(m_recPill, 200, 1.0);
  }

  if (m_recStartThread.joinable()) m_recStartThread.join();
  auto disp = m_disp;
  auto rec = m_recorder;
  m_recStartThread = std::thread([disp = std::move(disp), rec = std::move(rec), opts = std::move(opts)]() {
    std::string err;
    const bool started = rec->start(opts, &err);
    UiDispatcher<CaptureApp>::post(disp, [disp, started, err]() {
      CaptureApp* self = disp ? disp->owner.data() : nullptr;
      if (!self) return;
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

void CaptureApp::startRecDotPulse(bool fadeDown) {
  if (!m_recDot || !m_recordingUiActive || !m_recDot->window() || Theme::instance().reduceMotion()) {
    if (m_recDot) m_recDot->setOpacity(1.0);
    return;
  }
  const qreal fromOp = fadeDown ? 1.0 : 0.28;
  const qreal toOp = fadeDown ? 0.28 : 1.0;
  QPointer<CaptureApp> self(this);
  Motion::to(
      m_recDot, "rec_dot_pulse", fromOp, toOp, 650, QEasingCurve::InOutSine,
      [](FlexItem* dot, qreal v) { dot->setOpacity(v); },
      [self, nextDown = !fadeDown]() {
        if (auto* raw = self.data();
            raw && raw->m_recordingUiActive && raw->m_recorder && raw->m_recorder->isRecording()) {
          raw->startRecDotPulse(nextDown);
        }
      });
}

void CaptureApp::stopRecDotPulse() {
  if (!m_recDot) return;
  Motion::stop(m_recDot, "rec_dot_pulse");
  m_recDot->setOpacity(1.0);
}

void CaptureApp::onRecTimerTick() {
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

void CaptureApp::stopRecordingAndExit() {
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
      if (auto* raw = disp ? disp->owner.data() : nullptr) {
        raw->m_stopCompleted = true;
        raw->m_recordingUiActive = false;
        if (raw->m_win) raw->m_win->close();
      }
    });
  });
}

} // namespace lerp::capture
