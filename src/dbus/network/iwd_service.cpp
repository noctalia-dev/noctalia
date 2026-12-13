#include "dbus/network/iwd_service.h"

#include "core/log.h"
#include "dbus/network/iwd_diagnostics.h"
#include "dbus/network/iwd_secret_agent.h"
#include "dbus/system_bus.h"
#include "net/link_monitor.h"
#include "system/rfkill_helper.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <sdbus-c++/IProxy.h>
#include <sdbus-c++/Types.h>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace {

  constexpr Logger kLog("iwd");

  const sdbus::ServiceName kIwdBusName{"net.connman.iwd"};
  const sdbus::ObjectPath kRootPath{"/"};
  constexpr auto kDeviceInterface = "net.connman.iwd.Device";
  constexpr auto kStationInterface = "net.connman.iwd.Station";
  constexpr auto kStationDiagnosticInterface = "net.connman.iwd.StationDiagnostic";
  constexpr auto kNetworkInterface = "net.connman.iwd.Network";
  constexpr auto kKnownNetworkInterface = "net.connman.iwd.KnownNetwork";
  constexpr auto kObjectManagerInterface = "org.freedesktop.DBus.ObjectManager";

  using VariantMap = std::map<std::string, sdbus::Variant>;
  using ObjectInterfaces = std::map<std::string, VariantMap>;
  using ManagedObjects = std::map<sdbus::ObjectPath, ObjectInterfaces>;
  using OrderedNetwork = sdbus::Struct<sdbus::ObjectPath, std::int16_t>;

  template <typename T> std::optional<T> variantGet(const sdbus::Variant& value) {
    try {
      return value.get<T>();
    } catch (const sdbus::Error&) {
      return std::nullopt;
    }
  }

  constexpr auto kPropertiesInterface = "org.freedesktop.DBus.Properties";

  std::uint8_t signalFromIwdStrength(std::int16_t centiDbm) { return iwd_diagnostics::signalToPercent(centiDbm / 100); }

  std::optional<std::string> stringProp(const VariantMap& props, std::string_view name) {
    const auto it = props.find(std::string{name});
    if (it == props.end()) {
      return std::nullopt;
    }
    return variantGet<std::string>(it->second);
  }

  std::optional<bool> boolProp(const VariantMap& props, std::string_view name) {
    const auto it = props.find(std::string{name});
    if (it == props.end()) {
      return std::nullopt;
    }
    return variantGet<bool>(it->second);
  }

  std::optional<sdbus::ObjectPath> objectPathProp(const VariantMap& props, std::string_view name) {
    const auto it = props.find(std::string{name});
    if (it == props.end()) {
      return std::nullopt;
    }
    return variantGet<sdbus::ObjectPath>(it->second);
  }

  bool isRootPath(const sdbus::ObjectPath& path) { return std::string(path) == "/"; }

} // namespace

IwdService::IwdService(SystemBus& bus) : m_bus(bus) {
  if (!bus.nameHasOwner("net.connman.iwd")) {
    throw sdbus::Error(
        sdbus::Error::Name{"org.freedesktop.DBus.Error.ServiceUnknown"},
        "The name net.connman.iwd was not provided by any .service files"
    );
  }

  m_iwd = sdbus::createProxy(m_bus.connection(), kIwdBusName, kRootPath);
  m_iwd->uponSignal("InterfacesAdded")
      .onInterface(kObjectManagerInterface)
      .call([this](const sdbus::ObjectPath&, const ObjectInterfaces&) { refresh(); });
  m_iwd->uponSignal("InterfacesRemoved")
      .onInterface(kObjectManagerInterface)
      .call([this](const sdbus::ObjectPath&, const std::vector<std::string>&) { refresh(); });

  try {
    m_links = std::make_unique<LinkMonitor>();
    m_links->setChangeCallback([this]() { reapplyLinkState(); });
  } catch (const std::system_error& e) {
    kLog.warn("link monitor unavailable, wired links will not be reported: {}", e.what());
  }

  refresh();
}

IwdService::~IwdService() = default;

void IwdService::setChangeCallback(ChangeCallback callback) { m_changeCallback = std::move(callback); }

void IwdService::setSecretAgent(IwdSecretAgent* agent) {
  m_secretAgent = agent;
  if (m_secretAgent != nullptr) {
    m_secretAgent->setRequestCallback([this](const IwdSecretAgent::SecretRequest& request) {
      (void)request;
      if (!m_pendingPsk.empty()) {
        m_secretAgent->submitSecret(m_pendingPsk);
        m_pendingPsk.clear();
      } else {
        m_secretAgent->cancelSecret();
      }
    });
  }
}

