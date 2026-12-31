#include "capture/screenshot_service.h"

#include "capture/screenshot_geometry.h"
#include "capture/screenshot_region_overlay.h"
#include "cli/help.h"
#include "cli/parse.h"
#include "cli/schema.h"
#include "cli/schema_msg.h"
#include "compositors/compositor_platform.h"
#include "config/color_spec.h"
#include "config/config_service.h"
#include "config/config_types.h"
#include "config/schema/ranges.h"
#include "core/deferred_call.h"
#include "core/input/key_chord.h"
#include "core/input/key_modifiers.h"
#include "core/input/keybind_matcher.h"
#include "core/log.h"
#include "i18n/i18n.h"
#include "ipc/ipc_arg_parse.h"
#include "ipc/ipc_service.h"
#include "net/url_open.h"
#include "notification/notification.h"
#include "notification/notification_manager.h"
#include "pipewire/sound_player.h"
#include "render/codecs/image_encoder.h"
#include "render/core/image_decoder.h"
#include "render/core/image_resize.h"
#include "render/render_context.h"
#include "shell/bar/bar_reserved_zone.h"
#include "shell/dock/dock_geometry.h"
#include "shell/panel/panel_manager.h"
#include "shell/wayland/clipboard_service.h"
#include "shell/wayland/foreign_toplevels.h"
#include "time/time_format.h"
#include "util/file_utils.h"
#include "util/string_utils.h"
#include "wayland/wayland_connection.h"
#include "wayland/wayland_seat.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <gio/gio.h>
#include <nlohmann/json.hpp>
#include <sstream>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace {

  constexpr Logger kLog("screenshot");
  constexpr const char* kScreenshotPathEnv = "NOCTALIA_SCREENSHOT_PATH";
  constexpr const char* kStateOwner = "screenshot";
  constexpr const char* kLastRegionKey = "last_region";
  constexpr const char* kAnnotateStateOwner = "annotate";
  constexpr const char* kBackdropStateKey = "backdrop";

  std::optional<double> parseDouble(std::string_view text) {
    double value = 0.0;
    const auto* end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    if (result.ec != std::errc{} || result.ptr != end || !std::isfinite(value)) {
      return std::nullopt;
    }
    return value;
  }

  std::uint32_t regionModifierMask(ScreenshotRegionModifier modifier) {
    switch (modifier) {
    case ScreenshotRegionModifier::Super:
      return KeyMod::Super;
    case ScreenshotRegionModifier::Ctrl:
      return KeyMod::Ctrl;
    case ScreenshotRegionModifier::Alt:
      return KeyMod::Alt;
    case ScreenshotRegionModifier::Shift:
      return KeyMod::Shift;
    case ScreenshotRegionModifier::Space:
    case ScreenshotRegionModifier::None:
      return 0;
    }
    return 0;
  }

  std::string_view screenshotExtension(ScreenshotFormat format) {
    switch (format) {
    case ScreenshotFormat::Png:
      return ".png";
    case ScreenshotFormat::Jpeg:
      return ".jpg";
    case ScreenshotFormat::Webp:
      return ".webp";
    case ScreenshotFormat::Jxl:
      return ".jxl";
    }
    return ".png";
  }

  std::vector<std::uint8_t>
  encodeScreenshotFile(const ScreencopyImage& image, ScreenshotFormat format, int quality, std::string* errorOut) {
    switch (format) {
    case ScreenshotFormat::Png:
      return encodePng(image.rgba.data(), image.width, image.height, errorOut);
    case ScreenshotFormat::Jpeg:
      return encodeJpeg(image.rgba.data(), image.width, image.height, quality, errorOut);
    case ScreenshotFormat::Webp:
      return encodeWebp(image.rgba.data(), image.width, image.height, quality, errorOut);
    case ScreenshotFormat::Jxl:
      return encodeJxl(image.rgba.data(), image.width, image.height, quality, errorOut);
    }
    return {};
  }

  std::optional<std::int32_t> parseScreenshotQuality(std::string_view text) {
    std::int32_t value = 0;
    const auto* end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    const auto& range = noctalia::config::schema::kScreenshotQualityRange;
    if (result.ec != std::errc{} || result.ptr != end || value < *range.min || value > *range.max) {
      return std::nullopt;
    }
    return value;
  }

  std::optional<capture::AnnotationColor> parseAnnotationColor(std::string_view text) {
    std::array<float, 4> channels{};
    std::size_t index = 0;
    std::size_t start = 0;
    while (index < channels.size()) {
      const std::size_t comma = text.find(',', start);
      const std::string_view field = text.substr(start, comma == std::string_view::npos ? comma : comma - start);
      const auto parsed = parseDouble(field);
      if (!parsed.has_value()) {
        return std::nullopt;
      }
      channels[index] = std::clamp(static_cast<float>(*parsed), 0.0F, 1.0F);
      ++index;
      if (comma == std::string_view::npos) {
        break;
      }
      start = comma + 1;
    }
    if (index != channels.size()) {
      return std::nullopt;
    }
    return capture::AnnotationColor{
        .r = channels[0],
        .g = channels[1],
        .b = channels[2],
        .a = channels[3],
    };
  }

  std::string encodeRegion(const LogicalRect& region) {
    return std::format("{},{},{},{}", region.x, region.y, region.width, region.height);
  }

  std::optional<LogicalRect> parseRegion(std::string_view text) {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    std::istringstream input{std::string(text)};
    char firstSeparator = 0;
    char secondSeparator = 0;
    char thirdSeparator = 0;
    if (!(input >> x >> firstSeparator >> y >> secondSeparator >> width >> thirdSeparator >> height)
        || firstSeparator != ','
        || secondSeparator != ','
        || thirdSeparator != ',') {
      return std::nullopt;
    }
    if (width < 2 || height < 2) {
      return std::nullopt;
    }
    return LogicalRect{.x = x, .y = y, .width = width, .height = height};
  }

  std::string_view defaultFilenamePattern() { return "screenshot_%Y%m%d_%H%M%S"; }
  std::string primaryKeybindLabel(const std::vector<KeyChord>& configured, KeybindAction action) {
    if (!configured.empty()) {
      return keyChordDisplayLabel(configured.front());
    }
    const auto defaults = defaultKeybindSet(action);
    return defaults.empty() ? std::string{} : keyChordDisplayLabel(defaults.front());
  }

  std::string
  formatFilenameStem(std::string_view pattern, const std::string& labelBase, int suffix, bool appendModeSuffix) {
    const auto now = std::chrono::system_clock::now();
    const auto unixSeconds = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
    const std::string_view resolvedPattern = pattern.empty() ? defaultFilenamePattern() : pattern;
    std::string stem = formatLocalUnixTime(unixSeconds, resolvedPattern);
    if (stem.empty()) {
      stem = "screenshot";
    }

    if (suffix > 0) {
      stem += '-';
      stem += std::to_string(suffix);
    }
    if (appendModeSuffix && labelBase != "screenshot") {
      stem += '-';
      stem += labelBase;
    }
    return stem;
  }

  void applyConfirmAction(ScreenshotService::OutputOptions& options, capture::ConfirmAction action) {
    if (action == capture::ConfirmAction::None) {
      return;
    }
    options.copyToClipboard = action == capture::ConfirmAction::ForceClipboard;
    options.saveToFile = action == capture::ConfirmAction::ForceSave;
    if (options.skipAnnotateOnCopySave) {
      options.annotate = false;
    }
  }

  bool hasAnyOutput(const ScreenshotService::OutputOptions& options) {
    return options.saveToFile || options.copyToClipboard || (options.pipeToCommand && !options.pipeCommand.empty());
  }

  bool needsScreenshotPath(const ScreenshotService::OutputOptions& options) {
    return options.saveToFile || (options.pipeToCommand && !options.pipeCommand.empty());
  }

  // Decoded file pixels stand in for a capture: straight RGBA, no cursor variant.
  [[nodiscard]] std::expected<capture::ScreenshotImage, std::string> loadImageForAnnotation(const std::string& path) {
    auto loaded = loadImageFile(path);
    if (!loaded) {
      return std::unexpected(loaded.error());
    }
    if (loaded->width <= 0 || loaded->height <= 0) {
      return std::unexpected("image has no pixels");
    }
    return capture::ScreenshotImage{
        .image = ScreencopyImage{.width = loaded->width, .height = loaded->height, .rgba = std::move(loaded->rgba)},
        .cursorStatus = capture::CursorToggleStatus::NotCaptured,
    };
  }

  [[nodiscard]] bool resampleRgbaImage(ScreencopyImage& image, int targetWidth, int targetHeight) {
    if (targetWidth <= 0 || targetHeight <= 0 || image.width <= 0 || image.height <= 0) {
      return false;
    }
    if (image.width == targetWidth && image.height == targetHeight) {
      return true;
    }

    std::vector<std::uint8_t> resized =
        resizeToRgba(image.rgba.data(), image.width, image.height, ResizeSourceLayout::Rgba, targetWidth, targetHeight);
    if (resized.empty()) {
      return false;
    }

    image.width = targetWidth;
    image.height = targetHeight;
    image.rgba = std::move(resized);
    return true;
  }

  [[nodiscard]] bool resampleScreenshotImage(capture::ScreenshotImage& image, int width, int height) {
    return resampleRgbaImage(image.image, width, height)
        && (!image.alternative || resampleRgbaImage(*image.alternative, width, height));
  }

  capture::FrozenScreenshot*
  findFrozenScreenshot(std::vector<capture::FrozenScreenshot>& screenshots, wl_output* output) {
    for (auto& entry : screenshots) {
      if (entry.output == output) {
        return &entry;
      }
    }
    return nullptr;
  }

  void attachStdioToDevNull() {
    const int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      ::dup2(devnull, STDOUT_FILENO);
      ::dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) {
        ::close(devnull);
      }
    }
  }

  bool writeAll(int fd, const std::uint8_t* data, std::size_t size) {
    std::size_t offset = 0;
    while (offset < size) {
      const ssize_t written = ::write(fd, data + offset, size - offset);
      if (written < 0) {
        if (errno == EINTR) {
          continue;
        }
        return false;
      }
      if (written == 0) {
        return false;
      }
      offset += static_cast<std::size_t>(written);
    }
    return true;
  }

  void pipePngToCommandAsync(
      std::string command, std::vector<std::uint8_t> png, const std::optional<std::filesystem::path>& screenshotPath
  ) {
    if (command.empty() || png.empty()) {
      return;
    }
    std::string screenshotPathString = screenshotPath.has_value() ? screenshotPath->string() : std::string{};

    std::thread([command = std::move(command), png = std::move(png),
                 screenshotPathString = std::move(screenshotPathString)] {
      // Block SIGPIPE on this thread so a command that stops reading stdin makes
      // write() fail with EPIPE instead of terminating the whole process.
      sigset_t pipeMask;
      sigemptyset(&pipeMask);
      sigaddset(&pipeMask, SIGPIPE);
      pthread_sigmask(SIG_BLOCK, &pipeMask, nullptr);

      int stdinPipe[2] = {-1, -1};
      if (::pipe2(stdinPipe, O_CLOEXEC) != 0) {
        kLog.warn("screenshot pipe: failed to create stdin pipe");
        return;
      }

      const pid_t child = ::fork();
      if (child < 0) {
        kLog.warn("screenshot pipe: fork failed");
        ::close(stdinPipe[0]);
        ::close(stdinPipe[1]);
        return;
      }

      if (child == 0) {
        ::close(stdinPipe[1]);
        if (::dup2(stdinPipe[0], STDIN_FILENO) < 0) {
          ::_exit(126);
        }
        ::close(stdinPipe[0]);
        attachStdioToDevNull();
        if (screenshotPathString.empty()) {
          ::unsetenv(kScreenshotPathEnv);
        } else if (::setenv(kScreenshotPathEnv, screenshotPathString.c_str(), 1) != 0) {
          ::_exit(126);
        }
        // Restore default SIGPIPE handling for the spawned command.
        ::signal(SIGPIPE, SIG_DFL);
        pthread_sigmask(SIG_UNBLOCK, &pipeMask, nullptr);
        const char* argv[] = {"/bin/sh", "-lc", command.c_str(), nullptr};
        ::execv("/bin/sh", const_cast<char* const*>(argv));
        ::_exit(127);
      }

      ::close(stdinPipe[0]);
      const bool wrote = writeAll(stdinPipe[1], png.data(), png.size());
      ::close(stdinPipe[1]);
      if (!wrote) {
        kLog.warn("screenshot pipe: failed to write PNG to command stdin");
      }

      int status = 0;
      while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {
      }
      if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        kLog.warn("screenshot pipe: command exited with status {}", status);
      }
    }).detach();
  }

  std::vector<wl_output*> validOutputs(const WaylandConnection& wayland) {
    std::vector<wl_output*> outputs;
    for (const auto& output : wayland.outputs()) {
      if (output.output != nullptr && output.logicalWidth > 0 && output.logicalHeight > 0) {
        outputs.push_back(output.output);
      }
    }
    return outputs;
  }

  // Outputs whose bottom edge holds an enabled bar or dock while the top edge is free: the picker's
  // mode bar goes to the top there so it does not cover them.
  // The mode bar follows the bar like an attached panel: on the edge of a horizontal bar (top wins only
  // when no bar sits at the bottom), just inside it; with no horizontal bar, on a horizontal dock's edge;
  // else at the bottom.
  std::vector<capture::ModeBarPlacement> modeBarPlacements(const WaylandConnection& wayland, const Config& config) {
    std::vector<capture::ModeBarPlacement> placements;
    for (const auto& output : wayland.outputs()) {
      if (output.output == nullptr) {
        continue;
      }
      float topInset = 0.0F;
      float bottomInset = 0.0F;
      // Space a bar reserves on its edge; layer-shell places a dock on the same edge beyond it.
      float topReserved = 0.0F;
      float bottomReserved = 0.0F;
      bool topBar = false;
      bool bottomBar = false;
      for (const auto& base : config.bars) {
        const BarConfig bar = ConfigService::resolveForOutput(base, output);
        if (!bar.enabled || (bar.position != "top" && bar.position != "bottom")) {
          continue;
        }
        const auto distance = static_cast<float>(reservedBarEdgeDistance(bar, config.shell.shadow));
        const float reserved = bar.reserveSpace ? distance : 0.0F;
        if (bar.position == "top") {
          topBar = true;
          topInset = std::max(topInset, distance);
          topReserved = std::max(topReserved, reserved);
        } else {
          bottomBar = true;
          bottomInset = std::max(bottomInset, distance);
          bottomReserved = std::max(bottomReserved, reserved);
        }
      }
      bool topDock = false;
      const DockConfig dock = ConfigService::resolveForOutput(config.dock, output);
      if (dock.enabled && (dock.position == DockEdge::Top || dock.position == DockEdge::Bottom)) {
        const auto distance =
            static_cast<float>(shell::dock::dockThickness(dock) + std::max<std::int32_t>(0, dock.marginEdge));
        if (dock.position == DockEdge::Top) {
          topDock = true;
          topInset = std::max(topInset, topReserved + distance);
        } else {
          bottomInset = std::max(bottomInset, bottomReserved + distance);
        }
      }
      const bool top = (topBar && !bottomBar) || (!topBar && !bottomBar && topDock);
      placements.push_back({.output = output.output, .top = top, .edgeInset = top ? topInset : bottomInset});
    }
    return placements;
  }

  std::expected<wl_output*, std::string>
  resolveOutputSelector(const WaylandConnection& wayland, std::string_view selector) {
    const std::string token = StringUtils::trim(selector);
    if (token.empty()) {
      return std::unexpected("error: empty monitor selector\n");
    }

    std::vector<wl_output*> matches;
    std::vector<std::string> knownOutputs;
    for (const auto& output : wayland.outputs()) {
      if (output.output == nullptr || output.logicalWidth <= 0 || output.logicalHeight <= 0) {
        continue;
      }
      if (!output.connectorName.empty()) {
        knownOutputs.push_back(output.connectorName);
      }
      if (outputMatchesSelector(token, output)) {
        matches.push_back(output.output);
      }
    }

    std::ranges::sort(knownOutputs);
    knownOutputs.erase(std::ranges::unique(knownOutputs).begin(), knownOutputs.end());
    std::ranges::sort(matches, [](wl_output* a, wl_output* b) {
      return reinterpret_cast<std::uintptr_t>(a) < reinterpret_cast<std::uintptr_t>(b);
    });
    matches.erase(std::ranges::unique(matches).begin(), matches.end());

    if (matches.empty()) {
      std::string error = "error: unknown monitor selector \"" + token + "\"";
      if (!knownOutputs.empty()) {
        error += " (available: " + StringUtils::join(knownOutputs, ", ") + ")";
      }
      error += '\n';
      return std::unexpected(std::move(error));
    }
    if (matches.size() > 1) {
      std::vector<std::string> matchNames;
      matchNames.reserve(matches.size());
      for (wl_output* output : matches) {
        if (const auto* entry = wayland.findOutputByWl(output); entry != nullptr && !entry->connectorName.empty()) {
          matchNames.push_back(entry->connectorName);
        }
      }
      return std::unexpected(
          "error: monitor selector \""
          + token
          + "\" matched multiple outputs: "
          + StringUtils::join(matchNames, ", ")
          + "\n"
      );
    }

    return matches.front();
  }

  struct CapturedOutputFrame {
    capture::ScreenshotImage image;
    const WaylandOutput* output = nullptr;
  };

  struct RegionIntersectTarget {
    wl_output* output = nullptr;
    LogicalRect localRegion{};
  };

  struct GlobalRegionPiece {
    const WaylandOutput* output = nullptr;
    LogicalRect localRegion{};
    capture::ScreenshotImage image;
  };

  void blitOpaqueRgba(ScreencopyImage& canvas, int destX, int destY, const ScreencopyImage& source) {
    if (destX < 0 || destY < 0 || source.width <= 0 || source.height <= 0) {
      return;
    }
    const int copyWidth = std::min(source.width, canvas.width - destX);
    const int copyHeight = std::min(source.height, canvas.height - destY);
    if (copyWidth <= 0 || copyHeight <= 0) {
      return;
    }

    for (int y = 0; y < copyHeight; ++y) {
      const auto* srcRow =
          source.rgba.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(source.width) * 4U;
      auto* dstRow = canvas.rgba.data()
          + (static_cast<std::size_t>(destY + y) * static_cast<std::size_t>(canvas.width)
             + static_cast<std::size_t>(destX))
              * 4U;
      std::memcpy(dstRow, srcRow, static_cast<std::size_t>(copyWidth) * 4U);
    }
  }

  template <typename Piece>
  capture::ScreenshotImage makeScreenshotCanvas(int width, int height, std::vector<Piece>& pieces) {
    capture::ScreenshotImage canvas{
        .image = {.width = width, .height = height},
        .cursorVisible = pieces.front().image.cursorVisible,
        .cursorStatus = capture::CursorToggleStatus::Available,
    };
    for (const auto& piece : pieces) {
      if (!piece.image.canToggleCursor()) {
        canvas.cursorStatus = piece.image.cursorStatus;
        break;
      }
    }
    const std::size_t bytes = static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4U;
    canvas.image.rgba.assign(bytes, 0);
    const bool hasCursor =
        std::ranges::any_of(pieces, [](const auto& piece) { return piece.image.alternative.has_value(); });
    if (canvas.canToggleCursor() && hasCursor) {
      canvas.alternative = ScreencopyImage{.width = width, .height = height};
      canvas.alternative->rgba.assign(bytes, 0);
    } else {
      for (auto& piece : pieces) {
        if (piece.image.alternative && piece.image.cursorVisible != canvas.cursorVisible) {
          std::swap(piece.image.image, *piece.image.alternative);
          piece.image.cursorVisible = canvas.cursorVisible;
        }
        piece.image.alternative.reset();
      }
    }
    return canvas;
  }

  void blitScreenshot(capture::ScreenshotImage& canvas, int x, int y, const capture::ScreenshotImage& source) {
    blitOpaqueRgba(canvas.image, x, y, source.imageForCursor(canvas.cursorVisible));
    if (canvas.alternative) {
      blitOpaqueRgba(*canvas.alternative, x, y, source.imageForCursor(!canvas.cursorVisible));
    }
  }

  std::vector<RegionIntersectTarget> intersectGlobalRegion(const WaylandConnection& wayland, LogicalRect globalRegion) {
    const int globalX0 = globalRegion.x;
    const int globalY0 = globalRegion.y;
    const int globalX1 = globalRegion.x + globalRegion.width;
    const int globalY1 = globalRegion.y + globalRegion.height;

    std::vector<RegionIntersectTarget> targets;
    for (const auto& out : wayland.outputs()) {
      if (out.output == nullptr || out.logicalWidth <= 0 || out.logicalHeight <= 0) {
        continue;
      }
      const int ix0 = std::max(globalX0, out.logicalX);
      const int iy0 = std::max(globalY0, out.logicalY);
      const int ix1 = std::min(globalX1, out.logicalX + out.logicalWidth);
      const int iy1 = std::min(globalY1, out.logicalY + out.logicalHeight);
      if (ix1 <= ix0 || iy1 <= iy0) {
        continue;
      }
      targets.push_back(
          RegionIntersectTarget{
              .output = out.output,
              .localRegion = {
                  .x = ix0 - out.logicalX,
                  .y = iy0 - out.logicalY,
                  .width = ix1 - ix0,
                  .height = iy1 - iy0,
              },
          }
      );
    }
    return targets;
  }

  int scaleLogicalFloor(int logical, double scale) {
    return static_cast<int>(std::floor(static_cast<double>(logical) * scale));
  }

  int scaleLogicalCeil(int logical, double scale) {
    return static_cast<int>(std::ceil(static_cast<double>(logical) * scale));
  }

  std::optional<capture::ScreenshotImage>
  composeGlobalRegion(LogicalRect globalRegion, std::vector<GlobalRegionPiece> pieces) {
    if (globalRegion.width <= 0 || globalRegion.height <= 0 || pieces.empty()) {
      return std::nullopt;
    }

    if (pieces.size() == 1) {
      return std::move(pieces.front().image);
    }

    double canvasScale = 1.0;
    for (const auto& piece : pieces) {
      if (piece.output == nullptr || piece.localRegion.width <= 0 || piece.localRegion.height <= 0) {
        return std::nullopt;
      }
      // Canvas density comes from the outputs' mode/logical extents, so crop rounding on a
      // small piece near a seam cannot inflate the canvas. Odd transforms swap the mode axes.
      const bool rotated = (piece.output->effectiveTransform() & 1) != 0;
      const int modeWidth = rotated ? piece.output->height : piece.output->width;
      const int modeHeight = rotated ? piece.output->width : piece.output->height;
      const double outputScale = piece.output->configuredScale();
      canvasScale = std::max({
          canvasScale,
          capture::devicePixelsPerLogicalUnit(modeWidth, piece.output->logicalWidth, outputScale),
          capture::devicePixelsPerLogicalUnit(modeHeight, piece.output->logicalHeight, outputScale),
      });
    }

    const int canvasWidth = scaleLogicalCeil(globalRegion.width, canvasScale);
    const int canvasHeight = scaleLogicalCeil(globalRegion.height, canvasScale);
    if (canvasWidth <= 0 || canvasHeight <= 0) {
      return std::nullopt;
    }

    auto canvas = makeScreenshotCanvas(canvasWidth, canvasHeight, pieces);

    for (auto& piece : pieces) {
      const int globalPieceX = piece.output->logicalX + piece.localRegion.x;
      const int globalPieceY = piece.output->logicalY + piece.localRegion.y;
      const int offsetX = globalPieceX - globalRegion.x;
      const int offsetY = globalPieceY - globalRegion.y;
      const int destX = scaleLogicalFloor(offsetX, canvasScale);
      const int destY = scaleLogicalFloor(offsetY, canvasScale);
      const int targetWidth = scaleLogicalCeil(offsetX + piece.localRegion.width, canvasScale) - destX;
      const int targetHeight = scaleLogicalCeil(offsetY + piece.localRegion.height, canvasScale) - destY;
      if (!resampleScreenshotImage(piece.image, targetWidth, targetHeight)) {
        return std::nullopt;
      }
      blitScreenshot(canvas, destX, destY, piece.image);
    }

    return canvas;
  }

  std::optional<capture::ScreenshotImage> stitchOutputFrames(std::vector<CapturedOutputFrame> frames) {
    if (frames.empty()) {
      return std::nullopt;
    }

    for (const auto& frame : frames) {
      if (frame.output == nullptr || frame.output->logicalWidth <= 0 || frame.output->logicalHeight <= 0) {
        return std::nullopt;
      }
    }

    if (frames.size() == 1) {
      return std::move(frames.front().image);
    }

    // Stitch in physical pixels: pick a uniform canvas density equal to the highest captured
    // scale so the sharpest monitor keeps its full resolution. Each logical layout coordinate is
    // multiplied by this density; lower-density outputs are upscaled to keep the layout aligned.
    double canvasScale = 1.0;
    for (const auto& frame : frames) {
      const double scaleX =
          static_cast<double>(frame.image.image.width) / static_cast<double>(frame.output->logicalWidth);
      const double scaleY =
          static_cast<double>(frame.image.image.height) / static_cast<double>(frame.output->logicalHeight);
      canvasScale = std::max({canvasScale, scaleX, scaleY});
    }

    int minLogicalX = frames.front().output->logicalX;
    int minLogicalY = frames.front().output->logicalY;
    for (const auto& frame : frames) {
      minLogicalX = std::min(minLogicalX, frame.output->logicalX);
      minLogicalY = std::min(minLogicalY, frame.output->logicalY);
    }

    const auto outputPixelRect = [canvasScale, minLogicalX, minLogicalY](const WaylandOutput& output) {
      const int offsetX = output.logicalX - minLogicalX;
      const int offsetY = output.logicalY - minLogicalY;
      const int x = scaleLogicalFloor(offsetX, canvasScale);
      const int y = scaleLogicalFloor(offsetY, canvasScale);
      return LogicalRect{
          .x = x,
          .y = y,
          .width = scaleLogicalCeil(offsetX + output.logicalWidth, canvasScale) - x,
          .height = scaleLogicalCeil(offsetY + output.logicalHeight, canvasScale) - y,
      };
    };

    int canvasWidth = 0;
    int canvasHeight = 0;
    for (auto& frame : frames) {
      const LogicalRect pixelRect = outputPixelRect(*frame.output);
      canvasWidth = std::max(canvasWidth, pixelRect.x + pixelRect.width);
      canvasHeight = std::max(canvasHeight, pixelRect.y + pixelRect.height);
    }

    if (canvasWidth <= 0 || canvasHeight <= 0) {
      return std::nullopt;
    }

    auto canvas = makeScreenshotCanvas(canvasWidth, canvasHeight, frames);

    for (auto& frame : frames) {
      const LogicalRect pixelRect = outputPixelRect(*frame.output);
      if (!resampleScreenshotImage(frame.image, pixelRect.width, pixelRect.height)) {
        return std::nullopt;
      }
      blitScreenshot(canvas, pixelRect.x, pixelRect.y, frame.image);
    }

    return canvas;
  }

  // A color disc for the color-pick notification, in place of the generic bell. The thin ring is the
  // color shifted toward black (light colors) or white (dark colors), so the disc reads on any card.
  NotificationImageData colorDiscImage(const capture::PickedColor& color) {
    constexpr int kSize = 64;
    constexpr float kCenter = static_cast<float>(kSize) * 0.5F;
    constexpr float kRadius = kCenter - 1.0F;
    constexpr float kRingWidth = 2.0F;
    constexpr float kRingMix = 0.35F;

    const std::array<float, 3> fill{
        static_cast<float>(color.r), static_cast<float>(color.g), static_cast<float>(color.b)
    };
    // readableTextColorForBackground is opaque black or white, so its red channel picks the ring's direction.
    const float ringTarget = readableTextColorForBackground(color.color()).r * 255.0F;

    NotificationImageData image{
        .width = kSize,
        .height = kSize,
        .rowStride = kSize * 4,
        .hasAlpha = true,
        .bitsPerSample = 8,
        .channels = 4,
    };
    image.data.resize(static_cast<std::size_t>(kSize) * kSize * 4U);
    for (int y = 0; y < kSize; ++y) {
      for (int x = 0; x < kSize; ++x) {
        const float dx = static_cast<float>(x) + 0.5F - kCenter;
        const float dy = static_cast<float>(y) + 0.5F - kCenter;
        const float distance = std::sqrt((dx * dx) + (dy * dy));
        const float coverage = std::clamp(kRadius - distance + 0.5F, 0.0F, 1.0F);
        const float ring = std::clamp(distance - (kRadius - kRingWidth) + 0.5F, 0.0F, 1.0F) * kRingMix;
        auto* out = image.data.data() + ((static_cast<std::size_t>(y) * kSize) + static_cast<std::size_t>(x)) * 4U;
        for (std::size_t c = 0; c < fill.size(); ++c) {
          out[c] = static_cast<std::uint8_t>(std::lround(fill[c] + ((ringTarget - fill[c]) * ring)));
        }
        out[3] = static_cast<std::uint8_t>(std::lround(coverage * 255.0F));
      }
    }
    return image;
  }

  std::optional<std::string_view> callerCwdOf(const IpcService& ipc) {
    const auto& cwd = ipc.callerCwd();
    return cwd.has_value() ? std::optional<std::string_view>{*cwd} : std::nullopt;
  }

  struct ScreenshotBoolFlag {
    std::string_view on;
    std::string_view off;
    bool ScreenshotService::OutputOptions::* field;
  };

  constexpr std::array kScreenshotBoolFlags{
      ScreenshotBoolFlag{"--save-to-file", "--no-save-to-file", &ScreenshotService::OutputOptions::saveToFile},
      ScreenshotBoolFlag{
          "--copy-to-clipboard", "--no-copy-to-clipboard", &ScreenshotService::OutputOptions::copyToClipboard
      },
      ScreenshotBoolFlag{"--pipe-to-command", "--no-pipe-to-command", &ScreenshotService::OutputOptions::pipeToCommand},
      ScreenshotBoolFlag{"--freeze-screen", "--no-freeze-screen", &ScreenshotService::OutputOptions::freezeScreen},
      ScreenshotBoolFlag{"--confirm-region", "--no-confirm-region", &ScreenshotService::OutputOptions::confirmRegion},
      ScreenshotBoolFlag{
          "--remember-last-region", "--no-remember-last-region", &ScreenshotService::OutputOptions::rememberLastRegion
      },
      ScreenshotBoolFlag{"--show-cursor", "--no-show-cursor", &ScreenshotService::OutputOptions::showCursor},
      ScreenshotBoolFlag{"--annotate", "--no-annotate", &ScreenshotService::OutputOptions::annotate},
      ScreenshotBoolFlag{
          "--skip-annotate-on-copy-save", "--no-skip-annotate-on-copy-save",
          &ScreenshotService::OutputOptions::skipAnnotateOnCopySave
      },
      ScreenshotBoolFlag{
          "--append-mode-suffix", "--no-append-mode-suffix", &ScreenshotService::OutputOptions::appendModeSuffix
      },
  };

  capture::PickMode pickModeFromConfig(ScreenshotPickMode mode) {
    switch (mode) {
    case ScreenshotPickMode::Screen:
      return capture::PickMode::Screen;
    case ScreenshotPickMode::Window:
      return capture::PickMode::Window;
    case ScreenshotPickMode::Region:
      return capture::PickMode::Region;
    case ScreenshotPickMode::Auto:
    default:
      return capture::PickMode::Auto;
    }
  }

  std::optional<capture::PickMode> pickModeFromName(std::string_view name) {
    for (const auto& option : kScreenshotPickModes) {
      if (option.key == name) {
        return pickModeFromConfig(option.value);
      }
    }
    return std::nullopt;
  }

} // namespace

