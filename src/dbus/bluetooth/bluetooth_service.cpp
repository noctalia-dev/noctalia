#include "dbus/bluetooth/bluetooth_service.h"

#include "core/log.h"
#include "dbus/system_bus.h"
#include "dbus/upower/upower_service.h"
#include "i18n/i18n.h"
#include "ipc/ipc_service.h"
#include "notification/notifications.h"
#include "system/rfkill_helper.h"
#include "util/string_utils.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <map>
#include <optional>
#include <sdbus-c++/IConnection.h>
#include <sdbus-c++/IProxy.h>
#include <sdbus-c++/Types.h>
#include <string_view>
#include <utility>
#include <vector>

namespace {

  constexpr Logger kLog("bluetooth");

  const sdbus::ServiceName kBluezBusName{"org.bluez"};
  const sdbus::ObjectPath kRootPath{"/"};
  constexpr auto kAdapterInterface = "org.bluez.Adapter1";
  constexpr auto kDeviceInterface = "org.bluez.Device1";
  constexpr auto kBatteryInterface = "org.bluez.Battery1";
  constexpr auto kObjectManagerInterface = "org.freedesktop.DBus.ObjectManager";
  constexpr auto kPropertiesInterface = "org.freedesktop.DBus.Properties";

  using InterfaceProps = std::map<std::string, sdbus::Variant>;
  using ObjectInterfaces = std::map<std::string, InterfaceProps>;
  using ManagedObjects = std::map<sdbus::ObjectPath, ObjectInterfaces>;

  std::optional<std::string> rejectArgs(std::string_view command, const std::string& args) {
    if (StringUtils::trim(args).empty()) {
      return std::nullopt;
    }
    return "error: " + std::string(command) + " takes no arguments\n";
  }

  template <typename T> std::optional<T> variantGet(const sdbus::Variant& value) {
    try {
      return value.get<T>();
    } catch (const sdbus::Error&) {
      return std::nullopt;
    }
  }

  BluetoothDeviceKind classifyIcon(std::string_view icon) {
    // See https://specifications.freedesktop.org/icon-naming-spec/latest/
    // BlueZ uses names like "audio-headset", "input-mouse", "phone", "computer".
    if (icon == "audio-headset") {
      return BluetoothDeviceKind::Headset;
    }
    if (icon == "audio-headphones") {
      return BluetoothDeviceKind::Headphones;
    }
    if (icon == "audio-card" || icon == "audio-speakers") {
      return BluetoothDeviceKind::Speaker;
    }
    if (icon == "input-mouse") {
      return BluetoothDeviceKind::Mouse;
    }
    if (icon == "input-keyboard") {
      return BluetoothDeviceKind::Keyboard;
    }
    if (icon == "input-gaming") {
      return BluetoothDeviceKind::Gamepad;
    }
    if (icon == "phone") {
      return BluetoothDeviceKind::Phone;
    }
    if (icon == "computer") {
      return BluetoothDeviceKind::Computer;
    }
    if (icon == "video-display") {
      return BluetoothDeviceKind::Tv;
    }
    return BluetoothDeviceKind::Unknown;
  }

  BluetoothDeviceKind classifyClass(std::uint32_t cod) {
    // Bluetooth Class of Device: bits 8-12 are Major Device Class.
    const std::uint32_t major = (cod >> 8) & 0x1FU;
    const std::uint32_t minor = (cod >> 2) & 0x3FU;
    switch (major) {
    case 0x01: // Computer
      return BluetoothDeviceKind::Computer;
    case 0x02: // Phone
      return BluetoothDeviceKind::Phone;
    case 0x04: // Audio/Video
      switch (minor) {
      case 0x01: // Wearable headset
      case 0x02: // Hands-free
        return BluetoothDeviceKind::Headset;
      case 0x06:
        return BluetoothDeviceKind::Headphones;
      case 0x05: // Loudspeaker
      case 0x07: // Portable audio
        return BluetoothDeviceKind::Speaker;
      case 0x04:
        return BluetoothDeviceKind::Microphone;
      case 0x0A: // Video display/loudspeaker
      case 0x0B: // Video display/conferencing
        return BluetoothDeviceKind::Tv;
      default:
        return BluetoothDeviceKind::Headphones;
      }
    case 0x05: // Peripheral
      switch (minor & 0x0FU) {
      case 0x01:
        return BluetoothDeviceKind::Keyboard;
      case 0x02:
        return BluetoothDeviceKind::Mouse;
      default:
        return BluetoothDeviceKind::Unknown;
      }
    case 0x07: // Wearable
      return BluetoothDeviceKind::Watch;
    case 0x08: // Toy / Gamepad
      return BluetoothDeviceKind::Gamepad;
    default:
      return BluetoothDeviceKind::Unknown;
    }
  }

