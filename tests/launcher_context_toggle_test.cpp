#include "launcher/launcher_provider.h"
#include "shell/launcher/launcher_panel.h"
#include "shell/panel/panel_manager.h"
#include "shell/wayland/layer_surface.h"
#include "tests/test_check.h"
#include "wayland/wayland_connection.h"

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
  class StubPrefixedProvider final : public LauncherProvider {
  public:
    std::string_view defaultPrefix() const override { return "win"; }
    std::string_view id() const override { return "Windows"; }
    std::vector<LauncherResult> query(std::string_view) const override {
      return {
          {.id = "w1", .title = "Terminal"},
      };
    }
    bool activate(const LauncherResult&) override { return true; }
  };
} // namespace

class PanelManagerTestAccess {
public:
  // Supply the open panel without mapping a surface or connecting to a desktop.
  static void open(PanelManager& manager, LauncherPanel& panel, WaylandConnection& wayland, std::string_view context) {
    manager.m_surface = std::make_unique<LayerSurface>(wayland, LayerSurfaceConfig{});
    manager.m_activePanel = &panel;
    manager.m_activePanelId = "launcher";
    panel.onOpen(context);
  }
};

class LauncherPanelTestAccess {
public:
  static void checkToggles(PanelManager& manager, LauncherPanel& panel, WaylandConnection& wayland) {
    PanelManagerTestAccess::open(manager, panel, wayland, "");
    TEST_CHECK(manager.isActivePanelContext(""));

    // Switching from default apps view to a prefixed provider stays open.
    manager.togglePanel("launcher", {.context = "/win"});
    TEST_CHECK(manager.isOpen());
    TEST_CHECK(manager.isActivePanelContext("/win"));
    TEST_CHECK(panel.m_results.size() == 1);

    // Toggling with an empty context switches back to apps instead of closing.
    manager.togglePanel("launcher");
    TEST_CHECK(manager.isOpen());
    TEST_CHECK(manager.isActivePanelContext(""));
    TEST_CHECK(panel.m_query.empty());
    TEST_CHECK(panel.m_results.empty());

    // Toggling again while already on the apps view closes the launcher.
    manager.togglePanel("launcher");
    TEST_CHECK(!manager.isOpen());

    // Toggling the same prefixed provider closes even after typing a filter query.
    PanelManagerTestAccess::open(manager, panel, wayland, "/win");
    panel.onInputChanged("/win term");
    manager.togglePanel("launcher", {.context = "/win"});
    TEST_CHECK(!manager.isOpen());
  }
};

int main() {
  WaylandConnection wayland;
  PanelManager manager;
  LauncherPanel panel(nullptr, nullptr, nullptr);
  panel.addProvider(std::make_unique<StubPrefixedProvider>());
  LauncherPanelTestAccess::checkToggles(manager, panel, wayland);
}
