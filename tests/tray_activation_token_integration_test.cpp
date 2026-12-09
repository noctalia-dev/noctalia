#include "core/deferred_call.h"
#include "core/timer_manager.h"
#include "dbus/session_bus.h"
#include "dbus/tray/tray_service.h"
#include "tests/test_check.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <sdbus-c++/sdbus-c++.h>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace {
  constexpr auto kItemInterface = "org.kde.StatusNotifierItem";
  constexpr auto kMenuInterface = "com.canonical.dbusmenu";
  constexpr auto kItemPath = "/StatusNotifierItem";
  constexpr auto kUnsupportedItemPath = "/org/ayatana/NotificationItem";
  constexpr auto kMenuPath = "/MenuBar";

  using DbusMenuLayout =
      sdbus::Struct<std::int32_t, std::map<std::string, sdbus::Variant>, std::vector<sdbus::Variant>>;

  void runDeferredCalls() {
    for (auto& callback : DeferredCall::takePending()) {
      callback();
    }
  }

  void drainOnce(SessionBus& bus) {
    bus.processPendingEvents();
    runDeferredCalls();
    TimerManager::instance().tick();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  template <typename Predicate> bool drainUntil(SessionBus& bus, Predicate&& ready) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
      drainOnce(bus);
      if (std::invoke(ready)) {
        return true;
      }
    }
    return std::invoke(ready);
  }

  std::tuple<std::uint32_t, DbusMenuLayout> buildSingleEntryLayout() {
    std::map<std::string, sdbus::Variant> entryProps;
    entryProps.emplace("label", sdbus::Variant{std::string{"Show Window"}});
    entryProps.emplace("enabled", sdbus::Variant{true});
    entryProps.emplace("visible", sdbus::Variant{true});
    DbusMenuLayout entryNode{1, entryProps, {}};

    std::vector<sdbus::Variant> children;
    children.emplace_back(entryNode);
    DbusMenuLayout rootNode{0, {}, children};
    return {1U, std::move(rootNode)};
  }

  std::string findItemIdByBusName(const TrayService& tray, const std::string& busName) {
    for (const auto& item : tray.items()) {
      if (item.busName == busName) {
        return item.id;
      }
    }
    return {};
  }
} // namespace

