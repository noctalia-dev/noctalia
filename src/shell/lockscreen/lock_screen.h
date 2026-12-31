#pragma once

#include "auth/fingerprint_state.h"
#include "auth/pam_authenticator.h"
#include "capture/screencopy_capture.h"
#include "core/timer_manager.h"
#include "dbus/logind/user_switcher.h"
#include "shell/lockscreen/lockscreen_auth_policy.h"
#include "shell/lockscreen/lockscreen_session_actions.h"
#include "shell/render/lockscreen_transition_types.h"
#include "shell/session/switch_user_request.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

struct ScreencopyImage;

struct KeyboardEvent;
struct PointerEvent;
struct WaylandOutput;
struct ext_session_lock_v1;
struct wl_surface;
struct wl_output;
class ConfigService;

class CompositorPlatform;
class FingerprintAuthenticator;
class HttpClient;
class LockSurface;
class MprisService;
class RenderContext;
class SessionActionRunner;
class SharedTextureCache;
class SystemBus;
class WaylandConnection;
class WeatherService;
enum class LockscreenTransition : std::uint8_t;

class LockScreen {
public:
  LockScreen();
  ~LockScreen();

  bool initialize(
      WaylandConnection& wayland, RenderContext* renderContext, ConfigService* configService,
      SharedTextureCache* textureCache, SystemBus* systemBus, CompositorPlatform* compositorPlatform
  );
  void setSessionHooks(
      std::function<void()> onLocked, std::function<void()> onUnlocked, std::function<void()> onLockAborted,
      std::function<void()> onReadyForSleep
  );
  void setLoginBoxServices(
      SessionActionRunner* sessionActions, MprisService* mpris, const WeatherService* weather, HttpClient* httpClient
  );
  bool lock();
  void setUserSwitcher(UserSwitcher* userSwitcher);
  // A switch requested and not yet settled: waiting for the lock, asked, or awaiting logind.
  [[nodiscard]] bool userSwitchInProgress() const;
  // False only once logind says another session has the seat.
  [[nodiscard]] bool sessionMayHaveSeat() const;
  /// Hands the seat to a login screen (or runs `command`), leaving this session locked. While a lock
  /// is still pending, this happens once the compositor confirms it. Refused while another switch is
  /// pending (the first one's command stays) and while a password is being checked.
  SwitchUserRequest requestUserSwitch(std::optional<std::string> command = std::nullopt);
  /// Whether there is a login screen to switch to changed.
  void onUserSwitchAvailabilityChanged();
  void primeDesktopCaptures();
  void clearPrimedDesktopCaptures();
  void unlock();
  void onOutputChange();
  void onFontChanged();
  void onThemeChanged();
  void onGpuResourcesInvalidated();
  void prepareForGraphicsReset() noexcept;
  void onWallpaperChanged();
  void onConfigChanged();
  void onLockKeysChanged();
  void onKeyboardLayoutChanged();
  void requestLayout();
  void requestUpdate();
  /// After suspend/resume, discard pending callbacks on active lock surfaces
  /// while preserving queued work, then request an immediate redraw.
  void forceRepaintAfterResume();
  /// After suspend/resume, revoke the passwordless grace period as a safety net;
  /// the boottime expiry check alone would also have expired it by then.
  void onSystemResumed();
  /// logind's Active for this session. While another session has the seat nothing authenticates here:
  /// the password is dropped, the reader released, and late results are discarded.
  // nullopt: logind did not answer; a fresh password may still unlock, the reader waits, and logind
  // is asked again every few seconds through the refresh set below.
  void onSessionActiveChanged(std::optional<bool> active);
  void setActivityRefresh(std::function<void()> refresh);
  void onPointerEvent(const PointerEvent& event);
  void onKeyboardEvent(const KeyboardEvent& event);
  bool isActive() const noexcept;
  bool isReadyForSleep() const;
  /// Revoke passwordless unlock and wait for an uncovered lock frame before sleep.
  void prepareForSleep();
  /// Finish entry and acknowledge the safe lock buffers on powered-on outputs before powering off.
  /// Calls `done(false)` if cancelled or no safe frame arrives before the deadline.
  void prepareForOutputPowerOff(std::function<void(bool)> done);
  void cancelOutputPowerOff();
  void onOutputPowerChanged();
  /// Outputs were powered back on; keys right after this are wake keys.
  void markOutputsWoke();

  template <typename Fn> void forEachSurface(Fn&& fn) {
    for (auto& instance : m_instances) {
      if (instance.surface != nullptr) {
        fn(*instance.surface);
      }
    }
  }

  /// Runs `fn` once every lock surface on a powered-on output has acknowledged its fully revealed frame.
  /// Cleared if lock fails, unlocks, aborts, or the system resumes before dispatch.
  void runAfterSessionLocked(std::function<void()> fn);

  /// Revokes the grace window: in-flight grace unlock stops working, and arming is
  /// cleared for a lock already pending or engaged (sleep transitions call this).
  void resetGracePeriod();

