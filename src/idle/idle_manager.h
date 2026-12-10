#pragma once

#include "config/config_service.h"
#include "core/timer_manager.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

class ShellGlobals;
class WaylandConnection;
struct ext_idle_notification_v1;

class IdleManager {
public:
  /// Runs the resolved idle or resume action for this behavior.
  using ActionRunner = std::function<bool(const IdleBehaviorConfig& behavior, const IdleActionRequest& action)>;
  /// Starts the pre-action fade overlay; call `onFadeComplete` once every output has finished fading.
  /// `willLockSession` is true when the idle action locks the session, so the caller can capture
  /// a clean desktop snapshot before the overlay fades in.
  using GraceBeginCallback = std::function<void(
      const std::string& behaviorName, std::chrono::milliseconds fadeDuration, bool willLockSession,
      std::function<void()> onFadeComplete
  )>;
  /// `userCancelled` is true when input resumed during the fade before the idle action ran.
  /// `willLockSession` is true when a pending idle action would lock the session (Lock / LockAndSuspend).
  /// Invoked before idle actions run so the overlay can be torn down before suspend freezes the process.
  using GraceEndCallback = std::function<void(bool userCancelled, bool willLockSession)>;

  IdleManager();
  ~IdleManager();

  IdleManager(const IdleManager&) = delete;
  IdleManager& operator=(const IdleManager&) = delete;

  bool initialize(WaylandConnection& wayland, GraceBeginCallback onBegin, GraceEndCallback onEnd);
  void setActionRunner(ActionRunner runner);
  void setLiveIdleChangeCallback(std::function<void()> callback);
  void reload(const IdleConfig& config);
  /// Selects the battery idle profile while running on battery (and the default/AC one
  /// otherwise). Re-arms behaviors only when the active profile's behavior list actually changes.
  void setOnBattery(bool onBattery);
  /// D-Bus screensaver inhibits (e.g. Chrome video playback). Suppresses idle actions while > 0; a
  /// release restarts waiting countdowns once it outlasts a short debounce that absorbs inhibit renewals.
  void setScreenSaverInhibitLocks(std::int64_t locks);
  /// Apply locked timeouts without resuming completed actions or resetting unchanged timers.
  void setSessionLocked(bool locked);
  /// Seconds the compositor has reported session-idle (1s heartbeat notification); 0 when active or inhibited.
  /// Derived from elapsed monotonic time, so it stays accurate however rarely it is read.
  std::int64_t liveIdleSeconds() const noexcept;
  static void handleIdled(void* data, ext_idle_notification_v1* notification);
  static void handleResumed(void* data, ext_idle_notification_v1* notification);
  static void handleHeartbeatIdled(void* data, ext_idle_notification_v1* notification);
  static void handleHeartbeatResumed(void* data, ext_idle_notification_v1* notification);

private:
  enum class BehaviorPhase : std::uint8_t {
    Waiting,
    Fading,
    Idled,
  };

  struct BehaviorState {
    IdleManager* owner = nullptr;
    IdleBehaviorConfig config;
    ext_idle_notification_v1* notification = nullptr;
    std::uint32_t notificationTimeoutMs = 0;
    BehaviorPhase phase = BehaviorPhase::Waiting;
  };

  double effectiveTimeoutSeconds(const IdleBehaviorConfig& config) const;
  std::uint32_t effectiveTimeoutMilliseconds(const IdleBehaviorConfig& config) const;
  /// True while media holds an inhibit, including the debounce that absorbs inhibit renewals.
  bool screenSaverInhibited() const noexcept { return m_screenSaverInhibitLocks > 0 || m_inhibitReleasePending; }
  void applyScreenSaverInhibitRelease();
  void clearBehaviors();
  /// Effective behavior list for the current power source; the battery profile falls back to the
  /// default list when empty.
  [[nodiscard]] const std::vector<IdleBehaviorConfig>& selectedBehaviors() const noexcept;
  void applyIdleConfig(bool resumeAppliedActions = false);
  void syncHeartbeat();
  void destroyHeartbeat();
  void notifyLiveIdleChanged();
  void createBehavior(const IdleBehaviorConfig& config);
  void recreateBehaviorNotification(BehaviorState& behavior);
  void syncBehaviorNotification(BehaviorState& behavior);
  void recreateBehaviorNotifications();
  bool runBehavior(BehaviorState& behavior);
  void runResumeBehavior(BehaviorState& behavior);
  bool runAction(const IdleBehaviorConfig& behavior, const IdleActionRequest& action) const;
  void cancelActiveGrace(bool userCancelled);
  void graceFadeComplete();
  void joinActiveGrace(BehaviorState& behavior);
  bool hasActiveGrace() const noexcept { return !m_graceBehaviors.empty(); }

  WaylandConnection* m_wayland = nullptr;
  ShellGlobals* m_shellGlobals = nullptr;
  ActionRunner m_actionRunner;
  GraceBeginCallback m_onGraceBegin;
  GraceEndCallback m_onGraceEnd;
  std::function<void()> m_onLiveIdleChange;
  IdleConfig m_idleConfig;
  std::vector<IdleBehaviorConfig> m_registeredBehaviors;
  bool m_onBattery = false;
  Timer m_graceFallbackTimer;
  Timer m_inhibitReleaseTimer;
  std::vector<BehaviorState*> m_graceBehaviors;
  bool m_activeGraceWillLock = false;
  std::uint64_t m_graceGeneration = 0;
  std::vector<std::unique_ptr<BehaviorState>> m_behaviors;
  ext_idle_notification_v1* m_heartbeatNotification = nullptr;
  bool m_heartbeatCompositorIdle = false;
  std::chrono::steady_clock::time_point m_heartbeatIdleSince;
  std::int64_t m_screenSaverInhibitLocks = 0;
  bool m_inhibitReleasePending = false;
  bool m_sessionLocked = false;
};
