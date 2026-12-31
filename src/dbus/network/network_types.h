#pragma once

#include "dbus/network/network_manager_security.h"

#include <cstdint>
#include <string>

struct AccessPointInfo {
  std::string path;       // Backend access point object path.
  std::string devicePath; // Backend device object path this AP belongs to.
  std::string ssid;
  std::uint8_t strength = 0; // 0..100
  bool secured = false;
  // How the AP wants to be authenticated, derived from its RSN flags. Drives both
  // the credential form the UI shows and the NM key-mgmt value we write. A single
  // enum rather than parallel bools so contradictory states cannot be built.
  network_manager_security::KeyManagement keyManagement = network_manager_security::KeyManagement::Psk;
  bool active = false;

  bool isEnterprise() const noexcept { return network_manager_security::isEnterprise(keyManagement); }

  // True when the UI should collect credentials before connecting. OWE stays
  // secured (lock icon) but has no password to ask for.
  bool requiresCredentials() const noexcept {
    return network_manager_security::requiresCredentials(secured, keyManagement);
  }

  bool operator==(const AccessPointInfo&) const = default;
};

struct VpnConnectionInfo {
  std::string path; // Backend settings connection object path.
  std::string name;
  bool active = false;

  bool operator==(const VpnConnectionInfo&) const = default;
};

enum class NetworkConnectivity {
  Unknown = 0,
  None = 1,
  Wired = 2,
  Wireless = 3,
  Cellular = 4,
};

// NetworkManager's own connectivity *state* (how reachable the internet is),
// distinct from NetworkConnectivity above which is connection *kind*
// (Wired/Wireless/Cellular). Mirrors NM_CONNECTIVITY_* from NetworkManager.h.
enum class NmConnectivityState {
  Unknown = 0,
  None = 1,
  Portal = 2,
  Limited = 3,
  Full = 4,
};

struct NetworkState {
  NetworkConnectivity kind = NetworkConnectivity::Unknown;
  bool connected = false;
  bool resolving = false; // active connection is activating, not yet connected
  bool wirelessEnabled = false;
  bool scanning = false;
  bool vpnActive = false;          // a VPN connection is active or activating
  bool vpnConnected = false;       // a VPN tunnel is fully activated (routes applied)
  bool cellularActive = false;     // a cellular (gsm) connection is active or activating, primary or not
  bool hotspotActive = false;      // a Wi-Fi device is running as an access point
  std::string ssid;                // Wi-Fi only
  std::string ipv4;                // dotted-quad of first address; empty if none
  std::string interfaceName;       // e.g. "wlan0", "eth0"
  std::uint8_t signalStrength = 0; // 0..100, Wi-Fi only
  // Operating frequency of the associated BSS. Wi-Fi only; 0 when the backend
  // does not report one.
  std::uint32_t frequencyMhz = 0;
  // NM's root-object `Connectivity` property and the probe URI it checked
  // against (`ConnectivityCheckUri`). Only meaningful when the NixOS host has
  // connectivity checking enabled; otherwise stays Unknown/empty.
  NmConnectivityState connectivity = NmConnectivityState::Unknown;
  std::string connectivityCheckUri;

  bool operator==(const NetworkState&) const = default;
};

enum class NetworkChangeOrigin : std::uint8_t {
  External,
  Noctalia,
};