  void applyRfkillState(BluetoothState& out) {
    out.rfkillSoftBlocked = isRfkillSoftBlocked(RfkillDeviceType::Bluetooth);
  }

  void readAdapterProps(const InterfaceProps& props, BluetoothState& out) {
    out.adapterPresent = true;
    if (auto it = props.find("Powered"); it != props.end()) {
      if (auto v = variantGet<bool>(it->second)) {
        out.powered = *v;
      }
    }
    bool powerStateBlocked = false;
    if (auto it = props.find("PowerState"); it != props.end()) {
      if (auto v = variantGet<std::string>(it->second)) {
        powerStateBlocked = (*v == "off-blocked");
      }
    }
    if (auto it = props.find("Discoverable"); it != props.end()) {
      if (auto v = variantGet<bool>(it->second)) {
        out.discoverable = *v;
      }
    }
    if (auto it = props.find("Pairable"); it != props.end()) {
      if (auto v = variantGet<bool>(it->second)) {
        out.pairable = *v;
      }
    }
    if (auto it = props.find("Discovering"); it != props.end()) {
      if (auto v = variantGet<bool>(it->second)) {
        out.discovering = *v;
      }
    }
    if (auto it = props.find("Alias"); it != props.end()) {
      if (auto v = variantGet<std::string>(it->second)) {
        out.adapterName = std::move(*v);
      }
    } else if (auto nameIt = props.find("Name"); nameIt != props.end()) {
      if (auto v = variantGet<std::string>(nameIt->second)) {
        out.adapterName = std::move(*v);
      }
    }
    applyRfkillState(out);
    out.rfkillSoftBlocked = out.rfkillSoftBlocked || powerStateBlocked;
  }

  void mergeDeviceProps(const InterfaceProps& props, BluetoothDeviceInfo& out) {
    const bool sawAddress = props.contains("Address");
    const bool sawAlias = props.contains("Alias");
    const bool sawName = props.contains("Name");

    if (auto it = props.find("Address"); it != props.end()) {
      if (auto v = variantGet<std::string>(it->second)) {
        out.address = std::move(*v);
      }
    }
    if (auto it = props.find("Alias"); it != props.end()) {
      if (auto v = variantGet<std::string>(it->second)) {
        out.alias = std::move(*v);
      }
    }
    if (auto it = props.find("Name"); it != props.end()) {
      if (auto v = variantGet<std::string>(it->second)) {
        const std::string trimmed = StringUtils::trim(*v);
        if (!trimmed.empty() && (out.alias.empty() || (!sawAlias && !out.hasName))) {
          out.alias = std::move(*v);
        }
      }
    }
    if (sawAddress || sawAlias || sawName) {
      if (out.alias.empty()) {
        out.hasName = false;
      } else if (sawAlias || sawName || out.hasName) {
        const std::string trimmedAlias = StringUtils::trim(out.alias);
        out.hasName = !trimmedAlias.empty() && !bluetoothAliasMatchesAddress(trimmedAlias, out.address);
      }
    }
    if (auto it = props.find("Paired"); it != props.end()) {
      if (auto v = variantGet<bool>(it->second)) {
        out.paired = *v;
      }
    }
    if (auto it = props.find("Trusted"); it != props.end()) {
      if (auto v = variantGet<bool>(it->second)) {
        out.trusted = *v;
      }
    }
    if (auto it = props.find("Connected"); it != props.end()) {
      if (auto v = variantGet<bool>(it->second)) {
        out.connected = *v;
        if (out.connected) {
          out.connecting = false;
        } else {
          out.hasBattery = false;
          out.batteryPercent = 0;
          out.batteryFromUPower = false;
        }
      }
    }
    if (auto it = props.find("RSSI"); it != props.end()) {
      if (auto v = variantGet<std::int16_t>(it->second)) {
        out.rssi = *v;
        out.hasRssi = true;
      }
    }
    BluetoothDeviceKind kindFromIcon = BluetoothDeviceKind::Unknown;
    if (auto it = props.find("Icon"); it != props.end()) {
      if (auto v = variantGet<std::string>(it->second)) {
        kindFromIcon = classifyIcon(*v);
      }
    }
    if (kindFromIcon != BluetoothDeviceKind::Unknown) {
      out.kind = kindFromIcon;
    } else if (auto it = props.find("Class"); it != props.end()) {
      if (auto v = variantGet<std::uint32_t>(it->second)) {
        const auto kindFromCod = classifyClass(*v);
        if (kindFromCod != BluetoothDeviceKind::Unknown) {
          out.kind = kindFromCod;
        }
      }
    }
    if (out.alias.empty()) {
      out.alias = out.address.empty() ? i18n::tr("control-center.bluetooth.unknown-device") : out.address;
    }
  }

