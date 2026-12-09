#include "idle/idle_manager.h"

#include "config/config_types.h"
#include "core/deferred_call.h"
#include "core/log.h"
#include "ext-idle-notify-v1-client-protocol.h"
#include "shell/wayland/shell_globals.h"
#include "wayland/wayland_connection.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <limits>
#include <utility>

namespace {

  constexpr Logger kLog("idle");

  constexpr std::uint32_t kHeartbeatTimeoutMs = 1000;
  constexpr double kMaxIdleTimeoutMs = static_cast<double>(std::numeric_limits<std::uint32_t>::max());

  /// Browsers renew their screensaver inhibit during long playback by dropping it and immediately
  /// taking a new one (Firefox, roughly once a minute, with gaps measured at 370-660ms). Treating such
  /// a gap as a release would restart every idle countdown on each renewal, so a release has to outlive
  /// this window. Kept just above the observed gaps: it is added latency on every genuine pause, and
  /// letting a renewal slip through only costs a countdown restart that playback would suppress anyway.
  constexpr auto kInhibitReleaseDebounce = std::chrono::milliseconds(1000);

  const ext_idle_notification_v1_listener kIdleNotificationListener = {
      .idled = &IdleManager::handleIdled,
      .resumed = &IdleManager::handleResumed,
  };

  const ext_idle_notification_v1_listener kHeartbeatListener = {
      .idled = &IdleManager::handleHeartbeatIdled,
      .resumed = &IdleManager::handleHeartbeatResumed,
  };

  std::uint32_t timeoutSecondsToMilliseconds(double timeoutSeconds) {
    const double timeoutMs = std::clamp(std::ceil(timeoutSeconds * 1000.0), 1.0, kMaxIdleTimeoutMs);
    return static_cast<std::uint32_t>(timeoutMs);
  }

} // namespace

IdleManager::IdleManager() = default;

IdleManager::~IdleManager() {
  clearBehaviors();
  destroyHeartbeat();
}

bool IdleManager::initialize(WaylandConnection& wayland, GraceBeginCallback onBegin, GraceEndCallback onEnd) {
  m_wayland = &wayland;
  m_shellGlobals = &wayland.extension<ShellGlobals>();
  m_onGraceBegin = std::move(onBegin);
  m_onGraceEnd = std::move(onEnd);
  if (!m_shellGlobals->hasIdleNotifier()) {
    kLog.info("idle notify protocol unavailable");
  }
  return true;
}

void IdleManager::setActionRunner(ActionRunner runner) { m_actionRunner = std::move(runner); }

void IdleManager::setLiveIdleChangeCallback(std::function<void()> callback) {
  m_onLiveIdleChange = std::move(callback);
}

void IdleManager::notifyLiveIdleChanged() {
  if (m_onLiveIdleChange) {
    m_onLiveIdleChange();
  }
}

void IdleManager::setScreenSaverInhibitLocks(std::int64_t locks) {
  const std::int64_t next = std::max<std::int64_t>(0, locks);
  if (m_screenSaverInhibitLocks == next) {
    return;
  }
  const bool wasActive = inhibitSourceActive(IdleInhibitSource::ScreenSaver);
  m_screenSaverInhibitLocks = next;

  if (m_screenSaverInhibitLocks > 0) {
    if (m_inhibitReleasePending) {
      kLog.debug("screensaver inhibit renewed within debounce; idle countdowns kept running");
      m_inhibitReleasePending = false;
      m_inhibitReleaseTimer.stop();
    }
    if (!wasActive) {
      onInhibitStarted();
    }
    return;
  }

  if (!wasActive || m_inhibitReleasePending) {
    return;
  }
  m_inhibitReleasePending = true;
  m_inhibitReleaseTimer.start(kInhibitReleaseDebounce, [this] { applyScreenSaverInhibitRelease(); });
}