  static void handleLocked(void* data, ext_session_lock_v1* lock);
  static void handleFinished(void* data, ext_session_lock_v1* lock);

private:
  friend struct LockScreenUserSwitchTest;
  struct Instance {
    std::uint32_t outputName = 0;
    wl_output* output = nullptr;
    std::string connectorName;
    std::unique_ptr<LockSurface> surface;
    // Reported off by the compositor, so it cannot present a lock frame. Cleared once its surface acknowledges one.
    bool poweredOff = false;
  };

  void syncInstances();
  /// Updates `poweredOff` from compositor feedback while locked and some surface is still waiting.
  void refreshOutputPowerStates();
  [[nodiscard]] bool captureDesktopSnapshots();
  void invalidateDesktopCaptures();
  bool shouldCaptureDesktop() const;
  bool allSurfacesReady() const;
  bool tryFlushPendingAfterLocked();
  void dispatchPendingAfterLocked(bool timedOut = false);
  void cancelPendingAfterLocked();
  void armSleepReadyTimeout();
  void handleSleepReady();
  void suppressEntryTransition();
  void flushPendingOutputPowerOff();
  void armOutputPowerOffTimeout();
  void applyLockscreenStyle(LockSurface& surface) const;
  void applyOutputRestriction();
  void applyWallpaperStyleToSurfaces();
  bool isInteractiveOutput(const WaylandOutput& output) const;
  std::string wallpaperPathForOutput(const std::string& connectorName) const;
  void createInstance(const WaylandOutput& output);
  void chooseTransition();
  void handleTransitionStateChanged();
  void tryFinishAnimatedUnlock();
  void finishUnlock();
  void notifyLockAborted();
  void resetLockState();
  void clearInstances();
  void updatePromptOnSurfaces();
  void updateIndicatorsOnSurfaces();
  void applyIndicatorsToSurface(LockSurface& surface) const;
  void cycleKeyboardLayout();
  void handlePasswordEdited(const std::string& value);
  void tryAuthenticate();
  void handleAuthResult(std::uint64_t generation, const PamAuthenticator::Result& result);
  void invalidatePendingAuthentication();
  void startFingerprint();
  void stopFingerprint();
  // Drops a reader error being held on screen and the reader message waiting behind it.
  void clearFingerprintErrorHold();
  void handleFingerprintStatus(const std::string& message, bool isError);
  void handleFingerprintState(FingerprintState state);
  void handleFingerprintMatched();
  void forgetFingerprintState();
  void switchToLoginScreen();
  // After a request accepted (or unanswered): wait for logind to say whether the seat moved.
  void awaitUserSwitch(UserSwitcher::Result result);
  void flushPendingUserSwitch();
  void performUserSwitch(std::optional<std::string> command);
  // Wraps a user-switch reply so it only lands on a live lock screen still waiting for it.
  [[nodiscard]] UserSwitcher::ResultCallback userSwitchReply();
  // Reports a switch command that exited with an error right away, instead of after the timeout.
  [[nodiscard]] std::function<void()> userSwitchCommandFailed();
  // `why`: Denied and Uncertain have their own message; anything else is a plain failure.
  void showUserSwitchFailed(UserSwitcher::Result why = UserSwitcher::Result::Failed);
  // Dropped because an output did not show the lock in time: try again once it does.
  void showUserSwitchNotReady();
  // requestUserSwitch(), or the queued request taken up again (`resuming`), which keeps its lookup
  // deadline.
  SwitchUserRequest takeUserSwitch(std::optional<std::string> command, bool resuming);
  void reportUserSwitchFailure(const char* translationKey);
  // Every output shows the lock: otherwise the request waits for that (within the sleep deadline).
  [[nodiscard]] bool userSwitchMayProceed();
  // Right before the seat is handed over: whoever comes to this lock screen next must not find, or
  // reveal, what was typed in it.
  void forgetPasswordForUserSwitch();
  // Forgets every switch request, queued or under way, without touching the reader: answers still due
  // are ignored.
  void dropUserSwitch();
  // onSessionActiveChanged past the answer to a switch confirmation.
  void applySessionActivity(lockscreen::SessionActivity next);
  // The lock ends (unlocked, aborted, or finished by the compositor): no request, wait or held-back
  // reader outlives it into the next lock.
  void endUserSwitchCycle();
  // Input reached the lock screen: whoever is in front of it is back (see m_readerWaitsForInput).
  void noticeUserBack();
  [[nodiscard]] bool userSwitchPending() const;
  // Typing or Escape while a switch is pending: this session is wanted back.
  void cancelPendingUserSwitch();
  void updateUserSwitchOnSurfaces();
  void concealPasswordOnSurfaces();
  void applyUserSwitchToSurface(LockSurface& surface) const;
  [[nodiscard]] lockscreen::SwitchUserSupport switchUserSupport() const;
  static void clearSensitiveString(std::string& value);
  /// Passwordless grace window: any keypress or pointer movement beyond 5px unlocks
  /// without a password while the window is live (matches hyprlock).
  bool isInGracePeriod() const noexcept;
  void tryGraceUnlock();
  /// Runs the lock-screen action bound to this chord. True when the chord is bound
  /// (even if suppressed as a wake key), so the key is consumed.
  bool tryActionShortcut(std::uint32_t sym, std::uint32_t modifiers);