  void mergeBatteryProps(const InterfaceProps& props, BluetoothDeviceInfo& out) {
    if (!out.connected) {
      out.hasBattery = false;
      out.batteryPercent = 0;
      out.batteryFromUPower = false;
      return;
    }
    if (auto it = props.find("Percentage"); it != props.end()) {
      if (auto v = variantGet<std::uint8_t>(it->second)) {
        out.hasBattery = true;
        // BlueZ's own reading wins over UPower.
        out.batteryPercent = *v;
        out.batteryFromUPower = false;
      }
    }
  }

} // namespace

bool bluetoothAliasMatchesAddress(std::string_view alias, std::string_view address) {
  if (alias.empty() || address.empty() || alias.size() != address.size()) {
    return false;
  }
  for (std::size_t i = 0; i < alias.size(); ++i) {
    const auto a = static_cast<unsigned char>(alias[i]);
    const auto b = static_cast<unsigned char>(address[i]);
    if (a == b) {
      continue;
    }
    if ((a == '-' || a == ':') && (b == '-' || b == ':')) {
      continue;
    }
    if (std::tolower(a) != std::tolower(b)) {
      return false;
    }
  }
  return true;
}

struct BluetoothService::Impl {
  BluetoothService& self;
  SystemBus& bus;
  std::unique_ptr<sdbus::IProxy> root; // ObjectManager on "/"
  std::unique_ptr<sdbus::IProxy> adapter;
  std::unordered_map<std::string, std::unique_ptr<sdbus::IProxy>> objectProxies;
  std::string adapterPath;

  Impl(BluetoothService& s, SystemBus& b) : self(s), bus(b) {}

  sdbus::IProxy* ensureObjectProxy(const std::string& path) {
    auto it = objectProxies.find(path);
    if (it != objectProxies.end()) {
      return it->second.get();
    }
    std::unique_ptr<sdbus::IProxy> proxy;
    try {
      proxy = sdbus::createProxy(bus.connection(), kBluezBusName, sdbus::ObjectPath{path});
    } catch (const sdbus::Error& e) {
      kLog.debug("proxy create failed {}: {}", path, e.what());
      return nullptr;
    }
    proxy->uponSignal("PropertiesChanged")
        .onInterface(kPropertiesInterface)
        .call([this, objectPath = path](
                  const std::string& interfaceName, const InterfaceProps& changed,
                  const std::vector<std::string>& /*invalidated*/
              ) { onPropertiesChanged(objectPath, interfaceName, changed); });
    auto* raw = proxy.get();
    objectProxies.emplace(path, std::move(proxy));
    return raw;
  }

  void dropObjectProxy(const std::string& path) { objectProxies.erase(path); }

  void onInterfacesAdded(const sdbus::ObjectPath& path, const ObjectInterfaces& interfaces) {
    bool stateDirty = false;
    bool devicesDirty = false;
    if (auto it = interfaces.find(kAdapterInterface); it != interfaces.end() && adapterPath.empty()) {
      adoptAdapter(path, it->second);
      stateDirty = true;
    }

    if (auto it = interfaces.find(kDeviceInterface); it != interfaces.end()) {
      adoptDevice(path, it->second);
      ensureObjectProxy(path);
      devicesDirty = true;
    }
    if (auto it = interfaces.find(kBatteryInterface); it != interfaces.end()) {
      if (auto* dev = self.findDevice(path)) {
        mergeBatteryProps(it->second, *dev);
        devicesDirty = true;
      }
      ensureObjectProxy(path);
    }
    if (stateDirty) {
      self.emitState();
    }
    if (devicesDirty) {
      self.emitDevices();
    }
  }

  void onInterfacesRemoved(const sdbus::ObjectPath& path, const std::vector<std::string>& interfaces) {
    bool stateDirty = false;
    bool devicesDirty = false;
    for (const auto& iface : interfaces) {
      if (iface == kAdapterInterface && std::string(path) == adapterPath) {
        adapter.reset();
        adapterPath.clear();
        self.m_state = BluetoothState{};
        stateDirty = true;
        dropObjectProxy(path);
      } else if (iface == kDeviceInterface) {
        auto& vec = self.m_devices;
        std::erase_if(vec, [&](const BluetoothDeviceInfo& d) { return d.path == std::string(path); });
        self.m_localDeviceRequests.erase(std::string(path));
        devicesDirty = true;
        dropObjectProxy(path);
      } else if (iface == kBatteryInterface) {
        if (auto* dev = self.findDevice(path)) {
          dev->hasBattery = false;
          dev->batteryPercent = 0;
          dev->batteryFromUPower = false;
          devicesDirty = true;
        }
      }
    }
    if (stateDirty) {
      self.emitState();
    }
    if (devicesDirty) {
      self.emitDevices();
    }
  }