std::expected<ScreenshotIpcRequest, std::string> parseScreenshotIpcRequest(
    const noctalia::cli::Command& command, std::string_view args, ScreenshotService::OutputOptions base,
    std::optional<std::string_view> callerCwd
) {
  auto tokens = StringUtils::splitShellWords(args);
  if (!tokens) {
    return std::unexpected("error: unterminated quote in arguments\n");
  }
  // ParsedArgs holds views into `tokens`, which therefore outlives it.
  std::vector<char*> pointers;
  pointers.reserve(tokens->size());
  for (std::string& token : *tokens) {
    pointers.push_back(token.data());
  }
  const auto parsed = noctalia::cli::parseArgs(command, pointers);
  if (!parsed) {
    return std::unexpected(parsed.error() + "\n");
  }
  if (parsed->helpRequested) {
    return std::unexpected(noctalia::cli::renderHelp(command, "noctalia msg " + std::string(command.name)));
  }

  for (const ScreenshotBoolFlag& flag : kScreenshotBoolFlags) {
    const bool on = parsed->has(flag.on);
    const bool off = parsed->has(flag.off);
    if (on && off) {
      return std::unexpected(std::format("error: {} and {} cannot be combined\n", flag.on, flag.off));
    }
    if (on || off) {
      base.*flag.field = on;
    }
  }
  if (parsed->has("--pipe-command")) {
    base.pipeCommand = parsed->value("--pipe-command");
  }
  if (parsed->has("--filename-pattern")) {
    base.filenamePattern = parsed->value("--filename-pattern");
  }
  if (parsed->has("--directory")) {
    const std::string_view directory = parsed->value("--directory");
    base.directory = directory.empty() ? std::string() : FileUtils::resolvePath(directory, callerCwd).string();
  }
  if (parsed->has("--format")) {
    const std::string_view format = parsed->value("--format");
    const auto value = enumFromKey(kScreenshotFormats, format);
    if (!value) {
      return std::unexpected(std::format("error: invalid value '{}' for --format\n", format));
    }
    base.format = *value;
  }
  if (parsed->has("--quality")) {
    const std::string_view quality = parsed->value("--quality");
    const auto value = parseScreenshotQuality(quality);
    if (!value) {
      return std::unexpected(std::format("error: invalid value '{}' for --quality (expected 1 to 100)\n", quality));
    }
    base.quality = *value;
  }

  // A single-word target (screenshot-pick's mode) is a plain positional, so options may follow it.
  std::string target = parsed->joinedRemaining;
  if (target.empty() && !parsed->positionals.empty()) {
    target = std::string(parsed->positionals.front());
  }
  return ScreenshotIpcRequest{.options = std::move(base), .target = std::move(target)};
}