  WaylandConnection* m_wayland = nullptr;
  RenderContext* m_renderContext = nullptr;
  ConfigService* m_configService = nullptr;
  SharedTextureCache* m_textureCache = nullptr;
  SystemBus* m_systemBus = nullptr;
  CompositorPlatform* m_compositorPlatform = nullptr;
  ext_session_lock_v1* m_lock = nullptr;
  std::vector<Instance> m_instances;
  std::unordered_map<wl_output*, ScreencopyImage> m_desktopCaptures;
  PamAuthenticator m_authenticator;
  std::unique_ptr<FingerprintAuthenticator> m_fingerprint;
  std::string m_user;
  std::string m_password;
  std::string m_status;
  wl_surface* m_pointerSurface = nullptr;
  bool m_statusIsError = false;
  // The status is the lock screen's own error (a rejected password), not the reader's: the reader's
  // passive "ready" must not hide it until the field is edited or something happens at the reader.
  bool m_statusIsLockError = false;
  FingerprintState m_fingerprintState = FingerprintState::Unavailable;
  UserSwitcher* m_userSwitcher = nullptr;
  bool m_switchUserWhenLocked = false;
  std::optional<std::string> m_pendingUserSwitchCommand;
  // A switch request is waiting on logind or the display manager; further clicks are ignored.
  bool m_userSwitchBusy = false;
  // Bumped by each switch request and each cancel; answers carry the value they were made for.
  std::uint64_t m_userSwitchRequest = 0;
  // A switch request timed out and logind was asked again; its answer decides the message.
  bool m_confirmingUserSwitch = false;
  // A switch was cancelled: the reader waits for logind to confirm this session still has the seat.
  bool m_readerWaitsForActivity = false;
  // How the pending request was answered: an Uncertain one that times out reads "could not confirm".
  UserSwitcher::Result m_userSwitchResult = UserSwitcher::Result::Accepted;
  // Without logind, after a switch request that may have gone through: a login screen may own the
  // reader now, and nothing will say when this session is back in front. The first key press or click
  // on the lock screen does (not a pointer that merely moves or enters: a nudged mouse proves nothing).
  bool m_readerWaitsForInput = false;
  bool m_authenticating = false;
  // Which password checks and matches may unlock, and the session Active state.
  lockscreen::AuthPolicy m_authPolicy;
  bool m_lockPending = false;
  bool m_locked = false;
  bool m_lockStarting = false;
  bool m_desktopCapturesPrimed = false;
  std::uint64_t m_desktopCaptureGeneration = 0;
  bool m_lockDeferred = false;
  bool m_transitionSuppressed = false;
  bool m_unlocking = false;
  bool m_unlockFinishQueued = false;
  std::optional<LockscreenTransition> m_activeTransition;
  LockscreenTransitionParams m_transitionParams;
  float m_transitionDurationMs = 1500.0F;
  std::function<void()> m_pendingAfterLocked;
  std::uint64_t m_afterLockedGeneration = 0;
  std::function<void(bool)> m_pendingOutputPowerOff;
  std::uint64_t m_outputPowerOffGeneration = 0;
  bool m_outputPowerOffQueued = false;
  std::function<void()> m_onSessionLocked;
  std::function<void()> m_onSessionUnlocked;
  std::function<void()> m_onLockAborted;
  std::function<void()> m_onReadyForSleep;
  std::shared_ptr<void> m_aliveGuard = std::make_shared<int>(0);
  SessionActionRunner* m_sessionActions = nullptr;
  MprisService* m_mpris = nullptr;
  const WeatherService* m_weather = nullptr;
  HttpClient* m_httpClient = nullptr;
  Timer m_suspendTimeoutTimer;
  Timer m_outputPowerOffTimer;
  // CLOCK_BOOTTIME millis when the lock flow started; grace expires gracePeriodSeconds after it.
  std::int64_t m_lockedAtMillis = 0;
  bool m_graceAllowed = false;
  // CLOCK_BOOTTIME millis of the last resume or output power-on; guards wake keys.
  std::int64_t m_wokeAtMillis = 0;
  double m_pointerEnterX = 0.0;
  double m_pointerEnterY = 0.0;
  Timer m_unlockTransitionTimer;
  std::function<void()> m_refreshActivity;
  Timer m_activityRetryTimer;
  // Fires if the seat did not move after a switch request.
  Timer m_userSwitchTimer;
  // Bounds the availability lookup made before asking. One deadline per request: a request queued
  // again for an output plugged in meanwhile looks up again within what is left of it.
  Timer m_userSwitchLookupTimer;
  std::optional<std::chrono::steady_clock::time_point> m_userSwitchLookupDeadline;
  std::chrono::milliseconds m_userSwitchLookupTimeout{10000};
  // Keeps a reader error on the status line for a moment (see kFingerprintErrorHold); the reader's
  // "ready" that arrived meanwhile is shown afterwards.
  Timer m_fingerprintErrorHold;
  std::string m_heldFingerprintMessage;
};