void IwdService::subscribeObject(const std::string& path, const ObjectInterfaces& interfaces) {
  if (m_objectProxies.contains(path)) {
    return;
  }
  if (!interfaces.contains(kDeviceInterface)
      && !interfaces.contains(kStationInterface)
      && !interfaces.contains(kNetworkInterface)
      && !interfaces.contains(kKnownNetworkInterface)) {
    return;
  }

  try {
    auto proxy = sdbus::createProxy(m_bus.connection(), kIwdBusName, sdbus::ObjectPath{path});
    proxy->uponSignal("PropertiesChanged")
        .onInterface(kPropertiesInterface)
        .call([this](const std::string& interfaceName, const VariantMap&, const std::vector<std::string>&) {
          if (interfaceName == kDeviceInterface
              || interfaceName == kStationInterface
              || interfaceName == kNetworkInterface
              || interfaceName == kKnownNetworkInterface) {
            refresh();
          }
        });
    m_objectProxies.emplace(path, std::move(proxy));
  } catch (const sdbus::Error& e) {
    kLog.debug("failed to subscribe IWD object {}: {}", path, e.what());
  }
}

void IwdService::refresh() {
  if (m_refreshInFlight) {
    m_refreshQueued = true;
    return;
  }
  m_refreshInFlight = true;

  ManagedObjects objects;
  try {
    m_iwd->callMethod("GetManagedObjects").onInterface(kObjectManagerInterface).storeResultsTo(objects);
  } catch (const sdbus::Error& e) {
    kLog.warn("GetManagedObjects failed: {}", e.what());
    m_refreshInFlight = false;
    return;
  }

  NetworkState next;
  std::vector<AccessPointInfo> aps;
  std::vector<std::string> liveObjects;
  m_knownNetworks.clear();
  m_deviceNames.clear();

  for (const auto& [path, interfaces] : objects) {
    const std::string pathString = std::string(path);
    subscribeObject(pathString, interfaces);
    liveObjects.push_back(pathString);

    if (const auto it = interfaces.find(kDeviceInterface); it != interfaces.end()) {
      const auto name = stringProp(it->second, "Name").value_or("");
      const auto powered = boolProp(it->second, "Powered").value_or(true);
      next.wirelessEnabled = next.wirelessEnabled || powered;
      if (!name.empty()) {
        m_deviceNames[std::string(path)] = name;
      }
    }
    if (const auto it = interfaces.find(kKnownNetworkInterface); it != interfaces.end()) {
      if (auto name = stringProp(it->second, "Name"); name.has_value() && !name->empty()) {
        m_knownNetworks[*name] = std::string(path);
      }
    }
  }

  for (auto it = m_objectProxies.begin(); it != m_objectProxies.end();) {
    if (std::ranges::find(liveObjects, it->first) == liveObjects.end()) {
      it = m_objectProxies.erase(it);
    } else {
      ++it;
    }
  }

  for (const auto& [stationPath, interfaces] : objects) {
    const auto stationIt = interfaces.find(kStationInterface);
    if (stationIt == interfaces.end()) {
      continue;
    }

    auto stationProxy = sdbus::createProxy(m_bus.connection(), kIwdBusName, stationPath);
    const auto state = stringProp(stationIt->second, "State").value_or("");
    const bool connected = state == "connected";
    const bool connecting = state == "connecting" || state == "associating" || state == "authenticating";
    next.scanning = next.scanning || boolProp(stationIt->second, "Scanning").value_or(false);

    std::string connectedNetworkPath;
    if (auto connectedNetwork = objectPathProp(stationIt->second, "ConnectedNetwork");
        connectedNetwork.has_value() && !isRootPath(*connectedNetwork)) {
      connectedNetworkPath = std::string(*connectedNetwork);
    }

    if (connected || connecting) {
      next.kind = NetworkConnectivity::Wireless;
      next.connected = connected;
      next.resolving = connecting;
      next.interfaceName = m_deviceNames[std::string(stationPath)];
    }

    std::vector<OrderedNetwork> orderedNetworks;
    try {
      stationProxy->callMethod("GetOrderedNetworks").onInterface(kStationInterface).storeResultsTo(orderedNetworks);
    } catch (const sdbus::Error& e) {
      kLog.debug("GetOrderedNetworks failed on {}: {}", std::string(stationPath), e.what());
    }

    for (const auto& [networkPath, signal] : orderedNetworks) {
      const auto objectIt = objects.find(networkPath);
      if (objectIt == objects.end()) {
        continue;
      }
      const auto networkIt = objectIt->second.find(kNetworkInterface);
      if (networkIt == objectIt->second.end()) {
        continue;
      }

      const auto ssid = stringProp(networkIt->second, "Name").value_or("");
      if (ssid.empty()) {
        continue;
      }
      const auto type = stringProp(networkIt->second, "Type").value_or("");
      const bool active = boolProp(networkIt->second, "Connected").value_or(false)
          || (!connectedNetworkPath.empty() && connectedNetworkPath == std::string(networkPath));
      const std::uint8_t strength = signalFromIwdStrength(signal);

      auto existing = std::ranges::find(aps, ssid, &AccessPointInfo::ssid);
      if (existing != aps.end()) {
        existing->strength = std::max(existing->strength, strength);
        existing->active = existing->active || active;
        existing->secured = existing->secured || type != "open";
      } else {
        AccessPointInfo ap;
        ap.path = std::string(networkPath);
        ap.devicePath = std::string(stationPath);
        ap.ssid = ssid;
        ap.strength = strength;
        ap.secured = type != "open";
        ap.active = active;
        aps.push_back(std::move(ap));
      }

      if (active) {
        next.ssid = ssid;
        next.signalStrength = std::max(next.signalStrength, strength);
      }
    }

    if (connected) {
      try {
        VariantMap diagnostics;
        stationProxy->callMethod("GetDiagnostics").onInterface(kStationDiagnosticInterface).storeResultsTo(diagnostics);
        iwd_diagnostics::applyStationDiagnostics(next, diagnostics);
      } catch (const sdbus::Error& e) {
        kLog.debug("GetDiagnostics failed on {}: {}", std::string(stationPath), e.what());
      }
    }
  }

  std::ranges::sort(aps, [](const AccessPointInfo& a, const AccessPointInfo& b) {
    if (a.active != b.active) {
      return a.active > b.active;
    }
    return a.strength > b.strength;
  });

  m_iwdState = next;
  applyLinkState(next);

  m_accessPoints = std::move(aps);
  emitChangedIfNeeded(std::move(next));

  m_refreshInFlight = false;
  if (m_refreshQueued) {
    m_refreshQueued = false;
    refresh();
  }
}