struct ScreenshotService::CaptureBatch {
  enum class Kind : std::uint8_t { Freeze, Desktop, Region };

  struct Frame {
    wl_output* output = nullptr;
    std::optional<LogicalRect> region;
    std::unique_ptr<ScreenshotCapture> request;
    std::optional<capture::ScreenshotImage> image;
    std::string error;
  };

  void addOutputs(const std::vector<wl_output*>& outputs) {
    frames.reserve(outputs.size());
    for (auto* output : outputs) {
      frames.push_back({.output = output});
    }
  }

  Kind kind;
  OutputOptions options;
  LogicalRect globalRegion{};
  std::vector<Frame> frames;
  std::size_t remaining = 0;
};

ScreenshotService::ScreenshotService(
    WaylandConnection& wayland, CompositorPlatform& platform, ConfigService& configService,
    NotificationManager& notifications, ClipboardService* clipboard
)
    : m_wayland(wayland), m_platform(platform), m_notifications(notifications), m_configService(configService),
      m_clipboard(clipboard), m_capture(wayland), m_toplevelCapture(wayland) {}

ScreenshotService::~ScreenshotService() {
  {
    std::scoped_lock lock(m_deliveryMutex);
    m_deliveryShutdown = true;
  }
  m_deliveryCv.notify_all();
  // Queued screenshots are still encoded and saved; their main-thread callbacks are dropped via m_lifetime.
  if (m_deliveryWorker.joinable()) {
    m_deliveryWorker.join();
  }
}

void ScreenshotService::runOnDeliveryWorker(std::function<void()> job) {
  {
    std::scoped_lock lock(m_deliveryMutex);
    m_deliveryJobs.push_back(std::move(job));
  }
  if (!m_deliveryWorker.joinable()) {
    m_deliveryWorker = std::thread([this] { deliveryWorkerLoop(); });
  }
  m_deliveryCv.notify_one();
}

void ScreenshotService::deliveryWorkerLoop() {
  for (;;) {
    std::function<void()> job;
    {
      std::unique_lock lock(m_deliveryMutex);
      m_deliveryCv.wait(lock, [this] { return m_deliveryShutdown || !m_deliveryJobs.empty(); });
      if (m_deliveryJobs.empty()) {
        return;
      }
      job = std::move(m_deliveryJobs.front());
      m_deliveryJobs.pop_front();
    }
    job();
  }
}

void ScreenshotService::rememberRegion(const LogicalRect& region) {
  if (region.width < 2 || region.height < 2) {
    return;
  }
  m_configService.setStateString(kStateOwner, kLastRegionKey, encodeRegion(region));
}

std::optional<LogicalRect> ScreenshotService::loadRememberedRegion() const {
  const auto text = m_configService.stateString(kStateOwner, kLastRegionKey);
  if (!text.has_value()) {
    return std::nullopt;
  }
  auto region = parseRegion(*text);
  if (!region.has_value()) {
    return std::nullopt;
  }
  if (intersectGlobalRegion(m_wayland, *region).empty()) {
    return std::nullopt;
  }
  return region;
}

bool ScreenshotService::available() const noexcept {
  return m_capture.available() || m_wayland.extension<UmbrielScreenshots>().enabled();
}

void ScreenshotService::onOutputChange() {
  if (m_regionOverlay != nullptr) {
    m_regionOverlay->onOutputChange();
  }
  if (m_annotationOverlay != nullptr) {
    m_annotationOverlay->onOutputChange();
  }
  if (m_colorPickerOverlay != nullptr) {
    m_colorPickerOverlay->onOutputChange();
  }
}

bool ScreenshotService::onPointerEvent(const PointerEvent& event) {
  if (m_annotationOverlay != nullptr && m_annotationOverlay->isActive()) {
    return m_annotationOverlay->onPointerEvent(event);
  }
  if (m_colorPickerOverlay != nullptr && m_colorPickerOverlay->isActive()) {
    return m_colorPickerOverlay->onPointerEvent(event);
  }
  if (m_regionOverlay == nullptr || !m_regionOverlay->isActive()) {
    return false;
  }
  return m_regionOverlay->onPointerEvent(event);
}

bool ScreenshotService::onKeyboardEvent(const KeyboardEvent& event) {
  // While a capture is up, every press is the capture's: a compositor without a focus grab (niri)
  // leaves the keyboard on an older exclusive panel such as the launcher, and a press that fell
  // through from here would land in that panel's search field or launch its selected app (#4641).
  if (m_annotationOverlay != nullptr && m_annotationOverlay->isActive()) {
    return m_annotationOverlay->onKeyboardEvent(event) || event.pressed;
  }
  if (m_colorPickerOverlay != nullptr && m_colorPickerOverlay->isActive()) {
    if (event.pressed) {
      m_colorPickerOverlay->onKeyboardEvent(event);
    }
    return event.pressed;
  }

  const bool regionActive = m_regionOverlay != nullptr && m_regionOverlay->isActive();
  if (!event.pressed) {
    // The region overlay tracks the release of a held Space modifier.
    return regionActive && m_regionOverlay->onKeyRelease(event);
  }
  if (!m_freezeCaptureActive && !regionActive) {
    return false;
  }
  if (regionActive) {
    m_regionOverlay->onKeyboardEvent(event);
    return true;
  }
  if (KeybindMatcher::matches(KeybindAction::Cancel, event.sym, event.modifiers)) {
    cancelRegionCapture();
  }
  return true;
}

void ScreenshotService::onModifiersChanged() {
  if (m_regionOverlay != nullptr && m_regionOverlay->isActive()) {
    m_regionOverlay->onModifiersChanged();
  }
}

bool ScreenshotService::overlayBusy() const noexcept {
  return (m_regionOverlay != nullptr && m_regionOverlay->isActive())
      || (m_annotationOverlay != nullptr && m_annotationOverlay->isActive())
      || (m_colorPickerOverlay != nullptr && m_colorPickerOverlay->isActive())
      || m_nativeCapture.has_value()
      || m_freezeCaptureActive;
}

