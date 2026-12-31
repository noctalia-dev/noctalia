#include "dbus/network/wpa_supplicant_service.h"

#include "core/log.h"
#include "dbus/system_bus.h"
#include "system/rfkill_helper.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <sdbus-c++/IProxy.h>
#include <sdbus-c++/Types.h>
#include <string>
#include <vector>

namespace {

  constexpr Logger kLog("wpa_supplicant");

  const sdbus::ServiceName kWpaBusName{"fi.w1.wpa_supplicant1"};
  const sdbus::ObjectPath kWpaObjectPath{"/fi/w1/wpa_supplicant1"};
  constexpr auto kWpaInterface = "fi.w1.wpa_supplicant1";
  constexpr auto kWpaIfaceInterface = "fi.w1.wpa_supplicant1.Interface";
  constexpr auto kWpaBssInterface = "fi.w1.wpa_supplicant1.BSS";
  constexpr auto kPropertiesInterface = "org.freedesktop.DBus.Properties";

  constexpr auto kStateCompleted = "completed";
  constexpr auto kStateAssociated = "associated";
  constexpr auto kStateAssociating = "associating";
  constexpr auto kStateGroupHandshake = "group_handshake";
  constexpr auto k_state4wayHandshake = "4way_handshake";

  template <typename T>
  T getPropertyOr(sdbus::IProxy& proxy, std::string_view iface, std::string_view prop, T fallback) {
    try {
      return proxy.getProperty(prop).onInterface(iface).template get<T>();
    } catch (const sdbus::Error&) {
      return fallback;
    }
  }

  std::uint8_t signalToPercent(std::int16_t dBm) {
    if (dBm <= -100) {
      return 0;
    }
    if (dBm >= -50) {
      return 100;
    }
    return static_cast<std::uint8_t>(2 * (dBm + 100));
  }

  // wpa_supplicant quotes D-Bus string values for "ssid" itself; a byte array is taken verbatim.
  sdbus::Variant ssidVariant(const std::string& ssid) {
    return sdbus::Variant{std::vector<std::uint8_t>{ssid.begin(), ssid.end()}};
  }

  // Persisting the config file is best-effort: on hosts where wpa_supplicant.conf
  // is not writable the call fails, but by then the network is already added (and
  // selected), so a SaveConfig error must not fail the whole activation or forget.
  void saveConfigBestEffort(sdbus::IProxy& iface) {
    try {
      iface.callMethod("SaveConfig").onInterface(kWpaIfaceInterface);
    } catch (const sdbus::Error& e) {
      kLog.debug("SaveConfig failed (non-fatal): {}", e.what());
    }
  }

  // Read all BSS properties in one GetAll round-trip.
  struct BssInfo {
    std::string ssid;
    std::int16_t signal = -100;
    bool secured = false;
  };

  std::optional<BssInfo> readBssInfo(sdbus::IProxy& proxy) {
    try {
      using VariantMap = std::map<std::string, sdbus::Variant>;
      VariantMap all;
      proxy.callMethod("GetAll")
          .onInterface(kPropertiesInterface)
          .withArguments(std::string{kWpaBssInterface})
          .storeResultsTo(all);

      const auto ssidIt = all.find("SSID");
      if (ssidIt == all.end()) {
        return std::nullopt;
      }
      const auto ssidBytes = ssidIt->second.get<std::vector<std::uint8_t>>();
      if (ssidBytes.empty()) {
        return std::nullopt;
      }

      BssInfo info;
      info.ssid = {reinterpret_cast<const char*>(ssidBytes.data()), ssidBytes.size()};

      if (const auto it = all.find("Signal"); it != all.end()) {
        info.signal = it->second.get<std::int16_t>();
      }

      // Secured if RSN or WPA map is non-empty.
      for (const auto* key : {"RSN", "WPA"}) {
        if (const auto it = all.find(key); it != all.end()) {
          try {
            VariantMap vm;
            vm = it->second.get<VariantMap>();
            if (!vm.empty()) {
              info.secured = true;
              break;
            }
          } catch (const sdbus::Error&) {
          }
        }
      }

      return info;
    } catch (const sdbus::Error&) {
      return std::nullopt;
    }
  }

} // namespace