  void
  onPropertiesChanged(const std::string& objectPath, const std::string& interfaceName, const InterfaceProps& changed) {
    if (interfaceName == kAdapterInterface && objectPath == adapterPath) {
      BluetoothState next = self.m_state;
      readAdapterProps(changed, next);
      next.adapterPresent = true;
      const bool poweredChanged = next.powered != self.m_state.powered;
      BluetoothStateChangeOrigin origin = BluetoothStateChangeOrigin::External;
      if (poweredChanged) {
        kLog.debug("adapter Powered -> {}", next.powered);
        origin = self.consumePoweredChangeOrigin(next.powered);
      }
      if (next != self.m_state) {
        self.m_state = std::move(next);
        self.emitState(origin);
      }
      if (poweredChanged) {
        if (self.m_state.powered) {
          self.requestConnectPass();
        } else {
          self.cancelConnectPass();
        }
      }
      return;
    }
    if (interfaceName == kDeviceInterface) {
      if (auto* dev = self.findDevice(objectPath)) {
        BluetoothDeviceInfo updated = *dev;
        mergeDeviceProps(changed, updated);
        if (updated != *dev) {
          // The flip is read before the move overwrites the previous value; a Connected entry in
          // the changed dict that matches the cached value (redundant BlueZ signal) stays silent.
          const bool connectedFlipped = updated.connected != dev->connected;
          *dev = std::move(updated);
          if (connectedFlipped) {
            self.notifyConnectionChange(*dev);
          }
          self.emitDevices();
        }
      }
      return;
    }
    if (interfaceName == kBatteryInterface) {
      if (auto* dev = self.findDevice(objectPath)) {
        BluetoothDeviceInfo updated = *dev;
        mergeBatteryProps(changed, updated);
        if (updated != *dev) {
          *dev = std::move(updated);
          self.emitDevices();
        }
      }
    }
  }

  void adoptAdapter(const sdbus::ObjectPath& path, const InterfaceProps& props) {
    adapterPath = path;
    try {
      adapter = sdbus::createProxy(bus.connection(), kBluezBusName, path);
    } catch (const sdbus::Error& e) {
      kLog.warn("adapter proxy failed: {}", e.what());
      adapter.reset();
    }
    ensureObjectProxy(path);
    BluetoothState next{};
    readAdapterProps(props, next);
    self.m_state = std::move(next);
  }

  void adoptDevice(const sdbus::ObjectPath& path, const InterfaceProps& props) {
    if (auto* existing = self.findDevice(path)) {
      mergeDeviceProps(props, *existing);
      return;
    }
    BluetoothDeviceInfo info;
    info.path = path;
    mergeDeviceProps(props, info);
    self.m_devices.push_back(std::move(info));
  }

  void seedFromManagedObjects(const ManagedObjects& objects) {
    for (const auto& [path, interfaces] : objects) {
      if (auto it = interfaces.find(kAdapterInterface); it != interfaces.end() && adapterPath.empty()) {
        adoptAdapter(path, it->second);
      }
    }
    for (const auto& [path, interfaces] : objects) {
      if (auto it = interfaces.find(kDeviceInterface); it != interfaces.end()) {
        adoptDevice(path, it->second);
        ensureObjectProxy(path);
        if (auto battIt = interfaces.find(kBatteryInterface); battIt != interfaces.end()) {
          if (auto* dev = self.findDevice(path)) {
            mergeBatteryProps(battIt->second, *dev);
          }
        }
      }
    }
  }

  sdbus::IProxy* deviceProxy(const std::string& path) {
    auto it = objectProxies.find(path);
    if (it != objectProxies.end()) {
      return it->second.get();
    }
    return ensureObjectProxy(path);
  }
};

BluetoothService::BluetoothService(SystemBus& bus, UPowerService* upowerService)
    : m_impl(std::make_unique<Impl>(*this, bus)), m_upowerService(upowerService) {
  m_impl->root = sdbus::createProxy(bus.connection(), kBluezBusName, kRootPath);

  m_impl->root->uponSignal("InterfacesAdded")
      .onInterface(kObjectManagerInterface)
      .call([this](const sdbus::ObjectPath& path, const ObjectInterfaces& interfaces) {
        m_impl->onInterfacesAdded(path, interfaces);
      });
  m_impl->root->uponSignal("InterfacesRemoved")
      .onInterface(kObjectManagerInterface)
      .call([this](const sdbus::ObjectPath& path, const std::vector<std::string>& interfaces) {
        m_impl->onInterfacesRemoved(path, interfaces);
      });

  refresh();
}

BluetoothService::~BluetoothService() = default;

void BluetoothService::setStateCallback(StateCallback callback) { m_stateCallback = std::move(callback); }
void BluetoothService::setDevicesCallback(DevicesCallback callback) { m_devicesCallback = std::move(callback); }