void IdleManager::applyScreenSaverInhibitRelease() {
  if (!m_inhibitReleasePending) {
    return;
  }
  m_inhibitReleasePending = false;
  if (m_screenSaverInhibitLocks > 0) {
    return;
  }
  onInhibitReleased(IdleInhibitSource::ScreenSaver);
}

void IdleManager::setCaffeineActive(bool active) {
  setInhibitFlag(m_caffeineActive, IdleInhibitSource::Caffeine, active);
}

void IdleManager::setLogindIdleInhibited(bool inhibited) {
  setInhibitFlag(m_logindIdleInhibited, IdleInhibitSource::Logind, inhibited);
}

void IdleManager::setInhibitFlag(bool& flag, IdleInhibitSource source, bool active) {
  if (flag == active) {
    return;
  }
  flag = active;
  if (active) {
    onInhibitStarted();
  } else {
    onInhibitReleased(source);
  }
}

bool IdleManager::inhibitSourceActive(IdleInhibitSource source) const noexcept {
  switch (source) {
  case IdleInhibitSource::ScreenSaver:
    return m_screenSaverInhibitLocks > 0 || m_inhibitReleasePending;
  case IdleInhibitSource::Logind:
    return m_logindIdleInhibited;
  case IdleInhibitSource::Caffeine:
    return m_caffeineActive;
  }
  return false;
}

bool IdleManager::anyInhibitActive() const noexcept {
  return std::ranges::any_of(kIdleInhibitSources, [this](const auto& option) {
    return inhibitSourceActive(option.value);
  });
}

bool IdleManager::inhibited(const IdleBehaviorConfig& config) const {
  return std::ranges::any_of(kIdleInhibitSources, [this, &config](const auto& option) {
    return inhibitSourceActive(option.value) && !std::ranges::contains(config.ignoreInhibitors, option.value);
  });
}

void IdleManager::onInhibitStarted() {
  // Playback started mid-fade: abort the fade for behaviors this inhibit holds back rather than blanking
  // the screen over a fresh video. They return to Waiting and are re-armed when the inhibit is released.
  const auto heldBack = [this](const BehaviorState* behavior) {
    return behavior != nullptr && inhibited(behavior->config);
  };
  if (std::ranges::all_of(m_graceBehaviors, heldBack)) {
    cancelActiveGrace(true);
  } else if (std::ranges::any_of(m_graceBehaviors, heldBack)) {
    for (auto* behavior : m_graceBehaviors) {
      if (heldBack(behavior)) {
        behavior->phase = BehaviorPhase::Waiting;
      }
    }
    std::erase_if(m_graceBehaviors, heldBack);
    m_activeGraceWillLock = std::ranges::any_of(m_graceBehaviors, [](const BehaviorState* behavior) {
      const IdleActionKind kind = resolveIdleBehaviorActions(behavior->config).idleAction.kind;
      return kind == IdleActionKind::Lock || kind == IdleActionKind::LockAndSuspend;
    });
  }
  if (m_heartbeatCompositorIdle) {
    notifyLiveIdleChanged();
  }
}

void IdleManager::onInhibitReleased(IdleInhibitSource source) {
  // Notifications that idled while inhibited cannot report idle again before activity resumes, so
  // restart the waiting countdowns this source held back. Idled behaviors keep waiting for real input
  // to run their resume action.
  kLog.debug("{} inhibit released; restarting idle countdowns", enumToKey(kIdleInhibitSources, source));
  for (auto& behavior : m_behaviors) {
    if (behavior->phase == BehaviorPhase::Waiting
        && !std::ranges::contains(behavior->config.ignoreInhibitors, source)) {
      recreateBehaviorNotification(*behavior);
    }
  }

  // The heartbeat keeps tracking the compositor while inhibited; count live idle from the release so
  // it matches the restarted countdowns.
  if (m_heartbeatCompositorIdle && !anyInhibitActive()) {
    m_heartbeatIdleSince = std::chrono::steady_clock::now() - std::chrono::milliseconds(kHeartbeatTimeoutMs);
    notifyLiveIdleChanged();
  }
}