int main() {
  const std::string supportedBusName = "org.kde.StatusNotifierItem-4343-1";
  const std::string unsupportedBusName = "org.kde.StatusNotifierItem-4344-1";

  std::mutex supportedMutex;
  std::vector<std::string> supportedCalls;

  auto supportedConn = sdbus::createSessionBusConnection();
  supportedConn->requestName(sdbus::ServiceName{supportedBusName});
  auto supportedItem = sdbus::createObject(*supportedConn, sdbus::ObjectPath{kItemPath});
  supportedItem
      ->addVTable(
          sdbus::registerProperty("IconName").withGetter([] { return std::string{"test-tray-icon"}; }),
          sdbus::registerProperty("Menu").withGetter([] { return sdbus::ObjectPath{kMenuPath}; }),
          sdbus::registerMethod("ProvideXdgActivationToken").implementedAs([&](const std::string& token) {
            const std::scoped_lock lock(supportedMutex);
            supportedCalls.push_back("token:" + token);
          }),
          sdbus::registerMethod("Activate").implementedAs([&](std::int32_t x, std::int32_t y) {
            const std::scoped_lock lock(supportedMutex);
            supportedCalls.push_back("activate:" + std::to_string(x) + "," + std::to_string(y));
          })
      )
      .forInterface(kItemInterface);
  auto supportedMenu = sdbus::createObject(*supportedConn, sdbus::ObjectPath{kMenuPath});
  supportedMenu
      ->addVTable(
          sdbus::registerMethod("GetLayout")
              .implementedAs([](std::int32_t, std::int32_t, const std::vector<std::string>&) {
                return buildSingleEntryLayout();
              }),
          sdbus::registerMethod("Event").implementedAs([&](std::int32_t entryId, const std::string& eventName,
                                                           const sdbus::Variant&, std::uint32_t) {
            if (eventName == "clicked") {
              const std::scoped_lock lock(supportedMutex);
              supportedCalls.push_back("clicked:" + std::to_string(entryId));
            }
          })
      )
      .forInterface(kMenuInterface);
  supportedConn->enterEventLoopAsync();

  std::mutex unsupportedMutex;
  std::vector<std::string> unsupportedCalls;

  auto unsupportedConn = sdbus::createSessionBusConnection();
  unsupportedConn->requestName(sdbus::ServiceName{unsupportedBusName});
  auto unsupportedItem = sdbus::createObject(*unsupportedConn, sdbus::ObjectPath{kUnsupportedItemPath});
  unsupportedItem
      ->addVTable(
          sdbus::registerProperty("IconName").withGetter([] { return std::string{"test-tray-icon"}; }),
          sdbus::registerProperty("Menu").withGetter([] { return sdbus::ObjectPath{kMenuPath}; }),
          sdbus::registerMethod("Activate").implementedAs([&](std::int32_t x, std::int32_t y) {
            const std::scoped_lock lock(unsupportedMutex);
            unsupportedCalls.push_back("activate:" + std::to_string(x) + "," + std::to_string(y));
          })
      )
      .forInterface(kItemInterface);
  auto unsupportedMenu = sdbus::createObject(*unsupportedConn, sdbus::ObjectPath{kMenuPath});
  unsupportedMenu
      ->addVTable(
          sdbus::registerMethod("GetLayout")
              .implementedAs([](std::int32_t, std::int32_t, const std::vector<std::string>&) {
                return buildSingleEntryLayout();
              }),
          sdbus::registerMethod("Event").implementedAs([&](std::int32_t entryId, const std::string& eventName,
                                                           const sdbus::Variant&, std::uint32_t) {
            if (eventName == "clicked") {
              const std::scoped_lock lock(unsupportedMutex);
              unsupportedCalls.push_back("clicked:" + std::to_string(entryId));
            }
          })
      )
      .forInterface(kMenuInterface);
  unsupportedConn->enterEventLoopAsync();

  SessionBus bus;
  TrayService tray(bus);
  tray.setActivationTokenProvider([](std::uint32_t serial) { return "tok-" + std::to_string(serial); });
  tray.start();
  runDeferredCalls();

  std::string supportedId;
  std::string unsupportedId;
  TEST_CHECK(drainUntil(bus, [&]() {
    supportedId = findItemIdByBusName(tray, supportedBusName);
    unsupportedId = findItemIdByBusName(tray, unsupportedBusName);
    return !supportedId.empty()
        && !unsupportedId.empty()
        && tray.itemUsesDBusMenu(supportedId)
        && tray.itemUsesDBusMenu(unsupportedId);
  }));

  // 1. Left-click Activate sends ProvideXdgActivationToken strictly before Activate.
  TEST_CHECK(tray.activateItem(supportedId, 10, 20, 101));
  TEST_CHECK(drainUntil(bus, [&]() {
    const std::scoped_lock lock(supportedMutex);
    return supportedCalls.size() == 2;
  }));
  {
    const std::scoped_lock lock(supportedMutex);
    TEST_CHECK(supportedCalls == (std::vector<std::string>{"token:tok-101", "activate:10,20"}));
    supportedCalls.clear();
  }

  // Hydrate dbusmenu caches before activating menu entries.
  TEST_CHECK(drainUntil(bus, [&]() {
    return !tray.menuEntries(supportedId).empty() && !tray.menuEntries(unsupportedId).empty();
  }));

  // 2. Menu entry click sends ProvideXdgActivationToken strictly before Event("clicked").
  TEST_CHECK(tray.activateMenuEntry(supportedId, 1, 202));
  TEST_CHECK(drainUntil(bus, [&]() {
    const std::scoped_lock lock(supportedMutex);
    return supportedCalls.size() == 2;
  }));
  {
    const std::scoped_lock lock(supportedMutex);
    TEST_CHECK(supportedCalls == (std::vector<std::string>{"token:tok-202", "clicked:1"}));
    supportedCalls.clear();
  }

  // 3. Zero serial skips ProvideXdgActivationToken and still dispatches Event("clicked").
  TEST_CHECK(tray.activateMenuEntry(supportedId, 1, 0));
  TEST_CHECK(drainUntil(bus, [&]() {
    const std::scoped_lock lock(supportedMutex);
    return supportedCalls.size() == 1;
  }));
  {
    const std::scoped_lock lock(supportedMutex);
    TEST_CHECK(supportedCalls == (std::vector<std::string>{"clicked:1"}));
    supportedCalls.clear();
  }

  // 4. Items without ProvideXdgActivationToken still receive Activate and Event("clicked").
  TEST_CHECK(tray.activateItem(unsupportedId, 5, 6, 303));
  TEST_CHECK(drainUntil(bus, [&]() {
    const std::scoped_lock lock(unsupportedMutex);
    return unsupportedCalls.size() == 1;
  }));
  TEST_CHECK(tray.activateMenuEntry(unsupportedId, 1, 404));
  TEST_CHECK(drainUntil(bus, [&]() {
    const std::scoped_lock lock(unsupportedMutex);
    return unsupportedCalls.size() == 2;
  }));
  {
    const std::scoped_lock lock(unsupportedMutex);
    TEST_CHECK(unsupportedCalls == (std::vector<std::string>{"activate:5,6", "clicked:1"}));
  }

  supportedConn->leaveEventLoop();
  unsupportedConn->leaveEventLoop();
}
