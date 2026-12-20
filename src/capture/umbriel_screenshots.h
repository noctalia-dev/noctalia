#pragma once

#include "capture/pointer_cursor_capture.h"
#include "wayland/wayland_extension.h"

#include <optional>

struct umbriel_screenshot_manager_v2;
class WaylandConnection;

class UmbrielScreenshots final : public WaylandExtension {
public:
  enum class Kind : std::uint32_t { Output, Desktop, Window, Region };
  enum class Result : std::uint8_t { Ready, Cancelled, Failed };
  struct Frame {
    ScreencopyImage image;
    capture::CapturedCursor cursor;
    std::optional<LogicalRect> region;
  };
  using Completion = std::function<void(Result, Kind, Frame)>;

  explicit UmbrielScreenshots(WaylandConnection&) {}
  void onGlobal(wl_registry* registry, std::uint32_t name, std::string_view interface, std::uint32_t version) override;
  void onGlobalRemove(std::uint32_t name) override;
  void releaseGlobals() override;

  void setCompletion(Completion completion);
  bool request(Kind kind, const std::string& connector, bool confirm, bool freeze, LogicalRect initial);
  bool enabled() const { return m_manager != nullptr; }

private:
  void receive(
      std::uint32_t serial, std::uint32_t kind, int fd, std::uint32_t width, std::uint32_t height,
      capture::CapturedCursor cursor = {}
  );
  void complete(std::uint32_t serial, Result result, Kind kind = Kind::Region, Frame frame = {});
  umbriel_screenshot_manager_v2* m_manager = nullptr;
  std::uint32_t m_name = 0;
  std::uint32_t m_serial = 0;
  std::optional<LogicalRect> m_region;
  bool m_pending = false;
  Completion m_completion;
};
