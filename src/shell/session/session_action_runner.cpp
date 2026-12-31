#include "shell/session/session_action_runner.h"

#include "compositors/compositor_detect.h"
#include "compositors/compositor_platform.h"
#include "core/log.h"
#include "dbus/logind/user_switcher.h"
#include "i18n/i18n.h"
#include "notification/notifications.h"
#include "shell/lockscreen/lock_screen.h"
#include "system/process.h"
#include "util/string_utils.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {

  constexpr Logger kLog("session");
  constexpr std::chrono::milliseconds kPowerCommandTimeout{5000};

  enum class PowerLaunchMode {
    Blocking,
    Detached,
  };

  const char* valueOrUnset(const char* value) { return value != nullptr && value[0] != '\0' ? value : "<unset>"; }

  void logActionContext(std::string_view action) {
    const compositors::CompositorKind compositor = compositors::detect();
    kLog.info(
        "{} requested: compositor={} env_hint=\"{}\" xdg_session_id={} user={}", action, compositors::name(compositor),
        compositors::envHint(), valueOrUnset(std::getenv("XDG_SESSION_ID")), valueOrUnset(std::getenv("USER"))
    );
  }

  std::string commandLabel(const std::vector<std::string>& args) {
    std::string label;
    for (const std::string& arg : args) {
      if (arg.empty()) {
        continue;
      }
      if (!label.empty()) {
        label += ' ';
      }
      label += arg;
    }
    return label.empty() ? "<empty>" : label;
  }

  void
  logSessionCommandFailure(std::string_view action, std::string_view commandLabel, const process::RunResult& result) {
    if (result.timedOut) {
      kLog.warn("{}: {} timed out after {}ms", action, commandLabel, kPowerCommandTimeout.count());
    } else if (!result.err.empty()) {
      kLog.warn("{}: {} failed with code {}: {}", action, commandLabel, result.exitCode, result.err);
    } else if (!result.out.empty()) {
      kLog.warn("{}: {} failed with code {}: {}", action, commandLabel, result.exitCode, result.out);
    } else {
      kLog.warn("{}: {} failed with code {}", action, commandLabel, result.exitCode);
    }
  }

  const std::vector<std::vector<std::string>>& suspendCommandVariants() {
    static const std::vector<std::vector<std::string>> variants = {
        {"systemctl", "suspend"},
        {"loginctl", "suspend"},
        {"pm-suspend"},
        {"zzz"},
        {"pkexec", "pm-suspend"},
        {"run0", "pm-suspend"},
        {"pkexec", "sh", "-c", "echo mem > /sys/power/state"},
        {"run0", "sh", "-c", "echo mem > /sys/power/state"},
        {"sudo", "-n", "pm-suspend"},
        {"sudo", "-n", "zzz"},
        {"sudo", "-n", "sh", "-c", "echo mem > /sys/power/state"},
    };
    return variants;
  }

  const std::vector<std::vector<std::string>>& rebootCommandVariants() {
    static const std::vector<std::vector<std::string>> variants = {
        {"systemctl", "reboot"}, {"loginctl", "reboot"}, {"reboot"},         {"/sbin/reboot"},
        {"/usr/sbin/reboot"},    {"pkexec", "reboot"},   {"run0", "reboot"}, {"sudo", "-n", "reboot"},
    };
    return variants;
  }

  const std::vector<std::vector<std::string>>& rebootUefiCommandVariants() {
    static const std::vector<std::vector<std::string>> variants = {
        {"systemctl", "reboot", "--firmware-setup"},
    };
    return variants;
  }

  const std::vector<std::vector<std::string>>& shutdownCommandVariants() {
    static const std::vector<std::vector<std::string>> variants = {
        {"systemctl", "poweroff"}, {"loginctl", "poweroff"}, {"poweroff"},         {"/sbin/poweroff"},
        {"/usr/sbin/poweroff"},    {"pkexec", "poweroff"},   {"run0", "poweroff"}, {"sudo", "-n", "poweroff"},
    };
    return variants;
  }

  [[nodiscard]] bool runResolvedPowerCommand(
      std::string_view action, const std::vector<std::vector<std::string>>& commands,
      std::optional<std::size_t>& cacheIdx, PowerLaunchMode mode
  ) {
    if (commands.empty()) {
      kLog.warn("{}: no supported command found", action);
      cacheIdx.reset();
      return false;
    }

    bool attempted = false;
    const std::size_t start = cacheIdx.value_or(0) % commands.size();
    for (std::size_t offset = 0; offset < commands.size(); ++offset) {
      const std::size_t idx = (start + offset) % commands.size();
      const auto& command = commands[idx];
      if (command.empty() || command.front().empty()) {
        continue;
      }

      const char* executable = command.front().c_str();
      if (!process::commandExists(executable)) {
        kLog.debug("{}: {} not found", action, executable);
        continue;
      }

      attempted = true;
      const std::string label = commandLabel(command);
      if (mode == PowerLaunchMode::Detached) {
        if (process::runAsync(command)) {
          kLog.info("{}: {} launched", action, label);
          cacheIdx = idx;
          return true;
        }
        kLog.warn("{}: {} failed to launch", action, label);
        continue;
      }

      const process::RunResult result = process::runSyncWithTimeout(command, kPowerCommandTimeout);
      if (result) {
        kLog.info("{}: {} accepted", action, label);
        cacheIdx = idx;
        return true;
      }
      logSessionCommandFailure(action, label, result);
    }

    if (!attempted) {
      kLog.warn("{}: no supported command found", action);
    } else {
      kLog.warn("{}: all command methods failed", action);
    }
    cacheIdx.reset();
    return false;
  }

  [[nodiscard]] bool runPowerOverride(std::string_view action, const std::string& command, PowerLaunchMode mode) {
    if (mode == PowerLaunchMode::Detached) {
      if (process::runAsync(command)) {
        kLog.info("{}: custom override launched", action);
        return true;
      }
      kLog.warn("{}: custom override failed to launch", action);
      return false;
    }

    const process::RunResult result = process::runSync(command);
    if (result) {
      kLog.info("{}: custom override accepted", action);
      return true;
    }
    logSessionCommandFailure(action, command, result);
    return false;
  }

  [[nodiscard]] bool runPowerActionResolved(
      std::string_view action, const std::optional<std::string>& commandOverride,
      const std::vector<std::vector<std::string>>& variants, std::optional<std::size_t>& cacheIdx, PowerLaunchMode mode
  ) {
    if (commandOverride.has_value()) {
      return runPowerOverride(action, *commandOverride, mode);
    }
    return runResolvedPowerCommand(action, variants, cacheIdx, mode);
  }

  // `systemctl reboot --firmware-setup` needs systemd and a UEFI boot.
  bool rebootUefiSupported() {
    std::error_code ec;
    return std::filesystem::is_directory("/sys/firmware/efi", ec) && process::commandExists("systemctl");
  }

  [[nodiscard]] bool requestLock(LockScreen& lockScreen) {
    logActionContext("lock");
    if (!lockScreen.lock()) {
      kLog.warn("lock: lock screen request failed");
      return false;
    }
    kLog.info("lock: lock screen requested");
    return true;
  }

  void runPowerAction(std::function<bool()> hook, std::function<bool()> action, std::string_view actionName) {
    std::thread([hook = std::move(hook), action = std::move(action), actionName = std::string(actionName)] mutable {
      // A failing hook (e.g. killing an app that isn't running) must not block the action.
      if (hook && !hook()) {
        kLog.warn("{}: a configured hook failed, continuing", actionName);
      }
      if (!action()) {
        kLog.warn("{} failed after hooks completed", actionName);
      }
    }).detach();
  }

  void runShellCommand(std::function<bool()> hook, std::string command, std::string_view actionName) {
    std::thread([hook = std::move(hook), command = std::move(command), actionName = std::string(actionName)] mutable {
      if (hook && !hook()) {
        kLog.warn("{}: a configured hook failed, continuing", actionName);
      }
      if (!process::runAsync(command)) {
        kLog.warn("{}: command failed", actionName);
      }
    }).detach();
  }

} // namespace