void IwdService::requestScan() {
  for (const auto& [stationPath, ifname] : m_deviceNames) {
    (void)ifname;
    try {
      auto station = sdbus::createProxy(m_bus.connection(), kIwdBusName, sdbus::ObjectPath{stationPath});
      station->callMethod("Scan").onInterface(kStationInterface);
    } catch (const sdbus::Error& e) {
      kLog.debug("Scan failed on {}: {}", stationPath, e.what());
    }
  }
  refresh();
}

bool IwdService::activateAccessPoint(const AccessPointInfo& ap) {
  try {
    // Starting a new connect supersedes any previous in-flight one.
    m_connectProxy = sdbus::createProxy(m_bus.connection(), kIwdBusName, sdbus::ObjectPath{ap.path});
    m_connectProxy->callMethodAsync("Connect")
        .onInterface(kNetworkInterface)
        .uponReplyInvoke([this, ssid = ap.ssid](std::optional<sdbus::Error> error) {
          // consumed by the agent, or abandoned, never keep it around
          m_pendingPsk.clear();
          if (error) {
            kLog.warn("Connect failed for {}: {}", ssid, error->what());
          }
          refresh();
        });
    // dispatched; real result arrives via the change callback
    return true;
  } catch (const sdbus::Error& e) {
    m_pendingPsk.clear();
    kLog.warn("Connect dispatch failed for {}: {}", ap.ssid, e.what());
    return false;
  }
}

bool IwdService::activateAccessPoint(const AccessPointInfo& ap, const std::string& psk) {
  if (psk.empty()) {
    return activateAccessPoint(ap);
  }
  if (m_secretAgent == nullptr) {
    kLog.warn("IWD secret agent not available; cannot connect to secured network");
    return false;
  }
  // Store the PSK for the agent to submit when RequestPassphrase is called
  m_pendingPsk = psk;
  return activateAccessPoint(ap);
}

bool IwdService::canDisconnect() const noexcept {
  // iwd cannot take a wired link down, and the program that configures that
  // link can be any program. Thus this backend does not disconnect it.
  return m_state.kind != NetworkConnectivity::Wired;
}

PollSource* IwdService::pollSource() noexcept { return m_links.get(); }

void IwdService::reapplyLinkState() {
  // A link change does not change what iwd reports. Thus start from the last
  // iwd snapshot, not from a full refresh with its synchronous D-Bus calls.
  if (!m_hasStateSnapshot) {
    return;
  }
  NetworkState next = m_iwdState;
  applyLinkState(next);
  emitChangedIfNeeded(std::move(next));
}

