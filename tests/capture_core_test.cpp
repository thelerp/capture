#include "CaptureCore.h"

#include <QGuiApplication>
#include <QPainter>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

using namespace lerpos::capture;

namespace {

bool hasArgPair(const std::vector<std::string>& args, const std::string& flag, const std::string& val) {
  for (std::size_t i = 0; i + 1 < args.size(); ++i) {
    if (args[i] == flag && args[i + 1] == val) return true;
  }
  return false;
}

bool hasFlag(const std::vector<std::string>& args, const std::string& flag) {
  return std::find(args.begin(), args.end(), flag) != args.end();
}

void testRegionEvenAlignment() {
  const RegionRect reg{100, 200, 1280, 720};
  assert(reg.valid());
  assert(reg.toGrimGeom() == "100,200 1280x720");
  assert(reg.toGsrRegion() == "1280x720+100+200");
  const RegionRect alignedEven = reg.evenAligned();
  assert(alignedEven.width == 1280 && alignedEven.height == 720);

  const RegionRect odd{101, 203, 1281, 721};
  const RegionRect alignedOdd = odd.evenAligned();
  assert(alignedOdd.x == 101 && alignedOdd.y == 203);
  assert(alignedOdd.width == 1280 && alignedOdd.height == 720);
  assert((alignedOdd.width & 1) == 0 && (alignedOdd.height & 1) == 0);
  assert(alignedOdd.toGsrRegion() == "1280x720+101+203");
  assert(alignedOdd.toGrimGeom() == "101,203 1280x720");

  const RegionRect tiny{5, 5, 1, 1};
  const RegionRect alignedTiny = tiny.evenAligned();
  assert(alignedTiny.width == 2 && alignedTiny.height == 2);

  const RegionRect invalid{0, 0, 0, 100};
  assert(!invalid.valid());
  assert(!invalid.evenAligned().valid());
}

void testRotatedMonitorParsing() {
  const QByteArray json = R"([
    {
      "name": "DP-1",
      "x": 0, "y": 0,
      "width": 3840, "height": 2160,
      "scale": 1.5, "refreshRate": 144.0,
      "transform": 0, "focused": true,
      "activeWorkspace": { "id": 1 }
    },
    {
      "name": "DP-2",
      "x": 2560, "y": 0,
      "width": 2560, "height": 1440,
      "scale": 1.0, "refreshRate": 60.0,
      "transform": 1, "focused": false,
      "activeWorkspace": { "id": 2 }
    },
    {
      "name": "HDMI-A-1",
      "x": 4000, "y": 0,
      "width": 1920, "height": 1080,
      "scale": 1.5, "refreshRate": 60.0,
      "transform": 3, "focused": false,
      "activeWorkspace": { "id": 3 }
    },
    {
      "name": "DP-3",
      "x": 4720, "y": 0,
      "width": 1920, "height": 1080,
      "scale": 1.0, "refreshRate": 60.0,
      "transform": 2, "focused": false,
      "activeWorkspace": { "id": 4 }
    },
    {
      "name": "DP-4",
      "x": 6640, "y": 0,
      "width": 1920, "height": 1080,
      "scale": 1.0, "refreshRate": 60.0,
      "transform": 5, "focused": false,
      "activeWorkspace": { "id": 5 }
    },
    {
      "name": "DP-5",
      "x": 7720, "y": 0,
      "width": 1920, "height": 1080,
      "scale": 1.0, "refreshRate": 60.0,
      "transform": 7, "focused": false,
      "activeWorkspace": { "id": 6 }
    }
  ])";

  const auto mons = WaylandCapture::parseMonitorsJson(json);
  assert(mons.size() == 6);

  // transform = 0 @ 1.5x -> 2560x1440
  assert(mons[0].name == "DP-1");
  assert(mons[0].logicalW == 2560 && mons[0].logicalH == 1440);
  assert(mons[0].focused);

  // transform = 1 (90°) @ 1.0x -> width/height swapped: 1440x2560
  assert(mons[1].name == "DP-2");
  assert(mons[1].transform == 1);
  assert(mons[1].logicalW == 1440 && mons[1].logicalH == 2560);

  // transform = 3 (270°) @ 1.5x -> width/height swapped: 1080/1.5=720, 1920/1.5=1280
  assert(mons[2].name == "HDMI-A-1");
  assert(mons[2].transform == 3);
  assert(mons[2].logicalW == 720 && mons[2].logicalH == 1280);

  // transform = 2 (180°) -> NOT swapped: 1920x1080
  assert(mons[3].logicalW == 1920 && mons[3].logicalH == 1080);

  // transform = 5 & 7 (flipped 90°/270°) -> swapped: 1080x1920
  assert(mons[4].logicalW == 1080 && mons[4].logicalH == 1920);
  assert(mons[5].logicalW == 1080 && mons[5].logicalH == 1920);
}