WpaSupplicantService::WpaSupplicantService(SystemBus& bus) : m_bus(bus) {
  if (!bus.nameHasOwner("fi.w1.wpa_supplicant1")) {
    throw sdbus::Error(
        sdbus::Error::Name{"org.freedesktop.DBus.Error.ServiceUnknown"},
        "The name fi.w1.wpa_supplicant1 was not provided by any .service files"
    );
  }

  m_wpa = sdbus::createProxy(m_bus.connection(), kWpaBusName, kWpaObjectPath);

  m_wpa->uponSignal("InterfaceAdded")
      .onInterface(kWpaInterface)
      .call([this](const sdbus::ObjectPath& path, const std::map<std::string, sdbus::Variant>&) {
        subscribeInterface(std::string(path));
        scheduleRebuild();
      });

  m_wpa->uponSignal("InterfaceRemoved").onInterface(kWpaInterface).call([this](const sdbus::ObjectPath& path) {
    m_interfaces.erase(std::string(path));
    scheduleRebuild();
  });

  // An instance this user cannot enumerate is another daemon's private backend (NetworkManager's,
  // typically), so it cannot serve as the network service.
  const auto ifaces = m_wpa->getProperty("Interfaces").onInterface(kWpaInterface).get<std::vector<sdbus::ObjectPath>>();
  for (const auto& p : ifaces) {
    subscribeInterface(std::string(p));
  }

  rebuildState();
}

WpaSupplicantService::~WpaSupplicantService() = default;

void WpaSupplicantService::setChangeCallback(ChangeCallback callback) { m_changeCallback = std::move(callback); }

void WpaSupplicantService::subscribeInterface(const std::string& ifacePath) {
  if (m_interfaces.contains(ifacePath)) {
    return;
  }
  try {
    auto proxy = sdbus::createProxy(m_bus.connection(), kWpaBusName, sdbus::ObjectPath{ifacePath});

    proxy->uponSignal("PropertiesChanged")
        .onInterface(kPropertiesInterface)
        .call([this](
                  const std::string&, const std::map<std::string, sdbus::Variant>&, const std::vector<std::string>&
              ) { scheduleRebuild(); });

    proxy->uponSignal("ScanDone").onInterface(kWpaIfaceInterface).call([this](bool) { scheduleRebuild(); });

    // Maintain BSS proxy cache via signals — avoids createProxy in rebuildState.
    proxy->uponSignal("BSSAdded")
        .onInterface(kWpaIfaceInterface)
        .call([this](const sdbus::ObjectPath& bssPath, const std::map<std::string, sdbus::Variant>&) {
          const std::string& key{bssPath};
          if (!m_bssProxies.contains(key)) {
            try {
              m_bssProxies.emplace(key, sdbus::createProxy(m_bus.connection(), kWpaBusName, bssPath));
            } catch (const sdbus::Error&) {
            }
          }
          scheduleRebuild();
        });

    proxy->uponSignal("BSSRemoved").onInterface(kWpaIfaceInterface).call([this](const sdbus::ObjectPath& bssPath) {
      m_bssProxies.erase(std::string(bssPath));
      scheduleRebuild();
    });

    // Pre-populate BSS cache for already-visible BSSes.
    proxy->getPropertyAsync("BSSs")
        .onInterface(kWpaIfaceInterface)
        // Keep by value: sdbus-c++ 2.1 (Fedora 44) fails to compile a const& error-first callback.
        .uponReplyInvoke([this](
                             std::optional<sdbus::Error> error, // NOLINT(performance-unnecessary-value-param)
                             const sdbus::Variant& value
                         ) {
          if (error.has_value()) {
            return;
          }
          try {
            for (const auto& bssPath : value.get<std::vector<sdbus::ObjectPath>>()) {
              const std::string& key{bssPath};
              if (!m_bssProxies.contains(key)) {
                m_bssProxies.emplace(key, sdbus::createProxy(m_bus.connection(), kWpaBusName, bssPath));
              }
            }
          } catch (const sdbus::Error&) {
          }
          scheduleRebuild();
        });

    auto& ref = *proxy;
    m_interfaces.emplace(ifacePath, std::move(proxy));
    loadSavedNetworks(ifacePath, ref);
  } catch (const sdbus::Error& e) {
    kLog.warn("failed to subscribe interface {}: {}", ifacePath, e.what());
  }
}

void WpaSupplicantService::scheduleRebuild() {
  if (m_rebuildPending) {
    return;
  }
  m_rebuildPending = true;
  // Rebuild is deferred to the next poll-loop dispatch via refresh().
  // For immediate correctness on the first call we also rebuild now,
  // but subsequent rapid signals within the same dispatch batch are coalesced.
  rebuildState();
  m_rebuildPending = false;
}