void IdleManager::setSessionLocked(bool locked) {
  if (m_sessionLocked == locked) {
    return;
  }
  m_sessionLocked = locked;
  if (!locked) {
    recreateBehaviorNotifications();
    return;
  }

  // Completed actions retain their effects and resume listeners; fades finish on their current schedule.
  for (auto& behavior : m_behaviors) {
    syncBehaviorNotification(*behavior);
  }
}

double IdleManager::effectiveTimeoutSeconds(const IdleBehaviorConfig& config) const {
  if (m_sessionLocked && std::isfinite(config.lockedTimeoutSeconds) && config.lockedTimeoutSeconds > 0.0) {
    return config.lockedTimeoutSeconds;
  }
  return config.timeoutSeconds;
}

std::uint32_t IdleManager::effectiveTimeoutMilliseconds(const IdleBehaviorConfig& config) const {
  const double timeout = effectiveTimeoutSeconds(config);
  if (!config.enabled || !std::isfinite(timeout) || timeout <= 0.0) {
    return 0;
  }
  return timeoutSecondsToMilliseconds(timeout);
}

void IdleManager::reload(const IdleConfig& config) {
  clearBehaviors();
  m_idleConfig = config;

  if (m_wayland == nullptr) {
    destroyHeartbeat();
    return;
  }
  if (!m_shellGlobals->hasIdleNotifier()) {
    kLog.info("idle notify protocol unavailable; idle behaviors not registered");
    destroyHeartbeat();
    return;
  }
  if (m_wayland->seat() == nullptr) {
    kLog.warn("cannot register idle behaviors without a Wayland seat");
    destroyHeartbeat();
    return;
  }

  for (const auto& behavior : config.behaviors) {
    createBehavior(behavior);
  }
  syncHeartbeat();
}

std::int64_t IdleManager::liveIdleSeconds() const noexcept {
  if (!m_heartbeatCompositorIdle || anyInhibitActive()) {
    return 0;
  }
  const auto elapsed = std::chrono::steady_clock::now() - m_heartbeatIdleSince;
  return std::max<std::int64_t>(1, std::chrono::duration_cast<std::chrono::seconds>(elapsed).count());
}

void IdleManager::syncHeartbeat() {
  destroyHeartbeat();
  if (m_wayland == nullptr || !m_shellGlobals->hasIdleNotifier() || m_wayland->seat() == nullptr) {
    m_heartbeatCompositorIdle = false;
    return;
  }

  m_heartbeatNotification = m_shellGlobals->createIdleNotification(kHeartbeatTimeoutMs);
  if (m_heartbeatNotification == nullptr) {
    kLog.warn("failed to register idle heartbeat for live status");
    return;
  }

  ext_idle_notification_v1_add_listener(m_heartbeatNotification, &kHeartbeatListener, this);
  kLog.debug("registered idle heartbeat ({}ms)", kHeartbeatTimeoutMs);
}

void IdleManager::destroyHeartbeat() {
  if (m_heartbeatNotification != nullptr) {
    ext_idle_notification_v1_destroy(m_heartbeatNotification);
    m_heartbeatNotification = nullptr;
  }
  m_heartbeatCompositorIdle = false;
}

void IdleManager::clearBehaviors() {
  cancelActiveGrace(false);
  for (auto& behavior : m_behaviors) {
    if (behavior->notification != nullptr) {
      ext_idle_notification_v1_destroy(behavior->notification);
      behavior->notification = nullptr;
    }
  }
  m_behaviors.clear();
}