void testGsrAndWfArgs() {
  // 1. Full monitor + H264 + System & Mic simultaneous + cursor on
  RecordOptions opts;
  opts.monitorName = "DP-1";
  opts.codec = RecordCodec::H264Nvenc;
  opts.fps = 60;
  opts.recordSystemAudio = true;
  opts.recordMic = true;
  opts.showCursor = true;

  const auto argsBoth = ScreenRecorder::buildGsrArgs(opts, "/tmp/test.mp4");
  assert(hasArgPair(argsBoth, "-w", "DP-1"));
  assert(!hasFlag(argsBoth, "-region"));
  assert(hasArgPair(argsBoth, "-k", "h264"));
  assert(hasArgPair(argsBoth, "-f", "60"));
  assert(hasArgPair(argsBoth, "-cursor", "yes"));
  assert(hasArgPair(argsBoth, "-a", "default_output|default_input"));
  assert(hasArgPair(argsBoth, "-o", "/tmp/test.mp4"));

  // 2. Region (odd dimensions -> even-aligned) + HEVC + System audio only + cursor off
  RecordOptions regOpts;
  regOpts.region = RegionRect{101, 203, 1281, 721};
  regOpts.codec = RecordCodec::HevcNvenc;
  regOpts.fps = 120;
  regOpts.recordSystemAudio = true;
  regOpts.recordMic = false;
  regOpts.showCursor = false;

  const auto argsReg = ScreenRecorder::buildGsrArgs(regOpts, "/tmp/reg.mp4");
  assert(hasArgPair(argsReg, "-w", "region"));
  assert(hasArgPair(argsReg, "-region", "1280x720+101+203"));
  assert(hasArgPair(argsReg, "-k", "hevc"));
  assert(hasArgPair(argsReg, "-f", "120"));
  assert(hasArgPair(argsReg, "-cursor", "no"));
  assert(hasArgPair(argsReg, "-a", "default_output"));

  // 3. Default monitor + AV1 + Mic only
  RecordOptions av1Opts;
  av1Opts.codec = RecordCodec::Av1Nvenc;
  av1Opts.recordSystemAudio = false;
  av1Opts.recordMic = true;
  const auto argsAv1 = ScreenRecorder::buildGsrArgs(av1Opts, "/tmp/av1.mp4");
  assert(hasArgPair(argsAv1, "-w", "screen"));
  assert(hasArgPair(argsAv1, "-k", "av1"));
  assert(hasArgPair(argsAv1, "-a", "default_input"));

  // 4. GIF mode -> records raw H264 MP4 with NO audio track
  RecordOptions gifOpts;
  gifOpts.codec = RecordCodec::Gif;
  gifOpts.recordSystemAudio = true;
  gifOpts.recordMic = true;
  const auto argsGif = ScreenRecorder::buildGsrArgs(gifOpts, "/tmp/anim_raw.mp4");
  assert(hasArgPair(argsGif, "-k", "h264"));
  assert(!hasFlag(argsGif, "-a"));

  // 5. wf-recorder fallback even-pixel region alignment
  const auto wfArgs = ScreenRecorder::buildWfRecorderArgs(regOpts, "/tmp/wf.mp4", "h264_nvenc", true, "sink.monitor");
  assert(hasArgPair(wfArgs, "-g", "101,203 1280x720"));
  assert(hasArgPair(wfArgs, "-c", "h264_nvenc"));
  assert(hasFlag(wfArgs, "-asink.monitor"));
}