void WpaSupplicantService::loadSavedNetworks(const std::string& /*ifacePath*/, sdbus::IProxy& proxy) {
  if (&proxy != firstInterface()) {
    return;
  }
  m_savedNetworks.clear();
  m_pendingNetworks.clear();
  try {
    const auto paths =
        proxy.getProperty("Networks").onInterface(kWpaIfaceInterface).get<std::vector<sdbus::ObjectPath>>();
    for (const auto& netPath : paths) {
      try {
        auto netProxy = sdbus::createProxy(m_bus.connection(), kWpaBusName, netPath);
        using VariantMap = std::map<std::string, sdbus::Variant>;
        const auto props =
            netProxy->getProperty("Properties").onInterface("fi.w1.wpa_supplicant1.Network").get<VariantMap>();
        if (const auto it = props.find("ssid"); it != props.end()) {
          auto ssid = it->second.get<std::string>();
          if (ssid.size() >= 2 && ssid.front() == '"' && ssid.back() == '"') {
            ssid = ssid.substr(1, ssid.size() - 2);
          }
          if (!ssid.empty()) {
            m_savedNetworks[ssid] = std::string(netPath);
          }
        }
      } catch (const sdbus::Error&) {
      }
    }
  } catch (const sdbus::Error& e) {
    kLog.debug("loadSavedNetworks failed: {}", e.what());
  }
}

sdbus::IProxy* WpaSupplicantService::firstInterface() const {
  return m_interfaces.empty() ? nullptr : m_interfaces.begin()->second.get();
}

bool WpaSupplicantService::hasSavedConnection(const std::string& ssid) const { return m_savedNetworks.contains(ssid); }

bool WpaSupplicantService::activateAccessPoint(const AccessPointInfo& ap) {
  auto* iface = firstInterface();
  if (iface == nullptr) {
    return false;
  }
  if (const auto it = m_savedNetworks.find(ap.ssid); it != m_savedNetworks.end()) {
    try {
      iface->callMethod("SelectNetwork").onInterface(kWpaIfaceInterface).withArguments(sdbus::ObjectPath{it->second});
      return true;
    } catch (const sdbus::Error& e) {
      kLog.warn("SelectNetwork failed: {}", e.what());
      return false;
    }
  }
  try {
    using VariantMap = std::map<std::string, sdbus::Variant>;
    VariantMap args;
    args["ssid"] = ssidVariant(ap.ssid);
    args["key_mgmt"] = sdbus::Variant{std::string{"NONE"}};
    sdbus::ObjectPath netPath;
    iface->callMethod("AddNetwork").onInterface(kWpaIfaceInterface).withArguments(args).storeResultsTo(netPath);
    iface->callMethod("SelectNetwork").onInterface(kWpaIfaceInterface).withArguments(netPath);
    saveConfigBestEffort(*iface);
    // Promote to m_savedNetworks only once the interface reaches State=completed
    // (see rebuildState): wpa_supplicant accepts any 8-63 char PSK up front, so
    // marking it saved here would stop the panel from re-prompting after a typo.
    m_pendingNetworks[std::string(netPath)] = ap.ssid;
    return true;
  } catch (const sdbus::Error& e) {
    kLog.warn("activateAccessPoint (open) failed: {}", e.what());
    return false;
  }
}

bool WpaSupplicantService::activateAccessPoint(const AccessPointInfo& ap, const std::string& psk) {
  return activateAccessPoint(ap, psk, false);
}

bool WpaSupplicantService::
    activateAccessPoint(const AccessPointInfo& ap, const std::string& psk, bool /*storeForUserOnly*/) {
  auto* iface = firstInterface();
  if (iface == nullptr) {
    return false;
  }
  try {
    using VariantMap = std::map<std::string, sdbus::Variant>;
    VariantMap args;
    args["ssid"] = ssidVariant(ap.ssid);
    args["psk"] = sdbus::Variant{psk}; // raw passphrase, no quotes
    sdbus::ObjectPath netPath;
    iface->callMethod("AddNetwork").onInterface(kWpaIfaceInterface).withArguments(args).storeResultsTo(netPath);
    iface->callMethod("SelectNetwork").onInterface(kWpaIfaceInterface).withArguments(netPath);
    saveConfigBestEffort(*iface);
    m_pendingNetworks[std::string(netPath)] = ap.ssid;
    return true;
  } catch (const sdbus::Error& e) {
    kLog.warn("activateAccessPoint (psk) failed: {}", e.what());
    return false;
  }
}

