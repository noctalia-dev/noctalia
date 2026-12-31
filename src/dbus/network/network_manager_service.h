#pragma once

#include "core/timer_manager.h"
#include "dbus/network/inetwork_service.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

class SystemBus;

namespace sdbus {
  class IProxy;
}

class NetworkManagerService : public INetworkService {
public:
  using ChangeCallback = std::function<void(const NetworkState&, NetworkChangeOrigin)>;

  struct SavedWifi {
    std::int32_t priority = 0;      // highest connection.autoconnect-priority among this SSID's profiles
    std::vector<std::string> paths; // settings connection object paths, sorted
    bool operator==(const SavedWifi&) const = default;
  };

  struct SavedWired {
    std::string name;
    std::int32_t priority = 0;
    std::uint64_t timestamp = 0;
    bool operator==(const SavedWired&) const = default;
  };

  struct ScannedWiredDevice {
    std::string devicePath;
    std::string interfaceName;
    std::string hardwareAddress;
    std::string driver;
    std::string activeConnectionPath;
    std::string activeProfilePath;
    std::string activeProfileName;
    std::string ipv4;
    std::uint32_t speedMbps = 0;
    WiredDeviceStatus status = WiredDeviceStatus::Unknown;
    bool managed = false;
    bool carrier = false;
    std::vector<std::string> availableConnectionPaths;
    bool operator==(const ScannedWiredDevice&) const = default;
  };

  struct WiredActivationCandidate {
    std::string connectionPath;
    std::string devicePath;
    std::int32_t priority = 0;
    std::uint64_t timestamp = 0;
    bool operator==(const WiredActivationCandidate&) const = default;
  };

  explicit NetworkManagerService(SystemBus& bus);
  ~NetworkManagerService() override;

  NetworkManagerService(const NetworkManagerService&) = delete;
  NetworkManagerService& operator=(const NetworkManagerService&) = delete;

  void setChangeCallback(ChangeCallback callback) override;
  void refresh() override;

  // Follows the org.freedesktop.NetworkManager bus name: NetworkManager may start after the shell or
  // restart mid-session. Nothing is sent to it while it is off the bus.
  bool available() const noexcept override { return m_nm != nullptr; }
  const NetworkState& state() const noexcept override { return m_state; }
  bool hasStateSnapshot() const noexcept override { return m_hasStateSnapshot; }
  const std::vector<AccessPointInfo>& accessPoints() const noexcept override { return m_accessPoints; }
  const std::vector<VpnConnectionInfo>& vpnConnections() const noexcept override { return m_vpnConnections; }
  const std::vector<WiredDeviceInfo>& wiredDevices() const noexcept override { return m_wiredDeviceInfos; }

  // Trigger a Wi-Fi scan on every wifi device. Results arrive via PropertiesChanged.
  void requestScan() override;

  // Activate a saved connection for the given access point, or create an
  // in-memory profile for a new network and persist it after activation succeeds.
  // NM picks the matching saved connection automatically when the first argument is "/".
  // Returns false only on an immediate D-Bus error.
  bool activateAccessPoint(const AccessPointInfo& ap) override;
  bool activateAccessPoint(const AccessPointInfo& ap, const std::string& psk) override;

  bool supportsEnterprise() const noexcept override { return true; }
  bool activateEnterpriseAccessPoint(
      const AccessPointInfo& ap, const network_enterprise::EnterpriseCredentials& credentials
  ) override;

  // Activate / deactivate a saved VPN connection profile. Deactivate also
  // aborts a connection that is stuck activating.
  bool activateVpnConnection(const VpnConnectionInfo& vpn) override;
  bool deactivateVpnConnection(const VpnConnectionInfo& vpn) override;
  bool canActivateWiredConnection() const noexcept override;
  bool activateWiredConnection() override;
  bool activateWiredDevice(const std::string& devicePath, const std::string& connectionPath = {}) override;
  bool disconnectWiredDevice(const std::string& devicePath) override;
  bool canActivateCellularConnection() const noexcept override;
  bool activateCellularConnection() override;
  bool deactivateCellularConnection() override;

  // Enable / disable the Wi-Fi radio.
  void setWirelessEnabled(bool enabled, WirelessEnabledCompletion onComplete = {}) override;

  // Disconnect the active physical connection.
  void disconnect() override;

  // Delete every saved connection whose 802-11-wireless SSID matches.
  void forgetSsid(const std::string& ssid) override;

