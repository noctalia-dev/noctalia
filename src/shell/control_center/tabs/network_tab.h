#pragma once

#include "core/timer_manager.h"
#include "dbus/network/enterprise_credentials.h"
#include "dbus/network/network_secret_agent.h"
#include "dbus/network/network_types.h"
#include "shell/control_center/tab.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class AccessPointRow;
class Button;
class CellularRow;
class Collapsible;
class ExternalIpService;
class Flex;
class Input;
class Label;
class ModemManagerService;
class ScrollView;
class Select;
class Spinner;
class Toggle;
class WiredDeviceRow;
class INetworkService;

class NetworkTab : public Tab {
public:
  NetworkTab(
      INetworkService* network, NetworkSecretAgent* secrets, ExternalIpService* externalIp, ModemManagerService* modem
  );
  ~NetworkTab() override;

  std::unique_ptr<Flex> create() override;
  std::unique_ptr<Flex> createHeaderActions() override;
  void setActive(bool active) override;
  void onClose() override;

private:
  void doLayout(Renderer& renderer, float contentWidth, float bodyHeight) override;
  void doUpdate(Renderer& renderer) override;
  void onPanelCardOpacityChanged(float opacity) override;

  enum class PendingAction : std::uint8_t {
    None,
    Disconnect,
  };

  struct PendingWiredAction {
    enum class Kind : std::uint8_t {
      Connect,
      Disconnect,
    };
    Kind kind = Kind::Connect;
    std::string targetProfilePath;
    std::chrono::steady_clock::time_point startedAt;
  };

  // A backend exists and its daemon is on the bus.
  bool networkAvailable() const noexcept;
  bool syncCurrentCard();
  void beginPendingAction(PendingAction action);
  void requestWirelessEnabled(bool enabled);
  void handleWirelessEnabledCompletion(std::uint64_t generation, bool success);
  void rebuildApList(Renderer& renderer);
  // Pushes live signal values into the existing rows. Returns true if any changed.
  bool syncApRows();
  // Reconciles per-interface wired pending actions before rebuilds, and syncs
  // button/dropdown enabled states afterward.
  void reconcilePendingWiredActions();
  void scheduleNextWiredPendingTimeout();
  bool anyWiredSelectOpen() const noexcept;
  bool syncWiredCard();
  std::string resolvedWiredProfilePath(const WiredDeviceInfo& device) const;
  bool requestWiredDeviceConnect(const WiredDeviceInfo& device, const std::string& profilePath);
  void requestWiredDeviceDisconnect(const WiredDeviceInfo& device);
  void beginPendingWiredAction(const std::string& devicePath, PendingWiredAction action);
  // Same for the cellular rows and the cellular toggle. Returns true if any changed.
  bool syncCellularCard();
  // GNOME-style mobile-data semantics when the network backend owns a saved gsm
  // connection (toggle reflects cellularActive); otherwise raw modem power.
  bool cellularToggleChecked() const;
  bool cellularToggleDisplayChecked() const;
  void requestCellularEnabled(bool enabled);
  void syncPasswordCard();
  // Recreates one input per field of the pending VPN request.
  void rebuildVpnFields();
  // Moves keyboard focus into the prompt once after it appears on the active tab.
  void focusPendingPasswordPrompt();
  void showPasswordPrompt(const NetworkSecretAgent::SecretRequest& request);
  void showPasswordPrompt(const AccessPointInfo& ap);
  void submitPasswordPrompt(const std::string& value);
  void cancelPasswordPrompt();
  void clearPasswordPrompt();
  // Reads the enterprise form back out. Password comes from the shared field.
  network_enterprise::EnterpriseCredentials collectEnterpriseCredentials(const std::string& password) const;
  // Shows a message inside the credential card; empty hides the row. The prompt
  // stays open so the user can correct what is wrong.
  void setCredentialError(const std::string& message);
  // Reason this access point cannot be joined with a password, empty when it can.
  std::string enterpriseBlockReason(const AccessPointInfo& ap) const;
  std::string structureKey(
      const std::vector<AccessPointInfo>& aps, const std::vector<VpnConnectionInfo>& vpns,
      const std::vector<WiredDeviceInfo>& wiredDevices
  ) const;