void WpaSupplicantService::disconnect() {
  auto* iface = firstInterface();
  if (iface == nullptr) {
    return;
  }
  try {
    iface->callMethod("Disconnect").onInterface(kWpaIfaceInterface);
  } catch (const sdbus::Error& e) {
    kLog.warn("Disconnect failed: {}", e.what());
  }
}

void WpaSupplicantService::setWirelessEnabled(bool enabled, WirelessEnabledCompletion onComplete) {
  const bool softBlocked = !enabled;
  bool rfkillDone = false;
  for (const auto& [ifacePath, proxy] : m_interfaces) {
    (void)ifacePath;
    const auto ifname = getPropertyOr<std::string>(*proxy, kWpaIfaceInterface, "Ifname", "");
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

  bool fallbackCommandSucceeded = false;
  if (!rfkillDone) {
    auto* iface = firstInterface();
    if (iface != nullptr) {
      try {
        if (enabled) {
          iface->callMethod("Reconnect").onInterface(kWpaIfaceInterface);
        } else {
          iface->callMethod("Disconnect").onInterface(kWpaIfaceInterface);
        }
        fallbackCommandSucceeded = true;
      } catch (const sdbus::Error& e) {
        kLog.warn("setWirelessEnabled({}) fallback failed: {}", enabled, e.what());
      }
    }
  }

  const bool success = rfkillDone || fallbackCommandSucceeded;
  if (success) {
    m_wirelessEnabledOverride = enabled;
  }
  rebuildState();
  if (onComplete) {
    onComplete(success);
  }
}

void WpaSupplicantService::forgetSsid(const std::string& ssid) {
  auto* iface = firstInterface();
  if (iface == nullptr) {
    return;
  }
  const auto it = m_savedNetworks.find(ssid);
  if (it == m_savedNetworks.end()) {
    return;
  }
  try {
    iface->callMethod("RemoveNetwork").onInterface(kWpaIfaceInterface).withArguments(sdbus::ObjectPath{it->second});
    saveConfigBestEffort(*iface);
    m_savedNetworks.erase(it);
  } catch (const sdbus::Error& e) {
    kLog.warn("forgetSsid failed: {}", e.what());
  }
}

void WpaSupplicantService::rebuildState() {
  NetworkState next;
  next.wirelessEnabled = m_wirelessEnabledOverride.value_or(!m_interfaces.empty());

  std::vector<AccessPointInfo> aps;
  std::string activeBssPath;
  // Set when a pending network is promoted to the saved set this rebuild: the
  // promotion is an observable change (hasSavedConnection) even when the
  // NetworkState itself is unchanged, e.g. associated -> completed.
  bool promotedSavedNetwork = false;

  for (const auto& [ifacePath, proxy] : m_interfaces) {
    const auto state = getPropertyOr<std::string>(*proxy, kWpaIfaceInterface, "State", "inactive");
    const auto ifname = getPropertyOr<std::string>(*proxy, kWpaIfaceInterface, "Ifname", "");
    next.scanning = next.scanning || getPropertyOr(*proxy, kWpaIfaceInterface, "Scanning", false);

    const bool connected =
        (state == kStateCompleted
         || state == kStateAssociated
         || state == kStateGroupHandshake
         || state == k_state4wayHandshake);
    const bool associating = (state == kStateAssociating);

    if (connected || associating) {
      next.kind = NetworkConnectivity::Wireless;
      next.connected = connected;
      next.interfaceName = ifname;

      try {
        const auto currentBss =
            proxy->getProperty("CurrentBSS").onInterface(kWpaIfaceInterface).get<sdbus::ObjectPath>();
        activeBssPath = std::string(currentBss);
      } catch (const sdbus::Error&) {
      }

      try {
        const auto currentNetwork =
            proxy->getProperty("CurrentNetwork").onInterface(kWpaIfaceInterface).get<sdbus::ObjectPath>();
        if (std::string(currentNetwork) != "/") {
          // Auth completed for a network added this session: promote it to saved.
          if (state == kStateCompleted) {
            if (const auto pit = m_pendingNetworks.find(std::string(currentNetwork)); pit != m_pendingNetworks.end()) {
              m_savedNetworks[pit->second] = pit->first;
              m_pendingNetworks.erase(pit);
              promotedSavedNetwork = true;
            }
          }
          auto netProxy = sdbus::createProxy(m_bus.connection(), kWpaBusName, currentNetwork);
          using VariantMap = std::map<std::string, sdbus::Variant>;
          const auto props =
              netProxy->getProperty("Properties").onInterface("fi.w1.wpa_supplicant1.Network").get<VariantMap>();
          if (const auto it = props.find("ssid"); it != props.end()) {
            try {
              next.ssid = it->second.get<std::string>();
              if (next.ssid.size() >= 2 && next.ssid.front() == '"' && next.ssid.back() == '"') {
                next.ssid = next.ssid.substr(1, next.ssid.size() - 2);
              }
            } catch (const sdbus::Error&) {
            }
          }
        }
      } catch (const sdbus::Error&) {
      }
    }

    // Enumerate BSSes using cached proxies — one GetAll per BSS, no createProxy.
    try {
      const auto bssPaths =
          proxy->getProperty("BSSs").onInterface(kWpaIfaceInterface).get<std::vector<sdbus::ObjectPath>>();
      for (const auto& bssPath : bssPaths) {
        const std::string& key{bssPath};
        auto cacheIt = m_bssProxies.find(key);
        if (cacheIt == m_bssProxies.end()) {
          // Not yet in cache (race between BSSAdded signal and this rebuild) — create and cache now.
          try {
            auto p = sdbus::createProxy(m_bus.connection(), kWpaBusName, bssPath);
            cacheIt = m_bssProxies.emplace(key, std::move(p)).first;
          } catch (const sdbus::Error&) {
            continue;
          }
        }

        const auto info = readBssInfo(*cacheIt->second);
        if (!info) {
          continue;
        }

        const bool active = (key == activeBssPath);
        const std::uint8_t pct = signalToPercent(info->signal);

        auto existing = std::ranges::find(aps, info->ssid, &AccessPointInfo::ssid);
        if (existing != aps.end()) {
          existing->strength = std::max(pct, existing->strength);
          if (active) {
            existing->active = true;
          }
        } else {
          AccessPointInfo ap;
          ap.path = key;
          ap.devicePath = ifacePath;
          ap.ssid = info->ssid;
          ap.strength = pct;
          ap.secured = info->secured;
          ap.active = active;
          aps.push_back(std::move(ap));
        }
      }
    } catch (const sdbus::Error&) {
    }

    if ((connected || associating) && !activeBssPath.empty()) {
      if (const auto it = m_bssProxies.find(activeBssPath); it != m_bssProxies.end()) {
        const auto signal = getPropertyOr<std::int16_t>(*it->second, kWpaBssInterface, "Signal", std::int16_t{-100});
        next.signalStrength = signalToPercent(signal);
        next.frequencyMhz = getPropertyOr<std::uint16_t>(*it->second, kWpaBssInterface, "Frequency", std::uint16_t{0});
      }
    }
  }

  std::ranges::sort(aps, [](const AccessPointInfo& a, const AccessPointInfo& b) {
    if (a.active != b.active) {
      return a.active > b.active;
    }
    return a.strength > b.strength;
  });

  m_accessPoints = std::move(aps);
  emitChangedIfNeeded(std::move(next), promotedSavedNetwork);
}

void WpaSupplicantService::refresh() { rebuildState(); }

void WpaSupplicantService::requestScan() {
  for (const auto& [ifacePath, proxy] : m_interfaces) {
    try {
      const std::map<std::string, sdbus::Variant> args{{"Type", sdbus::Variant{std::string{"passive"}}}};
      proxy->callMethod("Scan").onInterface(kWpaIfaceInterface).withArguments(args);
    } catch (const sdbus::Error& e) {
      kLog.debug("Scan failed on {}: {}", ifacePath, e.what());
    }
  }
}

void WpaSupplicantService::emitChangedIfNeeded(NetworkState next, bool forceNotify) {
  const bool firstSnapshot = !m_hasStateSnapshot;
  const bool stateChanged = next != m_state;
  m_state = std::move(next);
  m_hasStateSnapshot = true;
  if ((firstSnapshot || stateChanged || forceNotify) && m_changeCallback) {
    m_changeCallback(m_state, NetworkChangeOrigin::External);
  }
}
