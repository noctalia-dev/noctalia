#pragma once

#include "core/timer_manager.h"
#include "dbus/bluetooth/bluetooth_agent.h"
#include "dbus/bluetooth/bluetooth_service.h"
#include "shell/control_center/tab.h"

#include <chrono>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

class BluetoothDeviceRow;
class Button;
class ObexAgent;
class Flex;
class Input;
class Label;
class ScrollView;
class Spinner;
class Toggle;

class BluetoothTab : public Tab {
public:
  BluetoothTab(BluetoothService* service, BluetoothAgent* agent, ObexAgent* obexAgent);
  ~BluetoothTab() override;

  std::unique_ptr<Flex> create() override;
  std::unique_ptr<Flex> createHeaderActions() override;
  void onClose() override;
  void setActive(bool active) override;

private:
  void doLayout(Renderer& renderer, float contentWidth, float bodyHeight) override;
  void doUpdate(Renderer& renderer) override;
  void onPanelCardOpacityChanged(float opacity) override;

  // Discovery started by this tab's Rescan. Pending until BlueZ confirms Discovering,
  // so a stop still fires while StartDiscovery is in flight.
  enum class DiscoveryLease : std::uint8_t {
    None,
    Pending,
    Active,
  };

  // Reconciles the lease with the adapter state; drops it when discovery ended elsewhere.
  void syncDiscoveryLease();
  // Forgets the lease without asking BlueZ to stop.
  void releaseDiscoveryLease();
  // Releases the lease and stops the discovery this tab started.
  void stopRequestedDiscovery();

  void syncHeader();
  // Rebuilds the active-transfer card from the ObexAgent snapshot when it changes.
  void syncTransferCard(Renderer& renderer);
  void syncPairingCard();
  void rebuildDeviceList(Renderer& renderer);
  // Pushes live metric values into the existing rows. Returns true if any changed.
  bool syncDeviceRows();
  std::string structureKey(const std::vector<BluetoothDeviceInfo>& devices) const;

  BluetoothService* m_service = nullptr;
  BluetoothAgent* m_agent = nullptr;
  ObexAgent* m_obexAgent = nullptr;
  int m_obexChangeToken = -1;

  Flex* m_rootLayout = nullptr;

  Flex* m_pairingCard = nullptr;
  Label* m_pairingTitle = nullptr;
  Label* m_pairingDetail = nullptr;
  Label* m_pairingCode = nullptr;
  Flex* m_pairingInputRow = nullptr;
  Input* m_pairingInput = nullptr;
  Flex* m_pairingButtonRow = nullptr;
  Button* m_pairingAccept = nullptr;
  Button* m_pairingTrustAndAllow = nullptr;
  Button* m_pairingReject = nullptr;

  ScrollView* m_listScroll = nullptr;
  Flex* m_list = nullptr;
  // Active OBEX transfer card, inserted after the adapter card while receiving.
  Flex* m_transferCard = nullptr;
  std::string m_transferKey;
  // First child of m_list, kept across list rebuilds so the scan spinner keeps spinning.
  Flex* m_adapterCard = nullptr;

  Toggle* m_powerToggle = nullptr;
  Toggle* m_discoverableToggle = nullptr;
  Button* m_rescanButton = nullptr;
  Spinner* m_scanSpinner = nullptr;

  Timer m_discoveryTimer;
  DiscoveryLease m_discoveryLease = DiscoveryLease::None;

  std::unordered_map<std::string, BluetoothDeviceRow*> m_deviceRows;

  // Order in which Available devices were first listed; new ones append so rows never move.
  std::unordered_map<std::string, std::uint64_t> m_firstSeen;
  std::uint64_t m_nextSeen = 0;
  // Defers rebuilds that only touch the Available section while a scan churns it.
  Timer m_rebuildTimer;
  std::chrono::steady_clock::time_point m_lastRebuildAt;

  std::string m_lastStructureKey;
  float m_lastListWidth = -1.0F;
};
