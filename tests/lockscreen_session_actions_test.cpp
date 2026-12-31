#include "config/config_types.h"
#include "shell/lockscreen/lockscreen_session_actions.h"
#include "tests/test_check.h"

#include <cstddef>
#include <string>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace {

  SessionPanelActionConfig action(std::string name) { return SessionPanelActionConfig{.action = std::move(name)}; }

  std::vector<std::string> names(const std::vector<SessionPanelActionConfig>& actions) {
    std::vector<std::string> out;
    out.reserve(actions.size());
    for (const auto& row : actions) {
      out.push_back(row.action);
    }
    return out;
  }

} // namespace

int main() {
  const std::vector defaults = {
      action("lock"), action("logout"), action("lock_and_suspend"), action("reboot"), action("shutdown")
  };

  TEST_CHECK(
      names(lockscreen::resolveSessionActions(defaults, defaults))
      == std::vector<std::string>({"logout", "lock_and_suspend", "reboot", "shutdown"})
  );

  auto oldExplicit = defaults;
  oldExplicit[2].label = "Sleep safely";
  oldExplicit[2].glyph = "bed";
  oldExplicit[2].variant = SessionActionButtonVariant::Primary;
  const auto resolvedExplicit = lockscreen::resolveSessionActions(oldExplicit, defaults);
  TEST_CHECK(resolvedExplicit.size() == 4);
  TEST_CHECK(resolvedExplicit[1] == oldExplicit[2]);

  const std::vector withSuspend = {action("logout"), action("lock_and_suspend"), action("suspend"), action("shutdown")};
  TEST_CHECK(
      names(lockscreen::resolveSessionActions(withSuspend, defaults))
      == std::vector<std::string>({"logout", "suspend", "shutdown"})
  );

  auto disabledSuspend = action("suspend");
  disabledSuspend.enabled = false;
  const std::vector withDisabledSuspend = {action("lock_and_suspend"), disabledSuspend, action("reboot")};
  TEST_CHECK(
      names(lockscreen::resolveSessionActions(withDisabledSuspend, defaults))
      == std::vector<std::string>({"lock_and_suspend", "reboot"})
  );

  auto customLockAndSuspend = action("lock_and_suspend");
  customLockAndSuspend.command = "systemctl sleep";
  customLockAndSuspend.label = "Sleep then hibernate";
  customLockAndSuspend.glyph = "bed";
  customLockAndSuspend.variant = SessionActionButtonVariant::Primary;
  const std::vector withCustomCommand = {customLockAndSuspend, action("shutdown")};
  TEST_CHECK(lockscreen::resolveSessionActions(withCustomCommand, defaults) == withCustomCommand);

  customLockAndSuspend.enabled = false;
  const std::vector withDisabledCustomCommand = {customLockAndSuspend, action("shutdown")};
  TEST_CHECK(
      names(lockscreen::resolveSessionActions(withDisabledCustomCommand, defaults))
      == std::vector<std::string>({"shutdown"})
  );

  auto emptyCommand = action("command");
  emptyCommand.command = "  ";
  const std::vector invalidOnly = {action("lock"), emptyCommand, action("unknown")};
  TEST_CHECK(
      names(lockscreen::resolveSessionActions(invalidOnly, defaults))
      == std::vector<std::string>({"logout", "lock_and_suspend", "reboot", "shutdown"})
  );

  // switch_user shows only with somewhere to switch to, unless the row runs its own command.
  const std::vector withSwitchUser = {action("logout"), action("switch_user"), action("shutdown")};
  TEST_CHECK(
      names(lockscreen::resolveSessionActions(withSwitchUser, defaults))
      == std::vector<std::string>({"logout", "shutdown"})
  );
  TEST_CHECK(
      names(lockscreen::resolveSessionActions(withSwitchUser, defaults, lockscreen::SwitchUserSupport::Available))
      == std::vector<std::string>({"logout", "switch_user", "shutdown"})
  );
  auto customSwitchUser = action("switch_user");
  customSwitchUser.command = "dm-tool switch-to-greeter";
  TEST_CHECK(lockscreen::resolveSessionActions({customSwitchUser}, defaults) == std::vector{customSwitchUser});
  // Without a system bus the runner refuses every switch, its own command included: no row either.
  TEST_CHECK(
      names(
          lockscreen::resolveSessionActions(
              {customSwitchUser, action("shutdown")}, defaults, lockscreen::SwitchUserSupport::None
          )
      )
      == std::vector<std::string>({"shutdown"})
  );

  // The built-in defaults list it after Log Out, and number every row 1 to 6 in order.
  const auto builtin = defaultSessionPanelActions();
  TEST_CHECK(builtin.size() == 6);
  for (std::size_t i = 0; i < builtin.size(); ++i) {
    TEST_CHECK(builtin[i].shortcut.has_value() && builtin[i].shortcut->sym == XKB_KEY_1 + i);
  }
  TEST_CHECK(
      names(lockscreen::resolveSessionActions(builtin, builtin))
      == std::vector<std::string>({"logout", "lock_and_suspend", "reboot", "shutdown"})
  );
  TEST_CHECK(
      names(lockscreen::resolveSessionActions(builtin, builtin, lockscreen::SwitchUserSupport::Available))
      == std::vector<std::string>({"logout", "switch_user", "lock_and_suspend", "reboot", "shutdown"})
  );

  return 0;
}