void BluetoothService::registerIpc(IpcService& ipc, const StateFeedbackCallback& stateFeedback) {
  auto setBluetooth = [this, stateFeedback](bool enabled) -> std::string {
    if (!hasStateSnapshot()) {
      return "error: bluetooth state unavailable\n";
    }
    if (!state().adapterPresent) {
      return "error: bluetooth adapter unavailable\n";
    }
    if (state().powered == enabled) {
      return "ok\n";
    }
    setPowered(enabled);
    if (stateFeedback) {
      stateFeedback(enabled);
    }
    return "ok\n";
  };

  ipc.bind(noctalia::cli::msg::bluetoothEnable, [setBluetooth](const std::string& args) -> std::string {
    if (auto err = rejectArgs("bluetooth-enable", args); err.has_value()) {
      return *err;
    }
    return setBluetooth(true);
  });

  ipc.bind(noctalia::cli::msg::bluetoothDisable, [setBluetooth](const std::string& args) -> std::string {
    if (auto err = rejectArgs("bluetooth-disable", args); err.has_value()) {
      return *err;
    }
    return setBluetooth(false);
  });

  ipc.bind(noctalia::cli::msg::bluetoothToggle, [this, setBluetooth](const std::string& args) -> std::string {
    if (auto err = rejectArgs("bluetooth-toggle", args); err.has_value()) {
      return *err;
    }
    if (!hasStateSnapshot()) {
      return "error: bluetooth state unavailable\n";
    }
    return setBluetooth(!state().powered);
  });

  ipc.bind(
      noctalia::cli::msg::bluetoothStatus,
      [this](const std::string& args) -> std::string {
        if (auto err = rejectArgs("bluetooth-status", args); err.has_value()) {
          return *err;
        }
        if (!hasStateSnapshot()) {
          return "error: bluetooth state unavailable\n";
        }
        return state().powered ? "on\n" : "off\n";
      },
      IpcService::HandlerOptions{.actionEditorVisibility = IpcService::ActionEditorVisibility::Hidden}
  );
}

void BluetoothService::refresh() {
  if (m_impl == nullptr || m_impl->root == nullptr) {
    return;
  }
  m_impl->root->callMethodAsync("GetManagedObjects")
      .onInterface(kObjectManagerInterface)
      .uponReplyInvoke([this](std::optional<sdbus::Error> err, const ManagedObjects& objects) {
        if (err.has_value()) {
          kLog.debug("GetManagedObjects failed: {}", err->what());
          return;
        }
        const BluetoothState previous = m_state;
        // `connecting` is local state BlueZ does not report; keep it so a re-sync does not hide an
        // in-flight Connect() or let the connect pass dial the same device twice.
        std::vector<std::string> connectingPaths;
        for (const auto& dev : m_devices) {
          if (dev.connecting) {
            connectingPaths.push_back(dev.path);
          }
        }
        m_devices.clear();
        m_state = BluetoothState{};
        m_impl->adapterPath.clear();
        m_impl->adapter.reset();
        m_impl->seedFromManagedObjects(objects);
        for (const auto& path : connectingPaths) {
          if (auto* dev = findDevice(path); dev != nullptr && !dev->connected) {
            dev->connecting = true;
          }
        }
        const BluetoothStateChangeOrigin origin = previous.powered != m_state.powered
            ? consumePoweredChangeOrigin(m_state.powered)
            : BluetoothStateChangeOrigin::External;
        m_hasStateSnapshot = true;
        emitState(origin);
        emitDevices();
        // Startup and resume are the only callers; a pass that is already queued or running is kept.
        if (m_state.powered) {
          requestConnectPass();
        } else {
          cancelConnectPass();
        }
      });
}

void BluetoothService::setPowered(bool enabled) {
  if (m_impl->adapter == nullptr) {
    return;
  }
  if (enabled) {
    const RfkillSwitchResult rfkillResult = setRfkillSoftBlocked(RfkillDeviceType::Bluetooth, false);
    if (rfkillResult.hardBlocked) {
      kLog.warn("setPowered: bluetooth rfkill reports a hard block");
    }
    if (!rfkillResult.success) {
      kLog.warn("setPowered: rfkill unblock failed ({}), trying BlueZ Powered anyway", rfkillResult.detail);
    }
    const bool wasSoftBlocked = m_state.rfkillSoftBlocked;
    applyRfkillState(m_state);
    if (wasSoftBlocked && !m_state.rfkillSoftBlocked) {
      emitState(BluetoothStateChangeOrigin::Noctalia);
    }
  }
  const bool changesPower = enabled != m_state.powered;
  if (changesPower) {
    m_pendingLocalPowered = enabled;
    ++m_pendingPoweredRevision;
  }
  const auto pendingRevision = m_pendingPoweredRevision;
  try {
    if (!enabled && m_state.discovering) {
      m_impl->adapter->callMethodAsync("StopDiscovery")
          .onInterface(kAdapterInterface)
          .uponReplyInvoke([](std::optional<sdbus::Error>) {}); // NOLINT(performance-unnecessary-value-param)
    }
    m_impl->adapter->setPropertyAsync("Powered")
        .onInterface(kAdapterInterface)
        .toValue(enabled)
        .uponReplyInvoke([this, enabled, changesPower, pendingRevision](std::optional<sdbus::Error> err) {
          if (err.has_value()) {
            if (changesPower && pendingRevision == m_pendingPoweredRevision && m_pendingLocalPowered == enabled) {
              m_pendingLocalPowered.reset();
            }
            kLog.warn("setPowered failed: {}", err->what());
            emitState();
          }
        });
  } catch (const sdbus::Error& e) {
    if (changesPower && pendingRevision == m_pendingPoweredRevision && m_pendingLocalPowered == enabled) {
      m_pendingLocalPowered.reset();
    }
    kLog.warn("setPowered failed: {}", e.what());
  }
}