bool ScreenshotService::captureBusy() const noexcept { return overlayBusy() || m_capture.busy() || m_captureBatch; }

ScreenshotService::OutputOptions ScreenshotService::outputOptionsFromConfig(const Config& config) {
  const auto& screenshot = config.shell.screenshot;
  OutputOptions options;
  options.saveToFile = screenshot.saveToFile;
  options.copyToClipboard = screenshot.copyToClipboard;
  options.pipeToCommand = screenshot.pipeToCommand;
  options.freezeScreen = screenshot.freezeScreen;
  options.confirmRegion = screenshot.confirmRegion;
  options.rememberLastRegion = screenshot.rememberLastRegion;
  options.showCursor = screenshot.showCursor;
  options.annotate = screenshot.annotate;
  options.skipAnnotateOnCopySave = screenshot.skipAnnotateOnCopySave;
  options.pipeCommand = screenshot.pipeCommand;
  options.directory = screenshot.directory;
  options.filenamePattern = screenshot.filenamePattern;
  options.appendModeSuffix = screenshot.appendModeSuffix;
  options.format = screenshot.format;
  options.quality = screenshot.quality;
  return options;
}

bool ScreenshotService::requestNativeCapture(
    UmbrielScreenshots::Kind kind, const OutputOptions& options, const std::string& connector,
    ext_foreign_toplevel_handle_v1* window
) {
  auto& native = m_wayland.extension<UmbrielScreenshots>();
  LogicalRect initial{};
  if (kind == UmbrielScreenshots::Kind::Region && options.rememberLastRegion) {
    initial = loadRememberedRegion().value_or(LogicalRect{});
  }
  if (!native.enabled()) {
    return false;
  }
  // Fall back only if the compositor has no native interface. Never retry a rejected grab.
  if (!native.request(
          kind, connector, options.confirmRegion, options.freezeScreen, m_configService.config().shell.screenshot,
          initial, window
      )) {
    notifyError("Screenshot failed");
    if (kind == UmbrielScreenshots::Kind::Outputs) {
      finishFreezeCapture();
    }
    return true;
  }
  m_nativeCapture = options;
  return true;
}

void ScreenshotService::finishNativeCapture(
    UmbrielScreenshots::Result result, UmbrielScreenshots::Kind kind, UmbrielScreenshots::Frame frame
) {
  auto options = std::exchange(m_nativeCapture, std::nullopt);
  if (!options) {
    return;
  }
  if (kind == UmbrielScreenshots::Kind::Outputs) {
    if (result == UmbrielScreenshots::Result::Ready) {
      m_frozenScreenshots = std::move(frame.frozen);
    }
    finishFreezeCapture();
    return;
  }
  if (options->rememberLastRegion && frame.region) {
    rememberRegion(*frame.region);
  }
  if (result == UmbrielScreenshots::Result::Cancelled) {
    return;
  }
  if (result == UmbrielScreenshots::Result::Failed) {
    notifyError("Screenshot failed");
    return;
  }
  if (kind == UmbrielScreenshots::Kind::PickColor) {
    deliverPickedColor(
        {static_cast<std::uint8_t>(frame.rgb >> 16), static_cast<std::uint8_t>(frame.rgb >> 8),
         static_cast<std::uint8_t>(frame.rgb)}
    );
    return;
  }
  applyConfirmAction(*options, frame.action);
  if (!options->annotate && !hasAnyOutput(*options)) {
    notifyError("No screenshot output enabled");
    return;
  }
  const char* mode = UmbrielScreenshots::fileLabel(kind);
  playCaptureSound();
  const auto path = needsScreenshotPath(*options) ? std::optional(makeScreenshotPath(*options, mode)) : std::nullopt;
  capture::ScreenshotImage image{.image = std::move(frame.image)};
  if (options->showCursor || options->annotate) {
    image = capture::composeCapturedCursor(std::move(image.image), std::move(frame.cursor), options->annotate);
    if (options->showCursor && image.alternative) {
      std::swap(image.image, *image.alternative);
    }
    image.cursorVisible = options->showCursor;
  }
  deliverCaptureResult(std::move(image), *options, path);
}

void ScreenshotService::registerIpc(IpcService& ipc, const ConfigService& configService) {
  m_wayland.extension<UmbrielScreenshots>().setCompletion(
      [this, alive = std::weak_ptr(m_lifetime)](
          UmbrielScreenshots::Result result, UmbrielScreenshots::Kind kind, UmbrielScreenshots::Frame frame
      ) {
        if (!alive.expired()) {
          finishNativeCapture(result, kind, std::move(frame));
        }
      }
  );
  ipc.bind(noctalia::cli::msg::screenshotRegion, [this, &ipc, &configService](const std::string& args) -> std::string {
    auto request = parseScreenshotIpcRequest(
        noctalia::cli::msg::screenshotRegion, args, outputOptionsFromConfig(configService.config()), callerCwdOf(ipc)
    );
    if (!request) {
      return request.error();
    }
    if (!available()) {
      return "error: screen capture is not available on this compositor\n";
    }
    if (overlayBusy()) {
      return "error: a screenshot overlay is already active\n";
    }
    auto* renderContext = PanelManager::instance().renderContext();
    if (renderContext == nullptr) {
      return "error: render context unavailable\n";
    }
    beginRegionCapture(*renderContext, request->options);
    return "ok\n";
  });

  ipc.bind(noctalia::cli::msg::screenshotPick, [this, &ipc, &configService](const std::string& args) -> std::string {
    auto request = parseScreenshotIpcRequest(
        noctalia::cli::msg::screenshotPick, args, outputOptionsFromConfig(configService.config()), callerCwdOf(ipc)
    );
    if (!request) {
      return request.error();
    }
    if (!available()) {
      return "error: screen capture is not available on this compositor\n";
    }
    if (overlayBusy()) {
      return "error: a screenshot overlay is already active\n";
    }
    auto* renderContext = PanelManager::instance().renderContext();
    if (renderContext == nullptr) {
      return "error: render context unavailable\n";
    }
    capture::PickMode mode = pickModeFromConfig(configService.config().shell.screenshot.pickMode);
    if (!request->target.empty()) {
      const auto parsed = pickModeFromName(request->target);
      if (!parsed.has_value()) {
        return "error: unknown pick mode: " + request->target + "\n";
      }
      mode = *parsed;
    }
    beginRegionCapture(*renderContext, request->options, true, mode);
    return "ok\n";
  });

  ipc.bind(
      noctalia::cli::msg::screenshotFullscreen, [this, &ipc, &configService](const std::string& args) -> std::string {
        auto request = parseScreenshotIpcRequest(
            noctalia::cli::msg::screenshotFullscreen, args, outputOptionsFromConfig(configService.config()),
            callerCwdOf(ipc)
        );
        if (!request) {
          return request.error();
        }
        if (!available()) {
          return "error: screen capture is not available on this compositor\n";
        }
        if (overlayBusy()) {
          return "error: a screenshot overlay is already active\n";
        }
        const std::string& token = request->target;
        const auto& options = request->options;
        if (token == "all" || token == "*") {
          captureAllOutputs(options);
          return "ok\n";
        }
        if (token == "pick") {
          const auto outputs = validOutputs(m_wayland);
          if (outputs.size() <= 1) {
            captureFullscreen(options, outputs.empty() ? nullptr : outputs.front());
            return "ok\n";
          }
          auto* renderContext = PanelManager::instance().renderContext();
          if (renderContext == nullptr) {
            return "error: render context unavailable\n";
          }
          beginFullscreenCapture(*renderContext, options);
          return "ok\n";
        }
        if (!token.empty() && token != "pick") {
          auto output = resolveOutputSelector(m_wayland, token);
          if (!output) {
            return output.error();
          }
          captureFullscreen(options, *output);
          return "ok\n";
        }

        captureFullscreen(options);
        return "ok\n";
      }
  );

  ipc.bind(
      noctalia::cli::msg::screenshotAnnotate, [this, &ipc, &configService](const std::string& args) -> std::string {
        auto request = parseScreenshotIpcRequest(
            noctalia::cli::msg::screenshotAnnotate, args, outputOptionsFromConfig(configService.config()),
            callerCwdOf(ipc)
        );
        if (!request) {
          return request.error();
        }
        if (!available()) {
          return "error: screen capture is not available on this compositor\n";
        }
        if (overlayBusy()) {
          return "error: a screenshot overlay is already active\n";
        }
        auto* renderContext = PanelManager::instance().renderContext();
        if (renderContext == nullptr) {
          return "error: render context unavailable\n";
        }
        beginAnnotation(*renderContext, request->options, true);
        return "ok\n";
      }
  );

  ipc.bind(noctalia::cli::msg::screenshotWindow, [this, &ipc, &configService](const std::string& args) -> std::string {
    auto request = parseScreenshotIpcRequest(
        noctalia::cli::msg::screenshotWindow, args, outputOptionsFromConfig(configService.config()), callerCwdOf(ipc)
    );
    if (!request) {
      return request.error();
    }
    if (!m_toplevelCapture.available() && !m_wayland.extension<UmbrielScreenshots>().enabled()) {
      return "error: window capture is not available on this compositor\n";
    }
    if (overlayBusy()) {
      return "error: a screenshot overlay is already active\n";
    }
    if (m_toplevelCapture.busy()) {
      return "error: a window capture is already in progress\n";
    }
    const auto& options = request->options;
    if (!options.annotate && !hasAnyOutput(options)) {
      return "error: no screenshot output enabled\n";
    }
    if (requestNativeCapture(UmbrielScreenshots::Kind::Window, options)) {
      rememberAnnotationCaptureTarget();
      return "ok\n";
    }
    const auto target = resolveFocusedCaptureTarget();
    if (!target.has_value()) {
      return "error: " + target.error() + "\n";
    }
    rememberAnnotationCaptureTarget();
    captureWindow(*target, options);
    return "ok\n";
  });

  // The live annotator draws over running apps, so it opens without screencopy;
  // only its Freeze action needs capture support. With a path it edits that image instead.
  ipc.bind(noctalia::cli::msg::annotate, [this, &ipc, &configService](const std::string& args) -> std::string {
    auto request = parseScreenshotIpcRequest(
        noctalia::cli::msg::annotate, args, outputOptionsFromConfig(configService.config()), callerCwdOf(ipc)
    );
    if (!request) {
      return request.error();
    }
    if (overlayBusy()) {
      return "error: a screenshot overlay is already active\n";
    }
    auto* renderContext = PanelManager::instance().renderContext();
    if (renderContext == nullptr) {
      return "error: render context unavailable\n";
    }
    const auto& options = request->options;
    const std::string& path = request->target;
    if (path.empty()) {
      beginAnnotation(*renderContext, options, false);
      return "ok\n";
    }
    const std::string resolved = FileUtils::resolvePath(path, callerCwdOf(ipc)).string();
    if (const auto started = beginImageFileAnnotation(*renderContext, resolved, options); !started) {
      return "error: " + started.error() + " (" + resolved + ")\n";
    }
    return "ok\n";
  });

  ipc.bind(noctalia::cli::msg::colorPick, [this](const std::string& args) -> std::string {
    if (!noctalia::ipc::splitWords(args).empty()) {
      return "error: color-pick takes no arguments\n";
    }
    if (!available()) {
      return "error: screen capture is not available on this compositor\n";
    }
    if (overlayBusy()) {
      return "error: a screenshot overlay is already active\n";
    }
    auto* renderContext = PanelManager::instance().renderContext();
    if (renderContext == nullptr) {
      return "error: render context unavailable\n";
    }
    beginColorPick(*renderContext);
    return "ok\n";
  });
}

std::expected<ext_foreign_toplevel_handle_v1*, std::string> ScreenshotService::resolveFocusedCaptureTarget() const {
  auto focusedId = m_platform.focusedCompositorWindowId();
  if (!focusedId.has_value() || focusedId->empty()) {
    focusedId = m_platform.focusedExtToplevelIdentifier();
  }
  if (focusedId.has_value() && !focusedId->empty()) {
    if (auto* handle = m_platform.extHandleForCompositorWindowId(*focusedId); handle != nullptr) {
      return handle;
    }
    if (m_platform.hasExactExtToplevelIdentity()) {
      return std::unexpected("focused window identity is not available yet: " + *focusedId);
    }
  } else if (m_platform.hasExactExtToplevelIdentity()) {
    return std::unexpected("no focused window identity reported by the compositor");
  }

  auto& toplevels = m_wayland.extension<ForeignToplevels>();
  const auto focused = toplevels.activeToplevel();
  if (!focused.has_value() || focused->handle == nullptr) {
    return std::unexpected("no focused window reported by the compositor");
  }
  const std::string appIdLower = StringUtils::toLower(focused->appId);
  const auto appBucketed =
      appIdLower.empty() ? toplevels.extWindowsWithoutAppId() : toplevels.extWindowsForApp(appIdLower, appIdLower);
  const auto siblings = appIdLower.empty() ? toplevels.windowsWithoutAppId(nullptr)
                                           : toplevels.windowsForApp(appIdLower, appIdLower, nullptr);
  std::size_t wlrSameTitleCount = 0;
  for (const auto& sibling : siblings) {
    if (!focused->title.empty() && sibling.title != focused->title) {
      continue;
    }
    ++wlrSameTitleCount;
  }
  const auto match = uniqueExtHandleForTitle(appBucketed, focused->title);
  if (match.matchCount == 0) {
    return std::unexpected("no window matches the focused window: " + focused->title);
  }
  if (match.handle == nullptr || wlrSameTitleCount != match.matchCount) {
    return std::unexpected("multiple windows match the focused window: " + focused->title);
  }
  return match.handle;
}

