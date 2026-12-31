#include "core/deferred_call.h"
#include "core/timer_manager.h"
#include "dbus/session_bus.h"
#include "dbus/tray/tray_service.h"
#include "tests/test_check.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <sdbus-c++/sdbus-c++.h>
#include <string>
#include <thread>

namespace {
  constexpr auto kItemInterface = "org.kde.StatusNotifierItem";
  constexpr auto kItemPath = "/StatusNotifierItem";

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

  void drainFor(SessionBus& bus, std::chrono::milliseconds duration) {
    const auto deadline = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < deadline) {
      drainOnce(bus);
    }
  }

  std::string iconNameOf(const TrayService& tray, const std::string& busName) {
    for (const auto& item : tray.items()) {
      if (item.busName == busName) {
        return item.iconName;
      }
    }
    return {};
  }
} // namespace

int main() {
  const std::string emitterName = "org.kde.StatusNotifierItem-1001-1";
  const std::string observerName = "org.kde.StatusNotifierItem-1002-1";

  // A bridge can export the same object path on two connections in one process.
  auto emitterConnection = sdbus::createSessionBusConnection();
  emitterConnection->requestName(sdbus::ServiceName{emitterName});
  auto emitter = sdbus::createObject(*emitterConnection, sdbus::ObjectPath{kItemPath});
  std::atomic<bool> changed = false;
  emitter
      ->addVTable(sdbus::registerProperty("IconName").withGetter([&] {
        return std::string{changed ? "emitter-icon-changed" : "emitter-icon"};
      }))
      .forInterface(kItemInterface);
  emitterConnection->enterEventLoopAsync();

  // Items share the default object path and register by well-known name, as Electron and
  // libappindicator items do.
  auto observerConnection = sdbus::createSessionBusConnection();
  observerConnection->requestName(sdbus::ServiceName{observerName});
  auto observer = sdbus::createObject(*observerConnection, sdbus::ObjectPath{kItemPath});
  std::atomic<int> observerReads = 0;
  observer
      ->addVTable(sdbus::registerProperty("IconName").withGetter([&] {
        ++observerReads;
        return std::string{"observer-icon"};
      }))
      .forInterface(kItemInterface);
  observerConnection->enterEventLoopAsync();

  SessionBus bus;
  TrayService tray(bus);
  tray.start();
  runDeferredCalls();

  TEST_CHECK(drainUntil(bus, [&]() {
    return iconNameOf(tray, emitterName) == "emitter-icon" && iconNameOf(tray, observerName) == "observer-icon";
  }));
  // Let registration-time metadata retries and owner lookups finish.
  drainFor(bus, std::chrono::milliseconds(1500));

  observerReads = 0;
  changed = true;
  emitter->emitSignal("NewIcon").onInterface(kItemInterface);
  TEST_CHECK(drainUntil(bus, [&]() { return iconNameOf(tray, emitterName) == "emitter-icon-changed"; }));
  drainFor(bus, std::chrono::milliseconds(300));
  TEST_CHECK(observerReads == 0);

  emitterConnection->leaveEventLoop();
  observerConnection->leaveEventLoop();
}