void BluetoothService::setDiscoverable(bool enabled) {
  if (m_impl->adapter == nullptr) {
    return;
  }
  try {
    m_impl->adapter->setPropertyAsync("Discoverable")
        .onInterface(kAdapterInterface)
        .toValue(enabled)
        .uponReplyInvoke([](std::optional<sdbus::Error> err) {
          if (err.has_value()) {
            kLog.warn("setDiscoverable failed: {}", err->what());
          }
        });
  } catch (const sdbus::Error& e) {
    kLog.warn("setDiscoverable failed: {}", e.what());
  }
}

void BluetoothService::setPairable(bool enabled) {
  if (m_impl->adapter == nullptr) {
    return;
  }
  try {
    m_impl->adapter->setPropertyAsync("Pairable")
        .onInterface(kAdapterInterface)
        .toValue(enabled)
        .uponReplyInvoke([](std::optional<sdbus::Error> err) {
          if (err.has_value()) {
            kLog.warn("setPairable failed: {}", err->what());
          }
        });
  } catch (const sdbus::Error& e) {
    kLog.warn("setPairable failed: {}", e.what());
  }
}

void BluetoothService::startDiscovery() {
  if (m_impl->adapter == nullptr) {
    return;
  }
  try {
    m_impl->adapter->callMethodAsync("StartDiscovery")
        .onInterface(kAdapterInterface)
        .uponReplyInvoke([](std::optional<sdbus::Error> err) {
          if (err.has_value()) {
            kLog.warn("StartDiscovery failed: {}", err->what());
          }
        });
  } catch (const sdbus::Error& e) {
    kLog.warn("StartDiscovery dispatch failed: {}", e.what());
  }
}

void BluetoothService::stopDiscovery() {
  if (m_impl->adapter == nullptr) {
    return;
  }
  try {
    m_impl->adapter->callMethodAsync("StopDiscovery")
        .onInterface(kAdapterInterface)
        .uponReplyInvoke([](std::optional<sdbus::Error> err) {
          if (err.has_value()) {
            kLog.debug("StopDiscovery failed: {}", err->what());
          }
        });
  } catch (const sdbus::Error& e) {
    kLog.debug("StopDiscovery dispatch failed: {}", e.what());
  }
}

bool BluetoothService::connect(const std::string& devicePath) {
  m_localDeviceRequests[devicePath] = true;
  if (!dispatchConnect(devicePath, {})) {
    m_localDeviceRequests.erase(devicePath);
    return false;
  }
  return true;
}

bool BluetoothService::dispatchConnect(const std::string& devicePath, std::function<void()> onReply) {
  auto* proxy = m_impl->deviceProxy(devicePath);
  if (proxy == nullptr) {
    return false;
  }
  if (auto* dev = findDevice(devicePath)) {
    dev->connecting = true;
    emitDevices();
  }
  try {
    proxy->callMethodAsync("Connect")
        .onInterface(kDeviceInterface)
        .uponReplyInvoke([this, devicePath, onReply = std::move(onReply)](std::optional<sdbus::Error> err) {
          if (err.has_value()) {
            kLog.warn("Device.Connect failed {}: {}", devicePath, err->what());
            // Only a connect the user asked for reports failure; connect-pass misses are routine.
            const bool local = m_localDeviceRequests.erase(devicePath) > 0;
            if (auto* dev = findDevice(devicePath)) {
              dev->connecting = false;
              if (local && m_connectionNotifications) {
                notify::error(
                    i18n::tr("notifications.internal.bluetooth"),
                    i18n::tr("notifications.internal.bluetooth-connect-failed-title", "device", dev->alias),
                    err->getMessage()
                );
              }
              emitDevices();
            }
          } else {
            settleLocalDeviceRequest(devicePath);
          }
          if (onReply) {
            onReply();
          }
        });
    return true;
  } catch (const sdbus::Error& e) {
    kLog.warn("Device.Connect dispatch failed {}: {}", devicePath, e.what());
    if (auto* dev = findDevice(devicePath)) {
      dev->connecting = false;
      emitDevices();
    }
    return false;
  }
}