void IdleManager::recreateBehaviorNotification(BehaviorState& behavior) {
  if (m_wayland == nullptr || !m_shellGlobals->hasIdleNotifier() || m_wayland->seat() == nullptr) {
    return;
  }

  // Re-arming an idled behavior (e.g. on unlock) has no natural resume event, so run it here —
  // otherwise screen_off's display-off is never undone and the screen stays black.
  if (behavior.phase == BehaviorPhase::Idled) {
    runResumeBehavior(behavior);
  }

  if (behavior.notification != nullptr) {
    ext_idle_notification_v1_destroy(behavior.notification);
    behavior.notification = nullptr;
  }
  behavior.notificationTimeoutMs = 0;
  behavior.phase = BehaviorPhase::Waiting;

  const auto timeoutMs = effectiveTimeoutMilliseconds(behavior.config);
  if (timeoutMs == 0) {
    return;
  }

  behavior.notification = m_shellGlobals->createIdleNotification(timeoutMs);
  if (behavior.notification == nullptr) {
    kLog.warn("failed to re-register idle behavior '{}'", behavior.config.name);
    return;
  }
  behavior.notificationTimeoutMs = timeoutMs;
  ext_idle_notification_v1_add_listener(behavior.notification, &kIdleNotificationListener, &behavior);
}

void IdleManager::syncBehaviorNotification(BehaviorState& behavior) {
  if (behavior.phase == BehaviorPhase::Waiting
      && behavior.notificationTimeoutMs != effectiveTimeoutMilliseconds(behavior.config)) {
    recreateBehaviorNotification(behavior);
  }
}

void IdleManager::recreateBehaviorNotifications() {
  if (m_wayland == nullptr || !m_shellGlobals->hasIdleNotifier() || m_wayland->seat() == nullptr) {
    return;
  }

  cancelActiveGrace(false);
  for (auto& behavior : m_behaviors) {
    recreateBehaviorNotification(*behavior);
  }
  kLog.debug("idle behavior notifications re-armed");
}

void IdleManager::createBehavior(const IdleBehaviorConfig& config) {
  if (!config.enabled) {
    return;
  }
  if (!std::isfinite(config.timeoutSeconds) || config.timeoutSeconds < 0.0) {
    kLog.warn("idle behavior '{}' ignored: timeout must be >= 0 seconds", config.name);
    return;
  }
  if (!std::isfinite(config.lockedTimeoutSeconds) || config.lockedTimeoutSeconds < 0.0) {
    kLog.warn("idle behavior '{}' ignored: locked timeout must be >= 0 seconds", config.name);
    return;
  }
  if (config.timeoutSeconds == 0.0 && config.lockedTimeoutSeconds == 0.0) {
    kLog.debug("idle behavior '{}' disabled by zero timeout", config.name);
    return;
  }
  const ResolvedIdleBehavior resolved = resolveIdleBehaviorActions(config);
  if (resolved.idleAction.kind == IdleActionKind::None) {
    kLog.warn("idle behavior '{}' ignored: needs an action", config.name);
    return;
  }

  auto behavior = std::make_unique<BehaviorState>();
  behavior->owner = this;
  behavior->config = config;
  recreateBehaviorNotification(*behavior);
  kLog.info(
      "registered idle behavior '{}' timeout={}s locked_timeout={}s", config.name, config.timeoutSeconds,
      config.lockedTimeoutSeconds
  );
  m_behaviors.push_back(std::move(behavior));
}

bool IdleManager::runBehavior(BehaviorState& behavior) {
  const ResolvedIdleBehavior resolved = resolveIdleBehaviorActions(behavior.config);
  const bool ok = runAction(behavior.config, resolved.idleAction);
  if (!ok) {
    kLog.warn("idle behavior '{}' action failed", behavior.config.name);
  }
  return ok;
}

void IdleManager::runResumeBehavior(BehaviorState& behavior) {
  const ResolvedIdleBehavior resolved = resolveIdleBehaviorActions(behavior.config);
  if (resolved.resumeAction.kind != IdleActionKind::None && !runAction(behavior.config, resolved.resumeAction)) {
    kLog.warn("idle behavior '{}' native resume action failed", behavior.config.name);
  }
  if (!resolved.resumeCommand.empty()
      && !runAction(
          behavior.config, IdleActionRequest{.kind = IdleActionKind::Command, .command = resolved.resumeCommand}
      )) {
    kLog.warn("idle behavior '{}' resume command failed", behavior.config.name);
  }
}

