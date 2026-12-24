#pragma once

#include "capture/pointer_cursor_capture.h"
#include "capture/screenshot_image.h"
#include "config/config_types.h"
#include "wayland/wayland_extension.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

struct umbriel_screen_capture_manager_v1;
struct ext_foreign_toplevel_handle_v1;
class WaylandConnection;

class UmbrielScreenshots final : public WaylandExtension {
public:
  enum class Kind : std::uint32_t { Output, Desktop, Window, Region, PickOutput, Outputs, PickColor };
  enum class Result : std::uint8_t { Ready, Cancelled, Failed };
  struct Frame {
    ScreencopyImage image;
    capture::CapturedCursor cursor;
    std::optional<LogicalRect> region;
    std::vector<capture::FrozenScreenshot> frozen;
    std::uint32_t rgb = 0;
    capture::ConfirmAction action = capture::ConfirmAction::None;
  };
  using Completion = std::function<void(Result, Kind, Frame)>;
  static const char* fileLabel(Kind kind);

  explicit UmbrielScreenshots(WaylandConnection& wayland) : m_wayland(wayland) {}
  void onGlobal(wl_registry* registry, std::uint32_t name, std::string_view interface, std::uint32_t version) override;
  void onGlobalRemove(std::uint32_t name) override;
  void releaseGlobals() override;

  void setCompletion(Completion completion);
  bool request(
      Kind kind, const std::string& connector, bool confirm, bool freeze, const ShellConfig::ScreenshotConfig& options,
      LogicalRect initial, ext_foreign_toplevel_handle_v1* window = nullptr
  );
  bool enabled() const { return m_manager != nullptr; }

private:
  struct Part {
    std::string output;
    ScreencopyImage image;
    capture::CapturedCursor cursor;
  };
  void addFrame(const char* output, std::uint32_t width, std::uint32_t height);
  bool importFrames(int fd);
  void complete(std::uint32_t serial, Result result);
  bool current(std::uint32_t serial) const { return m_pending && serial == m_serial; }

  WaylandConnection& m_wayland;
  umbriel_screen_capture_manager_v1* m_manager = nullptr;
  std::uint32_t m_name = 0;
  std::uint32_t m_serial = 0;
  Kind m_kind = Kind::Output;
  std::vector<Part> m_parts;
  Frame m_frame;
  std::size_t m_bytes = 0;
  bool m_invalid = false;
  bool m_pending = false;
  Completion m_completion;
};
