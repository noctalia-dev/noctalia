#include "shell/lockscreen/lockscreen_session_actions.h"

#include "shell/session/session_action_meta.h"
#include "util/string_utils.h"

#include <algorithm>

namespace {

  bool hasEnabledSuspend(const std::vector<SessionPanelActionConfig>& actions) {
    return std::ranges::any_of(actions, [](const SessionPanelActionConfig& row) {
      return row.enabled && row.action == "suspend";
    });
  }

  std::vector<SessionPanelActionConfig>
  filterActions(const std::vector<SessionPanelActionConfig>& actions, lockscreen::SwitchUserSupport switchUser) {
    const bool explicitSuspend = hasEnabledSuspend(actions);
    std::vector<SessionPanelActionConfig> out;
    out.reserve(actions.size());

    for (const auto& row : actions) {
      if (!row.enabled || !session_action::isKnown(row.action) || row.action == "lock") {
        continue;
      }
      if (row.action == "command" && (!row.command.has_value() || StringUtils::trim(*row.command).empty())) {
        continue;
      }
      if (row.action == "lock_and_suspend" && explicitSuspend) {
        continue;
      }
      if (lockscreen::isUnavailableSwitchUser(row, switchUser)) {
        continue;
      }
      out.push_back(row);
    }
    return out;
  }

} // namespace

bool lockscreen::isUnavailableSwitchUser(const SessionPanelActionConfig& row, SwitchUserSupport switchUser) {
  if (row.action != "switch_user" || switchUser == SwitchUserSupport::Available) {
    return false;
  }
  return switchUser == SwitchUserSupport::None || !row.command.has_value() || StringUtils::trim(*row.command).empty();
}

std::vector<SessionPanelActionConfig> lockscreen::resolveSessionActions(
    const std::vector<SessionPanelActionConfig>& configured, const std::vector<SessionPanelActionConfig>& defaults,
    SwitchUserSupport switchUser
) {
  auto resolved = filterActions(configured, switchUser);
  if (resolved.empty()) {
    resolved = filterActions(defaults, switchUser);
  }
  return resolved;
}