bool IdleManager::runAction(const IdleBehaviorConfig& behavior, const IdleActionRequest& action) const {
  if (action.kind == IdleActionKind::None) {
    return true;
  }
  if (!m_actionRunner) {
    return false;
  }
  return m_actionRunner(behavior, action);
}

void IdleManager::cancelActiveGrace(bool userCancelled) {
  if (!hasActiveGrace()) {
    return;
  }
  const bool willLockSession = m_activeGraceWillLock;
  for (auto* behavior : m_graceBehaviors) {
    if (behavior != nullptr) {
      behavior->phase = BehaviorPhase::Waiting;
    }
  }
  m_graceBehaviors.clear();
  m_activeGraceWillLock = false;
  m_graceFallbackTimer.stop();
  ++m_graceGeneration;
  if (m_onGraceEnd) {
    m_onGraceEnd(userCancelled, willLockSession);
  }
}

void IdleManager::graceFadeComplete() {
  if (!hasActiveGrace()) {
    return;
  }
  auto behaviors = std::move(m_graceBehaviors);
  m_graceBehaviors.clear();
  m_graceFallbackTimer.stop();

  // End grace (and tear down the overlay) before idle actions. Suspend can freeze the process
  // before a deferred hide runs, leaving the opaque layer surface stuck after resume.
  bool willDispatchLockAction = false;
  for (auto* behavior : behaviors) {
    if (behavior == nullptr || behavior->phase != BehaviorPhase::Fading) {
      continue;
    }
    const IdleActionKind idleKind = resolveIdleBehaviorActions(behavior->config).idleAction.kind;
    if (idleKind == IdleActionKind::Lock || idleKind == IdleActionKind::LockAndSuspend) {
      willDispatchLockAction = true;
    }
  }
  m_activeGraceWillLock = false;
  if (m_onGraceEnd) {
    m_onGraceEnd(false, willDispatchLockAction);
  }

  for (auto* behavior : behaviors) {
    if (behavior == nullptr || behavior->phase != BehaviorPhase::Fading) {
      continue;
    }
    behavior->phase = BehaviorPhase::Idled;
    kLog.info("idle behavior '{}' triggered after pre-action fade", behavior->config.name);
    runBehavior(*behavior);
  }
}

void IdleManager::joinActiveGrace(BehaviorState& behavior) {
  if (std::ranges::contains(m_graceBehaviors, &behavior)) {
    return;
  }
  const IdleActionKind idleKind = resolveIdleBehaviorActions(behavior.config).idleAction.kind;
  if (idleKind == IdleActionKind::Lock || idleKind == IdleActionKind::LockAndSuspend) {
    m_activeGraceWillLock = true;
  }
  behavior.phase = BehaviorPhase::Fading;
  m_graceBehaviors.push_back(&behavior);
}