SessionActionRunner::SessionActionRunner(CompositorPlatform& platform, LockScreen& lockScreen, SessionActionHooks hooks)
    : m_platform(platform), m_lockScreen(lockScreen), m_hooks(std::move(hooks)) {}

void SessionActionRunner::setHooks(SessionActionHooks hooks) { m_hooks = std::move(hooks); }

void SessionActionRunner::setPowerConfig(const ShellSessionConfig::ShellSessionPowerConfig& power) {
  std::scoped_lock lock(m_powerMutex);
  m_suspendCommandOverride = power.suspend;
  m_rebootCommandOverride = power.reboot;
  m_shutdownCommandOverride = power.shutdown;
  m_cachedSuspendAutoStartIdx.reset();
  m_cachedRebootAutoStartIdx.reset();
  m_cachedRebootUefiAutoStartIdx.reset();
  m_cachedShutdownAutoStartIdx.reset();
}

void SessionActionRunner::invoke(const SessionPanelActionConfig& cfg) const {
  // Before the generic command branch: a switch_user row with its own command must still lock first.
  if (cfg.action == "switch_user") {
    std::optional<std::string> command;
    if (cfg.command.has_value() && !StringUtils::trim(*cfg.command).empty()) {
      command = StringUtils::trim(*cfg.command);
    }
    const auto request = switchUser(std::move(command));
    // Already under way or a password being checked: the lock screen shows that much.
    if (request == SwitchUserRequest::Unavailable || request == SwitchUserRequest::NotLocked) {
      notify::error(
          "Noctalia", i18n::tr("session.errors.switch-user-title"), i18n::tr("session.errors.switch-user-body")
      );
    }
    return;
  }

  if (cfg.command.has_value() && !StringUtils::trim(*cfg.command).empty()) {
    runShellCommand(hookFor(cfg.action), StringUtils::trim(*cfg.command), cfg.action);
    return;
  }

  if (cfg.action == "command") {
    kLog.warn("session panel: custom action missing command");
    return;
  }

  if (cfg.action == "logout") {
    runPowerAction(m_hooks.onLogout, [platform = &m_platform] { return platform->requestSessionExit(); }, "logout");
    return;
  }
  if (cfg.action == "suspend") {
    runPowerAction({}, [this] { return requestSuspendDetached(); }, "suspend");
    return;
  }
  if (cfg.action == "lock_and_suspend") {
    if (!lockThenSuspendDetached()) {
      notify::error("Noctalia", i18n::tr("session.errors.lock-title"), i18n::tr("session.errors.lock-body"));
    }
    return;
  }
  if (cfg.action == "reboot") {
    runPowerAction(m_hooks.onReboot, [this] { return requestRebootDetached(); }, "reboot");
    return;
  }
  if (cfg.action == "reboot_uefi") {
    // Check before the rebooting hook runs so an unsupported system doesn't fire it for nothing.
    if (!rebootUefiSupported()) {
      kLog.error("reboot_uefi: requires systemd and a UEFI boot");
      return;
    }
    runPowerAction(m_hooks.onReboot, [this] { return requestRebootUefiDetached(); }, "reboot_uefi");
    return;
  }
  if (cfg.action == "shutdown") {
    runPowerAction(m_hooks.onShutdown, [this] { return requestShutdownDetached(); }, "shutdown");
    return;
  }
  if (cfg.action == "lock") {
    if (!lock()) {
      notify::error("Noctalia", i18n::tr("session.errors.lock-title"), i18n::tr("session.errors.lock-body"));
    }
    return;
  }
}