void ScreenshotService::rememberAnnotationCaptureTarget() {
  m_annotationCaptureTarget = nullptr;
  m_annotationCaptureError.clear();
  if (const auto target = resolveFocusedCaptureTarget(); target.has_value()) {
    m_annotationCaptureTarget = *target;
  } else {
    m_annotationCaptureError = target.error();
  }
}

ext_foreign_toplevel_handle_v1* ScreenshotService::liveAnnotationCaptureTarget() const {
  if (m_annotationCaptureTarget == nullptr) {
    return nullptr;
  }
  bool live = false;
  m_platform.foreignToplevels().visitExtToplevelHandles([&](ext_foreign_toplevel_handle_v1* candidate) {
    live = live || candidate == m_annotationCaptureTarget;
  });
  return live ? m_annotationCaptureTarget : nullptr;
}

void ScreenshotService::captureWindow(ext_foreign_toplevel_handle_v1* handle, const OutputOptions& options) {
  const std::optional<std::filesystem::path> destPath =
      needsScreenshotPath(options) ? std::optional(makeScreenshotPath(options, "window")) : std::nullopt;
  m_toplevelCapture.capture(
      handle, 0, 0, [this, options, destPath](std::optional<ScreencopyImage> image, std::string error) {
        if (error.empty() && image.has_value()) {
          playCaptureSound();
          deliverCaptureResult(
              capture::ScreenshotImage{
                  .image = std::move(*image),
                  .cursorVisible = false,
                  .cursorStatus = capture::CursorToggleStatus::NotCaptured,
              },
              options, destPath
          );
          return;
        }
        kLog.warn("window screenshot failed: {}", error);
        notifyError(error.empty() ? "Screenshot failed" : error);
      }
  );
}

wl_output* ScreenshotService::preferredCaptureOutput() const {
  if (wl_output* output = m_platform.preferredInteractiveOutput(); output != nullptr) {
    return output;
  }
  const auto outputs = validOutputs(m_wayland);
  return outputs.empty() ? nullptr : outputs.front();
}

void ScreenshotService::captureFullscreen(const OutputOptions& options, wl_output* output) {
  // Repeated shortcuts must not cancel or queue behind the current capture.
  if (captureBusy()) {
    return;
  }
  if (!available()) {
    notifyError("Screen capture is not available on this compositor");
    return;
  }
  if (!options.annotate && !hasAnyOutput(options)) {
    notifyError("No screenshot output enabled");
    return;
  }
  if (output == nullptr) {
    output = preferredCaptureOutput();
  }
  if (output == nullptr) {
    notifyError("No outputs available");
    return;
  }
  rememberAnnotationCaptureTarget();
  const auto* out = m_wayland.findOutputByWl(output);
  if (m_wayland.extension<UmbrielScreenshots>().enabled() && (!out || out->connectorName.empty())) {
    notifyError("No outputs available");
    return;
  }
  if (out && requestNativeCapture(UmbrielScreenshots::Kind::Output, options, out->connectorName)) {
    return;
  }
  playCaptureSound();
  captureOutput(output, std::nullopt, "screenshot", options);
}

void ScreenshotService::captureFullscreenInteractive(RenderContext& renderContext, const OutputOptions& options) {
  if (!available()) {
    notifyError("Screen capture is not available on this compositor");
    return;
  }
  if (!options.annotate && !hasAnyOutput(options)) {
    notifyError("No screenshot output enabled");
    return;
  }
  if (validOutputs(m_wayland).size() <= 1) {
    captureFullscreen(options);
    return;
  }
  beginFullscreenCapture(renderContext, options);
}

void ScreenshotService::beginRegionCapture(
    RenderContext& renderContext, const OutputOptions& options, bool rememberTarget,
    std::optional<capture::PickMode> pickMode
) {
  // Repeated shortcuts must not cancel or queue behind the current capture.
  if (captureBusy()) {
    return;
  }
  if (!available()) {
    notifyError("Screen capture is not available on this compositor");
    return;
  }
  if (!options.annotate && !hasAnyOutput(options)) {
    notifyError("No screenshot output enabled");
    return;
  }

  m_regionOutputOptions = options;
  m_regionRenderContext = &renderContext;
  m_regionFullscreenPick = false;
  m_regionPickMode = pickMode;
  m_pickWindowPicking = false;
  m_pickWindowUnavailableReason.clear();
  m_pickWindows.clear();
  m_pickWindowGeometries.clear();
  // The mode bar shows on the output the picker was opened on.
  m_pickModeBarOutput = pickMode.has_value() ? m_platform.preferredInteractiveOutput() : nullptr;
  if (pickMode.has_value() && !m_toplevelCapture.available()) {
    m_pickWindowUnavailableReason = i18n::tr("bar.screenshot.mode-window-no-capture");
  } else if (pickMode.has_value() && !m_platform.providesWindowGeometry()) {
    m_pickWindowUnavailableReason = i18n::tr("bar.screenshot.mode-window-no-positions");
  } else if (pickMode.has_value()) {
    m_pickWindowPicking = true;
    m_pickWindowGeometries = m_platform.visibleWindowGeometries();
    for (const auto& window : m_pickWindowGeometries) {
      m_pickWindows.push_back(
          capture::PickWindow{
              .id = window.windowId,
              .rect = LogicalRect{.x = window.x, .y = window.y, .width = window.width, .height = window.height},
          }
      );
    }
  }
  if (rememberTarget) {
    rememberAnnotationCaptureTarget();
  }

  // The native selector only takes regions; the picker also needs windows, monitors and its mode bar.
  if (!pickMode.has_value() && requestNativeCapture(UmbrielScreenshots::Kind::Region, options)) {
    return;
  }
  if (options.freezeScreen) {
    scheduleFreezeCapture();
    return;
  }

  startRegionOverlay(renderContext);
}

void ScreenshotService::beginFullscreenCapture(RenderContext& renderContext, const OutputOptions& options) {
  // Repeated shortcuts must not cancel or queue behind the current capture.
  if (captureBusy()) {
    return;
  }
  if (!available()) {
    notifyError("Screen capture is not available on this compositor");
    return;
  }
  if (!options.annotate && !hasAnyOutput(options)) {
    notifyError("No screenshot output enabled");
    return;
  }

  m_regionOutputOptions = options;
  m_regionRenderContext = &renderContext;
  m_regionFullscreenPick = true;
  m_regionPickMode.reset();
  rememberAnnotationCaptureTarget();
  if (requestNativeCapture(UmbrielScreenshots::Kind::PickOutput, options)) {
    return;
  }

  if (options.freezeScreen) {
    scheduleFreezeCapture();
    return;
  }

  startFullscreenOverlay(renderContext);
}

void ScreenshotService::ensureRegionOverlay() {
  if (m_regionRenderContext == nullptr) {
    return;
  }
  if (m_regionOverlay == nullptr) {
    m_regionOverlay = std::make_unique<capture::ScreenshotRegionOverlay>();
  }
  m_regionOverlay->initialize(m_wayland, m_regionRenderContext);
  const auto& keybinds = m_configService.config().keybinds;
  m_regionOverlay->setConfirmKeybindLabels(
      primaryKeybindLabel(keybinds.copy, KeybindAction::Copy), primaryKeybindLabel(keybinds.save, KeybindAction::Save),
      primaryKeybindLabel(keybinds.cancel, KeybindAction::Cancel)
  );
  const auto& screenshotCfg = m_configService.config().shell.screenshot;
  m_regionOverlay->setRegionModifier(
      regionModifierMask(screenshotCfg.regionModifier), screenshotCfg.regionModifier == ScreenshotRegionModifier::Space
  );
  m_regionOverlay->setSelectionBorderWidth(screenshotCfg.regionBorderWidth);
  m_regionOverlay->setDimOpacity(screenshotCfg.regionDimOpacity);
  m_regionOverlay->setShowRegionHint(screenshotCfg.showRegionHint);
  m_regionOverlay->setShowRegionDimensions(screenshotCfg.showRegionDimensions);
  m_regionOverlay->setFailureCallback([this](const std::string& message) {
    m_frozenScreenshots.clear();
    m_regionFullscreenPick = false;
    notifyError(message);
  });
  m_regionOverlay->setWindowPickCallback([this](const std::string& windowId) {
    m_frozenScreenshots.clear();
    if (m_regionOverlay != nullptr) {
      m_regionOverlay->setFrozenScreenshots({});
    }
    m_regionPickMode.reset();
    const auto picked = std::ranges::find(m_pickWindowGeometries, windowId, &WindowGeometry::windowId);
    auto* handle = picked != m_pickWindowGeometries.end() ? m_platform.extHandleForWindowGeometry(*picked) : nullptr;
    if (handle == nullptr) {
      notifyError("Window is no longer available");
      return;
    }
    if (m_toplevelCapture.busy()) {
      notifyError("A window capture is already in progress");
      return;
    }
    captureWindow(handle, m_regionOutputOptions);
  });

  m_regionOverlay->setCompleteCallback(
      [this](std::optional<LogicalRect> region, wl_output* output, capture::ConfirmAction action) {
        if (!region.has_value()) {
          if (m_regionOverlay != nullptr) {
            if (auto abandoned = m_regionOverlay->takeAbandonedRegion();
                abandoned.has_value() && m_regionOutputOptions.rememberLastRegion) {
              rememberRegion(*abandoned);
            }
            m_regionOverlay->setFrozenScreenshots({});
          }
          m_frozenScreenshots.clear();
          m_regionFullscreenPick = false;
          return;
        }

        if (m_regionFullscreenPick || output != nullptr) {
          if (output == nullptr) {
            m_frozenScreenshots.clear();
            if (m_regionOverlay != nullptr) {
              m_regionOverlay->setFrozenScreenshots({});
            }
            m_regionFullscreenPick = false;
            return;
          }
          if (m_regionOutputOptions.freezeScreen && m_regionOverlay != nullptr) {
            m_frozenScreenshots = m_regionOverlay->takeFrozenScreenshots();
          }
          playCaptureSound();
          completeFullscreenSelection(output, m_regionOutputOptions);
          m_regionFullscreenPick = false;
          return;
        }

        if (m_regionOutputOptions.rememberLastRegion) {
          rememberRegion(*region);
        }

        OutputOptions options = m_regionOutputOptions;
        applyConfirmAction(options, action);

        if (options.freezeScreen && m_regionOverlay != nullptr) {
          m_frozenScreenshots = m_regionOverlay->takeFrozenScreenshots();
        }
        playCaptureSound();
        if (options.freezeScreen && !m_frozenScreenshots.empty()) {
          deliverFrozenGlobalRegion(*region, options);
          return;
        }
        captureGlobalRegion(*region, options);
      }
  );
}

void ScreenshotService::startRegionOverlay(RenderContext& renderContext) {
  m_regionRenderContext = &renderContext;
  m_regionFullscreenPick = false;
  ensureRegionOverlay();
  m_regionOverlay->setFrozenScreenshots({});
  const bool picker = m_regionPickMode.has_value();
  const std::optional<LogicalRect> initial =
      (!picker && m_regionOutputOptions.rememberLastRegion) ? loadRememberedRegion() : std::nullopt;
  m_regionOverlay->setWindowPickUnavailableReason(m_pickWindowUnavailableReason);
  m_regionOverlay->setPickMode(m_regionPickMode, m_pickWindowPicking, m_pickWindows);
  m_regionOverlay->setModeBarPlacements(modeBarPlacements(m_wayland, m_configService.config()));
  m_regionOverlay->setModeBarOutput(m_pickModeBarOutput);
  m_regionOverlay->begin(false, false, !picker && m_regionOutputOptions.confirmRegion, initial);
}

void ScreenshotService::startFullscreenOverlay(RenderContext& renderContext) {
  m_regionRenderContext = &renderContext;
  m_regionFullscreenPick = true;
  ensureRegionOverlay();
  m_regionOverlay->setFrozenScreenshots({});
  m_regionOverlay->setPickMode(std::nullopt, false, {});
  m_regionOverlay->begin(false, true, false);
}

void ScreenshotService::scheduleFreezeCapture() {
  // Marking the freeze active up front makes overlayBusy() reject repeats until it starts.
  m_freezeCaptureActive = true;
  DeferredCall::callLater([this, alive = std::weak_ptr(m_lifetime)] {
    if (!alive.expired() && m_freezeCaptureActive && !m_captureBatch) {
      beginFreezeCapture();
    }
  });
}

void ScreenshotService::beginFreezeCapture() {
  if (m_regionRenderContext == nullptr) {
    m_freezeCaptureActive = false;
    notifyError("Render context unavailable");
    return;
  }

  m_frozenScreenshots.clear();
  if (m_freezeTarget == FreezeTarget::Annotation
      && requestNativeCapture(UmbrielScreenshots::Kind::Outputs, m_regionOutputOptions)) {
    m_freezeCaptureActive = false;
    return;
  }
  CaptureBatch batch{.kind = CaptureBatch::Kind::Freeze, .options = m_regionOutputOptions};
  batch.addOutputs(validOutputs(m_wayland));
  if (batch.frames.empty()) {
    m_freezeCaptureActive = false;
    notifyError("No outputs available");
    return;
  }

  m_freezeCaptureActive = true;
  startCaptureBatch(std::move(batch));
}

