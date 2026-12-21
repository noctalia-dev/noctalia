#pragma once

#include "dbus/network/network_manager_security.h"

#include <cstdint>
#include <string>
#include <vector>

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

// Manual DNS override stored in the active connection's profile. This is the
// profile's own configuration, not the effective resolver state the connection
// reports (NetworkState::dnsServers): ignoreAutoDns false means DHCP-provided
// resolvers are used even when a manual list is stored.
struct ConnectionDnsInfo {
  bool ignoreAutoDns = false;
  std::vector<std::string> servers; // dotted-quad IPv4 addresses

  bool operator==(const ConnectionDnsInfo&) const = default;
};

enum class NetworkConnectivity {
  Unknown = 0,
  None = 1,
  Wired = 2,
  Wireless = 3,
  Cellular = 4,
};

struct NetworkState {
  NetworkConnectivity kind = NetworkConnectivity::Unknown;
  bool connected = false;
  bool resolving = false; // active connection is activating, not yet connected
  bool wirelessEnabled = false;
  bool scanning = false;
  bool vpnActive = false;      // a VPN connection is active or activating
  bool vpnConnected = false;   // a VPN tunnel is fully activated (routes applied)
  bool cellularActive = false; // a cellular (gsm) connection is active or activating, primary or not
  bool hotspotActive = false;  // a Wi-Fi device is running as an access point
  std::string ssid;            // Wi-Fi only
  std::string ipv4;            // dotted-quad of first address; empty if none
  // Nameservers of the active connection, read from the same IP4Config object as
  // `ipv4`. Empty when the connection is down or the backend reports none.
  std::vector<std::string> dnsServers;
  std::string interfaceName;       // e.g. "wlan0", "eth0"
  std::uint8_t signalStrength = 0; // 0..100, Wi-Fi only
  // Operating frequency of the associated BSS. Wi-Fi only; 0 when the backend
  // does not report one.
  std::uint32_t frequencyMhz = 0;

  bool operator==(const NetworkState&) const = default;
};

enum class NetworkChangeOrigin : std::uint8_t {
  External,
  Noctalia,
};
