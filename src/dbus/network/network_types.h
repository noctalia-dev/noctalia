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

enum class WiredDeviceStatus : std::uint8_t {
  Unknown = 0,
  Unmanaged,
  Unavailable,
  Disconnected,
  Connecting,
  Connected,
  Disconnecting,
  Failed,
};

struct WiredProfileInfo {
  std::string path; // Backend settings connection object path.
  std::string name; // Human-readable connection.id.
  std::int32_t priority = 0;
  std::uint64_t timestamp = 0;

  bool operator==(const WiredProfileInfo&) const = default;
};

struct WiredDeviceInfo {
  std::string path;                 // Backend device object path.
  std::string interfaceName;        // e.g. "eth0", "eth1", "enp3s0"
  std::string hardwareAddress;      // MAC address, e.g. "00:00:5E:00:53:01"
  std::string driver;               // Kernel driver name, e.g. "r8152"
  std::string activeConnectionPath; // ActiveConnection object path, empty if none
  std::string activeProfilePath;    // Settings Connection path of active profile, empty if none
  std::string activeProfileName;    // Human-readable name of active profile
  std::string ipv4;                 // First IPv4 address when connected/connecting
  std::uint32_t speedMbps = 0;      // Negotiated link speed in Mbps (0 if down/unknown)
  WiredDeviceStatus status = WiredDeviceStatus::Unknown;
  bool managed = false;
  bool carrier = false;
  bool primary = false;
  std::vector<WiredProfileInfo> availableProfiles; // Compatible saved profiles, priority/recency ordered

  bool isConnected() const noexcept { return status == WiredDeviceStatus::Connected; }
  bool isConnecting() const noexcept { return status == WiredDeviceStatus::Connecting; }
  bool isDisconnecting() const noexcept { return status == WiredDeviceStatus::Disconnecting; }
  bool isActive() const noexcept { return isConnected() || isConnecting(); }

  bool canConnect() const noexcept {
    return managed
        && carrier
        && !isActive()
        && !isDisconnecting()
        && !availableProfiles.empty()
        && (status == WiredDeviceStatus::Disconnected || status == WiredDeviceStatus::Failed);
  }

  bool canDisconnect() const noexcept { return managed && (isConnected() || isConnecting()); }

  bool operator==(const WiredDeviceInfo&) const = default;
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

  bool operator==(const NetworkState&) const = default;
};

enum class NetworkChangeOrigin : std::uint8_t {
  External,
  Noctalia,
};
