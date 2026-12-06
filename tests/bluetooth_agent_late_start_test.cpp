#include "dbus/bluetooth/bluetooth_agent.h"
#include "dbus/system_bus.h"
#include "tests/test_check.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <sdbus-c++/sdbus-c++.h>
#include <string>
#include <thread>

using namespace std::chrono_literals;

int main() {
  SystemBus client;
  BluetoothAgent bluetooth(client);
  client.processPendingEvents();
  TEST_CHECK(!client.nameHasOwner("org.bluez"));

  auto wait = [&](const std::function<bool()>& ready) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!ready() && std::chrono::steady_clock::now() < deadline) {
      client.processPendingEvents();
      std::this_thread::sleep_for(1ms);
    }
    TEST_CHECK(ready());
  };

  // BlueZ appears after the agent was constructed.
  auto server = sdbus::createSystemBusConnection();
  std::atomic<int> registrations{0};
  std::atomic<int> defaultRequests{0};
  auto bluez = sdbus::createObject(*server, sdbus::ObjectPath{"/org/bluez"});
  bluez
      ->addVTable(
          sdbus::registerMethod("RegisterAgent").implementedAs([&](const sdbus::ObjectPath&, const std::string&) {
            ++registrations;
          }),
          sdbus::registerMethod("RequestDefaultAgent").implementedAs([&](const sdbus::ObjectPath&) {
            ++defaultRequests;
          }),
          sdbus::registerMethod("UnregisterAgent").implementedAs([](const sdbus::ObjectPath&) {})
      )
      .forInterface("org.bluez.AgentManager1");
  server->enterEventLoopAsync();
  server->requestName(sdbus::ServiceName{"org.bluez"});
  wait([&] { return defaultRequests.load() == 1; });
  TEST_CHECK(registrations.load() == 1);

  // A BlueZ restart registers the agent again.
  server->releaseName(sdbus::ServiceName{"org.bluez"});
  server->requestName(sdbus::ServiceName{"org.bluez"});
  wait([&] { return defaultRequests.load() == 2; });
  TEST_CHECK(registrations.load() == 2);

  server->releaseName(sdbus::ServiceName{"org.bluez"});
  server->leaveEventLoop();
  return 0;
}
