#include "dbus/bluetooth/bluetooth_service.h"
#include "dbus/system_bus.h"
#include "tests/test_check.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <sdbus-c++/sdbus-c++.h>
#include <semaphore>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

int main() {
  // Unit checks for MAC-address alias detection used to identify unnamed BlueZ devices.
  TEST_CHECK(bluetoothAliasMatchesAddress("00-11-22-33-44-55", "00:11:22:33:44:55"));
  TEST_CHECK(bluetoothAliasMatchesAddress("aa:bb:cc:dd:ee:ff", "AA:BB:CC:DD:EE:FF"));
  TEST_CHECK(bluetoothAliasMatchesAddress("73-2f-ef-7c-7d-58", "73:2F:EF:7C:7D:58"));
  TEST_CHECK(!bluetoothAliasMatchesAddress("Headphones", "00:11:22:33:44:55"));
  TEST_CHECK(!bluetoothAliasMatchesAddress("00-11-22-33-44-56", "00:11:22:33:44:55"));
  TEST_CHECK(!bluetoothAliasMatchesAddress("", "00:11:22:33:44:55"));
  TEST_CHECK(!bluetoothAliasMatchesAddress("00-11-22-33-44-55", ""));

  using Props = std::map<std::string, sdbus::Variant>;
  auto connection = sdbus::createSessionBusConnection(sdbus::ServiceName{"org.bluez"});
  auto root = sdbus::createObject(*connection, sdbus::ObjectPath{"/"});
  root->addObjectManager();
  auto adapter = sdbus::createObject(*connection, sdbus::ObjectPath{"/org/bluez/hci0"});
  const sdbus::ObjectPath devicePath{"/org/bluez/hci0/dev_00_11_22_33_44_55"};
  auto device = sdbus::createObject(*connection, devicePath);
  const sdbus::ObjectPath unnamedMacPath{"/org/bluez/hci0/dev_AA_BB_CC_DD_EE_FF"};
  auto unnamedMacDevice = sdbus::createObject(*connection, unnamedMacPath);
  const sdbus::ObjectPath namedPath{"/org/bluez/hci0/dev_11_22_33_44_55_66"};
  auto namedDevice = sdbus::createObject(*connection, namedPath);
  std::atomic<int> writes = 0;
  std::counting_semaphore<7> replies{0};
  auto delayedSetter = [&](bool) {
    // Timing out here means a property setter dispatched synchronously and waited for this reply.
    const bool released = replies.try_acquire_for(10s);
    TEST_CHECK(released);
    const int request = ++writes;
    if (request == 5 || request == 7) {
      throw sdbus::Error(sdbus::Error::Name{"org.bluez.Error.Failed"}, "Test property failure");
    }
  };
  adapter
      ->addVTable(
          sdbus::registerProperty("Powered").withGetter([] { return true; }).withSetter(delayedSetter),
          sdbus::registerProperty("Discoverable").withGetter([] { return false; }).withSetter(delayedSetter),
          sdbus::registerProperty("Pairable").withGetter([] { return true; }).withSetter(delayedSetter)
      )
      .forInterface("org.bluez.Adapter1");
  device
      ->addVTable(
          sdbus::registerProperty("Address").withGetter([] { return std::string{"00:11:22:33:44:55"}; }),
          sdbus::registerProperty("Trusted").withGetter([] { return false; }).withSetter(delayedSetter)
      )
      .forInterface("org.bluez.Device1");
  unnamedMacDevice
      ->addVTable(
          sdbus::registerProperty("Address").withGetter([] { return std::string{"AA:BB:CC:DD:EE:FF"}; }),
          sdbus::registerProperty("Alias").withGetter([] { return std::string{"AA-BB-CC-DD-EE-FF"}; })
      )
      .forInterface("org.bluez.Device1");
  namedDevice
      ->addVTable(
          sdbus::registerProperty("Address").withGetter([] { return std::string{"11:22:33:44:55:66"}; }),
          sdbus::registerProperty("Alias").withGetter([] { return std::string{"Desk Headphones"}; }),
          sdbus::registerProperty("Name").withGetter([] { return std::string{"Desk Headphones"}; })
      )
      .forInterface("org.bluez.Device1");
  connection->enterEventLoopAsync();
  SystemBus bus;
  BluetoothService service(bus, nullptr);
  auto wait = [&](const std::function<bool()>& ready) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!ready() && std::chrono::steady_clock::now() < deadline) {
      bus.processPendingEvents();
      std::this_thread::sleep_for(1ms);
    }
    TEST_CHECK(ready());
  };
  wait([&] { return service.hasStateSnapshot() && service.devices().size() == 3; });

  auto findByPath = [&](const std::string& path) -> const BluetoothDeviceInfo* {
    const auto& devs = service.devices();
    auto it = std::ranges::find_if(devs, [&](const BluetoothDeviceInfo& d) { return d.path == path; });
    return it == devs.end() ? nullptr : &(*it);
  };
  // Device without Name/Alias and device with MAC-only Alias both start unnamed; named device hasName.
  TEST_CHECK(findByPath(devicePath) != nullptr && !findByPath(devicePath)->hasName);
  TEST_CHECK(findByPath(unnamedMacPath) != nullptr && !findByPath(unnamedMacPath)->hasName);
  TEST_CHECK(findByPath(namedPath) != nullptr && findByPath(namedPath)->hasName);

  // RSSI updates alone must keep an unnamed device unnamed, while a late Name/Alias flips hasName to true.
  unnamedMacDevice->emitSignal("PropertiesChanged")
      .onInterface("org.freedesktop.DBus.Properties")
      .withArguments(
          std::string{"org.bluez.Device1"}, Props{{"RSSI", sdbus::Variant{static_cast<std::int16_t>(-58)}}},
          std::vector<std::string>{}
      );
  wait([&] {
    const auto* d = findByPath(unnamedMacPath);
    return d != nullptr && d->hasRssi && d->rssi == -58;
  });
  TEST_CHECK(!findByPath(unnamedMacPath)->hasName);

  unnamedMacDevice->emitSignal("PropertiesChanged")
      .onInterface("org.freedesktop.DBus.Properties")
      .withArguments(
          std::string{"org.bluez.Device1"}, Props{{"Name", sdbus::Variant{std::string{"Travel Buds"}}}},
          std::vector<std::string>{}
      );
  wait([&] {
    const auto* d = findByPath(unnamedMacPath);
    return d != nullptr && d->hasName && d->alias == "Travel Buds";
  });

  // Replies stay withheld until all four setters have returned. The server timeout
  // only guards against deadlock if a setter becomes synchronous again.
  service.setPowered(false);
  service.setDiscoverable(true);
  service.setPairable(false);
  service.setTrusted(devicePath, true);
  TEST_CHECK(writes == 0);
  replies.release(4);
  TEST_CHECK(service.state().powered);
  wait([&] { return writes == 4; });

  int stateChanges = 0;
  auto lastOrigin = BluetoothStateChangeOrigin::External;
  service.setStateCallback([&](const BluetoothState&, BluetoothStateChangeOrigin origin) {
    ++stateChanges;
    lastOrigin = origin;
  });
  auto emitPowered = [&](bool powered) {
    adapter->emitSignal("PropertiesChanged")
        .onInterface("org.freedesktop.DBus.Properties")
        .withArguments(
            std::string{"org.bluez.Adapter1"}, Props{{"Powered", sdbus::Variant{powered}}}, std::vector<std::string>{}
        );
    wait([&] { return service.state().powered == powered; });
  };
  emitPowered(false);
  TEST_CHECK(lastOrigin == BluetoothStateChangeOrigin::Noctalia);
  emitPowered(true);
  TEST_CHECK(lastOrigin == BluetoothStateChangeOrigin::External);

  // An earlier failure must not clear a newer request for the same power state.
  const int beforeRepeatedRequest = stateChanges;
  service.setPowered(false);
  service.setPowered(false);
  replies.release();
  wait([&] { return writes == 5 && stateChanges > beforeRepeatedRequest; });
  replies.release();
  wait([&] { return writes == 6; });
  emitPowered(false);
  TEST_CHECK(lastOrigin == BluetoothStateChangeOrigin::Noctalia);
  emitPowered(true);

  // A failed local request must not mislabel the next external power change.
  const int previousChanges = stateChanges;
  service.setPowered(false);
  replies.release();
  wait([&] { return writes == 7 && stateChanges > previousChanges; });
  TEST_CHECK(service.state().powered);
  emitPowered(false);
  TEST_CHECK(lastOrigin == BluetoothStateChangeOrigin::External);
  connection->leaveEventLoop();
}