void testAnnotationUndoRedoFullHistory() {
  AnnotationDocument doc;
  assert(!doc.canUndo());
  assert(!doc.canRedo());
  assert(doc.nextCounterNumber() == 1);

  Annotation a1;
  a1.kind = ToolKind::Arrow;
  a1.p1 = QPointF(10, 20);
  a1.p2 = QPointF(100, 120);
  doc.push(a1);

  Annotation a2;
  a2.kind = ToolKind::Counter;
  a2.p1 = QPointF(200, 150);
  a2.counterNumber = doc.nextCounterNumber();
  doc.push(a2);
  assert(doc.nextCounterNumber() == 2);
  assert(doc.items().size() == 2);

  // Move (replaceAt) annotation 0
  Annotation a1Moved = doc.items()[0];
  a1Moved.translate(QPointF(50, 30));
  assert(doc.replaceAt(0, a1Moved));
  assert(doc.items()[0].p1 == QPointF(60, 50));

  // Delete (removeAt) annotation 0
  assert(doc.removeAt(0));
  assert(doc.items().size() == 1);
  assert(doc.items()[0].kind == ToolKind::Counter);

  // Undo delete -> restores moved a1 at index 0!
  assert(doc.undo());
  assert(doc.items().size() == 2);
  assert(doc.items()[0].kind == ToolKind::Arrow);
  assert(doc.items()[0].p1 == QPointF(60, 50));

  // Undo move -> restores original a1 position (10, 20)!
  assert(doc.undo());
  assert(doc.items().size() == 2);
  assert(doc.items()[0].p1 == QPointF(10, 20));

  // Undo push a2 -> only a1 remains
  assert(doc.undo());
  assert(doc.items().size() == 1);

  // Redo all 3 steps cleanly!
  assert(doc.redo());
  assert(doc.items().size() == 2);
  assert(doc.redo());
  assert(doc.items()[0].p1 == QPointF(60, 50));
  assert(doc.redo());
  assert(doc.items().size() == 1);
  assert(!doc.canRedo());

  // Undo back to moved state, then push a new item -> redo stack must clear!
  assert(doc.undo());
  assert(doc.canRedo());
  Annotation a3;
  a3.kind = ToolKind::Rect;
  a3.p1 = QPointF(5, 5);
  a3.p2 = QPointF(40, 40);
  doc.push(a3);
  assert(!doc.canRedo());
  assert(doc.items().size() == 3);
}

void testAlphaPreservingRedactionAndBlurSpeed() {
  // 1. Alpha-preserving applyPixelate
  QImage alphaImg(100, 100, QImage::Format_ARGB32_Premultiplied);
  alphaImg.fill(Qt::transparent);
  {
    QPainter p(&alphaImg);
    // Semi-transparent red block in [0..50, 0..100], fully transparent in [50..100, 0..100]
    p.fillRect(0, 0, 48, 100, QColor(200, 40, 40, 128));
  }
  AnnotationDocument::applyPixelate(alphaImg, QRect(0, 0, 100, 100), 12);

  // Transparent right half must stay alpha == 0!
  assert(alphaImg.pixelColor(75, 50).alpha() == 0);
  // Semi-transparent left half must preserve alpha ~128 (not forced to 255!)
  const int leftAlpha = alphaImg.pixelColor(12, 50).alpha();
  assert(leftAlpha >= 120 && leftAlpha <= 136);

  // 2. Alpha-preserving fast O(W*H) 3-pass applyBlur
  QImage blurAlpha(120, 120, QImage::Format_ARGB32_Premultiplied);
  blurAlpha.fill(Qt::transparent);
  {
    QPainter p(&blurAlpha);
    p.fillRect(20, 20, 40, 40, QColor(40, 180, 240, 160));
  }
  AnnotationDocument::applyBlur(blurAlpha, blurAlpha.rect(), 6);
  // Far transparent corner must stay fully transparent!
  assert(blurAlpha.pixelColor(115, 115).alpha() == 0);
  // Center of blurred semi-transparent patch preserves partial alpha (< 200, > 80)
  const int centerA = blurAlpha.pixelColor(40, 40).alpha();
  assert(centerA > 80 && centerA < 200);

  // 3. Verify O(W*H) blur speed on a large 600x400 region with large radius (28)
  QImage perfImg(600, 400, QImage::Format_ARGB32_Premultiplied);
  perfImg.fill(QColor(30, 80, 200, 255));
  const auto t0 = std::chrono::steady_clock::now();
  AnnotationDocument::applyBlur(perfImg, perfImg.rect(), 28);
  const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - t0).count();
  assert(elapsedMs < 500); // Sliding window O(W*H) takes ~15-30ms in debug, <10ms release
}

