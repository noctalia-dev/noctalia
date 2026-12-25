#include "dbus/network/network_manager_service.h"
#include "dbus/system_bus.h"
#include "tests/test_check.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <sdbus-c++/sdbus-c++.h>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

namespace {

  using VariantMap = std::map<std::string, sdbus::Variant>;
  using SettingsMap = std::map<std::string, VariantMap>;

  struct ActivateCall {
    std::string connection;
    std::string device;
    std::string specificObject;
    bool operator==(const ActivateCall&) const = default;
  };

  const WiredDeviceInfo* findWired(const std::vector<WiredDeviceInfo>& devices, const std::string& path) {
    const auto it = std::ranges::find(devices, path, &WiredDeviceInfo::path);
    return it != devices.end() ? &*it : nullptr;
  }

  const sdbus::ObjectPath kRoot{"/"};
  const sdbus::ObjectPath kWifiDevice{"/org/freedesktop/NetworkManager/Devices/2"};
  const sdbus::ObjectPath kEth0Device{"/org/freedesktop/NetworkManager/Devices/7"};
  const sdbus::ObjectPath kEth1Device{"/org/freedesktop/NetworkManager/Devices/9"};
  const sdbus::ObjectPath kEth2Device{"/org/freedesktop/NetworkManager/Devices/12"};
  const sdbus::ObjectPath kVethDevice{"/org/freedesktop/NetworkManager/Devices/17"};
  const sdbus::ObjectPath kWifiActive{"/org/freedesktop/NetworkManager/ActiveConnection/10"};
  const sdbus::ObjectPath kEth0Active{"/org/freedesktop/NetworkManager/ActiveConnection/15"};
  const sdbus::ObjectPath kEth1Active{"/org/freedesktop/NetworkManager/ActiveConnection/16"};
  const sdbus::ObjectPath kEth0Ip4{"/org/freedesktop/NetworkManager/IP4Config/4"};
  const sdbus::ObjectPath kEth1Ip4{"/org/freedesktop/NetworkManager/IP4Config/6"};
  const sdbus::ObjectPath kSettingsEth0{"/org/freedesktop/NetworkManager/Settings/8"};
  const sdbus::ObjectPath kSettingsEth1{"/org/freedesktop/NetworkManager/Settings/10"};
  const sdbus::ObjectPath kSettingsEth0Preferred{"/org/freedesktop/NetworkManager/Settings/11"};
  const sdbus::ObjectPath kSettingsWifi{"/org/freedesktop/NetworkManager/Settings/20"};
  const sdbus::ObjectPath kSettingsAutoGen{"/org/freedesktop/NetworkManager/Settings/21"};
} // namespace

