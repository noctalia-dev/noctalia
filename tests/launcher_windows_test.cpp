#include "compositors/compositor_platform.h"
#include "compositors/workspace_backend.h"
#include "i18n/i18n_service.h"
#include "launcher/window_provider.h"
#include "tests/test_check.h"
#include "wayland/wayland_connection.h"

#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {
  class Windows final : public compositors::WorkspaceMetadataBackend {
  public:
    void setChangeCallback(ChangeCallback) override {}
    void cleanup() override {}
    std::vector<WorkspaceWindow> workspaceWindows(const std::string& output) const override {
      TEST_CHECK(output.empty());
      return {
          {.windowId = "left", .workspaceKey = "2", .appId = "org.test.Editor", .title = "Draft"},
          {.windowId = "right",
           .workspaceKey = "Inbox",
           .appId = "org.test.Editor",
           .title = "Draft",
           .minimizeState = WindowMinimizeState{.minimized = true}},
          {.windowId = "third", .appId = "org.test.Terminal"},
          {.title = "No focus target"},
      };
    }
    std::optional<std::string> focusedWindowId() const override { return focused; }
    bool focusWindowById(const std::string& id, bool) override {
      focused = id;
      return true;
    }
    std::optional<std::string> focused = "left";
  };
} // namespace

class CompositorPlatformTestAccess {
public:
  static void installWindows(CompositorPlatform& platform, std::unique_ptr<Windows> windows) {
    platform.m_workspaceMetadataBackend = std::move(windows);
  }
};

int main(int argc, char* argv[]) {
  TEST_CHECK(argc == 2);
  TEST_CHECK(setenv("NOCTALIA_APP_ASSETS_DIR", argv[1], 1) == 0);
  i18n::Service::instance().init("en");

  WaylandConnection wayland;
  CompositorPlatform platform(wayland);
  auto windows = std::make_unique<Windows>();
  auto& backend = *windows;
  CompositorPlatformTestAccess::installWindows(platform, std::move(windows));

  WindowProvider provider(&platform);
  provider.onLauncherOpened();
  backend.focused.reset();     // Focus is now on the launcher.
  provider.onLauncherOpened(); // In-place switch from apps to windows preserves initial active window.

  TEST_CHECK(!provider.includeInGlobalSearch());
  TEST_CHECK(!provider.supportsGrid());
  TEST_CHECK(provider.query("Dft").size() == 2);
  TEST_CHECK(provider.query("EDITOR").size() == 2);
  TEST_CHECK(provider.query("missing").empty());

  const auto active = provider.query("2");
  TEST_CHECK(active.size() == 1);
  TEST_CHECK(active.front().title == "Draft");
  TEST_CHECK(active.front().subtitle == "org.test.Editor · Workspace 2 · Active");
  TEST_CHECK(active.front().appIcon);

  const auto terminal = provider.query("Terminal");
  TEST_CHECK(terminal.size() == 1);
  TEST_CHECK(terminal.front().title == "org.test.Terminal");
  TEST_CHECK(terminal.front().subtitle == "org.test.Terminal");

  const auto inbox = provider.query("inbox");
  TEST_CHECK(inbox.size() == 1);
  TEST_CHECK(inbox.front().subtitle == "org.test.Editor · Workspace Inbox · Minimised");

  TEST_CHECK(!provider.activate({.id = "right", .providerId = "Applications"}));
  TEST_CHECK(!platform.focusedCompositorWindowId().has_value());
  TEST_CHECK(provider.activate(inbox.front()));
  TEST_CHECK(platform.focusedCompositorWindowId() == "right");

  provider.reset();
  provider.onLauncherOpened();
  TEST_CHECK(provider.query("2").at(0).subtitle == "org.test.Editor · Workspace 2");
}
