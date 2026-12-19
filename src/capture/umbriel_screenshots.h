#pragma once

#include "capture/pointer_cursor_capture.h"
#include "wayland/wayland_extension.h"

struct umbriel_screenshot_manager_v1;
class WaylandConnection;

class UmbrielScreenshots final : public WaylandExtension {
public:
  enum class Kind : std::uint32_t { Output, Desktop, Window, Region };
  enum class Result : std::uint8_t { Ready, Cancelled, Failed };
  struct Frame {
    ScreencopyImage image;
    std::optional<capture::CapturedCursor> cursor;
  };
  using Completion = std::function<void(Result, Kind, bool, Frame)>;

  explicit UmbrielScreenshots(WaylandConnection&) {}
  void onGlobal(wl_registry* registry, std::uint32_t name, std::string_view interface, std::uint32_t version) override;
  void onGlobalRemove(std::uint32_t name) override;
  void releaseGlobals() override;

  void setCompletion(Completion completion);
  void setFreezeScreen(bool freeze);
  bool request(Kind kind, const std::string& connector, bool confirm, bool freeze);
  bool enabled(bool showCursor) const;

private:
  void syncFreezeScreen();
  void receive(
      std::uint32_t serial, std::uint32_t kind, int fd, std::uint32_t width, std::uint32_t height,
      std::optional<capture::CapturedCursor> cursor = {}
  );
  void complete(std::uint32_t serial, Result result, Kind kind = Kind::Region, Frame frame = {});
  umbriel_screenshot_manager_v1* m_manager = nullptr;
  std::uint32_t m_name = 0;
  bool m_enabled = false;
  bool m_pending = false;
  bool m_freezeScreen = true;
  Completion m_completion;
};