void testCompositeAndBackdrop() {
  QImage base(400, 300, QImage::Format_ARGB32_Premultiplied);
  base.fill(QColor(24, 24, 28));
  {
    QPainter p(&base);
    for (int x = 0; x < 400; x += 2) {
      p.fillRect(x, 0, 1, 300, (x % 4 == 0) ? QColor(255, 0, 0) : QColor(0, 0, 255));
    }
  }

  AnnotationDocument doc;
  Annotation arrow;
  arrow.kind = ToolKind::Arrow;
  arrow.p1 = QPointF(40, 40);
  arrow.p2 = QPointF(160, 120);
  arrow.color = QColor(239, 68, 68);
  arrow.strokeWidth = 5.0;
  doc.push(arrow);

  Annotation pix;
  pix.kind = ToolKind::Pixelate;
  pix.p1 = QPointF(20, 20);
  pix.p2 = QPointF(100, 100);
  pix.strokeWidth = 4.0;
  doc.push(pix);

  Annotation blur;
  blur.kind = ToolKind::Blur;
  blur.p1 = QPointF(220, 20);
  blur.p2 = QPointF(300, 100);
  blur.strokeWidth = 4.0;
  doc.push(blur);

  Annotation text;
  text.kind = ToolKind::Text;
  text.p1 = QPointF(120, 160);
  text.text = QStringLiteral("Verified Callout");
  doc.push(text);

  // Verify hit-testing & translation
  assert(arrow.hitTest(QPointF(100, 80)));
  assert(!arrow.hitTest(QPointF(380, 280)));
  arrow.translate(QPointF(10, 10));
  assert(arrow.p1 == QPointF(50, 50));

  const QImage cropped = AnnotationDocument::renderComposite(base, QRectF(10, 10, 320, 220), doc.items(), false);
  assert(!cropped.isNull());
  assert(cropped.width() == 320 && cropped.height() == 220);

  // Pixelated area inside (20..100) averaged red+blue stripes => purple-ish (both R and B > 40)
  const QColor redactedPx = cropped.pixelColor(40, 40);
  assert(redactedPx.red() > 40 && redactedPx.blue() > 40);

  // Blurred area inside (220..300) also averaged red+blue stripes
  const QColor blurredPx = cropped.pixelColor(240, 40);
  assert(blurredPx.red() > 40 && blurredPx.blue() > 40);

  // Studio backdrop with smooth blurred drop shadow
  BackdropConfig bgCfg;
  bgCfg.preset = BackdropPreset::Ocean;
  bgCfg.paddingPx = 48;
  bgCfg.cornerRadiusPx = 14;
  bgCfg.shadowStrength = 2;
  const QImage framed = AnnotationDocument::renderComposite(base, QRectF(10, 10, 320, 220), doc.items(), bgCfg);
  assert(framed.width() > cropped.width() && framed.height() > cropped.height());

  // Verify Ivory preset shadow darkens pixels directly beneath screenshot compared to top edge
  BackdropConfig ivoryCfg;
  ivoryCfg.preset = BackdropPreset::Ivory;
  ivoryCfg.paddingPx = 48;
  ivoryCfg.shadowStrength = 2;
  const QImage ivoryFramed = AnnotationDocument::renderComposite(base, QRectF(10, 10, 320, 220), doc.items(), ivoryCfg);
  const QColor topMargin = ivoryFramed.pixelColor(ivoryFramed.width() / 2, 2);
  const QColor bottomShadow = ivoryFramed.pixelColor(ivoryFramed.width() / 2, ivoryFramed.height() - 10);
  assert(bottomShadow.lightness() < topMargin.lightness());
}

void testPathLookupAndSaveFormats() {
  assert(!WaylandCapture::findExecutable("sh").empty());
  assert(WaylandCapture::findExecutable("lerp_definitely_nonexistent_binary_xyz").empty());

  QImage img(64, 48, QImage::Format_ARGB32_Premultiplied);
  img.fill(QColor(59, 130, 246));

  const auto tmpDir = std::filesystem::temp_directory_path() / "lerp_capture_test_tmp";
  std::error_code ec;
  std::filesystem::remove_all(tmpDir, ec);

  std::string err;
  const auto pngPath = tmpDir / "out.png";
  const auto jpgPath = tmpDir / "out.jpg";
  assert(WaylandCapture::saveImage(img, pngPath, &err));
  assert(WaylandCapture::saveImage(img, jpgPath, &err));
  assert(std::filesystem::exists(pngPath));
  assert(std::filesystem::exists(jpgPath));
  std::filesystem::remove_all(tmpDir, ec);
}

} // namespace

int main(int argc, char* argv[]) {
  QGuiApplication app(argc, argv);

  testRegionEvenAlignment();
  testRotatedMonitorParsing();
  testGsrAndWfArgs();
  testAnnotationUndoRedoFullHistory();
  testAlphaPreservingRedactionAndBlurSpeed();
  testCompositeAndBackdrop();
  testPathLookupAndSaveFormats();

  const auto monitors = WaylandCapture::listMonitors();
  std::cout << "capture_core_test: monitors=" << monitors.size()
            << " - ALL TESTS PASSED\n";
  return 0;
}
