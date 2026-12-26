#pragma once

#include "config/config_types.h"

#include <vector>

namespace lockscreen {

  // `switchUserAvailable`: a login screen to switch to. Without one, a built-in
  // switch_user row is dropped; one with its own command stays.
  std::vector<SessionPanelActionConfig> resolveSessionActions(
      const std::vector<SessionPanelActionConfig>& configured, const std::vector<SessionPanelActionConfig>& defaults,
      bool switchUserAvailable = false
  );

  // A switch_user row that has nowhere to switch to (see resolveSessionActions).
  [[nodiscard]] bool isUnavailableSwitchUser(const SessionPanelActionConfig& row, bool switchUserAvailable);

} // namespace lockscreen
