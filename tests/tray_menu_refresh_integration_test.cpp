#include "core/deferred_call.h"
#include "core/timer_manager.h"
#include "dbus/session_bus.h"
#include "dbus/tray/tray_service.h"
#include "tests/test_check.h"

#include <chrono>
#include <cstdint>
#include <map>
#include <sdbus-c++/sdbus-c++.h>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace {
  constexpr auto kMenuInterface = "com.canonical.dbusmenu";
  using MenuNode = sdbus::Struct<std::int32_t, std::map<std::string, sdbus::Variant>, std::vector<sdbus::Variant>>;

  template <typename Predicate> bool waitFor(SessionBus& bus, Predicate ready) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
      bus.processPendingEvents();
      for (auto& callback : DeferredCall::takePending()) {
        callback();
      }
      TimerManager::instance().tick();
      if (ready()) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
  }
} // namespace

int main() {
  auto provider = sdbus::createSessionBusConnection();
  provider->requestName(sdbus::ServiceName{"org.kde.StatusNotifierItem-4242-1"});
  auto item = sdbus::createObject(*provider, sdbus::ObjectPath{"/StatusNotifierItem"});
  item->addVTable(
          sdbus::registerProperty("IconName").withGetter([] { return std::string{"test-tray-icon"}; }),
          sdbus::registerProperty("Menu").withGetter([] { return sdbus::ObjectPath{"/Menu"}; })
  ).forInterface("org.kde.StatusNotifierItem");

  std::uint32_t opens = 0;
  auto menu = sdbus::createObject(*provider, sdbus::ObjectPath{"/Menu"});
  menu->addVTable(
          sdbus::registerSignal("LayoutUpdated").withParameters<std::uint32_t, std::int32_t>("revision", "parent"),
          sdbus::registerMethod("Event").implementedAs([](std::int32_t, const std::string&, const sdbus::Variant&,
                                                          std::uint32_t) {}),
          sdbus::registerMethod("AboutToShow").implementedAs([&](std::int32_t parent) {
            TEST_CHECK(parent == 0);
            ++opens;
            // Some providers invalidate the layout instead of requesting a refresh in the reply.
            if (opens == 2) {
              menu->emitSignal("LayoutUpdated").onInterface(kMenuInterface).withArguments(opens, parent);
              return false;
            }
            return true;
          }),
          sdbus::registerMethod("GetLayout")
              .implementedAs([&](std::int32_t, std::int32_t, const std::vector<std::string>&) {
                const MenuNode child{1, {{"label", sdbus::Variant{std::to_string(opens)}}}, {}};
                return std::make_tuple(opens, MenuNode{0, {}, {sdbus::Variant{child}}});
              })
  ).forInterface(kMenuInterface);
  provider->enterEventLoopAsync();

  SessionBus bus;
  TrayService tray(bus);
  tray.start();
  TEST_CHECK(waitFor(bus, [&] {
    const auto items = tray.items();
    return items.size() == 1 && items.front().menuObjectPath == "/Menu";
  }));
  const std::string id = tray.items().front().id;
  std::string label;
  const auto refresh = [&] {
    const auto rows = tray.menuEntries(id);
    if (!rows.empty()) {
      label = rows.front().label;
    }
  };
  tray.setChangeCallback(refresh);
  for (const auto* expected : {"1", "2", "3"}) {
    tray.notifyMenuOpened(id);
    refresh();
    TEST_CHECK(waitFor(bus, [&] { return label == expected; }));
    tray.notifyMenuClosed(id);
  }
  provider->leaveEventLoop();
  TEST_CHECK(opens == 3);
}