int main() {
  auto connection = sdbus::createSessionBusConnection(sdbus::ServiceName{"org.freedesktop.NetworkManager"});

  std::mutex stateMutex;
  bool wirelessEnabled = true;
  bool includeEth2 = false;
  bool includeAutoGen = false;
  sdbus::ObjectPath primaryConnection = kWifiActive;
  std::vector<sdbus::ObjectPath> activeConnections{kWifiActive};

  std::uint32_t eth0State = 30; // NM_DEVICE_STATE_DISCONNECTED
  bool eth0Managed = true;
  bool eth0Carrier = true;
  std::uint32_t eth0Speed = 2500;
  sdbus::ObjectPath eth0Active = kRoot;
  sdbus::ObjectPath eth0ActiveConnProfile = kSettingsEth0;
  std::string eth0ActiveId = "Wired 1";
  std::vector<sdbus::ObjectPath> eth0Available{kSettingsEth0};

  std::uint32_t eth1State = 20; // NM_DEVICE_STATE_UNAVAILABLE
  bool eth1Managed = true;
  bool eth1Carrier = false;
  std::uint32_t eth1Speed = 0;
  sdbus::ObjectPath eth1Active = kRoot;
  sdbus::ObjectPath eth1ActiveConnProfile = kSettingsEth1;
  std::string eth1ActiveId = "Office LAN";
  std::vector<sdbus::ObjectPath> eth1Available{};

  bool failPreferredProfile = false;
  std::vector<ActivateCall> activateCalls;
  int deactivateCalls = 0;
  int wifiDisconnectCalls = 0;
  int eth0DisconnectCalls = 0;
  int eth1DisconnectCalls = 0;

  auto nm = sdbus::createObject(*connection, sdbus::ObjectPath{"/org/freedesktop/NetworkManager"});
  nm->addVTable(
        sdbus::registerProperty("PrimaryConnection").withGetter([&] {
          std::scoped_lock lock(stateMutex);
          return primaryConnection;
        }),
        sdbus::registerProperty("ActiveConnections").withGetter([&] {
          std::scoped_lock lock(stateMutex);
          return activeConnections;
        }),
        sdbus::registerProperty("WirelessEnabled").withGetter([&] {
          std::scoped_lock lock(stateMutex);
          return wirelessEnabled;
        }),
        sdbus::registerProperty("State").withGetter([] { return std::uint32_t{70}; }),
        sdbus::registerProperty("Connectivity").withGetter([] { return std::uint32_t{4}; }),
        sdbus::registerMethod("GetDevices").implementedAs([&] {
          std::scoped_lock lock(stateMutex);
          std::vector<sdbus::ObjectPath> devs{kWifiDevice, kEth0Device, kEth1Device, kVethDevice};
          if (includeEth2) {
            devs.push_back(kEth2Device);
          }
          return devs;
        }),
        sdbus::registerMethod("ActivateConnection")
            .implementedAs(
                [&](const sdbus::ObjectPath& connPath, const sdbus::ObjectPath& devPath,
                    const sdbus::ObjectPath& specificPath) -> sdbus::ObjectPath {
                  std::scoped_lock lock(stateMutex);
                  activateCalls.push_back(
                      ActivateCall{
                          .connection = std::string(connPath),
                          .device = std::string(devPath),
                          .specificObject = std::string(specificPath),
                      }
                  );
                  if (devPath == kEth1Device && !eth1Carrier) {
                    throw sdbus::Error(
                        sdbus::Error::Name{"org.freedesktop.NetworkManager.UnknownDevice"}, "eth1 has no carrier"
                    );
                  }
                  if (connPath == kSettingsEth1 && devPath == kEth0Device) {
                    throw sdbus::Error(
                        sdbus::Error::Name{"org.freedesktop.NetworkManager.UnknownDevice"}, "incompatible device"
                    );
                  }
                  if (failPreferredProfile && connPath == kSettingsEth0Preferred) {
                    throw sdbus::Error(
                        sdbus::Error::Name{"org.freedesktop.NetworkManager.Failed"}, "simulated profile failure"
                    );
                  }
                  return devPath == kEth1Device ? kEth1Active : kEth0Active;
                }
            ),
        sdbus::registerMethod("DeactivateConnection").implementedAs([&](const sdbus::ObjectPath&) {
          std::scoped_lock lock(stateMutex);
          ++deactivateCalls;
        })
  ).forInterface("org.freedesktop.NetworkManager");

  auto settings = sdbus::createObject(*connection, sdbus::ObjectPath{"/org/freedesktop/NetworkManager/Settings"});
  settings
      ->addVTable(sdbus::registerMethod("ListConnections").implementedAs([&] {
        std::scoped_lock lock(stateMutex);
        std::vector<sdbus::ObjectPath> conns{kSettingsEth1, kSettingsEth0, kSettingsEth0Preferred, kSettingsWifi};
        if (includeAutoGen) {
          conns.push_back(kSettingsAutoGen);
        }
        return conns;
      }))
      .forInterface("org.freedesktop.NetworkManager.Settings");

  auto registerConnectionProfile = [&](const sdbus::ObjectPath& path, const std::string& filename,
                                       const SettingsMap& cfg, std::uint32_t flags = 0) {
    auto obj = sdbus::createObject(*connection, path);
    obj->addVTable(
           sdbus::registerProperty("Flags").withGetter([flags] { return flags; }),
           sdbus::registerProperty("Filename").withGetter([filename] { return filename; }),
           sdbus::registerMethod("GetSettings").implementedAs([cfg] { return cfg; })
    ).forInterface("org.freedesktop.NetworkManager.Settings.Connection");
    return obj;
  };

  auto connEth0 = registerConnectionProfile(
      kSettingsEth0, "/etc/NetworkManager/system-connections/wired1.nmconnection",
      SettingsMap{
          {"connection",
           VariantMap{
               {"id", sdbus::Variant{std::string{"Wired 1"}}},
               {"type", sdbus::Variant{std::string{"802-3-ethernet"}}},
               {"autoconnect-priority", sdbus::Variant{std::int32_t{-100}}},
               {"timestamp", sdbus::Variant{std::uint64_t{2000}}},
           }},
      }
  );
  auto connEth1 = registerConnectionProfile(
      kSettingsEth1, "/etc/NetworkManager/system-connections/wired2.nmconnection",
      SettingsMap{
          {"connection",
           VariantMap{
               {"id", sdbus::Variant{std::string{"Office LAN"}}},
               {"type", sdbus::Variant{std::string{"802-3-ethernet"}}},
               {"interface-name", sdbus::Variant{std::string{"eth1"}}},
               {"autoconnect-priority", sdbus::Variant{std::int32_t{-999}}},
               {"timestamp", sdbus::Variant{std::uint64_t{1000}}},
           }},
      }
  );
  auto connEth0Preferred = registerConnectionProfile(
      kSettingsEth0Preferred, "/etc/NetworkManager/system-connections/wired1-preferred.nmconnection",
      SettingsMap{
          {"connection",
           VariantMap{
               {"id", sdbus::Variant{std::string{"Wired Preferred"}}},
               {"type", sdbus::Variant{std::string{"802-3-ethernet"}}},
               {"autoconnect-priority", sdbus::Variant{std::int32_t{10}}},
               {"timestamp", sdbus::Variant{std::uint64_t{3000}}},
           }},
      }
  );
  auto connWifi = registerConnectionProfile(
      kSettingsWifi, "/etc/NetworkManager/system-connections/example-wifi.nmconnection",
      SettingsMap{
          {"connection", VariantMap{{"type", sdbus::Variant{std::string{"802-11-wireless"}}}}},
          {"802-11-wireless",
           VariantMap{
               {"ssid",
                sdbus::Variant{std::vector<std::uint8_t>{'E', 'x', 'a', 'm', 'p', 'l', 'e', 'W', 'i', 'F', 'i'}}}
           }},
      }
  );
  // NM-generated unsaved in-memory Ethernet profile (UNSAVED | NM_GENERATED, empty filename).
  auto connAutoGen = registerConnectionProfile(
      kSettingsAutoGen, "",
      SettingsMap{
          {"connection",
           VariantMap{
               {"id", sdbus::Variant{std::string{"Wired connection auto"}}},
               {"type", sdbus::Variant{std::string{"802-3-ethernet"}}},
               {"autoconnect-priority", sdbus::Variant{std::int32_t{-500}}},
           }},
      },
      0x03U
  );

  auto eth0Ip4Obj = sdbus::createObject(*connection, kEth0Ip4);
  eth0Ip4Obj
      ->addVTable(sdbus::registerProperty("AddressData").withGetter([] {
        return std::vector<VariantMap>{VariantMap{{"address", sdbus::Variant{std::string{"192.0.2.10"}}}}};
      }))
      .forInterface("org.freedesktop.NetworkManager.IP4Config");

  auto eth1Ip4Obj = sdbus::createObject(*connection, kEth1Ip4);
  eth1Ip4Obj
      ->addVTable(sdbus::registerProperty("AddressData").withGetter([] {
        return std::vector<VariantMap>{VariantMap{{"address", sdbus::Variant{std::string{"198.51.100.15"}}}}};
      }))
      .forInterface("org.freedesktop.NetworkManager.IP4Config");

  auto wifiActiveObj = sdbus::createObject(*connection, kWifiActive);
  wifiActiveObj
      ->addVTable(
          sdbus::registerProperty("Type").withGetter([] { return std::string{"802-11-wireless"}; }),
          sdbus::registerProperty("State").withGetter([] { return std::uint32_t{2}; }),
          sdbus::registerProperty("Id").withGetter([] { return std::string{"ExampleWiFi"}; }),
          sdbus::registerProperty("Connection").withGetter([&] { return kSettingsWifi; }),
          sdbus::registerProperty("Devices").withGetter([&] { return std::vector<sdbus::ObjectPath>{kWifiDevice}; })
      )
      .forInterface("org.freedesktop.NetworkManager.Connection.Active");

  auto eth0ActiveObj = sdbus::createObject(*connection, kEth0Active);
  eth0ActiveObj
      ->addVTable(
          sdbus::registerProperty("Type").withGetter([] { return std::string{"802-3-ethernet"}; }),
          sdbus::registerProperty("State").withGetter([] { return std::uint32_t{2}; }),
          sdbus::registerProperty("Id").withGetter([&] {
            std::scoped_lock lock(stateMutex);
            return eth0ActiveId;
          }),
          sdbus::registerProperty("Connection").withGetter([&] {
            std::scoped_lock lock(stateMutex);
            return eth0ActiveConnProfile;
          }),
          sdbus::registerProperty("Devices").withGetter([&] { return std::vector<sdbus::ObjectPath>{kEth0Device}; })
      )
      .forInterface("org.freedesktop.NetworkManager.Connection.Active");

  auto eth1ActiveObj = sdbus::createObject(*connection, kEth1Active);
  eth1ActiveObj
      ->addVTable(
          sdbus::registerProperty("Type").withGetter([] { return std::string{"802-3-ethernet"}; }),
          sdbus::registerProperty("State").withGetter([] { return std::uint32_t{2}; }),
          sdbus::registerProperty("Id").withGetter([&] {
            std::scoped_lock lock(stateMutex);
            return eth1ActiveId;
          }),
          sdbus::registerProperty("Connection").withGetter([&] {
            std::scoped_lock lock(stateMutex);
            return eth1ActiveConnProfile;
          }),
          sdbus::registerProperty("Devices").withGetter([&] { return std::vector<sdbus::ObjectPath>{kEth1Device}; })
      )
      .forInterface("org.freedesktop.NetworkManager.Connection.Active");

  auto wifiDev = sdbus::createObject(*connection, kWifiDevice);
  wifiDev
      ->addVTable(
          sdbus::registerProperty("DeviceType").withGetter([] { return std::uint32_t{2}; }),
          sdbus::registerProperty("Managed").withGetter([] { return true; }),
          sdbus::registerProperty("State").withGetter([] { return std::uint32_t{100}; }),
          sdbus::registerProperty("Interface").withGetter([] { return std::string{"wlan0"}; }),
          sdbus::registerProperty("ActiveConnection").withGetter([&] { return kWifiActive; }),
          sdbus::registerProperty("Ip4Config").withGetter([&] { return kRoot; }),
          sdbus::registerProperty("AvailableConnections").withGetter([] { return std::vector<sdbus::ObjectPath>{}; }),
          sdbus::registerMethod("Disconnect").implementedAs([&] {
            std::scoped_lock lock(stateMutex);
            ++wifiDisconnectCalls;
          })
      )
      .forInterface("org.freedesktop.NetworkManager.Device");
  wifiDev
      ->addVTable(
          sdbus::registerProperty("ActiveAccessPoint").withGetter([&] { return kRoot; }),
          sdbus::registerProperty("Mode").withGetter([] { return std::uint32_t{2}; }),
          sdbus::registerProperty("LastScan").withGetter([] { return std::int64_t{0}; }),
          sdbus::registerMethod("GetAccessPoints").implementedAs([] { return std::vector<sdbus::ObjectPath>{}; }),
          sdbus::registerMethod("RequestScan").implementedAs([](const VariantMap&) {})
      )
      .forInterface("org.freedesktop.NetworkManager.Device.Wireless");

  auto eth0Dev = sdbus::createObject(*connection, kEth0Device);
  eth0Dev
      ->addVTable(
          sdbus::registerProperty("DeviceType").withGetter([] { return std::uint32_t{1}; }),
          sdbus::registerProperty("Managed").withGetter([&] {
            std::scoped_lock lock(stateMutex);
            return eth0Managed;
          }),
          sdbus::registerProperty("State").withGetter([&] {
            std::scoped_lock lock(stateMutex);
            return eth0State;
          }),
          sdbus::registerProperty("Interface").withGetter([] { return std::string{"eth0"}; }),
          sdbus::registerProperty("Driver").withGetter([] { return std::string{"r8152"}; }),
          sdbus::registerProperty("HwAddress").withGetter([] { return std::string{"00:00:5E:00:53:01"}; }),
          sdbus::registerProperty("ActiveConnection").withGetter([&] {
            std::scoped_lock lock(stateMutex);
            return eth0Active;
          }),
          sdbus::registerProperty("Ip4Config").withGetter([&] { return kEth0Ip4; }),
          sdbus::registerProperty("AvailableConnections").withGetter([&] {
            std::scoped_lock lock(stateMutex);
            return eth0Available;
          }),
          sdbus::registerMethod("Disconnect").implementedAs([&] {
            std::scoped_lock lock(stateMutex);
            ++eth0DisconnectCalls;
          })
      )
      .forInterface("org.freedesktop.NetworkManager.Device");
  eth0Dev
      ->addVTable(
          sdbus::registerProperty("Carrier").withGetter([&] {
            std::scoped_lock lock(stateMutex);
            return eth0Carrier;
          }),
          sdbus::registerProperty("Speed").withGetter([&] {
            std::scoped_lock lock(stateMutex);
            return eth0Speed;
          }),
          sdbus::registerProperty("HwAddress").withGetter([] { return std::string{"00:00:5E:00:53:01"}; })
      )
      .forInterface("org.freedesktop.NetworkManager.Device.Wired");

  auto eth1Dev = sdbus::createObject(*connection, kEth1Device);
  eth1Dev
      ->addVTable(
          sdbus::registerProperty("DeviceType").withGetter([] { return std::uint32_t{1}; }),
          sdbus::registerProperty("Managed").withGetter([&] {
            std::scoped_lock lock(stateMutex);
            return eth1Managed;
          }),
          sdbus::registerProperty("State").withGetter([&] {
            std::scoped_lock lock(stateMutex);
            return eth1State;
          }),
          sdbus::registerProperty("Interface").withGetter([] { return std::string{"eth1"}; }),
          sdbus::registerProperty("Driver").withGetter([] { return std::string{"r8152"}; }),
          sdbus::registerProperty("HwAddress").withGetter([] { return std::string{"00:00:5E:00:53:02"}; }),
          sdbus::registerProperty("ActiveConnection").withGetter([&] {
            std::scoped_lock lock(stateMutex);
            return eth1Active;
          }),
          // Intentionally returns a stale IP4Config path even while unavailable (like real NM).
          sdbus::registerProperty("Ip4Config").withGetter([&] { return kEth1Ip4; }),
          sdbus::registerProperty("AvailableConnections").withGetter([&] {
            std::scoped_lock lock(stateMutex);
            return eth1Available;
          }),
          sdbus::registerMethod("Disconnect").implementedAs([&] {
            std::scoped_lock lock(stateMutex);
            ++eth1DisconnectCalls;
          })
      )
      .forInterface("org.freedesktop.NetworkManager.Device");
  eth1Dev
      ->addVTable(
          sdbus::registerProperty("Carrier").withGetter([&] {
            std::scoped_lock lock(stateMutex);
            return eth1Carrier;
          }),
          sdbus::registerProperty("Speed").withGetter([&] {
            std::scoped_lock lock(stateMutex);
            return eth1Speed;
          }),
          sdbus::registerProperty("HwAddress").withGetter([] { return std::string{"00:00:5E:00:53:02"}; })
      )
      .forInterface("org.freedesktop.NetworkManager.Device.Wired");

  auto eth2Dev = sdbus::createObject(*connection, kEth2Device);
  eth2Dev
      ->addVTable(
          sdbus::registerProperty("DeviceType").withGetter([] { return std::uint32_t{1}; }),
          sdbus::registerProperty("Managed").withGetter([] { return false; }),
          sdbus::registerProperty("State").withGetter([] { return std::uint32_t{10}; }),
          sdbus::registerProperty("Interface").withGetter([] { return std::string{"enp4s0"}; }),
          sdbus::registerProperty("HwAddress").withGetter([] { return std::string{"00:00:5E:00:53:03"}; }),
          sdbus::registerProperty("ActiveConnection").withGetter([&] { return kRoot; }),
          sdbus::registerProperty("Ip4Config").withGetter([&] { return kRoot; }),
          sdbus::registerProperty("AvailableConnections").withGetter([] { return std::vector<sdbus::ObjectPath>{}; })
      )
      .forInterface("org.freedesktop.NetworkManager.Device");
  eth2Dev
      ->addVTable(
          sdbus::registerProperty("Carrier").withGetter([] { return true; }),
          sdbus::registerProperty("Speed").withGetter([] { return std::uint32_t{1000}; })
      )
      .forInterface("org.freedesktop.NetworkManager.Device.Wired");

  auto vethDev = sdbus::createObject(*connection, kVethDevice);
  vethDev
      ->addVTable(
          sdbus::registerProperty("DeviceType").withGetter([] { return std::uint32_t{20}; }),
          sdbus::registerProperty("Managed").withGetter([] { return false; }),
          sdbus::registerProperty("State").withGetter([] { return std::uint32_t{10}; }),
          sdbus::registerProperty("Interface").withGetter([] { return std::string{"veth0"}; }),
          sdbus::registerProperty("ActiveConnection").withGetter([&] { return kRoot; }),
          sdbus::registerProperty("Ip4Config").withGetter([&] { return kRoot; }),
          sdbus::registerProperty("AvailableConnections").withGetter([] { return std::vector<sdbus::ObjectPath>{}; })
      )
      .forInterface("org.freedesktop.NetworkManager.Device");

  connection->enterEventLoopAsync();

  SystemBus bus;
  NetworkManagerService service(bus);
  int changeCount = 0;
  service.setChangeCallback([&](const NetworkState&, NetworkChangeOrigin) { ++changeCount; });

  auto wait = [&](const std::function<bool()>& ready) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!ready() && std::chrono::steady_clock::now() < deadline) {
      bus.processPendingEvents();
      std::this_thread::sleep_for(1ms);
    }
    TEST_CHECK(ready());
  };

  wait([&] { return service.hasStateSnapshot(); });
  TEST_CHECK(service.state().kind == NetworkConnectivity::Wireless);
  TEST_CHECK(service.state().connected);
  TEST_CHECK(service.canActivateWiredConnection());

  // 0. Enumerates ALL Ethernet adapters (eth0, eth1) independently of Wi-Fi and excludes wlan0/veth0.
  TEST_CHECK(service.wiredDevices().size() == 2);
  {
    const auto* d0 = findWired(service.wiredDevices(), std::string(kEth0Device));
    const auto* d1 = findWired(service.wiredDevices(), std::string(kEth1Device));
    TEST_CHECK(d0 != nullptr && d1 != nullptr);
    TEST_CHECK(d0->interfaceName == "eth0");
    TEST_CHECK(d0->hardwareAddress == "00:00:5E:00:53:01");
    TEST_CHECK(d0->status == WiredDeviceStatus::Disconnected);
    TEST_CHECK(d0->managed && d0->carrier && d0->canConnect() && !d0->canDisconnect());
    TEST_CHECK(d0->ipv4.empty()); // Not connected yet -> stale Ip4Config must not leak.
    TEST_CHECK(d0->availableProfiles.size() == 1);
    TEST_CHECK(d0->availableProfiles[0].path == std::string(kSettingsEth0));
    TEST_CHECK(d0->availableProfiles[0].name == "Wired 1");

    TEST_CHECK(d1->interfaceName == "eth1");
    TEST_CHECK(d1->hardwareAddress == "00:00:5E:00:53:02");
    TEST_CHECK(d1->status == WiredDeviceStatus::Unavailable);
    TEST_CHECK(d1->managed && !d1->carrier && !d1->canConnect() && !d1->canDisconnect());
    TEST_CHECK(d1->ipv4.empty()); // Stale Ip4Config must not be read for unavailable device.
    TEST_CHECK(d1->availableProfiles.empty());

    // Reject activating unplugged eth1 or incompatible profile on eth0.
    TEST_CHECK(!service.activateWiredDevice(std::string(kEth1Device)));
    TEST_CHECK(!service.activateWiredDevice(std::string(kEth0Device), std::string(kSettingsEth1)));
    TEST_CHECK(!service.disconnectWiredDevice(std::string(kEth0Device)));
  }

  // 1. Existing generic activateWiredConnection still targets eth0's profile without touching Wi-Fi.
  TEST_CHECK(service.activateWiredConnection());
  wait([&] {
    std::scoped_lock lock(stateMutex);
    return !activateCalls.empty();
  });
  {
    std::scoped_lock lock(stateMutex);
    TEST_CHECK(activateCalls.size() == 1);
    TEST_CHECK(
        activateCalls[0]
        == (ActivateCall{
            .connection = std::string(kSettingsEth0),
            .device = std::string(kEth0Device),
            .specificObject = "/",
        })
    );
    TEST_CHECK(deactivateCalls == 0);
    TEST_CHECK(wifiDisconnectCalls == 0);
    activateCalls.clear();
  }

  // 2. Unplugging eth0 updates wiredDevices live (carrier=false, Unavailable) and flips canActivateWiredConnection().
  const int beforeUnplug = changeCount;
  {
    std::scoped_lock lock(stateMutex);
    eth0State = 20;
    eth0Carrier = false;
    eth0Available.clear();
  }
  eth0Dev->emitSignal("PropertiesChanged")
      .onInterface("org.freedesktop.DBus.Properties")
      .withArguments(
          std::string{"org.freedesktop.NetworkManager.Device"},
          VariantMap{
              {"State", sdbus::Variant{std::uint32_t{20}}},
              {"AvailableConnections", sdbus::Variant{std::vector<sdbus::ObjectPath>{}}},
          },
          std::vector<std::string>{}
      );
  wait([&] {
    const auto* d0 = findWired(service.wiredDevices(), std::string(kEth0Device));
    return !service.canActivateWiredConnection()
        && changeCount > beforeUnplug
        && d0 != nullptr
        && d0->status == WiredDeviceStatus::Unavailable
        && !d0->carrier;
  });

  // 3. Re-plugging eth0 with two compatible profiles sorts them by priority (Settings/11 > Settings/8)
  // and falls back on activateWiredConnection().
  const int beforeReplug = changeCount;
  {
    std::scoped_lock lock(stateMutex);
    eth0State = 30;
    eth0Carrier = true;
    eth0Available = {kSettingsEth0, kSettingsEth0Preferred};
    failPreferredProfile = true;
  }
  eth0Dev->emitSignal("PropertiesChanged")
      .onInterface("org.freedesktop.DBus.Properties")
      .withArguments(
          std::string{"org.freedesktop.NetworkManager.Device.Wired"}, VariantMap{{"Carrier", sdbus::Variant{true}}},
          std::vector<std::string>{}
      );
  wait([&] {
    const auto* d0 = findWired(service.wiredDevices(), std::string(kEth0Device));
    return service.canActivateWiredConnection()
        && changeCount > beforeReplug
        && d0 != nullptr
        && d0->availableProfiles.size() == 2;
  });
  {
    const auto* d0 = findWired(service.wiredDevices(), std::string(kEth0Device));
    TEST_CHECK(d0->availableProfiles[0].path == std::string(kSettingsEth0Preferred));
    TEST_CHECK(d0->availableProfiles[0].name == "Wired Preferred");
    TEST_CHECK(d0->availableProfiles[1].path == std::string(kSettingsEth0));
    TEST_CHECK(d0->availableProfiles[1].name == "Wired 1");
  }

  TEST_CHECK(service.activateWiredConnection());
  wait([&] {
    std::scoped_lock lock(stateMutex);
    return activateCalls.size() == 2;
  });
  {
    std::scoped_lock lock(stateMutex);
    TEST_CHECK(
        activateCalls[0]
        == (ActivateCall{
            .connection = std::string(kSettingsEth0Preferred),
            .device = std::string(kEth0Device),
            .specificObject = "/",
        })
    );
    TEST_CHECK(
        activateCalls[1]
        == (ActivateCall{
            .connection = std::string(kSettingsEth0),
            .device = std::string(kEth0Device),
            .specificObject = "/",
        })
    );
    activateCalls.clear();
    failPreferredProfile = false;
  }

  // 4. eth0 becomes connected (state 100, IPv4, 2500 Mbps) while eth1 is plugged with TWO compatible profiles.
  const int beforeDual = changeCount;
  {
    std::scoped_lock lock(stateMutex);
    eth0State = 100;
    eth0Active = kEth0Active;
    eth0ActiveConnProfile = kSettingsEth0;
    eth0ActiveId = "Wired 1";
    primaryConnection = kEth0Active;
    activeConnections = {kEth0Active, kWifiActive};

    eth1State = 30;
    eth1Carrier = true;
    eth1Speed = 1000;
    eth1Available = {kSettingsEth1, kSettingsEth0}; // Both compatible with eth1
  }
  nm->emitSignal("PropertiesChanged")
      .onInterface("org.freedesktop.DBus.Properties")
      .withArguments(
          std::string{"org.freedesktop.NetworkManager"},
          VariantMap{
              {"PrimaryConnection", sdbus::Variant{kEth0Active}},
              {"ActiveConnections", sdbus::Variant{std::vector<sdbus::ObjectPath>{kEth0Active, kWifiActive}}},
          },
          std::vector<std::string>{}
      );
  wait([&] {
    const auto* d0 = findWired(service.wiredDevices(), std::string(kEth0Device));
    const auto* d1 = findWired(service.wiredDevices(), std::string(kEth1Device));
    return changeCount > beforeDual
        && service.state().kind == NetworkConnectivity::Wired
        && d0 != nullptr
        && d0->status == WiredDeviceStatus::Connected
        && d0->ipv4 == "192.0.2.10"
        && d1 != nullptr
        && d1->status == WiredDeviceStatus::Disconnected
        && d1->availableProfiles.size() == 2;
  });
  {
    const auto* d0 = findWired(service.wiredDevices(), std::string(kEth0Device));
    const auto* d1 = findWired(service.wiredDevices(), std::string(kEth1Device));
    TEST_CHECK(d0->activeProfilePath == std::string(kSettingsEth0));
    TEST_CHECK(d0->activeProfileName == "Wired 1");
    TEST_CHECK(d0->speedMbps == 2500);
    TEST_CHECK(d0->primary);
    TEST_CHECK(d0->canDisconnect() && !d0->canConnect());

    // eth1 sorts compatible profiles by priority (-100 Wired 1 > -999 Office LAN).
    TEST_CHECK(d1->availableProfiles[0].path == std::string(kSettingsEth0));
    TEST_CHECK(d1->availableProfiles[1].path == std::string(kSettingsEth1));
    TEST_CHECK(d1->canConnect() && !d1->canDisconnect());
  }

  // 5. Explicitly activating chosen profile (Office LAN) strictly on eth1 does not touch eth0 or Wi-Fi.
  const int beforeEth1Activate = changeCount;
  TEST_CHECK(service.activateWiredDevice(std::string(kEth1Device), std::string(kSettingsEth1)));
  wait([&] {
    std::scoped_lock lock(stateMutex);
    return activateCalls.size() == 1 && changeCount > beforeEth1Activate;
  });
  {
    std::scoped_lock lock(stateMutex);
    TEST_CHECK(
        activateCalls[0]
        == (ActivateCall{
            .connection = std::string(kSettingsEth1),
            .device = std::string(kEth1Device),
            .specificObject = "/",
        })
    );
    TEST_CHECK(eth0DisconnectCalls == 0);
    TEST_CHECK(eth1DisconnectCalls == 0);
    TEST_CHECK(wifiDisconnectCalls == 0);
    activateCalls.clear();
  }

  // 5b. Explicit activateWiredDevice with failing profile must NOT silently fall back to another profile.
  {
    std::scoped_lock lock(stateMutex);
    failPreferredProfile = true;
  }
  const int beforeExplicitFail = changeCount;
  TEST_CHECK(service.activateWiredDevice(std::string(kEth0Device), std::string(kSettingsEth0Preferred)));
  wait([&] {
    std::scoped_lock lock(stateMutex);
    return activateCalls.size() == 1 && changeCount > beforeExplicitFail;
  });
  {
    std::scoped_lock lock(stateMutex);
    TEST_CHECK(activateCalls.size() == 1);
    TEST_CHECK(activateCalls[0].connection == std::string(kSettingsEth0Preferred));
    TEST_CHECK(activateCalls[0].device == std::string(kEth0Device));
    activateCalls.clear();
    failPreferredProfile = false;
  }

  // 5c. NM-generated unsaved Ethernet profile announced via Settings.NewConnection appears live.
  {
    std::scoped_lock lock(stateMutex);
    includeAutoGen = true;
    eth1Available = {kSettingsEth1, kSettingsEth0, kSettingsAutoGen};
  }
  settings->emitSignal("NewConnection")
      .onInterface("org.freedesktop.NetworkManager.Settings")
      .withArguments(kSettingsAutoGen);
  wait([&] {
    const auto* d1 = findWired(service.wiredDevices(), std::string(kEth1Device));
    return d1 != nullptr && d1->availableProfiles.size() == 3;
  });
  {
    const auto* d1 = findWired(service.wiredDevices(), std::string(kEth1Device));
    TEST_CHECK(std::ranges::any_of(d1->availableProfiles, [&](const WiredProfileInfo& prof) {
      return prof.path == std::string(kSettingsAutoGen) && prof.name == "Wired connection auto";
    }));
  }

  // 6. Switching eth0 to its other compatible profile (Settings/11) targets eth0 strictly.
  TEST_CHECK(service.activateWiredDevice(std::string(kEth0Device), std::string(kSettingsEth0Preferred)));
  wait([&] {
    std::scoped_lock lock(stateMutex);
    return activateCalls.size() == 1;
  });
  {
    std::scoped_lock lock(stateMutex);
    TEST_CHECK(
        activateCalls[0]
        == (ActivateCall{
            .connection = std::string(kSettingsEth0Preferred),
            .device = std::string(kEth0Device),
            .specificObject = "/",
        })
    );
    activateCalls.clear();
  }

  // 7. Mark eth1 Connecting (state 70), then disconnect strictly eth1 -> calls eth1.Disconnect only.
  {
    std::scoped_lock lock(stateMutex);
    eth1State = 70; // IP_CONFIG -> Connecting
    eth1Active = kEth1Active;
    activeConnections = {kEth0Active, kEth1Active, kWifiActive};
  }
  eth1Dev->emitSignal("PropertiesChanged")
      .onInterface("org.freedesktop.DBus.Properties")
      .withArguments(
          std::string{"org.freedesktop.NetworkManager.Device"},
          VariantMap{{"State", sdbus::Variant{std::uint32_t{70}}}}, std::vector<std::string>{}
      );
  wait([&] {
    const auto* d1 = findWired(service.wiredDevices(), std::string(kEth1Device));
    return d1 != nullptr && d1->status == WiredDeviceStatus::Connecting && d1->canDisconnect();
  });

  TEST_CHECK(service.disconnectWiredDevice(std::string(kEth1Device)));
  wait([&] {
    std::scoped_lock lock(stateMutex);
    return eth1DisconnectCalls == 1;
  });
  {
    std::scoped_lock lock(stateMutex);
    TEST_CHECK(eth0DisconnectCalls == 0);
    TEST_CHECK(wifiDisconnectCalls == 0);
  }

  // 8. Disconnect strictly eth0 -> calls eth0.Disconnect only.
  TEST_CHECK(service.disconnectWiredDevice(std::string(kEth0Device)));
  wait([&] {
    std::scoped_lock lock(stateMutex);
    return eth0DisconnectCalls == 1;
  });
  {
    std::scoped_lock lock(stateMutex);
    TEST_CHECK(eth1DisconnectCalls == 1);
    TEST_CHECK(wifiDisconnectCalls == 0);
  }

  // 9. Hot-plugging an unmanaged Ethernet device (enp4s0) with Wi-Fi OFF still reports all 3 Ethernet devices.
  {
    std::scoped_lock lock(stateMutex);
    wirelessEnabled = false;
    includeEth2 = true;
    primaryConnection = kRoot;
    activeConnections.clear();
  }
  nm->emitSignal("DeviceAdded").onInterface("org.freedesktop.NetworkManager").withArguments(kEth2Device);
  wait([&] { return service.wiredDevices().size() == 3; });
  {
    const auto* d2 = findWired(service.wiredDevices(), std::string(kEth2Device));
    TEST_CHECK(d2 != nullptr);
    TEST_CHECK(d2->interfaceName == "enp4s0");
    TEST_CHECK(d2->status == WiredDeviceStatus::Unmanaged);
    TEST_CHECK(!d2->canConnect() && !d2->canDisconnect());
  }

  connection->leaveEventLoop();
  return 0;
}