void IdleManager::handleIdled(void* data, ext_idle_notification_v1* /*notification*/) {
  auto* behavior = static_cast<BehaviorState*>(data);
  if (behavior == nullptr || behavior->owner == nullptr) {
    return;
  }
  if (behavior->phase != BehaviorPhase::Waiting) {
    return;
  }

  IdleManager& self = *behavior->owner;
  if (self.inhibited(behavior->config)) {
    kLog.info(
        "idle behavior '{}' suppressed (screensaver locks={}{}, logind={}, caffeine={})", behavior->config.name,
        self.m_screenSaverInhibitLocks, self.m_inhibitReleasePending ? " release pending" : "",
        self.m_logindIdleInhibited, self.m_caffeineActive
    );
    // Leave the notification idled: real input re-arms it in the compositor, and the inhibit release
    // restarts it. Recreating it here would restart the countdown on every inhibit renewal.
    return;
  }
  const IdleActionKind idleKind = resolveIdleBehaviorActions(behavior->config).idleAction.kind;

  const float fadeSec = self.m_idleConfig.preActionFadeSeconds;
  if (fadeSec > 0.0005F) {
    assert(self.m_onGraceBegin);
    if (self.hasActiveGrace()) {
      self.joinActiveGrace(*behavior);
      kLog.info("idle behavior '{}' joined active pre-action fade", behavior->config.name);
      return;
    }

    const int fadeMs = static_cast<int>(std::lround(static_cast<double>(fadeSec) * 1000.0));
    const auto fade = std::chrono::milliseconds(std::clamp(fadeMs, 1, 600000));
    kLog.info("idle behavior '{}' pre-action fade {}ms", behavior->config.name, fade.count());
    const bool willLockSession = idleKind == IdleActionKind::Lock || idleKind == IdleActionKind::LockAndSuspend;
    self.joinActiveGrace(*behavior);
    const std::uint64_t generation = ++self.m_graceGeneration;
    self.m_graceFallbackTimer.start(fade + std::chrono::milliseconds(250), [&self, generation] {
      if (self.m_graceGeneration != generation || !self.hasActiveGrace()) {
        return;
      }
      kLog.debug("idle pre-action fade fallback completed");
      self.graceFadeComplete();
    });
    self.m_onGraceBegin(behavior->config.name, fade, willLockSession, [ptr = &self, generation] {
      DeferredCall::callLater([ptr, generation] {
        if (ptr->m_graceGeneration != generation || !ptr->hasActiveGrace()) {
          return;
        }
        ptr->graceFadeComplete();
      });
    });
    return;
  }

  behavior->phase = BehaviorPhase::Idled;
  kLog.info("idle behavior '{}' triggered", behavior->config.name);
  self.runBehavior(*behavior);
}

void IdleManager::handleResumed(void* data, ext_idle_notification_v1* /*notification*/) {
  auto* behavior = static_cast<BehaviorState*>(data);
  if (behavior == nullptr || behavior->owner == nullptr) {
    return;
  }

  IdleManager& self = *behavior->owner;
  if (behavior->phase == BehaviorPhase::Fading) {
    kLog.info("idle behavior '{}' pre-action fade cancelled (user active)", behavior->config.name);
    self.cancelActiveGrace(true);
    for (auto& pending : self.m_behaviors) {
      self.syncBehaviorNotification(*pending);
    }
    return;
  }

  if (behavior->phase != BehaviorPhase::Idled) {
    return;
  }

  behavior->phase = BehaviorPhase::Waiting;
  kLog.info("idle behavior '{}' resumed", behavior->config.name);
  self.runResumeBehavior(*behavior);
  self.syncBehaviorNotification(*behavior);
}

void IdleManager::handleHeartbeatIdled(void* data, ext_idle_notification_v1* /*notification*/) {
  auto* self = static_cast<IdleManager*>(data);
  if (self == nullptr) {
    return;
  }
  // Record idle even while inhibited: ext-idle-notify cannot resend `idled` without an intervening
  // `resumed`, so dropping it here would strand the live status at active until real input.
  self->m_heartbeatCompositorIdle = true;
  // The compositor reports idle only once the heartbeat timeout has already elapsed.
  self->m_heartbeatIdleSince = std::chrono::steady_clock::now() - std::chrono::milliseconds(kHeartbeatTimeoutMs);
  if (!self->anyInhibitActive()) {
    self->notifyLiveIdleChanged();
  }
}

void IdleManager::handleHeartbeatResumed(void* data, ext_idle_notification_v1* /*notification*/) {
  auto* self = static_cast<IdleManager*>(data);
  if (self == nullptr) {
    return;
  }
  self->m_heartbeatCompositorIdle = false;
  self->notifyLiveIdleChanged();
}