  INetworkService* m_network = nullptr;
  NetworkSecretAgent* m_secrets = nullptr;
  ExternalIpService* m_externalIpService = nullptr;
  ModemManagerService* m_modem = nullptr;

  Flex* m_rootLayout = nullptr;
  Flex* m_currentCard = nullptr;
  Label* m_currentTitle = nullptr;
  Label* m_currentDetail = nullptr;
  Flex* m_passwordCard = nullptr;
  Label* m_passwordTitle = nullptr;
  Input* m_passwordInput = nullptr;
  Button* m_passwordRevealButton = nullptr;
  // 802.1X form. Hidden for pre-shared-key networks, which keep the single
  // password field below it.
  Flex* m_enterpriseFields = nullptr;
  Select* m_eapSelect = nullptr;
  Select* m_phase2Select = nullptr;
  Input* m_identityInput = nullptr;
  Input* m_anonymousIdentityInput = nullptr;
  Input* m_caCertInput = nullptr;
  Input* m_domainMatchInput = nullptr;
  Label* m_credentialError = nullptr;
  // VPN prompts: the plugin's explanation, and one input per field it asked for,
  // in place of the single password field.
  Label* m_passwordMessage = nullptr;
  Flex* m_vpnFields = nullptr;
  std::vector<Input*> m_vpnInputs;
  ScrollView* m_listScroll = nullptr;
  Flex* m_list = nullptr;

  Button* m_rescanButton = nullptr;
  Toggle* m_wifiToggle = nullptr;
  Flex* m_currentRow = nullptr;
  Button* m_disconnectButton = nullptr;
  Spinner* m_scanSpinner = nullptr;
  bool m_vpnVisible = true;
  bool m_wiredExpanded = true;
  bool m_wiredRebuildDeferred = false;

  Collapsible* m_wiredCardCollapsible = nullptr;
  std::unordered_map<std::string, WiredDeviceRow*> m_wiredRows;
  std::unordered_set<std::string> m_expandedWiredDevices;
  std::unordered_map<std::string, std::string> m_selectedWiredProfiles;
  std::unordered_map<std::string, PendingWiredAction> m_pendingWiredActions;

  std::unordered_map<std::string, AccessPointRow*> m_apRows;

  Toggle* m_cellularToggle = nullptr;
  std::vector<CellularRow*> m_cellularRows;

  std::string m_lastStructureKey;
  float m_lastListWidth = -1.0F;

  bool m_hasPendingSecret = false;
  bool m_pendingEnterprise = false;
  bool m_focusPasswordPrompt = false;
  std::string m_pendingSsid;
  std::optional<AccessPointInfo> m_pendingAccessPoint;
  bool m_pendingVpn = false;
  std::string m_pendingMessage;
  std::vector<NetworkSecretAgent::SecretField> m_pendingVpnFields;
  bool m_vpnFieldsDirty = false;
  bool m_active = false;

  // Disconnect stays disabled from click until the requested transition
  // lands (or times out), so a click on stale state cannot race another action.
  PendingAction m_pendingAction = PendingAction::None;
  NetworkConnectivity m_pendingBaselineKind = NetworkConnectivity::Unknown;
  std::string m_pendingBaselineInterface;
  std::string m_pendingBaselineSsid;
  std::chrono::steady_clock::time_point m_actionPendingSince;

  bool m_wifiTogglePending = false;
  bool m_wifiToggleTarget = false;
  bool m_wifiToggleWriteComplete = false;
  bool m_wifiToggleTargetObserved = false;
  std::uint64_t m_wifiToggleRequestGeneration = 0;

  // A cellular request is only observable once ModemManager and NM have walked
  // the modem through enable/registration, so the switch shows the requested
  // position until then. It stays clickable: a second click just retargets.
  bool m_cellularTogglePending = false;
  bool m_cellularToggleTarget = false;
  std::chrono::steady_clock::time_point m_cellularTogglePendingSince;

  Timer m_actionPendingTimer;
  Timer m_wiredPendingTimer;
  Timer m_cellularTogglePendingTimer;

  static constexpr std::chrono::seconds kActionPendingTimeout = std::chrono::seconds(6);
  static constexpr std::chrono::milliseconds kWiredSelectDeferredPoll = std::chrono::milliseconds(200);
  static constexpr std::chrono::seconds kCellularPendingTimeout = std::chrono::seconds(25);
};