std::function<bool()> SessionActionRunner::hookFor(std::string_view action) const {
  if (action == "logout") {
    return m_hooks.onLogout;
  }
  if (action == "reboot" || action == "reboot_uefi") {
    return m_hooks.onReboot;
  }
  if (action == "shutdown") {
    return m_hooks.onShutdown;
  }
  return {};
}

bool SessionActionRunner::lock() const { return requestLock(m_lockScreen); }

void SessionActionRunner::setUserSwitcher(UserSwitcher* userSwitcher) { m_userSwitcher = userSwitcher; }

bool SessionActionRunner::canSwitchUser() const { return m_userSwitcher != nullptr && m_userSwitcher->available(); }

lockscreen::SwitchUserSupport SessionActionRunner::switchUserSupport() const {
  if (m_userSwitcher == nullptr) {
    return lockscreen::SwitchUserSupport::None;
  }
  return m_userSwitcher->available() ? lockscreen::SwitchUserSupport::Available
                                     : lockscreen::SwitchUserSupport::CommandOnly;
}

SwitchUserRequest SessionActionRunner::switchUser(std::optional<std::string> command) const {
  logActionContext("switch_user");
  if (m_userSwitcher == nullptr) {
    kLog.warn("switch_user: no system bus to reach a display manager or logind");
    return SwitchUserRequest::Unavailable;
  }
  // Checked before locking: a refused request must not lock the session as a side effect.
  if (m_lockScreen.userSwitchInProgress()) {
    return SwitchUserRequest::InProgress;
  }
  // Nowhere to go any more (a menu opened before the login screen closed), or asked from outside the
  // seat (IPC while another session is in front): refused, still without locking.
  if (!command.has_value() && !m_userSwitcher->available()) {
    kLog.info("switch_user: refused, no login screen to switch to");
    return SwitchUserRequest::Unavailable;
  }
  if (!m_lockScreen.sessionMayHaveSeat()) {
    kLog.info("switch_user: refused, another session has the seat");
    return SwitchUserRequest::Unavailable;
  }
  // Never leave this session unlocked behind another user's: no lock, no switch. A lock still
  // pending opens the switcher once the compositor confirms it.
  if (!m_lockScreen.isActive() && !requestLock(m_lockScreen)) {
    return SwitchUserRequest::NotLocked;
  }
  // A lock deferred for want of an output is not a lock: refuse instead of waiting silently.
  if (!m_lockScreen.isActive()) {
    kLog.warn("switch_user: refused, the session lock is not up");
    return SwitchUserRequest::NotLocked;
  }
  const auto request = m_lockScreen.requestUserSwitch(std::move(command));
  if (request != SwitchUserRequest::Taken) {
    kLog.info("switch_user: not taken by the lock screen ({})", static_cast<int>(request));
  }
  return request;
}

