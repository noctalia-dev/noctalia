#pragma once

#include "shell/control_center/tab.h"

#include <cstdint>
#include <string>
#include <vector>

class Flex;
class Glyph;
class Label;
class ProgressBar;
class Renderer;
class Segmented;
class Separator;
class Toggle;
class UPowerService;
class PowerProfilesService;
class PowerTabTestAccess;
struct UPowerChargeLimitState;

class PowerTab : public Tab {
public:
  PowerTab(UPowerService* upower, PowerProfilesService* powerProfiles);

  std::unique_ptr<Flex> create() override;
  void onClose() override;

private:
  friend class PowerTabTestAccess;

  enum class ChargeLimitMode : std::uint8_t {
    Unsupported,
    UPowerActive,
    UPowerDisabled,
    ExternallyManaged,
    FirmwareManaged,
    ReadOnly,
  };

  struct ChargeLimitControlState {
    bool visible = false;
    bool checked = false;
    bool enabled = false;

    bool operator==(const ChargeLimitControlState&) const = default;
  };

  // The charge-limit state interpreted once for the whole tab: the charging card and the per-battery
  // info line must agree on what is actually happening instead of re-deriving it separately.
  struct ChargeLimitDisplay {
    ChargeLimitMode mode = ChargeLimitMode::Unsupported;
    ChargeLimitControlState control{};
    std::string configured;   // configured UPower preset, as displayed text ("" when absent)
    std::string effective;    // thresholds the kernel applies, as displayed text ("" when absent)
    bool restrictive = false; // the effective thresholds actually hold charge below full
    bool permitsFullCharge = false;
    bool toggleShown = false;  // a limit toggle is shown and the limit is not externally managed
    bool toggleOff = false;    // that toggle is off: the battery charges to full
    bool presetActive = false; // that toggle is on: the configured preset describes the battery
  };

  static ChargeLimitMode classifyChargeLimit(const UPowerChargeLimitState& state) noexcept;
  static ChargeLimitControlState chargeLimitControlState(const UPowerChargeLimitState& state) noexcept;
  static bool shouldShowChargeLimit(const UPowerChargeLimitState& state) noexcept;
  static ChargeLimitDisplay chargeLimitDisplay(const UPowerChargeLimitState& state);

  void doLayout(Renderer& renderer, float contentWidth, float bodyHeight) override;
  void doUpdate(Renderer& renderer) override;

  void buildStatusCard(Flex& root, float scale);
  void buildChargingCard(Flex& root, float scale);
  void buildProfilesCard(Flex& root, float scale);
  void buildHealthCard(Flex& root, float scale);
  void buildPeripheralsCard(Flex& root, float scale);

  void syncBatteryStatus();
  void rebuildBatteries();
  void rebuildChargeLimits();
  void syncPowerProfiles();
  void syncBatteryHealth();
  void rebuildPeripherals();

  UPowerService* m_upower = nullptr;
  PowerProfilesService* m_powerProfiles = nullptr;

  Flex* m_root = nullptr;

  // Battery status
  Flex* m_statusCard = nullptr;
  Flex* m_topRow = nullptr;
  Glyph* m_statusGlyph = nullptr;
  Label* m_percentLabel = nullptr;
  Label* m_stateLabel = nullptr;
  ProgressBar* m_levelBar = nullptr;
  Flex* m_timeRow = nullptr;
  Label* m_timeLabel = nullptr;
  Flex* m_rateRow = nullptr;
  Label* m_rateLabel = nullptr;
  Flex* m_batteryList = nullptr;

  struct BatteryStatusRow {
    Flex* row = nullptr;
    Separator* separator = nullptr;
    Label* nameLabel = nullptr;
    Label* pctLabel = nullptr;
    Label* stateLabel = nullptr;
    Flex* infoRow = nullptr;
    Flex* rateGroup = nullptr;
    Label* rateLabel = nullptr;
    Flex* timeGroup = nullptr;
    Label* timeLabel = nullptr;
    Flex* thresholdGroup = nullptr;
    Label* thresholdLabel = nullptr;
    ProgressBar* bar = nullptr;
  };
  std::vector<BatteryStatusRow> m_batteryRows;
  std::string m_lastBatteryKey;

  // Battery charging limits
  Flex* m_chargingCard = nullptr;
  Flex* m_chargingList = nullptr;
  struct ChargeLimitRow {
    Flex* row = nullptr;
    Label* nameLabel = nullptr;
    Label* behaviorLabel = nullptr;
    Label* configuredLabel = nullptr;
    Label* managementLabel = nullptr;
    Label* errorLabel = nullptr;
    Flex* controlRow = nullptr;
    Label* controlLabel = nullptr;
    Toggle* toggle = nullptr;
  };
  std::vector<ChargeLimitRow> m_chargeLimitRows;
  std::string m_lastChargeLimitKey;

  // Power profiles
  Flex* m_profilesCard = nullptr;
  Segmented* m_profiles = nullptr;
  Flex* m_inhibitedRow = nullptr;
  Label* m_inhibitedLabel = nullptr;
  std::vector<std::string> m_profileOrder;
  bool m_syncingProfiles = false;

  // Battery health
  Flex* m_healthCard = nullptr;
  Label* m_healthLabel = nullptr;
  ProgressBar* m_healthBar = nullptr;
  Label* m_designCaption = nullptr;
  Flex* m_healthList = nullptr;

  struct HealthRow {
    Flex* row = nullptr;
    Label* nameLabel = nullptr;
    Label* pctLabel = nullptr;
  };
  std::vector<HealthRow> m_healthRows;
  std::string m_lastHealthKey;

  // Peripheral batteries
  Flex* m_peripheralsCard = nullptr;
  Flex* m_peripheralsList = nullptr;

  struct PeripheralRow {
    std::string path;
    Flex* row = nullptr;
    Label* nameLabel = nullptr;
    Label* pctLabel = nullptr;
    ProgressBar* bar = nullptr;
  };
  std::vector<PeripheralRow> m_peripheralRows;
  std::string m_lastPeripheralKey;
};
