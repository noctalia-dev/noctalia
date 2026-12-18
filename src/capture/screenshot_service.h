#pragma once

#include "capture/annotation_overlay.h"
#include "capture/color_picker_overlay.h"
#include "capture/screenshot_backdrop.h"
#include "capture/screenshot_capture.h"
#include "capture/screenshot_region_overlay.h"
#include "capture/toplevel_thumbnail_capture.h"
#include "config/config_types.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

class ClipboardService;
struct ClipboardFingerprint;
class CompositorPlatform;
class ConfigService;
class IpcService;
class NotificationManager;
class RenderContext;
class WaylandConnection;
class SoundPlayer;
struct KeyboardEvent;
struct PointerEvent;
struct wl_output;

namespace noctalia::cli {
  struct Command;
} // namespace noctalia::cli

class ScreenshotService {
public:
  struct OutputOptions {
    bool saveToFile = true;
    bool copyToClipboard = false;
    bool pipeToCommand = false;
    bool freezeScreen = false;
    bool confirmRegion = false;
    bool rememberLastRegion = false;
    bool showCursor = false;
    bool annotate = false;
    bool skipAnnotateOnCopySave = false;
    std::string pipeCommand;
    std::string directory;
    std::string filenamePattern;
    bool appendModeSuffix = true;
    ScreenshotFormat format = ScreenshotFormat::Png;
    std::int32_t quality = 90;
    // Set from the annotation editor's backdrop panel; applied to the final image just before encoding.
    std::optional<capture::ScreenshotBackdrop> backdrop;

    bool operator==(const OutputOptions&) const = default;
  };

  ScreenshotService(
      WaylandConnection& wayland, CompositorPlatform& platform, ConfigService& configService,
      NotificationManager& notifications, ClipboardService* clipboard = nullptr
  );
  ~ScreenshotService();

  bool available() const noexcept;

  void captureFullscreen(const OutputOptions& options, wl_output* output = nullptr);
  void captureFullscreenInteractive(RenderContext& renderContext, const OutputOptions& options);
  void beginRegionCapture(RenderContext& renderContext, const OutputOptions& options, bool rememberTarget = true);
  void beginFullscreenCapture(RenderContext& renderContext, const OutputOptions& options);
  // freezeFirst selects the frozen annotator (screenshot-annotate); otherwise the overlay
  // starts transparent over the running desktop (annotate).
  void beginAnnotation(RenderContext& renderContext, const OutputOptions& options, bool freezeFirst);
  // Freezes every output and opens the color picker; the pick lands on the clipboard as #RRGGBB.
  void beginColorPick(RenderContext& renderContext);
  // Opens the annotator on an image decoded from disk, with no screencopy involved.
  // Returns the reason when the file cannot be decoded or no output can host the editor.
  [[nodiscard]] std::expected<void, std::string>
  beginImageFileAnnotation(RenderContext& renderContext, const std::string& path, const OutputOptions& options);
  bool overlayBusy() const noexcept;

  void onOutputChange();

  bool onPointerEvent(const PointerEvent& event);
  bool onKeyboardEvent(const KeyboardEvent& event);
  // Seat modifier change; refreshes the gesture cursor without pointer motion.
  void onModifiersChanged();

  static OutputOptions outputOptionsFromConfig(const Config& config);

  void registerIpc(IpcService& ipc, const ConfigService& configService);

  void setSoundPlayer(SoundPlayer* soundPlayer);

private:
  struct PendingCapture {
    wl_output* output = nullptr;
    std::optional<LogicalRect> region;
    OutputOptions outputOptions{};
    // The file name is chosen when the capture starts, so it cannot repeat one an earlier capture took.
    std::string labelBase;
    int pathSuffix = 0;
  };

  struct AllOutputCaptureTarget {
    wl_output* output = nullptr;
    std::string label;
  };

  struct AllOutputsBatch {
    OutputOptions options{};
    std::vector<AllOutputCaptureTarget> targets;
    std::vector<capture::FrozenScreenshot> frames;
    std::size_t next = 0;
  };

  struct GlobalRegionCaptureTarget {
    wl_output* output = nullptr;
    LogicalRect localRegion{};
  };

  struct GlobalRegionBatch {
    OutputOptions options{};
    LogicalRect globalRegion{};
    std::vector<GlobalRegionCaptureTarget> targets;
    struct Piece {
      wl_output* output = nullptr;
      LogicalRect localRegion{};
      capture::ScreenshotImage image;
    };
    std::vector<Piece> pieces;
    std::size_t next = 0;
  };