bool SessionActionRunner::requestSuspendDetached() const {
  logActionContext("suspend");
  if (m_hooks.onBeforePlainSuspend) {
    m_hooks.onBeforePlainSuspend();
  }
  std::scoped_lock lock(m_powerMutex);
  const bool started = runPowerActionResolved(
      "suspend", m_suspendCommandOverride, suspendCommandVariants(), m_cachedSuspendAutoStartIdx,
      PowerLaunchMode::Detached
  );
  if (!started && m_hooks.onPlainSuspendAborted) {
    m_hooks.onPlainSuspendAborted();
  }
  return started;
}

bool SessionActionRunner::requestRebootDetached() const {
  logActionContext("reboot");
  std::scoped_lock lock(m_powerMutex);
  return runPowerActionResolved(
      "reboot", m_rebootCommandOverride, rebootCommandVariants(), m_cachedRebootAutoStartIdx, PowerLaunchMode::Detached
  );
}

bool SessionActionRunner::requestRebootUefiDetached() const {
  logActionContext("reboot_uefi");
  std::scoped_lock lock(m_powerMutex);
  return runPowerActionResolved(
      "reboot_uefi", std::nullopt, rebootUefiCommandVariants(), m_cachedRebootUefiAutoStartIdx,
      PowerLaunchMode::Detached
  );
}

bool SessionActionRunner::requestShutdownDetached() const {
  logActionContext("shutdown");
  std::scoped_lock lock(m_powerMutex);
  return runPowerActionResolved(
      "shutdown", m_shutdownCommandOverride, shutdownCommandVariants(), m_cachedShutdownAutoStartIdx,
      PowerLaunchMode::Detached
  );
}

bool SessionActionRunner::lockThenSuspendDetached() const {
  m_lockScreen.runAfterSessionLocked([this] { (void)requestSuspendDetached(); });
  m_lockScreen.prepareForSleep();
  return true;
}