void ScreenshotService::startCaptureBatch(CaptureBatch batch) {
  m_captureBatch = std::make_shared<CaptureBatch>(std::move(batch));
  auto& active = *m_captureBatch;
  active.remaining = active.frames.size();
  const bool retainCursor = active.options.annotate
      || (active.kind == CaptureBatch::Kind::Freeze && m_freezeTarget == FreezeTarget::Annotation);

  // Submit every output before waiting for a frame. Keep the original layout order even if replies race.
  for (auto& frame : active.frames) {
    frame.request = std::make_unique<ScreenshotCapture>(m_wayland);
    frame.request->capture(
        frame.output, frame.region, active.options.showCursor, retainCursor,
        [this, &active, &frame](std::optional<capture::ScreenshotImage> image, const std::string& error) {
          frame.image = std::move(image);
          frame.error = error;
          if (--active.remaining == 0) {
            // Leave the last Wayland callback before destroying its capture. Cancellation drops the batch.
            DeferredCall::callLater([this, pending = std::weak_ptr(m_captureBatch)] {
              if (!pending.expired()) {
                finishCaptureBatch();
              }
            });
          }
        }
    );
  }
}

void ScreenshotService::finishCaptureBatch() {
  auto batch = std::move(m_captureBatch);
  if (batch->kind == CaptureBatch::Kind::Freeze) {
    for (auto& frame : batch->frames) {
      if (!frame.image || !frame.error.empty()) {
        kLog.warn("failed to freeze output: {}", frame.error.empty() ? "empty frame" : frame.error);
      } else if (m_wayland.findOutputByWl(frame.output) != nullptr) {
        m_frozenScreenshots.push_back({.output = frame.output, .image = std::move(*frame.image)});
      }
    }
    finishFreezeCapture();
    return;
  }

  const bool region = batch->kind == CaptureBatch::Kind::Region;
  std::vector<GlobalRegionPiece> pieces;
  std::vector<CapturedOutputFrame> frames;
  for (auto& frame : batch->frames) {
    if (!frame.image || !frame.error.empty()) {
      kLog.warn("screenshot failed: {}", frame.error.empty() ? "empty frame" : frame.error);
      notifyError(frame.error.empty() ? "Screenshot failed" : frame.error);
      return;
    }
    const auto* out = m_wayland.findOutputByWl(frame.output);
    if (out == nullptr) {
      notifyError("Failed to combine screenshots");
      return;
    }
    if (region) {
      pieces.push_back({.output = out, .localRegion = *frame.region, .image = std::move(*frame.image)});
    } else {
      frames.push_back({.image = std::move(*frame.image), .output = out});
    }
  }

  auto image =
      region ? composeGlobalRegion(batch->globalRegion, std::move(pieces)) : stitchOutputFrames(std::move(frames));
  if (!image) {
    notifyError("Failed to combine screenshots");
    return;
  }
  const auto& options = batch->options;
  const auto destPath = needsScreenshotPath(options)
      ? std::optional(makeScreenshotPath(options, region ? "region" : "desktop"))
      : std::nullopt;
  deliverCaptureResult(std::move(*image), options, destPath);
}

void ScreenshotService::finishFreezeCapture() {
  m_freezeCaptureActive = false;
  const FreezeTarget target = std::exchange(m_freezeTarget, FreezeTarget::Region);

  if (m_regionRenderContext == nullptr) {
    notifyError("Render context unavailable");
    m_frozenScreenshots.clear();
    return;
  }

  if (target == FreezeTarget::Annotation) {
    if (m_frozenScreenshots.empty()) {
      notifyError("Failed to freeze the screen");
      if (m_annotationOverlay != nullptr && m_annotationOverlay->isActive()) {
        m_annotationOverlay->resumeAfterCapture();
      }
      return;
    }
    ensureAnnotationOverlay();
    m_annotationOverlay->setFrozenScreenshots(std::move(m_frozenScreenshots));
    m_frozenScreenshots.clear();
    if (m_annotationOverlay->isActive()) {
      m_annotationOverlay->resumeAfterCapture();
    } else {
      m_annotationOverlay->begin();
    }
    return;
  }

  if (target == FreezeTarget::ColorPicker) {
    if (m_frozenScreenshots.empty()) {
      notifyError("Failed to freeze screen");
      return;
    }
    ensureColorPickerOverlay();
    m_colorPickerOverlay->begin(std::move(m_frozenScreenshots), preferredCaptureOutput());
    m_frozenScreenshots.clear();
    return;
  }

  if (m_frozenScreenshots.empty()) {
    notifyError("Failed to freeze screen");
    return;
  }

  ensureRegionOverlay();
  m_regionOverlay->setFrozenScreenshots(std::move(m_frozenScreenshots));
  const bool plainRegion = !m_regionFullscreenPick && !m_regionPickMode.has_value();
  const std::optional<LogicalRect> initial =
      (plainRegion && m_regionOutputOptions.rememberLastRegion) ? loadRememberedRegion() : std::nullopt;
  m_regionOverlay->setWindowPickUnavailableReason(m_pickWindowUnavailableReason);
  m_regionOverlay->setPickMode(m_regionPickMode, m_pickWindowPicking, m_pickWindows);
  m_regionOverlay->setModeBarPlacements(modeBarPlacements(m_wayland, m_configService.config()));
  m_regionOverlay->setModeBarOutput(m_pickModeBarOutput);
  m_regionOverlay->begin(true, m_regionFullscreenPick, plainRegion && m_regionOutputOptions.confirmRegion, initial);
}

void ScreenshotService::abortFreezeCapture(const std::string& message) {
  m_captureBatch.reset();
  m_freezeCaptureActive = false;
  m_freezeTarget = FreezeTarget::Region;
  m_frozenScreenshots.clear();
  if (!message.empty()) {
    notifyError(message);
  }
}

void ScreenshotService::cancelRegionCapture() {
  if (m_freezeCaptureActive) {
    abortFreezeCapture({});
    return;
  }
  if (m_regionOverlay != nullptr && m_regionOverlay->isActive()) {
    m_regionOverlay->cancelSelection();
  }
}

capture::AnnotationToolState ScreenshotService::loadAnnotationToolState() const {
  capture::AnnotationToolState state = capture::defaultAnnotationToolState();
  if (const auto tool = m_configService.stateString(kAnnotateStateOwner, "tool"); tool.has_value()) {
    if (const auto parsed = capture::annotationToolFromName(*tool); parsed.has_value()) {
      state.tool = *parsed;
    }
  }
  if (const auto fill = m_configService.stateString(kAnnotateStateOwner, "fill"); fill.has_value()) {
    if (const auto parsed = capture::annotationFillModeFromName(*fill); parsed.has_value()) {
      state.fill = *parsed;
    }
  }
  if (const auto encoded = m_configService.stateString(kAnnotateStateOwner, "toolbar_positions"); encoded.has_value()) {
    const nlohmann::json positions = nlohmann::json::parse(*encoded, nullptr, false);
    bool invalid = !positions.is_object();
    if (positions.is_object()) {
      for (const auto& [outputName, position] : positions.items()) {
        if (outputName.empty() || !position.is_object()) {
          invalid = true;
          continue;
        }
        const auto x = position.find("x");
        const auto y = position.find("y");
        if (x == position.end() || y == position.end() || !x->is_number() || !y->is_number()) {
          invalid = true;
          continue;
        }
        const double parsedX = x->get<double>();
        const double parsedY = y->get<double>();
        if (!std::isfinite(parsedX) || !std::isfinite(parsedY)) {
          invalid = true;
          continue;
        }
        state.toolbarPositions.insert_or_assign(outputName, capture::AnnotationPoint{.x = parsedX, .y = parsedY});
      }
    }
    if (invalid) {
      kLog.warn("invalid annotation toolbar position state");
    }
  }
  for (std::size_t i = 0; i < capture::kAnnotationToolCount; ++i) {
    const std::string name(capture::annotationToolName(static_cast<capture::AnnotationTool>(i)));
    if (const auto width = m_configService.stateString(kAnnotateStateOwner, std::format("width_{}", name));
        width.has_value()) {
      if (const auto parsed = parseDouble(*width); parsed.has_value()) {
        state.width[i] = *parsed;
      }
    }
    if (const auto color = m_configService.stateString(kAnnotateStateOwner, std::format("color_{}", name));
        color.has_value()) {
      if (const auto parsed = parseAnnotationColor(*color); parsed.has_value()) {
        state.color[i] = *parsed;
      }
    }
  }
  return state;
}

void ScreenshotService::persistAnnotationToolState(std::string_view key, std::string_view value) {
  m_configService.setStateString(kAnnotateStateOwner, key, value);
}

void ScreenshotService::ensureAnnotationOverlay() {
  if (m_regionRenderContext == nullptr) {
    m_regionRenderContext = PanelManager::instance().renderContext();
  }
  if (m_regionRenderContext == nullptr) {
    return;
  }
  if (m_annotationOverlay == nullptr) {
    m_annotationOverlay = std::make_unique<capture::AnnotationOverlay>();
  }
  m_annotationOverlay->initialize(m_wayland, m_regionRenderContext);
  m_annotationOverlay->setStateSetter([this](std::string_view key, std::string_view value) {
    persistAnnotationToolState(key, value);
  });
  m_annotationOverlay->setFailureCallback([this](const std::string& message) {
    m_pendingDelivery.reset();
    notifyError(message);
  });
  m_annotationOverlay->setClosedCallback([this] {
    m_pendingDelivery.reset();
    endAnnotationSession();
  });
  m_annotationOverlay->setBackdropChangedCallback([this](const capture::ScreenshotBackdropSettings& backdrop) {
    persistScreenshotBackdrop(backdrop);
  });
  m_annotationOverlay->setFeedbackCallback([this](const std::string& message) { notifyError(message); });
  m_annotationOverlay->setFreezeCallback([this] {
    if (m_annotationOverlay == nullptr || !m_annotationOverlay->isActive()) {
      return;
    }
    if (!available()) {
      notifyError("Screen capture is not available on this compositor");
      return;
    }
    // Hide the ink before requesting the frozen frames.
    m_annotationOverlay->hideForCapture();
    m_freezeTarget = FreezeTarget::Annotation;
    beginFreezeCapture();
  });
  m_annotationOverlay->setCaptureRegionCallback([this] {
    if (m_annotationOverlay == nullptr || !m_annotationOverlay->isActive()) {
      return;
    }
    if (!available()) {
      notifyError("Screen capture is not available on this compositor");
      return;
    }
    OutputOptions options = m_pendingDelivery.has_value() ? m_pendingDelivery->options : m_regionOutputOptions;
    options.annotate = true;
    if (m_annotationOverlay->mode() != capture::AnnotationMode::Live) {
      options.showCursor = m_annotationOverlay->cursorVisible();
    }
    m_annotationOverlay->cancel();
    // The editor held focus, so keep the target recorded before it opened.
    beginRegionCapture(*m_regionRenderContext, options, false);
  });
  m_annotationOverlay->setCaptureWindowCallback([this] {
    if (m_annotationOverlay == nullptr || !m_annotationOverlay->isActive()) {
      return;
    }
    if (!m_toplevelCapture.available() && !m_wayland.extension<UmbrielScreenshots>().enabled()) {
      notifyError("Window capture is not available on this compositor");
      return;
    }
    if (m_toplevelCapture.busy()) {
      notifyError("A window capture is already in progress");
      return;
    }
    OutputOptions options = m_pendingDelivery.has_value() ? m_pendingDelivery->options : m_regionOutputOptions;
    options.annotate = true;
    ext_foreign_toplevel_handle_v1* target = liveAnnotationCaptureTarget();
    if (target == nullptr) {
      notifyError(
          m_annotationCaptureError.empty() ? "The window that was focused when the editor opened is no longer available"
                                           : m_annotationCaptureError
      );
      return;
    }
    m_annotationOverlay->cancel();
    if (!requestNativeCapture(UmbrielScreenshots::Kind::Window, options, {}, target)) {
      captureWindow(target, options);
    }
  });
  // Done applies the policy captured before the editor opened; Copy and Save apply it too, adding their own
  // output. Without one (frozen annotator) Copy and Save deliver only their own output.
  m_annotationOverlay->setExportCallback([this](ScreencopyImage image, capture::AnnotationExport action) {
    if (m_annotationExportInFlight) {
      return false;
    }
    OutputOptions options;
    std::optional<std::filesystem::path> destPath;
    if (m_pendingDelivery.has_value()) {
      options = m_pendingDelivery->options;
      destPath = m_pendingDelivery->destPath;
    } else if (action == capture::AnnotationExport::Done) {
      return true;
    } else {
      options = m_regionOutputOptions;
      options.saveToFile = false;
      options.copyToClipboard = false;
      options.pipeToCommand = false;
    }
    options.annotate = false;
    options.copyToClipboard = options.copyToClipboard || action == capture::AnnotationExport::Copy;
    options.saveToFile = options.saveToFile || action == capture::AnnotationExport::Save;
    if (options.saveToFile && !destPath.has_value()) {
      destPath = makeScreenshotPath(options, "annotated");
    }
    applyEditorBackdrop(options);
    if (action == capture::AnnotationExport::Done) {
      // The editor closes itself on Done; drop the policy now so a repeated Enter cannot deliver twice.
      m_pendingDelivery.reset();
      finishDelivery(std::move(image), options, destPath);
      return true;
    }
    // Failures keep the editor open so the edit is not lost; until the result is in, further exports are ignored.
    m_annotationExportInFlight = true;
    finishDelivery(
        std::move(image), options, destPath,
        [this, session = m_annotationSession, revision = m_annotationOverlay->contentRevision()](bool delivered) {
          // The editor this export came from may be gone; a newer one must stay untouched.
          if (session != m_annotationSession) {
            return;
          }
          m_annotationExportInFlight = false;
          // Edits made while the export ran keep the editor, and its delivery policy, alive.
          if (delivered && m_annotationOverlay != nullptr && m_annotationOverlay->contentRevision() == revision) {
            m_pendingDelivery.reset();
            m_annotationOverlay->cancel();
          }
        }
    );
    return true;
  });
}

