#include "config/config_types.h"
#include "shell/dock/dock_model.h"
#include "shell/wayland/wayland_toplevels.h"
#include "tests/test_check.h"

#include <vector>

int main() {
  using shell::dock::windowToClose;

  DockConfig config;
  TEST_CHECK(config.middleClickAction == DockMiddleClickAction::None);
  config.middleClickAction = DockMiddleClickAction::CloseWindow;
  DockMonitorOverride monitor;
  TEST_CHECK(resolveDockMonitorOverride(config, monitor).middleClickAction == DockMiddleClickAction::CloseWindow);
  monitor.middleClickAction = DockMiddleClickAction::None;
  TEST_CHECK(resolveDockMonitorOverride(config, monitor).middleClickAction == DockMiddleClickAction::None);

  std::vector<ToplevelInfo> windows;
  TEST_CHECK(windowToClose(windows, {}, {}) == nullptr);
  windows.push_back({.identifier = "one", .exactIdentity = true});
  TEST_CHECK(windowToClose(windows, {}, {}) == windows.data());
  windows.push_back({.identifier = "two", .exactIdentity = true});
  TEST_CHECK(windowToClose(windows, {.identifier = "two"}, {.identifier = "one"}) == &windows[1]);
  TEST_CHECK(windowToClose(windows, {.identifier = "other"}, {.identifier = "one"}) == windows.data());
  TEST_CHECK(windowToClose(windows, {}, {.identifier = "gone"}) == nullptr);
  TEST_CHECK(windowToClose(windows, {}, {}) == nullptr);

  // Synthetic app/title identifiers can collide. Only the live handles distinguish these windows.
  auto* first = reinterpret_cast<zwlr_foreign_toplevel_handle_v1*>(0x1);
  auto* second = reinterpret_cast<zwlr_foreign_toplevel_handle_v1*>(0x2);
  windows = {{.identifier = "same", .handle = first}, {.identifier = "same", .handle = second}};
  TEST_CHECK(windowToClose(windows, {.handle = second}, {.handle = first}) == &windows[1]);
  TEST_CHECK(windowToClose(windows, {}, {.handle = first}) == windows.data());
  TEST_CHECK(windowToClose(windows, {}, {.identifier = "same"}) == nullptr);
  windows = {{.identifier = "synthetic"}};
  TEST_CHECK(windowToClose(windows, {}, {}) == nullptr);
  return 0;
}