  // Whether any saved connection matches the SSID (uses cached snapshot refreshed on every refresh()).
  bool hasSavedConnection(const std::string& ssid) const override;
  std::optional<std::int32_t> connectionPriority(const std::string& ssid) const override;
  void setConnectionPriority(const std::string& ssid, std::int32_t priority) override;

private:
  void refreshAccessPoints(const std::function<void()>& onComplete);
  void refreshSavedConnections(const std::function<void()>& onComplete);
  void refreshWiredDevices(const std::function<void()>& onComplete);
  void reconcileWiredDeviceWatchers(const std::set<std::string>& devicePaths);
  void rebuildWiredCandidates();
  // Rebuilds the VPN profile list and, from one pass over NM's active
  // connections, the derived flags those profiles share with cellular
  // (m_anyVpnConnected, m_anyCellularActive).
  void refreshVpnAndActiveConnections(const std::function<void()>& onComplete);
  void reconcileVpnActiveWatchers(const std::set<std::string>& activePaths);
  void finishSavedConnections(
      std::map<std::string, SavedWifi>& wifi, std::map<std::string, SavedWired>& wiredConnections,
      std::vector<std::string>& cellularConnectionPaths, const std::function<void()>& onComplete
  );
  void finishRefreshAccessPoints(std::vector<AccessPointInfo>& aps, const std::function<void()>& onComplete);
  bool addAndActivateAccessPoint(
      const AccessPointInfo& ap, const std::optional<std::string>& psk,
      const std::optional<network_enterprise::EnterpriseCredentials>& credentials = std::nullopt
  );
  void watchPendingAccessPointActivation(
      const std::string& ssid, const std::string& devicePath, const std::string& connectionPath,
      const std::string& activePath
  );
  void handlePendingAccessPointActivationState(const std::string& activePath, std::uint32_t state);
  void persistConnectionToDisk(const std::string& connectionPath, const std::string& ssid);
  void deleteUnsavedConnection(const std::string& connectionPath, const std::string& ssid);
  // Async rebind pipeline. All proxy destruction happens in async reply
  // context, never inside a proxy's own signal handler.
  void requestRebind();
  // allowActivatedAsPrimary: when false (no NM PrimaryConnection yet), a fully
  // activated physical device must not be reported as the connected primary — it
  // may be a bridge/bond slave or a link that has not become the default route.
  // Only mid-activation links are surfaced (resolving state).
  void resolvePhysicalPrimary(
      bool allowActivatedAsPrimary, const std::function<void(std::string connectionPath, std::string devicePath)>& done
  );
  void adoptActiveConnection(const std::string& connectionPath, const std::string& devicePath);
  void rebindActiveDevice(const std::string& devicePath);
  void rebindActiveAccessPoint(const std::string& apPath);
  void ensureWifiDeviceSubscribed(const std::string& devicePath);
  void collectWifiDevices(
      const std::function<void(std::vector<std::string> devicePaths, std::int64_t lastScanBaseline)>& done
  );
  void tryActivateWiredConnection(
      const std::shared_ptr<std::vector<WiredActivationCandidate>>& candidates, std::size_t index
  );
  void tryActivateCellularConnection(const std::shared_ptr<std::vector<std::string>>& candidates, std::size_t index);
  // Shared deactivate-by-profile-paths machinery used by the VPN and cellular
  // toggles. Deactivates active (or stuck-activating) connections whose profile
  // path is in the set. Returns false only on an immediate dispatch error.
  bool deactivateConnectionsByProfilePaths(const std::set<std::string>& profilePaths, std::string_view kindTag);
  // Subscribe to the running NetworkManager and read its state.
  void attach();
  // Drop every proxy, cached object path, and derived state of the instance that left.
  void detach();
  void readStateAsync(const std::function<void(NetworkState)>& onComplete);
  [[nodiscard]] NetworkChangeOrigin consumeWirelessEnabledChangeOrigin(bool enabled);
  void beginScan(std::int64_t lastScanBaseline);
  void endScan();

  struct PendingAccessPointActivation;

  SystemBus& m_bus;
  std::unique_ptr<sdbus::IProxy> m_busDaemon; // NameOwnerChanged watch for NetworkManager.
  std::unique_ptr<sdbus::IProxy> m_nm;
  std::unique_ptr<sdbus::IProxy> m_nmSettings;
  std::unique_ptr<sdbus::IProxy> m_activeConnection;
  std::unique_ptr<sdbus::IProxy> m_activeDevice;
  std::unique_ptr<sdbus::IProxy> m_activeAp;
  std::unordered_map<std::string, std::unique_ptr<sdbus::IProxy>> m_wifiDevices;
  std::unordered_map<std::string, std::unique_ptr<sdbus::IProxy>> m_wiredDevices;
  std::unordered_map<std::string, std::unique_ptr<sdbus::IProxy>> m_vpnActiveWatchers;
  std::string m_activeConnectionPath;
  std::string m_activeDevicePath;
  std::string m_activeApPath;
  NetworkState m_state;
  std::vector<AccessPointInfo> m_accessPoints;
  std::vector<VpnConnectionInfo> m_vpnConnections;
  std::vector<WiredDeviceInfo> m_wiredDeviceInfos;
  std::map<std::string, SavedWifi> m_savedWifi; // keyed by SSID
  std::map<std::string, SavedWired> m_savedWiredConnections;
  std::vector<ScannedWiredDevice> m_scannedWiredDevices;
  std::vector<WiredActivationCandidate> m_wiredCandidates;
  std::vector<std::string> m_savedCellularConnectionPaths;
  std::unordered_map<std::string, std::unique_ptr<PendingAccessPointActivation>> m_pendingApActivations;
  // Finished activations whose proxy may still be executing its own handler;
  // freed at the next refresh completion (an async reply context).
  std::vector<std::unique_ptr<PendingAccessPointActivation>> m_retiredApActivations;
  std::shared_ptr<int> m_lifetimeToken;
  bool m_refreshInFlight = false;
  bool m_refreshQueued = false;
  bool m_rebindInFlight = false;
  bool m_rebindQueued = false;
  bool m_emitOnNextRefresh = false;
  bool m_scanning = false;
  bool m_anyVpnConnected = false;
  bool m_anyCellularActive = false;
  bool m_hotspotActive = false; // a Wi-Fi device is running in access-point mode
  std::int64_t m_scanBaselineLastScan = 0;
  Timer m_scanTimeoutTimer;
  std::uint64_t m_scanGeneration = 0;
  std::optional<bool> m_pendingLocalWirelessEnabled;
  std::vector<std::shared_ptr<WirelessEnabledCompletion>> m_pendingWirelessCompletions;
  bool m_hasStateSnapshot = false;
  ChangeCallback m_changeCallback;

  static constexpr std::chrono::seconds kScanTimeout = std::chrono::seconds(30);
};