void ScreenshotService::endAnnotationSession() {
  ++m_annotationSession;
  m_annotationExportInFlight = false;
}

void ScreenshotService::beginAnnotation(RenderContext& renderContext, const OutputOptions& options, bool freezeFirst) {
  if (captureBusy()) {
    return;
  }
  m_regionRenderContext = &renderContext;
  m_regionOutputOptions = options;
  m_regionFullscreenPick = false;
  m_pendingDelivery.reset();
  endAnnotationSession();

  ensureAnnotationOverlay();
  if (m_annotationOverlay == nullptr) {
    notifyError("Render context unavailable");
    return;
  }
  rememberAnnotationCaptureTarget();
  m_annotationOverlay->setToolState(loadAnnotationToolState());
  m_annotationOverlay->setCursorVisible(options.showCursor);

  if (freezeFirst) {
    m_freezeTarget = FreezeTarget::Annotation;
    scheduleFreezeCapture();
    return;
  }

  m_annotationOverlay->setFrozenScreenshots({});
  m_annotationOverlay->begin();
}

void ScreenshotService::beginColorPick(RenderContext& renderContext) {
  if (!available()) {
    notifyError("Screen capture is not available on this compositor");
    return;
  }
  if (captureBusy()) {
    return;
  }
  if (requestNativeCapture(UmbrielScreenshots::Kind::PickColor, {})) {
    return;
  }
  m_regionRenderContext = &renderContext;
  // Defaults: no cursor in the frozen frames, no annotation cursor retention.
  m_regionOutputOptions = OutputOptions{};
  m_regionFullscreenPick = false;
  m_freezeTarget = FreezeTarget::ColorPicker;
  scheduleFreezeCapture();
}

void ScreenshotService::ensureColorPickerOverlay() {
  if (m_colorPickerOverlay == nullptr) {
    m_colorPickerOverlay = std::make_unique<capture::ColorPickerOverlay>();
  }
  m_colorPickerOverlay->initialize(m_wayland, m_regionRenderContext);
  const auto& keybinds = m_configService.config().keybinds;
  m_colorPickerOverlay->setKeybindLabels({
      .pick = primaryKeybindLabel(keybinds.validate, KeybindAction::Validate),
      .move = std::format(
          "{} {} {} {}", primaryKeybindLabel(keybinds.left, KeybindAction::Left),
          primaryKeybindLabel(keybinds.up, KeybindAction::Up), primaryKeybindLabel(keybinds.down, KeybindAction::Down),
          primaryKeybindLabel(keybinds.right, KeybindAction::Right)
      ),
      .cancel = primaryKeybindLabel(keybinds.cancel, KeybindAction::Cancel),
  });
  m_colorPickerOverlay->setFailureCallback([this](const std::string& message) { notifyError(message); });
  m_colorPickerOverlay->setPickCallback([this](std::optional<capture::PickedColor> color) {
    if (color.has_value()) {
      deliverPickedColor(*color);
    }
  });
}

void ScreenshotService::deliverPickedColor(const capture::PickedColor& color) {
  std::string hex = formatRgbHex(color.color());
  if (m_clipboard == nullptr || !m_clipboard->isAvailable() || !m_clipboard->copyText(hex)) {
    kLog.warn("color pick clipboard copy failed");
    // The body still carries the value so the pick is not lost.
    m_notifications.addInternal(
        "Noctalia", i18n::tr("bar.color-picker.copy-failed"), std::move(hex), Urgency::Critical,
        kDefaultNotificationTimeout, std::nullopt, colorDiscImage(color)
    );
    return;
  }
  m_notifications.addInternal(
      "Noctalia", i18n::tr("bar.color-picker.copied"), std::move(hex), Urgency::Low, kDefaultNotificationTimeout,
      std::nullopt, colorDiscImage(color)
  );
}

std::expected<void, std::string> ScreenshotService::beginImageFileAnnotation(
    RenderContext& renderContext, const std::string& path, const OutputOptions& options
) {
  if (preferredCaptureOutput() == nullptr) {
    return std::unexpected("no usable output for the annotation editor");
  }
  auto image = loadImageForAnnotation(path);
  if (!image) {
    return std::unexpected(image.error());
  }

  m_regionRenderContext = &renderContext;
  m_regionOutputOptions = options;
  m_regionFullscreenPick = false;
  m_frozenScreenshots.clear();

  // Done writes a new screenshot file rather than overwriting the source image.
  const std::optional<std::filesystem::path> destPath =
      needsScreenshotPath(options) ? std::optional(makeScreenshotPath(options, "annotated")) : std::nullopt;
  rememberAnnotationCaptureTarget();
  beginImageAnnotation(std::move(*image), options, destPath);
  return {};
}

void ScreenshotService::beginImageAnnotation(
    capture::ScreenshotImage image, const OutputOptions& options, std::optional<std::filesystem::path> destPath
) {
  ensureAnnotationOverlay();
  if (m_annotationOverlay == nullptr) {
    kLog.warn("annotate requested but no render context is available; delivering unannotated");
    finishDelivery(std::move(image.image), options, std::move(destPath));
    return;
  }
  m_pendingDelivery = PendingDelivery{.options = options, .destPath = std::move(destPath)};
  endAnnotationSession();
  m_annotationOverlay->setToolState(loadAnnotationToolState());
  m_annotationOverlay->setCursorVisible(options.showCursor);
  m_annotationOverlay->setScreenshotBackdrop(loadScreenshotBackdrop());
  m_annotationOverlay->beginImage(std::move(image), preferredCaptureOutput());
}

void ScreenshotService::deliverFrozenGlobalRegion(LogicalRect globalRegion, const OutputOptions& options) {
  const auto targets = intersectGlobalRegion(m_wayland, globalRegion);
  if (targets.empty()) {
    notifyError("Failed to crop frozen screenshot");
    m_frozenScreenshots.clear();
    return;
  }

  std::vector<GlobalRegionPiece> pieces;
  pieces.reserve(targets.size());
  for (const auto& target : targets) {
    auto* frozen = findFrozenScreenshot(m_frozenScreenshots, target.output);
    const auto* out = m_wayland.findOutputByWl(target.output);
    if (frozen == nullptr || out == nullptr) {
      notifyError("Failed to crop frozen screenshot");
      m_frozenScreenshots.clear();
      return;
    }
    auto cropped = cropScreenshotImage(frozen->image, out->logicalWidth, out->logicalHeight, target.localRegion);
    if (!cropped.has_value()) {
      notifyError("Failed to crop frozen screenshot");
      m_frozenScreenshots.clear();
      return;
    }
    pieces.push_back(
        GlobalRegionPiece{
            .output = out,
            .localRegion = target.localRegion,
            .image = std::move(*cropped),
        }
    );
  }

  m_frozenScreenshots.clear();
  auto composed = composeGlobalRegion(globalRegion, std::move(pieces));
  if (!composed.has_value()) {
    notifyError("Failed to crop frozen screenshot");
    return;
  }

  const std::optional<std::filesystem::path> destPath =
      needsScreenshotPath(options) ? std::optional(makeScreenshotPath(options, "region")) : std::nullopt;
  deliverCaptureResult(std::move(*composed), options, destPath);
}

void ScreenshotService::captureGlobalRegion(LogicalRect globalRegion, const OutputOptions& options) {
  const auto targets = intersectGlobalRegion(m_wayland, globalRegion);
  if (targets.empty()) {
    notifyError("No outputs available");
    return;
  }
  if (targets.size() == 1) {
    captureOutput(targets.front().output, targets.front().localRegion, "region", options);
    return;
  }

  CaptureBatch batch{.kind = CaptureBatch::Kind::Region, .options = options, .globalRegion = globalRegion};
  batch.frames.reserve(targets.size());
  for (const auto& target : targets) {
    batch.frames.push_back({.output = target.output, .region = target.localRegion});
  }
  startCaptureBatch(std::move(batch));
}

void ScreenshotService::deliverFrozenRegion(LogicalRect region, wl_output* output, const OutputOptions& options) {
  auto* frozen = findFrozenScreenshot(m_frozenScreenshots, output);
  const auto* out = m_wayland.findOutputByWl(output);
  if (frozen == nullptr || out == nullptr) {
    notifyError("Failed to crop frozen screenshot");
    m_frozenScreenshots.clear();
    return;
  }

  auto cropped = cropScreenshotImage(frozen->image, out->logicalWidth, out->logicalHeight, region);
  m_frozenScreenshots.clear();
  if (!cropped.has_value()) {
    notifyError("Failed to crop frozen screenshot");
    return;
  }

  const std::optional<std::filesystem::path> destPath =
      needsScreenshotPath(options) ? std::optional(makeScreenshotPath(options, "region")) : std::nullopt;
  deliverCaptureResult(std::move(*cropped), options, destPath);
}

void ScreenshotService::completeFullscreenSelection(wl_output* output, const OutputOptions& options) {
  if (output == nullptr) {
    m_frozenScreenshots.clear();
    return;
  }
  if (options.freezeScreen && !m_frozenScreenshots.empty()) {
    const auto* out = m_wayland.findOutputByWl(output);
    if (out == nullptr) {
      notifyError("Failed to crop frozen screenshot");
      m_frozenScreenshots.clear();
      return;
    }
    deliverFrozenRegion(
        LogicalRect{
            .x = 0,
            .y = 0,
            .width = out->logicalWidth,
            .height = out->logicalHeight,
        },
        output, options
    );
    return;
  }
  m_frozenScreenshots.clear();
  captureOutput(output, std::nullopt, "screenshot", options);
}

void ScreenshotService::captureOutput(
    wl_output* output, std::optional<LogicalRect> region, const std::string& labelBase, const OutputOptions& options,
    int pathSuffix
) {
  if (output == nullptr) {
    notifyError("No output for capture");
    return;
  }

  PendingCapture pending{
      .output = output,
      .region = region,
      .outputOptions = options,
      .labelBase = labelBase,
      .pathSuffix = pathSuffix,
  };
  if (m_capture.busy()) {
    m_captureQueue.push_back(std::move(pending));
    return;
  }
  startCapture(pending);
}

void ScreenshotService::startCapture(const PendingCapture& pending) {
  auto destPath = needsScreenshotPath(pending.outputOptions)
      ? std::optional(makeScreenshotPath(pending.outputOptions, pending.labelBase, pending.pathSuffix))
      : std::nullopt;
  m_capture.capture(
      pending.output, pending.region, pending.outputOptions.showCursor, pending.outputOptions.annotate,
      [this, options = pending.outputOptions,
       destPath = std::move(destPath)](std::optional<capture::ScreenshotImage> image, const std::string& error) {
        onCaptureComplete(std::move(image), error, options, destPath);
      }
  );
}

void ScreenshotService::startNextQueuedCapture() {
  if (m_captureQueue.empty() || m_capture.busy()) {
    return;
  }
  DeferredCall::callLater([this] {
    if (m_captureQueue.empty() || m_capture.busy()) {
      return;
    }
    PendingCapture pending = std::move(m_captureQueue.front());
    m_captureQueue.erase(m_captureQueue.begin());
    startCapture(pending);
  });
}

void ScreenshotService::captureAllOutputs(const OutputOptions& options) {
  if (captureBusy()) {
    return;
  }
  rememberAnnotationCaptureTarget();
  if (requestNativeCapture(UmbrielScreenshots::Kind::Desktop, options)) {
    return;
  }
  const auto outputs = validOutputs(m_wayland);
  if (outputs.empty()) {
    notifyError("No outputs available");
    return;
  }
  playCaptureSound();
  if (outputs.size() == 1) {
    const auto* out = m_wayland.findOutputByWl(outputs.front());
    if (out == nullptr) {
      notifyError("No outputs available");
      return;
    }
    captureOutput(
        outputs.front(), std::nullopt, out->connectorName.empty() ? "monitor-1" : out->connectorName, options
    );
    return;
  }

  CaptureBatch batch{.kind = CaptureBatch::Kind::Desktop, .options = options};
  batch.addOutputs(outputs);
  startCaptureBatch(std::move(batch));
}

void ScreenshotService::deliverCaptureResult(
    capture::ScreenshotImage image, const OutputOptions& options, std::optional<std::filesystem::path> destPath
) {
  if (options.annotate && image.image.width > 0 && image.image.height > 0) {
    beginImageAnnotation(std::move(image), options, std::move(destPath));
    return;
  }
  finishDelivery(std::move(image.image), options, std::move(destPath));
}

// The backdrop comes only from the Image-mode editor, which previews and edits it.
void ScreenshotService::applyEditorBackdrop(OutputOptions& options) const {
  if (m_annotationOverlay != nullptr && m_annotationOverlay->mode() == capture::AnnotationMode::Image) {
    options.backdrop = capture::resolveScreenshotBackdrop(m_annotationOverlay->screenshotBackdrop());
  }
}

