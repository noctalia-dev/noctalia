#pragma once

#include "config/power_profiles.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

class SystemBus;
class IpcService;

namespace sdbus {
  class IProxy;
}

std::string profileLabel(std::string_view profile);
std::string_view profileGlyphName(std::string_view profile);

struct PowerProfilesState {
  std::string activeProfile;
  std::vector<std::string> profiles;
  std::string performanceInhibited;
  std::string backend;
  std::string error;
  std::map<std::string, std::string> descriptions;

  bool operator==(const PowerProfilesState&) const = default;
};

enum class PowerProfilesChangeOrigin : std::uint8_t {
  External,
  Noctalia,
};

class PowerProfilesService {
public:
  using ChangeCallback = std::function<void(const PowerProfilesState&, PowerProfilesChangeOrigin)>;

  explicit PowerProfilesService(SystemBus& bus);
  ~PowerProfilesService();

  void setChangeCallback(ChangeCallback callback);
  void refresh();
  void configure(const PowerProfileConfig& config);
  power::Presentation presentation(std::string_view id, bool osd = false) const;
  const std::vector<std::string>& visibleProfiles() const { return m_visible; }
  std::uint64_t revision() const { return m_revision; }
  const PowerProfileConfig& config() const { return m_config; }

  bool hasStateSnapshot() const noexcept { return m_hasStateSnapshot; }
  const PowerProfilesState& state() const noexcept { return m_state; }
  const std::string& activeProfile() const noexcept { return m_state.activeProfile; }
  const std::vector<std::string>& profiles() const noexcept { return m_state.profiles; }

  [[nodiscard]] bool setActiveProfile(std::string_view profile, bool feedback = false);
  [[nodiscard]] bool cycleActiveProfile(int direction = 1, bool feedback = false);
  bool feedbackRequested() const { return m_feedback; }

  void registerIpc(IpcService& ipc);

private:
  [[nodiscard]] PowerProfilesChangeOrigin consumeActiveProfileChangeOrigin(std::string_view profile);
  void emitChangedIfNeeded(PowerProfilesState next, bool stateSnapshot);

  void restart();
  void finishRefresh(PowerProfilesState next);
  void refreshTuned();
  void finishSwitch(std::string error);
  void updateLists();

  SystemBus& m_bus;
  std::unique_ptr<sdbus::IProxy> m_owner;
  std::unique_ptr<sdbus::IProxy> m_tuned;
  PowerProfileConfig m_config;
  std::vector<std::string> m_visible;
  std::vector<std::string> m_cycle;
  std::string m_queued;
  std::string m_switchError;
  bool m_switching = false;
  bool m_feedback = false;
  bool m_queuedFeedback = false;
  std::uint64_t m_revision = 0;
  std::unique_ptr<sdbus::IProxy> m_proxy;
  std::shared_ptr<int> m_lifetimeToken = std::make_shared<int>(0);
  PowerProfilesState m_state;
  std::optional<std::string> m_pendingLocalActiveProfile;
  ChangeCallback m_changeCallback;
  bool m_hasStateSnapshot = false;
  bool m_refreshInFlight = false;
  bool m_refreshQueued = false;
};