bool BluetoothService::disconnectDevice(const std::string& devicePath) {
  auto* proxy = m_impl->deviceProxy(devicePath);
  if (proxy == nullptr) {
    return false;
  }
  m_localDeviceRequests[devicePath] = false;
  try {
    proxy->callMethodAsync("Disconnect")
        .onInterface(kDeviceInterface)
        .uponReplyInvoke([this, devicePath](std::optional<sdbus::Error> err) {
          if (err.has_value()) {
            kLog.warn("Device.Disconnect failed {}: {}", devicePath, err->what());
            m_localDeviceRequests.erase(devicePath);
            return;
          }
          settleLocalDeviceRequest(devicePath);
        });
    return true;
  } catch (const sdbus::Error& e) {
    kLog.warn("Device.Disconnect dispatch failed {}: {}", devicePath, e.what());
    m_localDeviceRequests.erase(devicePath);
    return false;
  }
}

bool BluetoothService::pair(const std::string& devicePath) {
  auto* proxy = m_impl->deviceProxy(devicePath);
  if (proxy == nullptr) {
    return false;
  }
  if (auto* dev = findDevice(devicePath)) {
    dev->connecting = true;
    emitDevices();
  }
  m_localDeviceRequests[devicePath] = true;
  try {
    proxy->callMethodAsync("Pair")
        .onInterface(kDeviceInterface)
        .uponReplyInvoke([this, devicePath](std::optional<sdbus::Error> err) {
          // Pairing normally brings the link up before Pair() replies, so that flip has already
          // consumed the entry; a device that pairs without connecting would otherwise leave it stale.
          m_localDeviceRequests.erase(devicePath);
          if (!err.has_value()) {
            setTrusted(devicePath, true);
            return;
          }
          kLog.warn("Device.Pair failed {}: {}", devicePath, err->what());
          if (auto* dev = findDevice(devicePath)) {
            dev->connecting = false;
            emitDevices();
          }
        });
    return true;
  } catch (const sdbus::Error& e) {
    m_localDeviceRequests.erase(devicePath);
    kLog.warn("Device.Pair dispatch failed {}: {}", devicePath, e.what());
    if (auto* dev = findDevice(devicePath)) {
      dev->connecting = false;
      emitDevices();
    }
    return false;
  }
}

void BluetoothService::setTrusted(const std::string& devicePath, bool trusted) {
  auto* proxy = m_impl->deviceProxy(devicePath);
  if (proxy == nullptr) {
    return;
  }
  try {
    proxy->setPropertyAsync("Trusted")
        .onInterface(kDeviceInterface)
        .toValue(trusted)
        .uponReplyInvoke([devicePath](std::optional<sdbus::Error> err) {
          if (err.has_value()) {
            kLog.warn("setTrusted failed {}: {}", devicePath, err->what());
          }
        });
  } catch (const sdbus::Error& e) {
    kLog.warn("setTrusted failed {}: {}", devicePath, e.what());
  }
}

void BluetoothService::forget(const std::string& devicePath) {
  if (m_impl->adapter == nullptr) {
    return;
  }
  // Removing a connected device drops its link first; InterfacesRemoved clears the entry.
  if (const auto* dev = findDevice(devicePath); dev != nullptr && dev->connected) {
    m_localDeviceRequests[devicePath] = false;
  }
  try {
    m_impl->adapter->callMethodAsync("RemoveDevice")
        .onInterface(kAdapterInterface)
        .withArguments(sdbus::ObjectPath{devicePath})
        .uponReplyInvoke([this, devicePath](std::optional<sdbus::Error> err) {
          if (err.has_value()) {
            kLog.warn("RemoveDevice failed {}: {}", devicePath, err->what());
            m_localDeviceRequests.erase(devicePath);
          }
        });
  } catch (const sdbus::Error& e) {
    kLog.warn("RemoveDevice dispatch failed {}: {}", devicePath, e.what());
    m_localDeviceRequests.erase(devicePath);
  }
}

BluetoothDeviceInfo* BluetoothService::findDevice(const std::string& path) {
  auto it = std::ranges::find(m_devices, path, &BluetoothDeviceInfo::path);
  return it == m_devices.end() ? nullptr : &*it;
}

void BluetoothService::notifyConnectionChange(const BluetoothDeviceInfo& dev) {
  // Consumed even with notifications off so a later toggle does not inherit stale entries.
  if (auto it = m_localDeviceRequests.find(dev.path);
      it != m_localDeviceRequests.end() && it->second == dev.connected) {
    m_localDeviceRequests.erase(it);
    return;
  }
  if (!m_connectionNotifications) {
    return;
  }
  // Powering the adapter off (here, rfkill, another tool) drops every link at once; BlueZ may report
  // the drops before or after Powered=false, and the pending local request covers the former.
  if (!dev.connected && (!m_state.powered || m_pendingLocalPowered == false)) {
    return;
  }
  const char* titleKey = dev.connected ? "notifications.internal.bluetooth-connected-title"
                                       : "notifications.internal.bluetooth-disconnected-title";
  notify::info(i18n::tr("notifications.internal.bluetooth"), i18n::tr(titleKey, "device", dev.alias), "");
}