// The editor's backdrop lives in the annotate state, next to its tool preferences.
void ScreenshotService::persistScreenshotBackdrop(const capture::ScreenshotBackdropSettings& backdrop) {
  const nlohmann::json json = {
      {"enabled", backdrop.enabled},
      {"gradient", backdrop.gradient},
      {"gradient_start", colorSpecToConfigString(backdrop.gradientStart)},
      {"gradient_end", colorSpecToConfigString(backdrop.gradientEnd)},
      {"gradient_angle", backdrop.gradientAngle},
      {"padding", backdrop.padding},
      {"corner_radius", backdrop.cornerRadius},
      {"shadow", backdrop.shadow},
      {"shadow_color", colorSpecToConfigString(backdrop.shadowColor)},
      {"shadow_opacity", backdrop.shadowOpacity},
      {"shadow_blur", backdrop.shadowBlur},
      {"shadow_offset_x", backdrop.shadowOffsetX},
      {"shadow_offset_y", backdrop.shadowOffsetY},
  };
  persistAnnotationToolState(kBackdropStateKey, json.dump());
}

capture::ScreenshotBackdropSettings ScreenshotService::loadScreenshotBackdrop() const {
  capture::ScreenshotBackdropSettings backdrop;
  const auto text = m_configService.stateString(kAnnotateStateOwner, kBackdropStateKey);
  if (!text.has_value()) {
    return backdrop;
  }
  const nlohmann::json json = nlohmann::json::parse(*text, nullptr, false);
  if (!json.is_object()) {
    return backdrop;
  }
  const auto read = [&json](const char* key, auto& out) {
    if (const auto it = json.find(key); it != json.end()) {
      try {
        out = it->get<std::remove_reference_t<decltype(out)>>();
      } catch (const nlohmann::json::exception&) {
      }
    }
  };
  const auto readColor = [&json](const char* key, ColorSpec& out) {
    if (const auto it = json.find(key); it != json.end() && it->is_string()) {
      try {
        out = colorSpecFromConfigString(it->get<std::string>());
      } catch (const std::exception&) {
      }
    }
  };
  read("enabled", backdrop.enabled);
  read("gradient", backdrop.gradient);
  readColor("gradient_start", backdrop.gradientStart);
  readColor("gradient_end", backdrop.gradientEnd);
  read("gradient_angle", backdrop.gradientAngle);
  read("padding", backdrop.padding);
  read("corner_radius", backdrop.cornerRadius);
  read("shadow", backdrop.shadow);
  readColor("shadow_color", backdrop.shadowColor);
  read("shadow_opacity", backdrop.shadowOpacity);
  read("shadow_blur", backdrop.shadowBlur);
  read("shadow_offset_x", backdrop.shadowOffsetX);
  read("shadow_offset_y", backdrop.shadowOffsetY);
  return backdrop;
}

// One capture on its way out: the worker fills size and PNG, the main thread records the clipboard result.
struct ScreenshotService::DeliveryProgress {
  int width = 0;
  int height = 0;
  std::vector<std::uint8_t> png;
  std::optional<ClipboardFingerprint> clipboardCopy;
  std::string clipboardError;
};

void ScreenshotService::finishDelivery(
    ScreencopyImage image, const OutputOptions& options, std::optional<std::filesystem::path> destPath,
    std::function<void(bool)> onDone
) {
  // The file appears only when the worker writes it; keep makeScreenshotPath() off this name until then.
  if (destPath.has_value()) {
    m_pathsInFlight.insert(*destPath);
  }
  runOnDeliveryWorker([this, alive = std::weak_ptr<int>(m_lifetime), image = std::move(image), options,
                       destPath = std::move(destPath), onDone = std::move(onDone)] mutable {
    if (options.backdrop.has_value()) {
      image = capture::applyScreenshotBackdrop(image, *options.backdrop);
    }

    const bool saveFile = options.saveToFile && destPath.has_value();
    const bool pipe = options.pipeToCommand && !options.pipeCommand.empty();
    // Clipboard and pipe consumers always receive PNG; only the saved file uses the configured format.
    const bool needsPng = options.copyToClipboard || pipe || (saveFile && options.format == ScreenshotFormat::Png);

    // Written by the worker before each hand-off, read and updated only by the main-thread steps below.
    auto progress = std::make_shared<DeliveryProgress>();
    progress->width = image.width;
    progress->height = image.height;

    if (needsPng) {
      std::string encodeError;
      progress->png = encodePng(image.rgba.data(), image.width, image.height, &encodeError);
      if (progress->png.empty()) {
        kLog.warn("screenshot encode failed: {}", encodeError);
        DeferredCall::callLater([this, alive, destPath = std::move(destPath), encodeError = std::move(encodeError),
                                 onDone = std::move(onDone)] {
          if (alive.expired()) {
            return;
          }
          releaseScreenshotPath(destPath);
          notifyError(encodeError.empty() ? "Failed to encode screenshot" : encodeError);
          if (onDone) {
            onDone(false);
          }
        });
        return;
      }
    }

    // Offer the clipboard copy as soon as its PNG exists, before the file is encoded and written.
    if (options.copyToClipboard) {
      DeferredCall::callLater([this, alive, progress] {
        if (!alive.expired()) {
          copyDeliveryToClipboard(*progress);
        }
      });
    }

    if (destPath.has_value()) {
      std::error_code ec;
      std::filesystem::create_directories(destPath->parent_path(), ec);
      if (ec) {
        kLog.warn("screenshot directory create failed: {}", destPath->parent_path().string());
      }
    }

    std::optional<std::filesystem::path> savedPath;
    std::string saveError;
    if (saveFile) {
      std::string encodeError;
      std::vector<std::uint8_t> encoded;
      if (options.format != ScreenshotFormat::Png) {
        encoded = encodeScreenshotFile(image, options.format, options.quality, &encodeError);
      }
      const std::vector<std::uint8_t>& fileBytes = options.format == ScreenshotFormat::Png ? progress->png : encoded;
      if (fileBytes.empty()) {
        kLog.warn("screenshot encode failed: {}", encodeError);
        saveError = encodeError.empty() ? "Failed to encode screenshot" : encodeError;
      } else {
        std::ofstream out(*destPath, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(fileBytes.data()), static_cast<std::streamsize>(fileBytes.size()));
        if (!out) {
          kLog.warn("screenshot write failed: {}", destPath->string());
          saveError = "Failed to save screenshot";
        } else {
          savedPath = *destPath;
        }
      }
    }

    DeferredCall::callLater([this, alive = std::move(alive), progress = std::move(progress), options,
                             destPath = std::move(destPath), savedPath = std::move(savedPath),
                             saveError = std::move(saveError), onDone = std::move(onDone)] mutable {
      if (alive.expired()) {
        return;
      }
      releaseScreenshotPath(destPath);
      const bool delivered = completeDelivery(*progress, options, destPath, savedPath, saveError);
      if (onDone) {
        onDone(delivered);
      }
    });
  });
}

void ScreenshotService::releaseScreenshotPath(const std::optional<std::filesystem::path>& path) {
  if (!path.has_value()) {
    return;
  }
  if (const auto it = m_pathsInFlight.find(*path); it != m_pathsInFlight.end()) {
    m_pathsInFlight.erase(it);
  }
}

void ScreenshotService::copyDeliveryToClipboard(DeliveryProgress& progress) {
  if (m_clipboard == nullptr || !m_clipboard->isAvailable()) {
    kLog.warn("screenshot clipboard copy skipped: clipboard unavailable");
    progress.clipboardError = "Clipboard is not available";
  } else if (m_clipboard->copyImagePng(progress.png)) {
    progress.clipboardCopy = ClipboardFingerprint::of(progress.png);
  } else {
    kLog.warn("screenshot clipboard copy failed");
    progress.clipboardError = "Failed to copy screenshot to clipboard";
  }
}

bool ScreenshotService::completeDelivery(
    DeliveryProgress& progress, const OutputOptions& options, const std::optional<std::filesystem::path>& destPath,
    const std::optional<std::filesystem::path>& savedPath, const std::string& saveError
) {
  bool delivered = savedPath.has_value() || progress.clipboardCopy.has_value();
  const std::string& failureMessage = saveError.empty() ? progress.clipboardError : saveError;

  if (savedPath.has_value()) {
    notifySaved(*savedPath, progress.width, progress.height, progress.clipboardCopy);
  }

  if (options.pipeToCommand && !options.pipeCommand.empty()) {
    pipePngToCommandAsync(options.pipeCommand, std::move(progress.png), destPath);
    delivered = true;
  }

  if (!delivered) {
    notifyError(failureMessage.empty() ? "No screenshot output enabled" : failureMessage);
  }
  return delivered;
}

void ScreenshotService::onCaptureComplete(
    std::optional<capture::ScreenshotImage> image, const std::string& error, const OutputOptions& options,
    std::optional<std::filesystem::path> destPath
) {
  if (!error.empty() || !image.has_value()) {
    kLog.warn("screenshot failed: {}", error.empty() ? "empty frame" : error);
    notifyError(error.empty() ? "Screenshot failed" : error);
    startNextQueuedCapture();
    return;
  }

  deliverCaptureResult(std::move(*image), options, std::move(destPath));
  startNextQueuedCapture();
}

std::filesystem::path ScreenshotService::outputDirectory(const OutputOptions& options) const {
  if (options.directory.empty()) {
    return FileUtils::defaultPicturesDirectory();
  }
  return FileUtils::expandUserPath(options.directory);
}

std::filesystem::path
ScreenshotService::makeScreenshotPath(const OutputOptions& options, const std::string& labelBase, int suffix) const {
  const auto dir = outputDirectory(options);
  const std::string_view extension = screenshotExtension(options.format);
  constexpr int kMaxCollisionSuffix = 10000;
  for (int attempt = std::max(0, suffix); attempt <= kMaxCollisionSuffix; ++attempt) {
    std::string filename = formatFilenameStem(options.filenamePattern, labelBase, attempt, options.appendModeSuffix);
    filename.append(extension);
    std::filesystem::path path = dir / filename;
    std::error_code ec;
    // An open editor still holds the name its Done or Save will write to.
    const bool heldByEditor = m_pendingDelivery.has_value() && m_pendingDelivery->destPath == path;
    if (!heldByEditor && !m_pathsInFlight.contains(path) && !std::filesystem::exists(path, ec)) {
      return path;
    }
  }
  std::string filename =
      formatFilenameStem(options.filenamePattern, labelBase, kMaxCollisionSuffix, options.appendModeSuffix);
  filename.append(extension);
  return dir / filename;
}

void ScreenshotService::notifySaved(
    const std::filesystem::path& path, int width, int height, std::optional<ClipboardFingerprint> clipboardCopy
) {
  std::optional<NotificationPreview> preview;
  if (width > 0 && height > 0) {
    preview = NotificationPreview{.path = path.string(), .width = width, .height = height};
  }
  m_notifications.addOrReplace(
      NotificationRequest{
          .appName = "Noctalia",
          .summary = "Screenshot saved",
          .body = path.filename().string(),
          .origin = NotificationOrigin::Internal,
          .actions =
              {"default", i18n::tr("notifications.actions.open"), "photo", i18n::tr("notifications.actions.open"),
               "folder-open", i18n::tr("notifications.actions.show-in-folder"), "pencil",
               i18n::tr("notifications.actions.annotate"), "trash", i18n::tr("notifications.actions.delete")},
          .actionHandler =
              [this, path, clipboardCopy](const std::string& actionKey, const std::string& activationToken) {
                if (actionKey == "default" || actionKey == "photo") {
                  (void)net::openFile(path, activationToken);
                } else if (actionKey == "folder-open") {
                  (void)net::revealFile(path, activationToken);
                } else if (actionKey == "pencil") {
                  annotateSavedScreenshot(path);
                } else if (actionKey == "trash") {
                  deleteSavedScreenshot(path, clipboardCopy);
                }
              },
          .icon = std::string("noctalia-glyph:screenshot"),
          .actionIcons = true,
          .preview = std::move(preview),
      }
  );
}

void ScreenshotService::annotateSavedScreenshot(const std::filesystem::path& path) {
  if (overlayBusy()) {
    notifyError("A screenshot overlay is already active");
    return;
  }
  auto* renderContext = PanelManager::instance().renderContext();
  if (renderContext == nullptr) {
    notifyError("Render context unavailable");
    return;
  }
  if (const auto started =
          beginImageFileAnnotation(*renderContext, path.string(), outputOptionsFromConfig(m_configService.config()));
      !started) {
    notifyError(started.error());
  }
}

void ScreenshotService::deleteSavedScreenshot(
    const std::filesystem::path& path, const std::optional<ClipboardFingerprint>& clipboardCopy
) {
  GFile* file = g_file_new_for_path(path.c_str());
  GError* error = nullptr;
  const bool trashed = g_file_trash(file, nullptr, &error) != FALSE;
  g_object_unref(file);
  if (!trashed) {
    const std::string message = error != nullptr ? error->message : "Failed to move screenshot to trash";
    if (error != nullptr) {
      g_error_free(error);
    }
    kLog.warn("screenshot trash failed for {}: {}", path.string(), message);
    notifyError(message);
    return;
  }
  if (clipboardCopy.has_value()
      && m_clipboard != nullptr
      && m_configService.config().shell.screenshot.deleteClearsClipboard) {
    (void)m_clipboard->forgetData(*clipboardCopy);
  }
}

void ScreenshotService::notifyError(const std::string& message) {
  m_notifications.addInternal("Noctalia", "Screenshot failed", message, Urgency::Critical);
}

void ScreenshotService::setSoundPlayer(SoundPlayer* soundPlayer) { m_soundPlayer = soundPlayer; }

void ScreenshotService::playCaptureSound() {
  if (m_soundPlayer != nullptr) {
    m_soundPlayer->play(SoundPlayer::kEventScreenCapture);
  }
}
