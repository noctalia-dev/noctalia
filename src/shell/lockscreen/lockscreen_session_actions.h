#pragma once

#include "config/config_types.h"

#include <cstdint>
#include <vector>

namespace lockscreen {

  // What switch_user can do here, as the session action runner sees it.
  enum class SwitchUserSupport : std::uint8_t {
    None,        // no system bus: nothing can switch, not even a row's own command
    CommandOnly, // no login screen found: only a row with its own command
    Available,   // a login screen or another session to switch to
  };

  // switch_user rows follow `switchUser`: with CommandOnly a built-in row is dropped and one with its
  // own command stays; with None every one is dropped.
  std::vector<SessionPanelActionConfig> resolveSessionActions(
      const std::vector<SessionPanelActionConfig>& configured, const std::vector<SessionPanelActionConfig>& defaults,
      SwitchUserSupport switchUser = SwitchUserSupport::CommandOnly
  );

  // A switch_user row that cannot switch (see resolveSessionActions).
  [[nodiscard]] bool isUnavailableSwitchUser(const SessionPanelActionConfig& row, SwitchUserSupport switchUser);

} // namespace lockscreen
