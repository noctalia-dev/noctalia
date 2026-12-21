#pragma once

#include "dbus/network/enterprise_credentials.h"
#include "dbus/network/network_types.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

// Abstract interface shared by the NetworkManager, wpa_supplicant, and iwd
// backends. UI code should use this type so it works with any backend.
class IpcService;

class INetworkService {
public:
  using ChangeCallback = std::function<void(const NetworkState&, NetworkChangeOrigin)>;
  using WirelessFeedbackCallback = std::function<void(bool enabled)>;
  using WirelessEnabledCompletion = std::function<void(bool success)>;

  virtual ~INetworkService() = default;

  virtual void setChangeCallback(ChangeCallback callback) = 0;
  virtual void refresh() = 0;

  // False while the backend daemon is off the bus. State then reads as defaults and actions are no-ops;
  // the UI presents the network as unavailable.
  virtual bool available() const noexcept { return true; }
  virtual const NetworkState& state() const noexcept = 0;
  virtual bool hasStateSnapshot() const noexcept = 0;
  virtual const std::vector<AccessPointInfo>& accessPoints() const noexcept = 0;
  virtual const std::vector<VpnConnectionInfo>& vpnConnections() const noexcept = 0;

  virtual void requestScan() = 0;
  virtual bool activateAccessPoint(const AccessPointInfo& ap) = 0;
  virtual bool activateAccessPoint(const AccessPointInfo& ap, const std::string& psk) = 0;

  // 802.1X association. Backends that cannot build an EAP profile keep the
  // defaults, and the UI offers the enterprise form only where it is supported.
  virtual bool supportsEnterprise() const noexcept { return false; }
  virtual bool activateEnterpriseAccessPoint(
      const AccessPointInfo& /*ap*/, const network_enterprise::EnterpriseCredentials& /*credentials*/
  ) {
    return false;
  }
  virtual bool activateVpnConnection(const VpnConnectionInfo& vpn) = 0;
  virtual bool deactivateVpnConnection(const VpnConnectionInfo& vpn) = 0;
  virtual bool canActivateWiredConnection() const noexcept { return false; }
  virtual bool activateWiredConnection() { return false; }
  // GNOME-style mobile-data control over a saved cellular (gsm) connection.
  // Activation brings up the modem and the data connection; deactivation drops
  // the data connection but leaves the modem registered. Only backends that own
  // cellular profiles (NetworkManager) implement this.
  virtual bool canActivateCellularConnection() const noexcept { return false; }
  virtual bool activateCellularConnection() { return false; }
  virtual bool deactivateCellularConnection() { return false; }
  virtual void setWirelessEnabled(bool enabled, WirelessEnabledCompletion onComplete = {}) = 0;
  virtual void disconnect() = 0;
  virtual void forgetSsid(const std::string& ssid) = 0;
  virtual bool hasSavedConnection(const std::string& ssid) const = 0;
  // Autoconnect priority of the saved profile(s) for an SSID; nullopt when the SSID has no saved
  // profile or the backend has no per-network priority (only NetworkManager has one).
  virtual std::optional<std::int32_t> connectionPriority(const std::string& /*ssid*/) const { return std::nullopt; }
  virtual void setConnectionPriority(const std::string& /*ssid*/, std::int32_t /*priority*/) {}
  // Manual DNS override stored in the active connection's profile; nullopt when there is no active
  // physical connection or the backend exposes none.
  virtual std::optional<ConnectionDnsInfo> activeConnectionDns() const { return std::nullopt; }
  // Replace the manual DNS override of the active connection's profile and apply it live. An empty
  // list clears the override (back to DHCP-provided DNS). Returns false when the input is invalid;
  // nothing is written then.
  virtual bool setConnectionDns(const std::vector<std::string>& /*servers*/) { return true; }
  void registerIpc(IpcService& ipc, const WirelessFeedbackCallback& wirelessFeedback = {});
};