void BluetoothService::settleLocalDeviceRequest(const std::string& devicePath) {
  auto it = m_localDeviceRequests.find(devicePath);
  if (it == m_localDeviceRequests.end()) {
    return;
  }
  // Already at the target on a successful reply: the flip either consumed the entry already or will
  // never come (device was in that state before the request).
  const auto* dev = findDevice(devicePath);
  if (dev == nullptr || dev->connected == it->second) {
    m_localDeviceRequests.erase(it);
  }
}

BluetoothStateChangeOrigin BluetoothService::consumePoweredChangeOrigin(bool powered) {
  if (!m_pendingLocalPowered.has_value()) {
    return BluetoothStateChangeOrigin::External;
  }
  const bool matchesLocalRequest = *m_pendingLocalPowered == powered;
  m_pendingLocalPowered.reset();
  return matchesLocalRequest ? BluetoothStateChangeOrigin::Noctalia : BluetoothStateChangeOrigin::External;
}

void BluetoothService::setConnectWhenEnabled(bool enabled) {
  m_connectWhenEnabled = enabled;
  if (!enabled) {
    cancelConnectPass();
  }
}

void BluetoothService::setConnectionNotifications(bool enabled) { m_connectionNotifications = enabled; }

void BluetoothService::requestConnectPass() {
  if (!m_connectWhenEnabled || !m_state.powered || m_connectPassActive) {
    return;
  }
  m_connectPassActive = true;
  // The controller is not ready to connect the instant Powered flips.
  m_connectPassTimer.start(std::chrono::seconds(2), [this] { startConnectPass(); });
}

void BluetoothService::cancelConnectPass() {
  m_connectPassTimer.stop();
  m_connectQueue.clear();
  m_connectPassActive = false;
  // Replies to Connect() calls already sent must not advance a newer pass.
  ++m_connectPassGeneration;
}

void BluetoothService::startConnectPass() {
  if (!m_state.powered) {
    cancelConnectPass();
    return;
  }
  m_connectQueue.clear();
  for (const auto& dev : m_devices) {
    m_connectQueue.push_back(dev.path);
  }
  connectNextQueued();
}

void BluetoothService::connectNextQueued() {
  while (!m_connectQueue.empty()) {
    const std::string path = std::move(m_connectQueue.front());
    m_connectQueue.pop_front();
    // Re-checked per step: a device may have reconnected itself or been connected manually while
    // earlier entries were paging.
    const auto* dev = findDevice(path);
    if (dev == nullptr || !dev->paired || !dev->trusted || dev->connected || dev->connecting) {
      continue;
    }
    const std::uint64_t generation = m_connectPassGeneration;
    if (dispatchConnect(path, [this, generation] {
          if (generation == m_connectPassGeneration) {
            connectNextQueued();
          }
        })) {
      return;
    }
  }
  m_connectPassActive = false;
}

void BluetoothService::emitState(BluetoothStateChangeOrigin origin) {
  if (m_stateCallback) {
    m_stateCallback(m_state, origin);
  }
}

void BluetoothService::emitDevices() {
  // Merged on emit so devices adopted between UPower ticks pick up their battery.
  applyUPowerBattery();
  if (m_devicesCallback) {
    m_devicesCallback(m_devices);
  }
}

void BluetoothService::refreshBatteryFromUPower() {
  if (applyUPowerBattery() && m_devicesCallback) {
    m_devicesCallback(m_devices);
  }
}

bool BluetoothService::applyUPowerBattery() {
  if (m_upowerService == nullptr) {
    return false;
  }

  bool hasChange = false;
  for (auto& device : m_devices) {
    const bool fromBluez = device.hasBattery && !device.batteryFromUPower;
    if (!device.connected || fromBluez || device.address.empty()) {
      continue;
    }

    const auto* info = m_upowerService->peripheralBatteryForSerial(device.address);
    if (info != nullptr) {
      const auto percent = static_cast<std::uint8_t>(std::clamp(std::lround(info->state.percentage), 0L, 100L));
      if (!device.hasBattery || device.batteryPercent != percent) {
        device.hasBattery = true;
        device.batteryPercent = percent;
        device.batteryFromUPower = true;
        hasChange = true;
        kLog.debug("upower battery {} -> {}%", device.address, percent);
      }
    } else if (device.batteryFromUPower) {
      device.hasBattery = false;
      device.batteryPercent = 0;
      device.batteryFromUPower = false;
      hasChange = true;
      kLog.debug("upower battery {} gone", device.address);
    }
  }

  return hasChange;
}