void IwdService::applyLinkState(NetworkState& next) const {
  if (m_links == nullptr) {
    return;
  }

  // A wired link only displaces Wi-Fi once it can actually carry traffic: a
  // cable into a dead socket comes up with carrier and no address.
  const LinkMonitor::Link* wired = m_links->primaryWired();
  if (wired == nullptr || !wired->connected() || wired->ipv4.empty()) {
    // iwd reports the association but not the address on it, so a Wi-Fi
    // connection has no IP unless the link monitor supplies one.
    if (next.kind == NetworkConnectivity::Wireless && next.connected) {
      if (const LinkMonitor::Link* wireless = m_links->findLink(next.interfaceName); wireless != nullptr) {
        next.ipv4 = wireless->ipv4;
      }
    }
    return;
  }

  next.kind = NetworkConnectivity::Wired;
  next.connected = true;
  next.resolving = false;
  next.interfaceName = wired->name;
  next.ipv4 = wired->ipv4;
  next.ssid.clear();
  next.signalStrength = 0;
  next.frequencyMhz = 0;
}

void IwdService::setWirelessEnabled(bool enabled, WirelessEnabledCompletion onComplete) {
  const bool softBlocked = !enabled;
  bool rfkillDone = false;
  for (const auto& [stationPath, ifname] : m_deviceNames) {
    (void)stationPath;
    if (ifname.empty()) {
      continue;
    }
    const RfkillSwitchResult result = setRfkillSoftBlockedForNetInterface(ifname, softBlocked);
    if (result.hardBlocked) {
      kLog.warn("setWirelessEnabled: rfkill reports a hard block on {}", ifname);
    }
    if (result.success) {
      rfkillDone = true;
      break;
    }
  }

  if (!rfkillDone) {
    const RfkillSwitchResult fallback = setRfkillSoftBlocked(RfkillDeviceType::Wlan, softBlocked);
    if (fallback.hardBlocked) {
      kLog.warn("setWirelessEnabled: wlan rfkill reports a hard block");
    }
    if (fallback.success) {
      rfkillDone = true;
    } else if (!fallback.detail.empty()) {
      kLog.debug("setWirelessEnabled: wlan rfkill fallback: {}", fallback.detail);
    }
  }

  bool poweredUpdated = false;
  for (const auto& [stationPath, ifname] : m_deviceNames) {
    (void)ifname;
    try {
      auto device = sdbus::createProxy(m_bus.connection(), kIwdBusName, sdbus::ObjectPath{stationPath});
      device->setProperty("Powered").onInterface(kDeviceInterface).toValue(enabled);
      poweredUpdated = true;
    } catch (const sdbus::Error& e) {
      kLog.debug("setting IWD Powered failed on {}: {}", stationPath, e.what());
    }
  }

  refresh();
  if (onComplete) {
    onComplete(rfkillDone || poweredUpdated);
  }
}

void IwdService::disconnect() {
  for (const auto& [stationPath, ifname] : m_deviceNames) {
    (void)ifname;
    try {
      auto station = sdbus::createProxy(m_bus.connection(), kIwdBusName, sdbus::ObjectPath{stationPath});
      station->callMethod("Disconnect").onInterface(kStationInterface);
    } catch (const sdbus::Error& e) {
      kLog.debug("Disconnect failed on {}: {}", stationPath, e.what());
    }
  }
  refresh();
}

void IwdService::forgetSsid(const std::string& ssid) {
  const auto it = m_knownNetworks.find(ssid);
  if (it == m_knownNetworks.end()) {
    return;
  }
  try {
    auto knownNetwork = sdbus::createProxy(m_bus.connection(), kIwdBusName, sdbus::ObjectPath{it->second});
    knownNetwork->callMethod("Forget").onInterface(kKnownNetworkInterface);
    m_knownNetworks.erase(it);
    refresh();
  } catch (const sdbus::Error& e) {
    kLog.warn("Forget failed for {}: {}", ssid, e.what());
  }
}

bool IwdService::hasSavedConnection(const std::string& ssid) const { return m_knownNetworks.contains(ssid); }

void IwdService::emitChangedIfNeeded(NetworkState next) {
  const bool firstSnapshot = !m_hasStateSnapshot;
  const bool stateChanged = next != m_state;
  m_state = std::move(next);
  m_hasStateSnapshot = true;
  if ((firstSnapshot || stateChanged) && m_changeCallback) {
    m_changeCallback(m_state, NetworkChangeOrigin::External);
  }
}