  enum class FreezeTarget : std::uint8_t { Region, Annotation, ColorPicker };

  struct FreezeRequest {
    wl_output* output = nullptr;
  };

  // Delivery policy captured before the annotator opened, applied when the user hits Done.
  struct PendingDelivery {
    OutputOptions options{};
    std::optional<std::filesystem::path> destPath;
  };

  // One capture on its way out, defined in the source file.
  struct DeliveryProgress;

  void captureOutput(
      wl_output* output, std::optional<LogicalRect> region, const std::string& labelBase, const OutputOptions& options,
      int pathSuffix = 0
  );
  void captureWindow(ext_foreign_toplevel_handle_v1* handle, const OutputOptions& options);
  void ensureRegionOverlay();
  void startRegionOverlay(RenderContext& renderContext);
  void startFullscreenOverlay(RenderContext& renderContext);
  void scheduleFreezeCapture();
  void beginFreezeCapture();
  void startNextFreezeCapture();
  void
  onFreezeFrameCaptured(FreezeRequest request, std::optional<capture::ScreenshotImage> image, const std::string& error);
  void finishFreezeCapture();
  void abortFreezeCapture(const std::string& message);
  void cancelRegionCapture();
  void ensureAnnotationOverlay();
  // Detaches a running export from the editor it was started in.
  void endAnnotationSession();
  void releaseScreenshotPath(const std::optional<std::filesystem::path>& path);
  void ensureColorPickerOverlay();
  void deliverPickedColor(const capture::PickedColor& color);
  void beginImageAnnotation(
      capture::ScreenshotImage image, const OutputOptions& options, std::optional<std::filesystem::path> destPath
  );
  capture::AnnotationToolState loadAnnotationToolState() const;
  void persistAnnotationToolState(std::string_view key, std::string_view value);
  void deliverFrozenRegion(LogicalRect region, wl_output* output, const OutputOptions& options);
  void deliverFrozenGlobalRegion(LogicalRect globalRegion, const OutputOptions& options);
  void captureGlobalRegion(LogicalRect globalRegion, const OutputOptions& options);
  void completeFullscreenSelection(wl_output* output, const OutputOptions& options);
  void startNextGlobalRegionCapture();
  void onGlobalRegionFrameCaptured(
      wl_output* output, LogicalRect localRegion, std::optional<capture::ScreenshotImage> image,
      const std::string& error
  );
  void finishGlobalRegionBatch();
  void cancelGlobalRegionBatch();
  void startNextQueuedCapture();
  void startCapture(const PendingCapture& pending);
  void captureAllOutputs(const OutputOptions& options);
  void startNextAllOutputsCapture();
  void onAllOutputsFrameCaptured(
      wl_output* output, const std::string& label, std::optional<capture::ScreenshotImage> image,
      const std::string& error
  );
  void finishAllOutputsBatch();
  void cancelAllOutputsBatch();
  void deliverCaptureResult(
      capture::ScreenshotImage image, const OutputOptions& options, std::optional<std::filesystem::path> destPath
  );
  // Encodes on the delivery worker. The clipboard gets the PNG on the main thread as soon as it is encoded; the
  // file is encoded and saved afterwards, then the notification and the pipe follow on the main thread.
  // onDone runs on the main thread with whether any output was delivered.
  void finishDelivery(
      ScreencopyImage image, const OutputOptions& options, std::optional<std::filesystem::path> destPath,
      std::function<void(bool)> onDone = {}
  );
  void copyDeliveryToClipboard(DeliveryProgress& progress);
  bool completeDelivery(
      DeliveryProgress& progress, const OutputOptions& options, const std::optional<std::filesystem::path>& destPath,
      const std::optional<std::filesystem::path>& savedPath, const std::string& saveError
  );
  void runOnDeliveryWorker(std::function<void()> job);
  void deliveryWorkerLoop();
  void applyEditorBackdrop(OutputOptions& options) const;
  void persistScreenshotBackdrop(const capture::ScreenshotBackdropSettings& backdrop);
  capture::ScreenshotBackdropSettings loadScreenshotBackdrop() const;
  void onCaptureComplete(
      std::optional<capture::ScreenshotImage> image, const std::string& error, const OutputOptions& options,
      std::optional<std::filesystem::path> destPath
  );
  wl_output* preferredCaptureOutput() const;
  // Focused window: compositor window id (Hyprland mapping or exact identity backend), else the
  // wlr activated toplevel matched by title and app id. Exact-identity backends fail explicitly
  // while the id join is pending instead of falling back to the title join.
  std::expected<ext_foreign_toplevel_handle_v1*, std::string> resolveFocusedCaptureTarget() const;
  // A picker or the annotator takes compositor focus, so record the target before either opens.
  void rememberAnnotationCaptureTarget();
  ext_foreign_toplevel_handle_v1* liveAnnotationCaptureTarget() const;
  std::filesystem::path outputDirectory(const OutputOptions& options) const;
  std::filesystem::path
  makeScreenshotPath(const OutputOptions& options, const std::string& labelBase, int suffix = 0) const;
  // clipboardCopy: the PNG put on the clipboard with this capture, forgotten again by Delete.
  void notifySaved(
      const std::filesystem::path& path, int width, int height, std::optional<ClipboardFingerprint> clipboardCopy
  );
  void annotateSavedScreenshot(const std::filesystem::path& path);
  void
  deleteSavedScreenshot(const std::filesystem::path& path, const std::optional<ClipboardFingerprint>& clipboardCopy);
  void notifyError(const std::string& message);
  void rememberRegion(const LogicalRect& region);
  std::optional<LogicalRect> loadRememberedRegion() const;
  void playCaptureSound();

