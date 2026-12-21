#pragma once

#include <QByteArray>
#include <QColor>
#include <QImage>
#include <QPointF>
#include <QRectF>
#include <QString>

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace lerpos::capture {

struct MonitorInfo {
  std::string name;
  int x = 0;
  int y = 0;
  int width = 0;       // Physical width
  int height = 0;      // Physical height
  int logicalW = 0;    // Logical Wayland width (accounts for scale & transform)
  int logicalH = 0;    // Logical Wayland height (accounts for scale & transform)
  double scale = 1.0;
  double refreshHz = 60.0;
  int transform = 0;   // Hyprland wl_output transform (1,3,5,7 swap width/height)
  bool focused = false;
  int activeWorkspaceId = 0;
};

struct WindowTarget {
  std::string address;
  std::string appClass;
  std::string title;
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;
  int workspace = 0;
};

struct RegionRect {
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;
  [[nodiscard]] bool valid() const noexcept { return width > 0 && height > 0; }
  [[nodiscard]] RegionRect evenAligned() const noexcept;
  [[nodiscard]] std::string toGrimGeom() const;
  [[nodiscard]] std::string toGsrRegion() const;
};

// Non-Destructive Annotation Model
enum class ToolKind {
  Select = 0,
  Crop,
  Arrow,
  Rect,
  Ellipse,
  Pen,
  Highlighter,
  Text,
  Counter,
  Pixelate,
  Blur,
};

struct Annotation {
  ToolKind kind = ToolKind::Arrow;
  QPointF p1;
  QPointF p2;
  std::vector<QPointF> points; // Used by Pen & Highlighter
  QColor color{239, 68, 68};   // Default crimson
  double strokeWidth = 4.0;
  QString text;
  int counterNumber = 1;
  bool filled = false;

  [[nodiscard]] QRectF boundingBox() const;
  [[nodiscard]] bool hitTest(const QPointF& pt, double tolerance = 10.0) const;
  void translate(const QPointF& delta);
};

enum class BackdropPreset {
  None = 0,
  Obsidian,
  Midnight,
  Ocean,
  Sunset,
  Aurora,
  Graphite,
  Ivory,
};

struct BackdropConfig {
  BackdropPreset preset = BackdropPreset::None;
  int paddingPx = 48;
  int cornerRadiusPx = 14;
  int shadowStrength = 2; // 0 = off, 1 = soft, 2 = deep
};

class AnnotationDocument {
public:
  void clear();
  void push(Annotation ann);
  bool removeAt(int index);
  bool replaceAt(int index, Annotation ann);
  bool undo();
  bool redo();

  [[nodiscard]] bool canUndo() const noexcept { return !m_undoStack.empty(); }
  [[nodiscard]] bool canRedo() const noexcept { return !m_redoStack.empty(); }
  [[nodiscard]] const std::vector<Annotation>& items() const noexcept { return m_items; }
  [[nodiscard]] int nextCounterNumber() const noexcept;

  // Composites baseImage + cropRect + true pixelation/blur redaction + anti-aliased
  // vector annotations + optional studio backdrop with smooth blurred drop shadow.
  [[nodiscard]] static QImage renderComposite(
      const QImage& baseImage,
      const QRectF& cropRect,
      const std::vector<Annotation>& items,
      const BackdropConfig& backdrop,
      int highlightSelectedIndex = -1);

  [[nodiscard]] static QImage renderComposite(
      const QImage& baseImage,
      const QRectF& cropRect,
      const std::vector<Annotation>& items,
      bool studioBackdrop = false,
      int highlightSelectedIndex = -1);

  // Irreversible pixel-level redaction helpers (alpha-preserving on ARGB32_Premultiplied).
  static void applyPixelate(QImage& img, const QRect& region, int blockSize = 14);
  static void applyBlur(QImage& img, const QRect& region, int radius = 10);

private:
  void saveUndoSnapshot();

  std::vector<Annotation> m_items;
  std::vector<std::vector<Annotation>> m_undoStack;
  std::vector<std::vector<Annotation>> m_redoStack;
};

// Wayland Screenshot & Clipboard Engine (grim + slurp + wl-copy + hyprctl)
class WaylandCapture {
public:
  static std::string findExecutable(const char* name);
  static std::vector<MonitorInfo> parseMonitorsJson(const QByteArray& json);
  static std::vector<MonitorInfo> listMonitors();
  static std::vector<WindowTarget> listWindows();
  static std::string defaultAudioSinkMonitor();
  static std::string defaultAudioMicSource();

  static QImage captureFullScreen(const std::string& monitorName = {},
                                  bool includeCursor = false,
                                  std::string* errorOut = nullptr);
  static QImage captureRegion(const RegionRect& region,
                              bool includeCursor = false,
                              std::string* errorOut = nullptr);
  static std::optional<RegionRect> selectRegionInteractive(std::string* errorOut = nullptr);

  static bool copyImageToClipboard(const QImage& image, std::string* errorOut = nullptr);
  static std::filesystem::path defaultScreenshotPath(const std::string& ext = "png");
  static std::filesystem::path defaultRecordingPath(const std::string& ext = "mp4");
  static bool saveImage(const QImage& image,
                        const std::filesystem::path& path,
                        std::string* errorOut = nullptr);
};

// Wayland Zero-Copy Hardware Screen Recorder (gpu-screen-recorder primary, wf-recorder fallback)
enum class RecordCodec {
  H264Nvenc = 0,
  HevcNvenc,
  Av1Nvenc,
  Gif,
};

struct RecordOptions {
  std::string monitorName; // Empty = primary monitor ("screen")
  RegionRect region;       // If valid(), records exact even-aligned Wayland region
  RecordCodec codec = RecordCodec::H264Nvenc;
  int fps = 60;
  bool recordSystemAudio = true;
  bool recordMic = false;
  bool showCursor = true;
  std::filesystem::path outputPath;
};

class ScreenRecorder {
public:
  ScreenRecorder() = default;
  ~ScreenRecorder();

  ScreenRecorder(const ScreenRecorder&) = delete;
  ScreenRecorder& operator=(const ScreenRecorder&) = delete;

  static std::vector<std::string> buildGsrArgs(const RecordOptions& opts,
                                               const std::filesystem::path& rawOutputPath);
  static std::vector<std::string> buildWfRecorderArgs(const RecordOptions& opts,
                                                      const std::filesystem::path& rawOutputPath,
                                                      const std::string& codecName,
                                                      bool useYuv420,
                                                      const std::string& audioDevice = {});

  bool start(const RecordOptions& opts, std::string* errorOut = nullptr);
  bool stop(std::string* errorOut = nullptr);

  [[nodiscard]] bool isRecording() const noexcept;
  [[nodiscard]] bool isProcessAlive() const;
  [[nodiscard]] std::filesystem::path outputPath() const;
  [[nodiscard]] std::string activeEngineLabel() const;
  [[nodiscard]] std::uint64_t currentFileSizeBytes() const;

private:
  mutable std::mutex m_mutex;
  mutable pid_t m_pid = -1;
  bool m_convertToGif = false;
  std::filesystem::path m_rawRecordPath;
  std::filesystem::path m_finalOutputPath;
  std::string m_engineLabel;
};

} // namespace lerpos::capture