  WaylandConnection& m_wayland;
  CompositorPlatform& m_platform;
  NotificationManager& m_notifications;
  ConfigService& m_configService;
  ClipboardService* m_clipboard = nullptr;
  ScreenshotCapture m_capture;
  ToplevelThumbnailCapture m_toplevelCapture;
  std::unique_ptr<capture::ScreenshotRegionOverlay> m_regionOverlay;
  std::vector<PendingCapture> m_captureQueue;
  std::unique_ptr<AllOutputsBatch> m_allOutputsBatch;
  std::unique_ptr<GlobalRegionBatch> m_globalRegionBatch;
  OutputOptions m_regionOutputOptions{};
  RenderContext* m_regionRenderContext = nullptr;
  bool m_regionFullscreenPick = false;
  std::vector<capture::FrozenScreenshot> m_frozenScreenshots;
  std::unique_ptr<capture::AnnotationOverlay> m_annotationOverlay;
  std::unique_ptr<capture::ColorPickerOverlay> m_colorPickerOverlay;
  ext_foreign_toplevel_handle_v1* m_annotationCaptureTarget = nullptr;
  std::string m_annotationCaptureError;
  std::vector<FreezeRequest> m_pendingFreezeCaptures;
  std::optional<PendingDelivery> m_pendingDelivery;
  FreezeTarget m_freezeTarget = FreezeTarget::Region;
  bool m_freezeCaptureActive = false;
  SoundPlayer* m_soundPlayer = nullptr;
  // A Copy or Save from the annotator is being encoded; further exports are ignored so one edit is not delivered twice.
  bool m_annotationExportInFlight = false;
  std::uint64_t m_annotationSession = 0;
  // Destinations handed to the delivery worker and not yet reported back.
  std::multiset<std::filesystem::path> m_pathsInFlight;

  // Encoding a large screenshot takes from a fraction of a second (PNG) to seconds (lossless WebP), so it runs
  // on one worker in capture order instead of blocking the main loop. Callbacks check m_lifetime.
  std::shared_ptr<int> m_lifetime = std::make_shared<int>(0);
  std::mutex m_deliveryMutex;
  std::condition_variable m_deliveryCv;
  std::deque<std::function<void()>> m_deliveryJobs;
  bool m_deliveryShutdown = false;
  std::thread m_deliveryWorker;
};

struct ScreenshotIpcRequest {
  ScreenshotService::OutputOptions options;
  std::string target; // screenshot-fullscreen target / annotate path; empty when omitted
};

// Applies `noctalia msg <command>` flags on top of `base` (the [shell.screenshot] snapshot).
// The error string is the complete IPC response: an "error: ...\n" line, or the help text.
std::expected<ScreenshotIpcRequest, std::string> parseScreenshotIpcRequest(
    const noctalia::cli::Command& command, std::string_view args, ScreenshotService::OutputOptions base,
    std::optional<std::string_view> callerCwd
);
