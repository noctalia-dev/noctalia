#include "shell/lockscreen/lock_screen.h"

#include "auth/fingerprint_authenticator.h"
#include "capture/screencopy_util.h"
#include "compositors/compositor_platform.h"
#include "config/config_service.h"
#include "config/config_types.h"
#include "core/deferred_call.h"
#include "core/input/key_chord.h"
#include "core/input/keybind_matcher.h"
#include "core/log.h"
#include "core/random.h"
#include "dbus/logind/user_switcher.h"
#include "ext-session-lock-v1-client-protocol.h"
#include "i18n/i18n.h"
#include "render/render_context.h"
#include "shell/desktop/desktop_widget_layout.h"
#include "shell/keyboard_layout_label.h"
#include "shell/lockscreen/lock_surface.h"
#include "shell/lockscreen/lockscreen_session_actions.h"
#include "shell/session/session_action_runner.h"
#include "shell/wallpaper/wallpaper_geometry.h"
#include "shell/wayland/capture_globals.h"
#include "shell/wayland/shell_globals.h"
#include "ui/palette.h"
#include "wayland/wayland_connection.h"
#include "wayland/wayland_seat.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <string>
#include <thread>
#include <utility>

namespace {

  constexpr Logger kLog("lockscreen");
  constexpr auto kUserSwitchConfirmTimeout = std::chrono::seconds(5);
  constexpr auto kActivityRetryInterval = std::chrono::seconds(5);
  // How long a reader error ("did not match") stays readable before the reader's own "ready" replaces
  // it: the reader re-arms within a quarter second.
  constexpr auto kFingerprintErrorHold = std::chrono::milliseconds(2500);

  // CLOCK_BOOTTIME counts suspend time but is monotonic, so realtime adjustments
  // can never push an expired grace deadline back into the future.
  std::int64_t bootTimeMillis() {
    timespec ts{};
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return static_cast<std::int64_t>(ts.tv_sec) * 1000 + static_cast<std::int64_t>(ts.tv_nsec) / 1000000;
  }

  // Keys arriving this soon after a resume or output power change are treated as
  // wake keys and never fire lock-screen action shortcuts.
  constexpr std::int64_t kWakeShortcutGuardMillis = 1000;

  Color resolveWallpaperFillColor(const WallpaperConfig& config) {
    // The lockscreen is an ext-session-lock surface: any transparency lets the
    // compositor's "client hasn't painted" fallback (e.g. niri's red) bleed
    // through. With no wallpaper image and no configured fill color, paint an
    // opaque black background so the lock surface is always fully opaque.
    if (!config.fillColor) {
      return rgba(0.0F, 0.0F, 0.0F, 1.0F);
    }
    return resolveColorSpec(*config.fillColor);
  }

  LockscreenTransitionKind renderTransitionKind(LockscreenTransition transition) {
    switch (transition) {
    case LockscreenTransition::Fade:
      return LockscreenTransitionKind::Fade;
    case LockscreenTransition::Wipe:
      return LockscreenTransitionKind::Wipe;
    case LockscreenTransition::Disc:
      return LockscreenTransitionKind::Disc;
    case LockscreenTransition::Stripes:
      return LockscreenTransitionKind::Stripes;
    case LockscreenTransition::Zoom:
      return LockscreenTransitionKind::Zoom;
    case LockscreenTransition::Honeycomb:
      return LockscreenTransitionKind::Honeycomb;
    case LockscreenTransition::Vortex:
      return LockscreenTransitionKind::Vortex;
    case LockscreenTransition::Pixel:
      return LockscreenTransitionKind::Pixel;
    case LockscreenTransition::Diamond:
      return LockscreenTransitionKind::Diamond;
    case LockscreenTransition::Golden:
      return LockscreenTransitionKind::Golden;
    case LockscreenTransition::Melt:
      return LockscreenTransitionKind::Melt;
    case LockscreenTransition::Crt:
      return LockscreenTransitionKind::Crt;
    }
    std::unreachable();
  }

  // An output can only carry a lock surface once it is complete and has real geometry.
  bool hasUsableOutput(const WaylandConnection& wayland) {
    return std::ranges::any_of(wayland.outputs(), [](const WaylandOutput& output) {
      return output.done && output.output != nullptr && output.hasUsableGeometry();
    });
  }

  const ext_session_lock_v1_listener kSessionLockListener = {
      .locked = &LockScreen::handleLocked,
      .finished = &LockScreen::handleFinished,
  };

} // namespace

LockScreen::LockScreen() = default;

LockScreen::~LockScreen() {
  m_aliveGuard.reset();
  invalidatePendingAuthentication();
  clearInstances();
  resetLockState();
}

bool LockScreen::initialize(
    WaylandConnection& wayland, RenderContext* renderContext, ConfigService* configService,
    SharedTextureCache* textureCache, SystemBus* systemBus, CompositorPlatform* compositorPlatform
) {
  m_wayland = &wayland;
  m_renderContext = renderContext;
  m_configService = configService;
  m_textureCache = textureCache;
  m_systemBus = systemBus;
  m_compositorPlatform = compositorPlatform;
  m_user = PamAuthenticator::currentUsername();

  if (m_systemBus != nullptr) {
    m_fingerprint = std::make_unique<FingerprintAuthenticator>(*m_systemBus);
    m_fingerprint->setAuthenticatedCallback([this] { handleFingerprintMatched(); });
    m_fingerprint->setStatusCallback([this](const std::string& message, bool isError) {
      handleFingerprintStatus(message, isError);
    });
    m_fingerprint->setStateCallback([this](FingerprintState state) { handleFingerprintState(state); });
  }
  return true;
}

void LockScreen::setSessionHooks(
    std::function<void()> onLocked, std::function<void()> onUnlocked, std::function<void()> onLockAborted,
    std::function<void()> onReadyForSleep
) {
  m_onSessionLocked = std::move(onLocked);
  m_onSessionUnlocked = std::move(onUnlocked);
  m_onLockAborted = std::move(onLockAborted);
  m_onReadyForSleep = std::move(onReadyForSleep);
}

void LockScreen::setLoginBoxServices(
    SessionActionRunner* sessionActions, MprisService* mpris, const WeatherService* weather, HttpClient* httpClient
) {
  m_sessionActions = sessionActions;
  m_mpris = mpris;
  m_weather = weather;
  m_httpClient = httpClient;
  for (auto& instance : m_instances) {
    if (instance.surface != nullptr) {
      instance.surface->setLoginBoxServices(m_sessionActions, m_mpris, m_weather, m_httpClient);
    }
  }
}

bool LockScreen::lock() {
  if (m_wayland == nullptr || m_renderContext == nullptr) {
    invalidateDesktopCaptures();
    notifyLockAborted();
    return false;
  }
  if (m_configService != nullptr && !m_configService->isLockScreenEnabled()) {
    invalidateDesktopCaptures();
    kLog.debug("lock screen disabled");
    notifyLockAborted();
    return false;
  }
  if (m_compositorPlatform != nullptr && m_compositorPlatform->shouldSuppressLockTransition()) {
    suppressEntryTransition();
  }
  if (isActive() || m_lockStarting) {
    return true;
  }
  m_lockedAtMillis = bootTimeMillis();
  m_graceAllowed = true;
  kLog.debug("lock requested, grace starts at {}", m_lockedAtMillis);
  if (m_wayland->extension<ShellGlobals>().sessionLockManager() == nullptr) {
    invalidateDesktopCaptures();
    kLog.warn("session lock protocol unavailable");
    notifyLockAborted();
    return false;
  }
  if (!hasUsableOutput(*m_wayland)) {
    m_lockDeferred = true;
    kLog.warn("no outputs available for lock screen; lock deferred until an output is connected");
    // No output can ever show a lock surface, so run any pending post-lock action (e.g. suspend)
    // immediately instead of holding it until a monitor reconnects.
    dispatchPendingAfterLocked();
    flushPendingOutputPowerOff();
    return true;
  }

  m_lockStarting = true;

  if (m_desktopCapturesPrimed) {
    m_desktopCapturesPrimed = false;
  } else {
    invalidateDesktopCaptures();
    if (shouldCaptureDesktop()) {
      (void)captureDesktopSnapshots();
    }
  }

  if (!hasUsableOutput(*m_wayland)) {
    m_lockStarting = false;
    m_lockDeferred = true;
    kLog.warn("outputs disappeared while preparing lock screen; lock deferred until an output is connected");
    dispatchPendingAfterLocked();
    flushPendingOutputPowerOff();
    return true;
  }

  if (!m_transitionSuppressed
      && m_compositorPlatform != nullptr
      && m_compositorPlatform->shouldSuppressLockTransition()) {
    suppressEntryTransition();
  }
  chooseTransition();

  m_lock = ext_session_lock_manager_v1_lock(m_wayland->extension<ShellGlobals>().sessionLockManager());
  if (m_lock == nullptr) {
    kLog.warn("failed to create session lock object");
    resetLockState();
    notifyLockAborted();
    return false;
  }
  if (ext_session_lock_v1_add_listener(m_lock, &kSessionLockListener, this) != 0) {
    ext_session_lock_v1_destroy(m_lock);
    m_lock = nullptr;
    kLog.warn("failed to register session lock listener");
    resetLockState();
    notifyLockAborted();
    return false;
  }

  m_lockPending = true;
  m_lockStarting = false;
  m_locked = false;
  clearSensitiveString(m_password);
  m_status = i18n::tr("lockscreen.waiting");
  m_statusIsError = false;
  m_statusIsLockError = false;
  syncInstances();
  if (m_instances.empty()) {
    kLog.warn("no outputs available for lock screen");
    resetLockState();
    notifyLockAborted();
    return false;
  }
  wl_display_flush(m_wayland->display());
  kLog.info("session lock requested");
  return true;
}

void LockScreen::unlock() {
  m_lockDeferred = false;
  cancelPendingAfterLocked();
  cancelOutputPowerOff();
  if (!isActive()) {
    m_transitionSuppressed = false;
    invalidateDesktopCaptures();
    return;
  }

  if (m_unlocking) {
    return;
  }

  resetGracePeriod();
  invalidatePendingAuthentication();
  stopFingerprint();
  forgetFingerprintState();
  endUserSwitchCycle();

  if (m_locked) {
    m_unlocking = true;
    for (auto& instance : m_instances) {
      if (instance.surface != nullptr) {
        instance.surface->startExitTransition();
      }
    }
    tryFinishAnimatedUnlock();
    if (m_unlocking) {
      const auto timeoutMs = static_cast<std::int64_t>(std::ceil(m_transitionDurationMs)) + 1000;
      m_unlockTransitionTimer.start(std::chrono::milliseconds(timeoutMs), [this] {
        if (!m_unlocking) {
          return;
        }
        kLog.warn("lockscreen exit transition timed out; completing unlock");
        finishUnlock();
      });
    }
    return;
  }

  finishUnlock();
}

void LockScreen::finishUnlock() {
  if (!isActive() && m_lock == nullptr) {
    return;
  }

  m_unlockTransitionTimer.stop();
  m_unlocking = false;
  m_unlockFinishQueued = false;

  const bool wasLockedInteractive = m_locked;

  if (m_lock != nullptr) {
    if (m_locked) {
      ext_session_lock_v1_unlock_and_destroy(m_lock);
      kLog.info("session unlock requested");
    } else {
      ext_session_lock_v1_destroy(m_lock);
      kLog.info("session lock request cancelled");
    }
    m_lock = nullptr;
  }

  m_lockPending = false;
  m_locked = false;
  clearSensitiveString(m_password);
  m_status.clear();
  m_statusIsError = false;
  m_statusIsLockError = false;
  m_wayland->stopKeyRepeat();
  invalidateDesktopCaptures();
  m_activeTransition.reset();
  m_transitionSuppressed = false;

  // Tear down widgets while lock surfaces still exist. Session hooks run only after
  // isActive() is false so LockscreenWidgetsController::applyVisibility() hides first.
  if (wasLockedInteractive && m_onSessionUnlocked) {
    m_onSessionUnlocked();
  }

  clearInstances();
  m_pointerSurface = nullptr;
  wl_display_flush(m_wayland->display());
}

void LockScreen::onFontChanged() { requestLayout(); }

void LockScreen::requestLayout() {
  for (auto& inst : m_instances) {
    if (inst.surface != nullptr) {
      inst.surface->requestLayout();
    }
  }
}

void LockScreen::requestUpdate() {
  for (auto& inst : m_instances) {
    if (inst.surface != nullptr) {
      inst.surface->requestUpdate();
    }
  }
}

void LockScreen::forceRepaintAfterResume() {
  for (auto& inst : m_instances) {
    if (inst.surface != nullptr) {
      inst.surface->forceRepaintAfterResume();
    }
  }
}

void LockScreen::onOutputChange() {
  if (!isActive()) {
    invalidateDesktopCaptures();
  }
  if (m_lockDeferred) {
    if (m_wayland != nullptr && !m_wayland->outputs().empty()) {
      m_lockDeferred = false;
      lock();
    }
    return;
  }
  if (!isActive()) {
    return;
  }
  syncInstances();
  applyWallpaperStyleToSurfaces();
  handleSleepReady();
  if (m_locked && !allSurfacesReady()) {
    armSleepReadyTimeout();
  }
  if (m_unlocking) {
    for (auto& instance : m_instances) {
      if (instance.surface != nullptr && !instance.surface->exitTransitionComplete()) {
        instance.surface->startExitTransition();
      }
    }
    tryFinishAnimatedUnlock();
  }
}

void LockScreen::onThemeChanged() {
  if (!isActive()) {
    return;
  }
  for (auto& instance : m_instances) {
    if (instance.surface != nullptr) {
      if (m_configService != nullptr) {
        instance.surface->setWallpaperFillColor(resolveWallpaperFillColor(m_configService->config().wallpaper));
      }
      instance.surface->onThemeChanged();
    }
  }
}

void LockScreen::onGpuResourcesInvalidated() {
  if (!isActive()) {
    return;
  }
  for (auto& instance : m_instances) {
    if (instance.surface != nullptr) {
      instance.surface->onGpuResourcesInvalidated();
    }
  }
}

void LockScreen::prepareForGraphicsReset() noexcept {
  for (auto& instance : m_instances) {
    if (instance.surface != nullptr) {
      instance.surface->prepareForGraphicsReset();
    }
  }
}

void LockScreen::onConfigChanged() {
  if (m_configService == nullptr) {
    return;
  }
  if (!m_configService->isLockScreenEnabled()) {
    if (isActive()) {
      unlock();
    }
    return;
  }
  if (!isActive()) {
    return;
  }
  for (auto& instance : m_instances) {
    if (instance.surface != nullptr) {
      applyLockscreenStyle(*instance.surface);
    }
  }
  applyOutputRestriction();
  applyWallpaperStyleToSurfaces();
  // lockscreen.fingerprint applies to the lock already on screen.
  if (m_locked && !m_unlocking) {
    if (m_configService->config().lockscreen.fingerprint) {
      startFingerprint();
    } else {
      stopFingerprint();
      forgetFingerprintState();
    }
    updatePromptOnSurfaces();
  }
  requestUpdate();
  requestLayout();
}

void LockScreen::onWallpaperChanged() {
  if (!isActive() || m_configService == nullptr) {
    return;
  }
  if (!m_configService->config().lockscreen.wallpaper.empty()) {
    return;
  }
  applyWallpaperStyleToSurfaces();
  requestLayout();
}

void LockScreen::onPointerEvent(const PointerEvent& event) {
  // Nothing done here counts while another session has the seat (grace, reader retries, buttons).
  if (!isActive() || !m_locked || m_unlocking || !m_authPolicy.sessionActive()) {
    return;
  }
  if (event.type == PointerEvent::Type::Button && event.pressed) {
    noticeUserBack();
  }

  if (event.type == PointerEvent::Type::Enter && event.surface != nullptr) {
    m_pointerSurface = event.surface;
    m_pointerEnterX = event.sx;
    m_pointerEnterY = event.sy;
  } else if (event.type == PointerEvent::Type::Leave && event.surface == m_pointerSurface) {
    m_pointerSurface = nullptr;
  } else if (
      (event.type == PointerEvent::Type::Button || event.type == PointerEvent::Type::Axis) && event.surface != nullptr
  ) {
    m_pointerSurface = event.surface;
  }

  if (event.type == PointerEvent::Type::Motion && isInGracePeriod()) {
    const double dx = event.sx - m_pointerEnterX;
    const double dy = event.sy - m_pointerEnterY;
    if (std::sqrt(dx * dx + dy * dy) > 5.0) {
      tryGraceUnlock();
      return;
    }
  }

  if (m_fingerprint && event.type == PointerEvent::Type::Button && event.pressed) {
    m_fingerprint->retryOnActivity();
  }
  wl_surface* target = event.surface != nullptr ? event.surface : m_pointerSurface;
  if (target == nullptr) {
    return;
  }

  for (auto& instance : m_instances) {
    if (instance.surface->wlSurface() == target) {
      if (!instance.surface->transitionInputReady()) {
        return;
      }
      instance.surface->onPointerEvent(event);
      return;
    }
  }
}

void LockScreen::onKeyboardEvent(const KeyboardEvent& event) {
  if (!isActive() || m_unlocking) {
    return;
  }
  if (!m_locked || !m_authPolicy.sessionActive()) {
    return;
  }
  if (!event.pressed) {
    return;
  }
  if (!event.repeat) {
    noticeUserBack();
  }
  if (isInGracePeriod()) {
    tryGraceUnlock();
    return;
  }

  if (m_fingerprint && !event.repeat) {
    m_fingerprint->retryOnActivity();
  }
  LockSurface* targetSurface = nullptr;
  if (m_pointerSurface != nullptr) {
    for (auto& instance : m_instances) {
      if (instance.surface != nullptr
          && !instance.surface->isBlackout()
          && instance.surface->wlSurface() == m_pointerSurface) {
        targetSurface = instance.surface.get();
        break;
      }
    }
  }
  if (targetSurface == nullptr) {
    for (auto& instance : m_instances) {
      if (instance.surface != nullptr && !instance.surface->isBlackout()) {
        targetSurface = instance.surface.get();
        break;
      }
    }
  }
  if (targetSurface == nullptr || !targetSurface->transitionInputReady()) {
    return;
  }

  // The password field always owns plain printable keys; Space is a Validate
  // chord but must type a space, not submit (passwords may contain spaces).
  if (!isPlainPrintableKey(event.utf32, event.modifiers, event.preedit)
      && KeybindMatcher::matches(KeybindAction::Validate, event.sym, event.modifiers)) {
    tryAuthenticate();
    return;
  }

  // Cancel clears a non-empty password before any action shortcut bound to the
  // same key can fire, so a stray key mid-password never runs a session action.
  const bool cancel = KeybindMatcher::matches(KeybindAction::Cancel, event.sym, event.modifiers);
  // Escape while a switch is pending: this session is wanted back. (A modifier or a key that only
  // wakes the screen does not count; typing does, through handlePasswordEdited.)
  if (cancel) {
    cancelPendingUserSwitch();
  }
  if ((!cancel || m_password.empty())
      && !isPlainPrintableKey(event.utf32, event.modifiers, event.preedit)
      && tryActionShortcut(event.sym, event.modifiers)) {
    return;
  }

  if (cancel) {
    clearSensitiveString(m_password);
    m_status = i18n::tr("lockscreen.password-cleared");
    m_statusIsError = false;
    m_statusIsLockError = false;
    updatePromptOnSurfaces();
    return;
  }

  targetSurface->onKeyboardEvent(event);
}

bool LockScreen::tryActionShortcut(std::uint32_t sym, std::uint32_t modifiers) {
  if (m_sessionActions == nullptr || m_configService == nullptr) {
    return false;
  }
  const auto actions = lockscreen::resolveSessionActions(
      m_configService->config().shell.session.actions, defaultSessionPanelActions(), switchUserSupport()
  );
  const auto match = std::ranges::find_if(actions, [sym, modifiers](const SessionPanelActionConfig& row) {
    return row.lockscreenShortcut.has_value() && keyChordMatches(*row.lockscreenShortcut, sym, modifiers);
  });
  if (match == actions.end()) {
    return false;
  }
  // A key that wakes the screen must only wake it: suspending again on the wake
  // key would trap the user in a sleep loop.
  const bool outputsOff = m_compositorPlatform != nullptr && m_compositorPlatform->shouldSuppressLockTransition();
  if (outputsOff || (m_wokeAtMillis > 0 && bootTimeMillis() < m_wokeAtMillis + kWakeShortcutGuardMillis)) {
    kLog.debug("ignoring lock-screen shortcut for \"{}\": outputs waking", match->action);
    return true;
  }
  kLog.info("lock-screen shortcut invoking \"{}\"", match->action);
  m_sessionActions->invoke(*match);
  return true;
}

void LockScreen::markOutputsWoke() {
  m_wokeAtMillis = bootTimeMillis();
  if (m_fingerprint) {
    m_fingerprint->retryOnActivity();
  }
}

bool LockScreen::isActive() const noexcept { return m_lockPending || m_locked; }

bool LockScreen::isInGracePeriod() const noexcept {
  if (!m_graceAllowed || !m_locked || m_lockedAtMillis <= 0) {
    return false;
  }
  if (m_configService == nullptr || m_configService->config().lockscreen.gracePeriodSeconds <= 0) {
    return false;
  }
  // Boottime deadline, evaluated fresh on every interaction: a cached timestamp
  // would keep the grace window alive indefinitely.
  const std::int64_t windowMillis =
      static_cast<std::int64_t>(m_configService->config().lockscreen.gracePeriodSeconds) * 1000;
  return bootTimeMillis() < m_lockedAtMillis + windowMillis;
}

void LockScreen::tryGraceUnlock() {
  if (!isInGracePeriod()) {
    return;
  }
  kLog.info("unlocking within grace period (lockedAt={})", m_lockedAtMillis);
  unlock();
}

void LockScreen::resetGracePeriod() {
  m_lockedAtMillis = 0;
  m_graceAllowed = false;
}

void LockScreen::onSystemResumed() {
  if (m_graceAllowed) {
    kLog.info("system resumed; revoking passwordless grace period");
  }
  markOutputsWoke();
  resetGracePeriod();
  cancelPendingAfterLocked();
  cancelOutputPowerOff();
}

bool LockScreen::isReadyForSleep() const { return m_locked && !m_unlocking && allSurfacesReady(); }

void LockScreen::prepareForSleep() {
  resetGracePeriod();
  refreshOutputPowerStates();
  if (isReadyForSleep()) {
    handleSleepReady();
  } else if (m_locked) {
    armSleepReadyTimeout();
  }
}

void LockScreen::suppressEntryTransition() {
  if (m_transitionSuppressed || m_unlocking) {
    return;
  }
  m_transitionSuppressed = true;
  m_activeTransition.reset();
  if (m_configService == nullptr || !m_configService->config().lockscreen.blurredDesktop) {
    invalidateDesktopCaptures();
  }
  for (auto& instance : m_instances) {
    if (instance.surface != nullptr) {
      instance.surface->suppressEntryTransition();
    }
  }
  kLog.debug("desktop lock transition suppressed for powered-off outputs");
}

void LockScreen::onOutputPowerChanged() {
  if (m_compositorPlatform == nullptr) {
    return;
  }
  refreshOutputPowerStates();
  if (!m_compositorPlatform->shouldSuppressLockTransition()) {
    markOutputsWoke();
    return;
  }
  if (isActive() || m_lockStarting || m_lockDeferred) {
    suppressEntryTransition();
  } else if (m_configService == nullptr || !m_configService->config().lockscreen.blurredDesktop) {
    invalidateDesktopCaptures();
  }
  handleSleepReady();
}

void LockScreen::prepareForOutputPowerOff(std::function<void(bool)> done) {
  cancelOutputPowerOff();
  if (!done) {
    return;
  }
  if (m_unlocking) {
    done(false);
    return;
  }
  if (!isActive() && !m_lockStarting) {
    if (m_lockDeferred) {
      suppressEntryTransition();
    }
    if (m_configService == nullptr || !m_configService->config().lockscreen.blurredDesktop) {
      invalidateDesktopCaptures();
    }
    done(true);
    return;
  }
  m_pendingOutputPowerOff = std::move(done);
  suppressEntryTransition();
  refreshOutputPowerStates();
  armOutputPowerOffTimeout();
  flushPendingOutputPowerOff();
}

void LockScreen::cancelOutputPowerOff() {
  ++m_outputPowerOffGeneration;
  m_outputPowerOffQueued = false;
  m_outputPowerOffTimer.stop();
  if (m_pendingOutputPowerOff) {
    auto pending = std::move(m_pendingOutputPowerOff);
    m_pendingOutputPowerOff = {};
    pending(false);
  }
}

void LockScreen::armOutputPowerOffTimeout() {
  if (m_outputPowerOffTimer.active() || !m_pendingOutputPowerOff) {
    return;
  }
  m_outputPowerOffTimer.start(std::chrono::seconds(3), [this] {
    refreshOutputPowerStates();
    if (isReadyForSleep()) {
      flushPendingOutputPowerOff();
      return;
    }
    kLog.warn("output power-off cancelled: safe lock frame was not acknowledged before the deadline");
    cancelOutputPowerOff();
  });
}

void LockScreen::flushPendingOutputPowerOff() {
  if (!m_pendingOutputPowerOff || m_outputPowerOffQueued || ((!isReadyForSleep()) && (isActive() || m_lockStarting))) {
    return;
  }
  m_outputPowerOffQueued = true;
  const auto generation = m_outputPowerOffGeneration;
  const std::weak_ptr<void> guard = m_aliveGuard;
  DeferredCall::callLater([this, guard, generation] {
    if (guard.expired() || generation != m_outputPowerOffGeneration) {
      return;
    }
    m_outputPowerOffQueued = false;
    if ((isActive() || m_lockStarting) && !isReadyForSleep()) {
      armOutputPowerOffTimeout();
      return;
    }
    m_outputPowerOffTimer.stop();
    auto pending = std::move(m_pendingOutputPowerOff);
    m_pendingOutputPowerOff = {};
    pending(true);
  });
}

void LockScreen::armSleepReadyTimeout() {
  if (!m_locked || m_unlocking || m_suspendTimeoutTimer.active()) {
    return;
  }
  const auto animationMs =
      m_activeTransition.has_value() ? static_cast<std::int64_t>(std::ceil(m_transitionDurationMs)) : 0;
  m_suspendTimeoutTimer.start(std::chrono::milliseconds(animationMs) + std::chrono::seconds(3), [this] {
    if (!m_locked || m_unlocking) {
      return;
    }
    refreshOutputPowerStates();
    if (allSurfacesReady()) {
      handleSleepReady();
      return;
    }
    kLog.warn("lock screen did not acknowledge its revealed frame before the sleep deadline");
    // No switch without a settled lock frame on every lit output: drop it and say so, rather than hand
    // the seat over with an output that may still show the desktop.
    if (std::exchange(m_switchUserWhenLocked, false)) {
      m_pendingUserSwitchCommand.reset();
      showUserSwitchNotReady();
    }
    if (m_onReadyForSleep) {
      m_onReadyForSleep();
    }
    dispatchPendingAfterLocked(true);
  });
}

void LockScreen::handleSleepReady() {
  // An acknowledged frame shows that its output is powered on.
  for (auto& instance : m_instances) {
    if (instance.surface != nullptr && instance.surface->readyForSleep()) {
      instance.poweredOff = false;
    }
  }
  if (!isReadyForSleep()) {
    return;
  }
  m_suspendTimeoutTimer.stop();
  kLog.debug("lock screen ready for sleep");
  if (m_onReadyForSleep) {
    m_onReadyForSleep();
  }
  tryFlushPendingAfterLocked();
  flushPendingOutputPowerOff();
  flushPendingUserSwitch();
}

void LockScreen::flushPendingUserSwitch() {
  if (!m_switchUserWhenLocked || !m_locked || m_unlocking || !isReadyForSleep()) {
    return;
  }
  m_switchUserWhenLocked = false;
  // Not taken up again (a password being checked meanwhile, the seat lost): the request ends here.
  if (takeUserSwitch(std::exchange(m_pendingUserSwitchCommand, std::nullopt), true) != SwitchUserRequest::Taken) {
    m_userSwitchLookupDeadline.reset();
  }
}

bool LockScreen::tryFlushPendingAfterLocked() {
  if (m_pendingAfterLocked && isReadyForSleep()) {
    dispatchPendingAfterLocked();
    return true;
  }
  return false;
}

void LockScreen::handleTransitionStateChanged() {
  if (m_unlocking) {
    tryFinishAnimatedUnlock();
  }
}

void LockScreen::tryFinishAnimatedUnlock() {
  if (!m_unlocking || m_unlockFinishQueued) {
    return;
  }
  const bool complete = std::ranges::all_of(m_instances, [](const Instance& instance) {
    return instance.surface == nullptr || instance.surface->exitTransitionComplete();
  });
  if (!complete) {
    return;
  }

  m_unlockFinishQueued = true;
  DeferredCall::callLater([this] {
    if (m_unlocking) {
      finishUnlock();
    }
  });
}

void LockScreen::cancelPendingAfterLocked() {
  ++m_afterLockedGeneration;
  m_pendingAfterLocked = {};
  m_suspendTimeoutTimer.stop();
}

void LockScreen::dispatchPendingAfterLocked(bool timedOut) {
  if (m_pendingAfterLocked) {
    auto pending = std::move(m_pendingAfterLocked);
    m_pendingAfterLocked = {};
    m_suspendTimeoutTimer.stop();
    const auto generation = m_afterLockedGeneration;
    const std::weak_ptr<void> guard = m_aliveGuard;
    DeferredCall::callLater([this, guard, generation, timedOut, pending = std::move(pending)] mutable {
      if (guard.expired() || generation != m_afterLockedGeneration || m_unlocking || (!isActive() && !m_lockDeferred)) {
        return;
      }
      if (!timedOut && isActive() && !isReadyForSleep()) {
        m_pendingAfterLocked = std::move(pending);
        armSleepReadyTimeout();
        return;
      }
      pending();
    });
  }
}

void LockScreen::runAfterSessionLocked(std::function<void()> fn) {
  if (fn == nullptr) {
    return;
  }
  cancelPendingAfterLocked();
  m_pendingAfterLocked = std::move(fn);
  if (tryFlushPendingAfterLocked()) {
    return;
  }
  if (isActive()) {
    if (m_locked) {
      armSleepReadyTimeout();
    }
    return;
  }
  if (!lock()) {
    cancelPendingAfterLocked();
  }
}

void LockScreen::handleLocked(void* data, ext_session_lock_v1* /*lock*/) {
  auto* self = static_cast<LockScreen*>(data);
  // Ignore locked events after unlock()/handleFinished() tore down the lock object.
  // A late event would re-engage the locked state with no matching unlock hook.
  if (self->m_lock == nullptr || !self->m_lockPending) {
    return;
  }
  self->m_lockPending = false;
  self->m_locked = true;
  // A switch queued before the lock was up looks availability up itself once it goes ahead.
  if (self->m_userSwitcher != nullptr && !self->m_switchUserWhenLocked) {
    self->m_userSwitcher->refresh();
  }
  // Idle status is empty; the surface renders the password hint itself.
  self->m_status.clear();
  self->m_statusIsError = false;
  self->m_statusIsLockError = false;
  for (auto& instance : self->m_instances) {
    instance.surface->setLockedState(true);
    instance.surface->setOnLogin([self] { self->tryAuthenticate(); });
    instance.surface->startEnterTransition();
  }

  self->refreshOutputPowerStates();
  self->armSleepReadyTimeout();

  self->updatePromptOnSurfaces();
  self->updateIndicatorsOnSurfaces();
  self->m_authPolicy.beginLock();
  if (self->m_fingerprint != nullptr) {
    self->m_fingerprint->beginLock();
  }
  if (self->m_refreshActivity) {
    self->m_refreshActivity();
  }
  self->startFingerprint();
  kLog.info("session is locked");
  if (self->m_onSessionLocked) {
    self->m_onSessionLocked();
  }
  self->handleSleepReady();
  self->flushPendingUserSwitch();
}

void LockScreen::handleFinished(void* data, ext_session_lock_v1* /*lock*/) {
  auto* self = static_cast<LockScreen*>(data);
  kLog.info("session lock finished by compositor");
  const bool wasLockedInteractive = self->m_locked;
  self->resetGracePeriod();
  self->cancelPendingAfterLocked();
  self->cancelOutputPowerOff();
  self->m_unlockTransitionTimer.stop();
  self->m_unlocking = false;
  self->m_unlockFinishQueued = false;
  self->invalidatePendingAuthentication();
  self->stopFingerprint();
  self->forgetFingerprintState();
  self->endUserSwitchCycle();

  if (self->m_lock != nullptr) {
    if (self->m_locked) {
      ext_session_lock_v1_unlock_and_destroy(self->m_lock);
    } else {
      ext_session_lock_v1_destroy(self->m_lock);
    }
    self->m_lock = nullptr;
  }
  self->m_lockPending = false;
  self->m_locked = false;
  self->m_lockStarting = false;
  clearSensitiveString(self->m_password);
  self->m_status.clear();
  self->m_statusIsError = false;
  self->m_statusIsLockError = false;
  self->invalidateDesktopCaptures();
  self->m_activeTransition.reset();
  self->m_transitionSuppressed = false;
  if (wasLockedInteractive && self->m_onSessionUnlocked) {
    self->m_onSessionUnlocked();
  } else if (!wasLockedInteractive && self->m_onLockAborted) {
    self->m_onLockAborted();
  }
  self->clearInstances();
  self->m_pointerSurface = nullptr;
}

void LockScreen::syncInstances() {
  if (m_wayland == nullptr) {
    return;
  }

  const auto& outputs = m_wayland->outputs();

  std::erase_if(m_instances, [&](Instance& instance) {
    const auto it = std::ranges::find(outputs, instance.outputName, &WaylandOutput::name);
    const bool exists = it != outputs.end() && it->done && it->output != nullptr && it->hasUsableGeometry();
    if (!exists && instance.surface != nullptr && instance.surface->wlSurface() == m_pointerSurface) {
      m_pointerSurface = nullptr;
    }
    return !exists;
  });

  for (auto& instance : m_instances) {
    const auto it = std::ranges::find(outputs, instance.outputName, &WaylandOutput::name);
    if (it == outputs.end() || instance.surface == nullptr) {
      continue;
    }
    instance.surface->syncOutputScale(
        it->scale, it->configuredScaleNumerator > 0 ? static_cast<std::uint32_t>(it->configuredScaleNumerator) : 1U
    );
  }

  for (const auto& output : outputs) {
    if (!output.done || output.output == nullptr || !output.hasUsableGeometry()) {
      continue;
    }
    const bool exists = std::ranges::contains(m_instances, output.name, &Instance::outputName);
    if (!exists) {
      createInstance(output);
    }
  }

  applyOutputRestriction();
}

bool LockScreen::shouldCaptureDesktop() const {
  if (m_configService == nullptr
      || m_wayland == nullptr
      || m_wayland->extension<ScreencopyGlobals>().manager() == nullptr) {
    return false;
  }
  const auto& lockscreen = m_configService->config().lockscreen;
  return lockscreen.blurredDesktop || (!m_transitionSuppressed && !lockscreen.transitions.empty());
}

void LockScreen::refreshOutputPowerStates() {
  if (m_compositorPlatform == nullptr || !m_locked || std::ranges::none_of(m_instances, [](const Instance& instance) {
        return instance.surface != nullptr && !instance.surface->readyForSleep();
      })) {
    return;
  }
  const auto states = m_compositorPlatform->outputPowerStates();
  for (auto& instance : m_instances) {
    const auto state = states.find(instance.connectorName);
    const bool poweredOff = state != states.end() && !state->second;
    if (poweredOff != instance.poweredOff) {
      instance.poweredOff = poweredOff;
      kLog.debug("lock output {} powered {}", instance.connectorName, poweredOff ? "off" : "on");
    }
  }
}

bool LockScreen::allSurfacesReady() const {
  for (const auto& instance : m_instances) {
    if (instance.surface != nullptr && !instance.poweredOff && !instance.surface->readyForSleep()) {
      return false;
    }
  }

  // With all outputs disconnected, no surface can ever render, so allow pending
  // actions to run instead of waiting for the fallback timeout.
  return true;
}

void LockScreen::primeDesktopCaptures() {
  if (m_configService != nullptr && !m_configService->isLockScreenEnabled()) {
    return;
  }
  if (isActive() || m_lockStarting) {
    return;
  }
  invalidateDesktopCaptures();
  if (m_compositorPlatform != nullptr
      && m_compositorPlatform->shouldSuppressLockTransition()
      && (m_configService == nullptr || !m_configService->config().lockscreen.blurredDesktop)) {
    return;
  }
  if (!shouldCaptureDesktop()) {
    return;
  }
  const std::uint64_t generation = m_desktopCaptureGeneration;
  if (captureDesktopSnapshots() && generation == m_desktopCaptureGeneration) {
    m_desktopCapturesPrimed = true;
  }
}

void LockScreen::clearPrimedDesktopCaptures() { invalidateDesktopCaptures(); }

void LockScreen::invalidateDesktopCaptures() {
  ++m_desktopCaptureGeneration;
  m_desktopCapturesPrimed = false;
  m_desktopCaptures.clear();
}

bool LockScreen::captureDesktopSnapshots() {
  if (m_wayland == nullptr) {
    return false;
  }

  const std::uint64_t generation = m_desktopCaptureGeneration;

  std::vector<WaylandOutput> targets;
  for (const auto& output : m_wayland->outputs()) {
    if (!output.done || output.output == nullptr || !output.hasUsableGeometry() || !isInteractiveOutput(output)) {
      continue;
    }
    targets.push_back(output);
  }

  if (targets.empty()) {
    return true;
  }

  const auto firstCaptureDeadline = std::chrono::steady_clock::now() + screencopy::kBlockingCaptureTimeout;
  WaylandConnection captureWayland(WaylandConnection::Purpose::Sibling);
  captureWayland.extension<ScreencopyGlobals>();
  std::string setupError;
  if (!captureWayland.connectUntil(firstCaptureDeadline, m_wayland, setupError)) {
    kLog.warn("lockscreen desktop capture setup failed: {}", setupError);
    return true;
  }

  ScreencopyCapture capture(captureWayland);
  if (!capture.available()) {
    kLog.warn("lockscreen desktop capture requested but isolated screencopy is unavailable");
    return true;
  }

  bool firstCapture = true;
  for (const auto& target : targets) {
    if (generation != m_desktopCaptureGeneration) {
      return false;
    }

    const auto& captureOutputs = captureWayland.outputs();
    const auto captureIt = std::ranges::find_if(captureOutputs, [&target](const WaylandOutput& candidate) {
      return candidate.name == target.name
          && (target.connectorName.empty() || candidate.connectorName == target.connectorName);
    });
    if (captureIt == captureOutputs.end() || captureIt->output == nullptr) {
      kLog.debug("skipping lockscreen desktop capture for disappeared output {}", target.connectorName);
      continue;
    }

    ScreencopyImage image;
    std::string error;
    const auto deadline =
        firstCapture ? std::optional<std::chrono::steady_clock::time_point>(firstCaptureDeadline) : std::nullopt;
    firstCapture = false;
    const screencopy::CaptureOutputStatus captureStatus = screencopy::captureOutputBlocking(
        capture, captureWayland, captureIt->output, image, error, false, m_wayland, deadline
    );
    if (captureStatus != screencopy::CaptureOutputStatus::Success) {
      if (generation != m_desktopCaptureGeneration) {
        return false;
      }
      kLog.warn("lockscreen desktop capture failed for {}: {}", target.connectorName, error);
      if (captureStatus == screencopy::CaptureOutputStatus::EventLoopFailed) {
        break;
      }
      continue;
    }

    if (generation != m_desktopCaptureGeneration) {
      return false;
    }

    const auto& outputs = m_wayland->outputs();
    const auto currentIt = std::ranges::find(outputs, target.name, &WaylandOutput::name);
    if (currentIt == outputs.end()
        || !currentIt->done
        || currentIt->output != target.output
        || currentIt->connectorName != target.connectorName
        || currentIt->width != target.width
        || currentIt->height != target.height
        || currentIt->effectiveLogicalWidth() != target.effectiveLogicalWidth()
        || currentIt->effectiveLogicalHeight() != target.effectiveLogicalHeight()
        || currentIt->scale != target.scale
        || currentIt->configuredScaleNumerator != target.configuredScaleNumerator
        || currentIt->transform != target.transform
        || !currentIt->hasUsableGeometry()
        || !isInteractiveOutput(*currentIt)) {
      kLog.debug("discarding lockscreen desktop capture for changed output {}", target.connectorName);
      continue;
    }

    if (!screencopy::orientCaptureNative(image, *m_wayland, currentIt->output)) {
      kLog.warn("lockscreen desktop capture orientation failed for {}", target.connectorName);
      continue;
    }
    if (generation != m_desktopCaptureGeneration) {
      return false;
    }
    m_desktopCaptures[currentIt->output] = std::move(image);
  }
  return generation == m_desktopCaptureGeneration;
}

void LockScreen::chooseTransition() {
  m_activeTransition.reset();
  m_transitionParams = {};
  m_transitionDurationMs = 1500.0F;
  if (m_transitionSuppressed) {
    return;
  }
  if (m_configService == nullptr
      || m_wayland == nullptr
      || m_wayland->extension<ScreencopyGlobals>().manager() == nullptr) {
    return;
  }

  const auto& config = m_configService->config().lockscreen;
  m_transitionDurationMs = config.transitionDurationMs;
  if (config.transitions.empty()) {
    return;
  }

  const auto index = std::min(
      config.transitions.size() - 1,
      static_cast<std::size_t>(std::floor(Random::randomFloat(0.0F, static_cast<float>(config.transitions.size()))))
  );
  m_activeTransition = config.transitions[index];
  m_transitionParams.smoothness = config.edgeSmoothness;

  switch (*m_activeTransition) {
  case LockscreenTransition::Wipe:
    m_transitionParams.direction = std::floor(Random::randomFloat(0.0F, 4.0F));
    break;
  case LockscreenTransition::Disc:
    m_transitionParams.centerX = Random::randomFloat(0.2F, 0.8F);
    m_transitionParams.centerY = Random::randomFloat(0.2F, 0.8F);
    break;
  case LockscreenTransition::Stripes:
    m_transitionParams.stripeCount = std::round(Random::randomFloat(4.0F, 24.0F));
    m_transitionParams.angle = Random::randomFloat(0.0F, 360.0F);
    break;
  case LockscreenTransition::Honeycomb:
    m_transitionParams.cellSize = Random::randomFloat(0.02F, 0.06F);
    m_transitionParams.centerX = Random::randomFloat(0.2F, 0.8F);
    m_transitionParams.centerY = Random::randomFloat(0.2F, 0.8F);
    break;
  case LockscreenTransition::Vortex:
    m_transitionParams.centerX = Random::randomFloat(0.2F, 0.8F);
    m_transitionParams.centerY = Random::randomFloat(0.2F, 0.8F);
    break;
  case LockscreenTransition::Pixel:
    m_transitionParams.cellSize = Random::randomFloat(0.02F, 0.05F);
    m_transitionParams.centerX = Random::randomFloat(0.2F, 0.8F);
    m_transitionParams.centerY = Random::randomFloat(0.2F, 0.8F);
    break;
  case LockscreenTransition::Diamond:
    m_transitionParams.cellSize = Random::randomFloat(0.0345F, 0.069F);
    m_transitionParams.centerX = Random::randomFloat(0.2F, 0.8F);
    m_transitionParams.centerY = Random::randomFloat(0.2F, 0.8F);
    break;
  case LockscreenTransition::Golden:
    m_transitionParams.centerX = Random::randomFloat(0.2F, 0.8F);
    m_transitionParams.centerY = Random::randomFloat(0.2F, 0.8F);
    m_transitionParams.angle = Random::randomFloat(0.0F, 360.0F);
    break;
  case LockscreenTransition::Melt:
    m_transitionParams.angle = Random::randomFloat(0.0F, 360.0F);
    break;
  case LockscreenTransition::Fade:
  case LockscreenTransition::Zoom:
  case LockscreenTransition::Crt:
    break;
  }
}

void LockScreen::applyLockscreenStyle(LockSurface& surface) const {
  if (m_configService == nullptr) {
    return;
  }
  const auto& lockscreen = m_configService->config().lockscreen;
  surface.setBackgroundStyle(lockscreen.blurIntensity, lockscreen.tintIntensity, lockscreen.tintColor);
}

bool LockScreen::isInteractiveOutput(const WaylandOutput& output) const {
  if (m_configService == nullptr) {
    return true;
  }

  const auto& selectedMonitors = m_configService->config().lockscreen.monitors;
  if (selectedMonitors.empty()) {
    return true;
  }

  const bool anyConfiguredPresent =
      m_wayland != nullptr && std::ranges::any_of(m_wayland->outputs(), [&](const WaylandOutput& candidate) {
        return candidate.output != nullptr && std::ranges::any_of(selectedMonitors, [&](const std::string& match) {
                 return outputMatchesSelector(match, candidate);
               });
      });
  if (!anyConfiguredPresent) {
    return true;
  }

  return std::ranges::any_of(selectedMonitors, [&](const std::string& match) {
    return outputMatchesSelector(match, output);
  });
}

void LockScreen::applyOutputRestriction() {
  for (auto& instance : m_instances) {
    if (instance.surface == nullptr) {
      continue;
    }

    const WaylandOutput* output = nullptr;
    if (m_wayland != nullptr) {
      for (const auto& candidate : m_wayland->outputs()) {
        if (candidate.output == instance.output || candidate.connectorName == instance.connectorName) {
          output = &candidate;
          break;
        }
      }
    }

    const bool interactive = output != nullptr ? isInteractiveOutput(*output) : true;
    instance.surface->setBlackout(!interactive);
  }
  requestLayout();
}

std::string LockScreen::wallpaperPathForOutput(const std::string& connectorName) const {
  if (m_configService == nullptr) {
    return {};
  }
  const auto& config = m_configService->config();
  const std::string& customWallpaper = config.lockscreen.wallpaper;
  if (!customWallpaper.empty()) {
    return customWallpaper;
  }
  if (!config.wallpaper.enabled) {
    return {};
  }
  return m_configService->getWallpaperPath(connectorName);
}

void LockScreen::applyWallpaperStyleToSurfaces() {
  if (!isActive() || m_configService == nullptr) {
    return;
  }
  const auto& wallpaperConfig = m_configService->config().wallpaper;
  const WallpaperFillMode fillMode = wallpaperConfig.fillMode;
  const Color fillColor = resolveWallpaperFillColor(wallpaperConfig);
  for (auto& instance : m_instances) {
    if (instance.surface == nullptr
        || instance.surface->isBlackout()
        || instance.surface->usesDesktopCaptureBackground()) {
      continue;
    }
    instance.surface->setWallpaperPath(wallpaperPathForOutput(instance.connectorName));
    instance.surface->setWallpaperFillMode(fillMode);
    instance.surface->setWallpaperCoverage(
        wallpaperTextureCoverage(m_wayland->outputs(), instance.outputName, fillMode)
    );
    instance.surface->setWallpaperFillColor(fillColor);
  }
}

void LockScreen::createInstance(const WaylandOutput& output) {
  auto surface = std::make_unique<LockSurface>(*m_wayland, m_configService);
  surface->setRenderContext(m_renderContext);
  surface->setTextureCache(m_textureCache);
  surface->setLockedState(m_locked);
  applyLockscreenStyle(*surface);
  surface->setOutputKey(desktop_widgets::outputKey(output));
  if (m_configService != nullptr) {
    surface->setWallpaperPath(wallpaperPathForOutput(output.connectorName));
    const WallpaperFillMode fillMode = m_configService->config().wallpaper.fillMode;
    surface->setWallpaperFillMode(fillMode);
    surface->setWallpaperCoverage(wallpaperTextureCoverage(m_wayland->outputs(), output.name, fillMode));
    surface->setWallpaperFillColor(resolveWallpaperFillColor(m_configService->config().wallpaper));
  }
  if (auto captureIt = m_desktopCaptures.find(output.output); captureIt != m_desktopCaptures.end()) {
    const bool useAsBackground = m_configService != nullptr && m_configService->config().lockscreen.blurredDesktop;
    surface->setDesktopCapture(std::move(captureIt->second), useAsBackground);
    m_desktopCaptures.erase(captureIt);
  }
  const std::optional<LockscreenTransitionKind> transition =
      m_activeTransition.has_value() ? std::optional{renderTransitionKind(*m_activeTransition)} : std::nullopt;
  surface->configureTransition(transition, m_transitionParams, m_transitionDurationMs);
  surface->setSleepReadyCallback([this] { handleSleepReady(); });
  surface->setTransitionCallback([this] { handleTransitionStateChanged(); });
  surface->setOnLogin([this] { tryAuthenticate(); });
  surface->setOnCycleLayout([this] { cycleKeyboardLayout(); });
  surface->setOnPasswordChanged([this](const std::string& value) { handlePasswordEdited(value); });
  surface->setLoginBoxServices(m_sessionActions, m_mpris, m_weather, m_httpClient);
  surface->setPromptState(m_user, m_password, m_status, m_statusIsError, m_authenticating);
  surface->setFingerprintState(m_fingerprintState);
  applyUserSwitchToSurface(*surface);
  applyIndicatorsToSurface(*surface);

  surface->setBlackout(!isInteractiveOutput(output));

  if (!surface->initialize(m_lock, output.output, output.scale)) {
    kLog.warn("failed to create lock surface for output {}", output.name);
    return;
  }

  m_instances.push_back(
      Instance{
          .outputName = output.name,
          .output = output.output,
          .connectorName = output.connectorName,
          .surface = std::move(surface),
      }
  );
}

void LockScreen::notifyLockAborted() {
  m_transitionSuppressed = false;
  cancelOutputPowerOff();
  if (m_onLockAborted) {
    m_onLockAborted();
  }
}

void LockScreen::resetLockState() {
  m_activityRetryTimer.stop();
  clearFingerprintErrorHold();
  // A command still running, or an answer still due, belongs to the lock that asked: not to this one.
  endUserSwitchCycle();
  cancelPendingAfterLocked();
  cancelOutputPowerOff();
  m_unlockTransitionTimer.stop();
  m_lockDeferred = false;
  m_lockStarting = false;
  m_transitionSuppressed = false;
  m_unlocking = false;
  m_unlockFinishQueued = false;
  m_activeTransition.reset();
  invalidateDesktopCaptures();
  resetGracePeriod();
  if (m_lock == nullptr) {
    m_lockPending = false;
    m_locked = false;
    return;
  }
  // unlock_and_destroy is required once the compositor may have entered the locked
  // state (including while m_lockPending is still true locally).
  ext_session_lock_v1_unlock_and_destroy(m_lock);
  m_lock = nullptr;
  m_lockPending = false;
  m_locked = false;
}

void LockScreen::clearInstances() { m_instances.clear(); }

void LockScreen::updatePromptOnSurfaces() {
  for (auto& instance : m_instances) {
    instance.surface->setPromptState(m_user, m_password, m_status, m_statusIsError, m_authenticating);
    instance.surface->setFingerprintState(m_fingerprintState);
  }
}

void LockScreen::applyIndicatorsToSurface(LockSurface& surface) const {
  const bool capsLock = m_wayland != nullptr && m_wayland->keyboardLockKeysState().capsLock;
  bool hasMultipleLayouts = false;
  bool switchable = false;
  std::string layoutLabel;
  if (m_compositorPlatform != nullptr) {
    hasMultipleLayouts = m_compositorPlatform->keyboardLayoutNames().size() > 1;
    switchable = m_compositorPlatform->hasKeyboardLayoutBackend();
    const std::string layoutName = m_compositorPlatform->currentKeyboardLayoutName();
    layoutLabel = m_configService != nullptr
        ? resolveKeyboardLayoutLabel(
              layoutName, KeyboardLayoutDisplayMode::Short, m_configService->config().shell.keyboardLayout.customLabels
          )
        : formatKeyboardLayoutLabel(layoutName, KeyboardLayoutDisplayMode::Short);
  }
  surface.setKeyboardIndicators(capsLock, hasMultipleLayouts, switchable, std::move(layoutLabel));
}

void LockScreen::updateIndicatorsOnSurfaces() {
  for (auto& instance : m_instances) {
    if (instance.surface != nullptr) {
      applyIndicatorsToSurface(*instance.surface);
    }
  }
}

void LockScreen::cycleKeyboardLayout() {
  if (m_compositorPlatform == nullptr || !m_compositorPlatform->cycleKeyboardLayout()) {
    return;
  }
  updateIndicatorsOnSurfaces();
}

void LockScreen::onLockKeysChanged() {
  if (!isActive()) {
    return;
  }
  updateIndicatorsOnSurfaces();
}

void LockScreen::onKeyboardLayoutChanged() {
  if (!isActive()) {
    return;
  }
  updateIndicatorsOnSurfaces();
}

void LockScreen::invalidatePendingAuthentication() {
  m_authPolicy.invalidate();
  m_authenticating = false;
}

void LockScreen::handlePasswordEdited(const std::string& value) {
  // Typing while a switch is pending: this session is wanted back.
  if (value != m_password) {
    cancelPendingUserSwitch();
  }
  // Text that did not come with a key press (an input method) also says someone is here.
  if (!value.empty()) {
    noticeUserBack();
  }
  if (m_authenticating) {
    m_password = value;
    updatePromptOnSurfaces();
    return;
  }
  if (m_password == value && m_status.empty() && !m_statusIsError) {
    return;
  }
  m_password = value;
  m_status.clear();
  m_statusIsError = false;
  m_statusIsLockError = false;
  updatePromptOnSurfaces();
}

void LockScreen::tryAuthenticate() {
  if (m_authenticating || !m_locked || m_unlocking || !m_authPolicy.sessionActive()) {
    return;
  }
  cancelPendingUserSwitch();
  if (m_password.empty()) {
    const bool allowEmptyPassword =
        m_configService != nullptr && m_configService->config().lockscreen.allowEmptyPassword;
    if (!allowEmptyPassword) {
      return;
    }
  }

  const auto check = m_authPolicy.beginPasswordCheck();
  if (!check.has_value()) {
    return;
  }
  const std::uint64_t generation = *check;
  // The reader keeps listening while PAM runs: a finger still unlocks during a slow check, and the
  // policy counts only one of the two results.
  if (m_wayland != nullptr) {
    m_wayland->stopKeyRepeat();
  }

  std::string password = m_password;
  clearSensitiveString(m_password);

  m_authenticating = true;
  m_status = i18n::tr("lockscreen.authenticating");
  m_statusIsError = false;
  m_statusIsLockError = false;
  updatePromptOnSurfaces();

  const PamAuthenticator authenticator = m_authenticator;
  // PAM runs in noctalia-pam-helper against the service set at build time
  // (-Dpam_service, "login" by default). If fingerprint is enabled, strip
  // pam_fprintd from it: noctalia drives the reader itself over D-Bus and the
  // two can't share the sensor. See docs/fingerprint.md.
  PamAuthenticator::Messages pamMessages{
      .startFailed = i18n::tr("auth.pam.start-failed"),
      .userUnavailable = i18n::tr("auth.pam.user-unavailable"),
      .authenticationFailed = i18n::tr("auth.pam.authentication-failed"),
  };
  const std::weak_ptr<void> guard = m_aliveGuard;
  std::thread([this, guard, generation, password = std::move(password), authenticator,
               pamMessages = std::move(pamMessages)] mutable {
    const auto result = authenticator.authenticateCurrentUser(password, pamMessages);
    clearSensitiveString(password);
    DeferredCall::callLater([this, guard, generation, result] {
      // The shell may have torn the lock screen down while PAM ran (pam_faillock can take seconds).
      if (!guard.expired()) {
        handleAuthResult(generation, result);
      }
    });
  }).detach();
}

void LockScreen::handleAuthResult(std::uint64_t generation, const PamAuthenticator::Result& result) {
  if (!m_locked || !m_authPolicy.isCurrent(generation)) {
    return;
  }

  m_authenticating = false;

  if (result.success) {
    if (!m_authPolicy.acceptPasswordSuccess(generation)) {
      return;
    }
    stopFingerprint();
    m_status = i18n::tr("lockscreen.unlocked");
    m_statusIsError = false;
    updatePromptOnSurfaces();
    unlock();
    return;
  }

  m_status = result.message.empty() ? i18n::tr("lockscreen.authentication-failed") : result.message;
  m_statusIsError = true;
  m_statusIsLockError = true;
  updatePromptOnSurfaces();
  // Re-arms the reader (if it was paused or ran out of scans) while this lock has rounds left.
  startFingerprint();
}

void LockScreen::startFingerprint() {
  if (m_fingerprint == nullptr || !m_authPolicy.readerAllowed()) {
    return;
  }
  if (m_configService != nullptr && !m_configService->config().lockscreen.fingerprint) {
    forgetFingerprintState();
    return;
  }
  // Still listening (kept through a password check) or out of fingerprints: nothing to re-arm. A
  // restart within the same lock never refills the budget (FingerprintAuthenticator::beginLock).
  // Nor while a switch is on its way, queued behind the lock included: the login screen gets the reader.
  if (m_fingerprint->active() || userSwitchInProgress() || m_readerWaitsForActivity || m_readerWaitsForInput) {
    return;
  }
  m_fingerprint->start();
}

void LockScreen::stopFingerprint() {
  // A "ready" held back behind a reader error would claim a reader that is no longer listening.
  clearFingerprintErrorHold();
  if (m_fingerprint != nullptr) {
    m_fingerprint->stop();
  }
  // Nor may the cue: a stopped reader is not listening, whatever it last reported.
  if (m_fingerprintState != FingerprintState::Unavailable) {
    forgetFingerprintState();
    if (isActive()) {
      updatePromptOnSurfaces();
    }
  }
}

void LockScreen::clearFingerprintErrorHold() {
  m_fingerprintErrorHold.stop();
  m_heldFingerprintMessage.clear();
}

void LockScreen::handleFingerprintStatus(const std::string& message, bool isError) {
  if (!isActive()) {
    return;
  }
  // The authenticator reports the state before its message, so m_fingerprintState is this message's.
  const bool errorHeld = m_fingerprintErrorHold.active();
  if (!lockscreen::showFingerprintMessage({
          .passwordTyped = !m_password.empty(),
          .authenticating = m_authenticating,
          .lockErrorShown = m_statusIsLockError,
          .fingerprintErrorHeld = errorHeld,
          .isError = isError,
          .state = m_fingerprintState,
      })) {
    // Shown once the error has been read, unless something else happens at the reader meanwhile.
    if (errorHeld && !isError && m_fingerprintState == FingerprintState::Ready) {
      m_heldFingerprintMessage = message;
    }
    return;
  }
  m_heldFingerprintMessage.clear();
  if (isError && !message.empty()) {
    m_fingerprintErrorHold.start(kFingerprintErrorHold, [this] {
      auto held = std::exchange(m_heldFingerprintMessage, {});
      if (!held.empty()
          && m_fingerprint != nullptr
          && m_fingerprint->active()
          && m_fingerprintState == FingerprintState::Ready) {
        handleFingerprintStatus(held, false);
      }
    });
  } else {
    m_fingerprintErrorHold.stop();
  }
  m_statusIsLockError = false;
  // Empty message means verification disarmed; fall back to the idle prompt (rendered by the surface).
  m_status = message.empty() ? std::string{} : message;
  m_statusIsError = isError;
  updatePromptOnSurfaces();
}

void LockScreen::handleFingerprintState(FingerprintState state) {
  if (m_fingerprintState == state) {
    return;
  }
  m_fingerprintState = state;
  if (isActive()) {
    updatePromptOnSurfaces();
  }
}

void LockScreen::handleFingerprintMatched() {
  // The reader runs next to the password field: a match wins over a half-typed password
  // or a password check still in flight, but not over an unlock already under way, nor
  // while another session has the seat.
  if (!m_locked || m_unlocking || !m_authPolicy.acceptFingerprintMatch()) {
    return;
  }
  invalidatePendingAuthentication();
  clearSensitiveString(m_password);
  m_status = i18n::tr("lockscreen.unlocked");
  m_statusIsError = false;
  m_statusIsLockError = false;
  updatePromptOnSurfaces();
  unlock();
}

void LockScreen::forgetFingerprintState() { m_fingerprintState = FingerprintState::Unavailable; }

void LockScreen::setUserSwitcher(UserSwitcher* userSwitcher) { m_userSwitcher = userSwitcher; }

lockscreen::SwitchUserSupport LockScreen::switchUserSupport() const {
  if (m_userSwitcher == nullptr) {
    return lockscreen::SwitchUserSupport::None;
  }
  return m_userSwitcher->available() ? lockscreen::SwitchUserSupport::Available
                                     : lockscreen::SwitchUserSupport::CommandOnly;
}

SwitchUserRequest LockScreen::requestUserSwitch(std::optional<std::string> command) {
  return takeUserSwitch(std::move(command), false);
}

SwitchUserRequest LockScreen::takeUserSwitch(std::optional<std::string> command, bool resuming) {
  if (m_userSwitcher == nullptr || m_unlocking || !isActive()) {
    return SwitchUserRequest::Unavailable;
  }
  // One request at a time: a second one while the first waits, is answered or is awaited would ask
  // twice, or replace the first one's command.
  if (userSwitchInProgress()) {
    return SwitchUserRequest::InProgress;
  }
  // A new request gets the whole lookup allowance, whatever an earlier one left behind; only the
  // request queued again for an output keeps what is left of its own.
  if (!resuming) {
    m_userSwitchLookupDeadline.reset();
  }
  // A password being checked may still unlock: handing the seat over meanwhile would leave the
  // outcome to whichever comes first. The reader keeps listening; the switch can be asked again.
  if (m_authenticating) {
    return SwitchUserRequest::Authenticating;
  }
  if (!m_authPolicy.sessionActive()) {
    return SwitchUserRequest::Unavailable;
  }
  // Whoever comes back to this seat must authenticate, even within a grace window.
  resetGracePeriod();
  // Hand the seat over only once the lock is engaged and every lit output shows a settled lock frame,
  // never during the entry transition (which can still paint the captured desktop). A deferred lock
  // with no usable output never gets here: no lock, no switch.
  if (!m_locked || !isReadyForSleep()) {
    m_switchUserWhenLocked = true;
    m_pendingUserSwitchCommand = std::move(command);
    // Bounded: an output that never shows the lock drops the request (see armSleepReadyTimeout).
    armSleepReadyTimeout();
    return SwitchUserRequest::Taken;
  }
  performUserSwitch(std::move(command));
  return SwitchUserRequest::Taken;
}

void LockScreen::performUserSwitch(std::optional<std::string> command) {
  if (m_userSwitcher == nullptr || !m_locked || m_unlocking || !m_authPolicy.sessionActive() || userSwitchPending()) {
    return;
  }
  resetGracePeriod();
  ++m_userSwitchRequest;
  if (command.has_value()) {
    forgetPasswordForUserSwitch();
    // Hand the reader over before asking: a login screen claims it as soon as it appears.
    stopFingerprint();
    if (m_userSwitcher->runCommand(*command, userSwitchCommandFailed())) {
      awaitUserSwitch(UserSwitcher::Result::Accepted);
    } else {
      showUserSwitchFailed();
    }
    return;
  }
  // Fresh availability first (a login screen may have closed); the reply comes back later. Each call
  // is bounded, but lookups restarted by logind or display manager signals would otherwise keep the
  // request waiting: it gets m_userSwitchLookupTimeout in all, kept across a queue for an output.
  m_userSwitchBusy = true;
  const std::weak_ptr<void> guard = m_aliveGuard;
  const std::uint64_t request = m_userSwitchRequest;
  const auto now = std::chrono::steady_clock::now();
  if (!m_userSwitchLookupDeadline.has_value()) {
    m_userSwitchLookupDeadline = now + m_userSwitchLookupTimeout;
  }
  const auto left = std::max(
      std::chrono::milliseconds(0),
      std::chrono::duration_cast<std::chrono::milliseconds>(*m_userSwitchLookupDeadline - now)
  );
  m_userSwitchLookupTimer.start(left, [this, request] {
    if (!m_userSwitchBusy || request != m_userSwitchRequest) {
      return;
    }
    kLog.warn("switch user: no answer on where the seat can go; giving up");
    ++m_userSwitchRequest;
    m_userSwitchBusy = false;
    showUserSwitchFailed();
  });
  m_userSwitcher->refresh([this, guard, request] {
    if (guard.expired() || !m_userSwitchBusy || request != m_userSwitchRequest) {
      return;
    }
    m_userSwitchLookupTimer.stop();
    m_userSwitchBusy = false;
    switchToLoginScreen();
  });
}

UserSwitcher::ResultCallback LockScreen::userSwitchReply() {
  m_userSwitchBusy = true;
  const std::weak_ptr<void> guard = m_aliveGuard;
  // Bound to this request: after a cancel and a new request, a late answer to the first is not the
  // second's.
  return [this, guard, request = m_userSwitchRequest](UserSwitcher::Result result) {
    if (guard.expired() || !m_userSwitchBusy || request != m_userSwitchRequest) {
      return;
    }
    m_userSwitchBusy = false;
    // Already off the seat: the switch happened, nothing to confirm or report.
    if (!m_locked || m_unlocking || !m_authPolicy.sessionActive()) {
      return;
    }
    // The session stays locked either way: whoever comes back unlocks it as usual.
    switch (result) {
    case UserSwitcher::Result::Accepted:
    case UserSwitcher::Result::Uncertain:
      awaitUserSwitch(result);
      return;
    case UserSwitcher::Result::Denied:
      showUserSwitchFailed(result);
      return;
    case UserSwitcher::Result::Failed:
      // Withdrawn because an output plugged in meanwhile does not show the lock yet.
      if (!isReadyForSleep()) {
        showUserSwitchNotReady();
      } else {
        showUserSwitchFailed(result);
      }
      return;
    }
  };
}

void LockScreen::switchToLoginScreen() {
  if (m_userSwitcher == nullptr || m_userSwitchBusy || !m_locked || m_unlocking || !m_authPolicy.sessionActive()) {
    return;
  }
  // Checked before each further way: the request still current, this session still locked with the
  // seat, and every lit output still showing the lock (one plugged in meanwhile may not be yet).
  const std::weak_ptr<void> guard = m_aliveGuard;
  auto stillWanted = [this, guard, request = m_userSwitchRequest] {
    return !guard.expired()
        && request == m_userSwitchRequest
        && m_userSwitchBusy
        && m_authPolicy.sessionActive()
        && isReadyForSleep();
  };
  // The display manager already refused (or failed) to say whether it switches: say so, and keep the
  // reader and what was typed, since nobody will be asked.
  if (const auto blocked = m_userSwitcher->blockedResult(); blocked.has_value()) {
    showUserSwitchFailed(*blocked);
    return;
  }
  // Nowhere to go any more (the login screen closed, the display manager left): nobody to ask either.
  if (!m_userSwitcher->available()) {
    showUserSwitchFailed();
    return;
  }
  // An output plugged in while availability was looked up: it must show the lock first.
  if (!userSwitchMayProceed()) {
    return;
  }
  m_userSwitchLookupDeadline.reset();
  forgetPasswordForUserSwitch();
  // Hand the reader over before asking: a login screen claims it as soon as it appears.
  stopFingerprint();
  m_userSwitcher->switchToLoginScreen(userSwitchReply(), std::move(stillWanted), userSwitchCommandFailed());
}

bool LockScreen::userSwitchMayProceed() {
  if (isReadyForSleep()) {
    return true;
  }
  // Queued again, as when the request came before the lock was up: the frame that settles flushes
  // it, and the sleep deadline (not restarted if already running) drops it otherwise.
  m_switchUserWhenLocked = true;
  m_pendingUserSwitchCommand.reset();
  armSleepReadyTimeout();
  return false;
}

void LockScreen::forgetPasswordForUserSwitch() {
  clearFingerprintErrorHold();
  clearSensitiveString(m_password);
  concealPasswordOnSurfaces();
  // An earlier error (a rejected password, a failed switch) says nothing about this request; without
  // logind no Active change would ever clear it.
  m_status.clear();
  m_statusIsError = false;
  m_statusIsLockError = false;
  updatePromptOnSurfaces();
}

void LockScreen::dropUserSwitch() {
  m_switchUserWhenLocked = false;
  m_pendingUserSwitchCommand.reset();
  ++m_userSwitchRequest;
  m_userSwitchBusy = false;
  m_userSwitchTimer.stop();
  m_userSwitchLookupTimer.stop();
  m_userSwitchLookupDeadline.reset();
  m_confirmingUserSwitch = false;
}

void LockScreen::endUserSwitchCycle() {
  dropUserSwitch();
  m_activityRetryTimer.stop();
  m_readerWaitsForActivity = false;
  m_readerWaitsForInput = false;
  m_userSwitchResult = UserSwitcher::Result::Accepted;
}

std::function<void()> LockScreen::userSwitchCommandFailed() {
  const std::weak_ptr<void> guard = m_aliveGuard;
  return [this, guard, request = m_userSwitchRequest] {
    // A seat that already moved means the command did its job before failing.
    if (guard.expired()
        || request != m_userSwitchRequest
        || !m_locked
        || m_unlocking
        || m_authPolicy.activity() == lockscreen::SessionActivity::Inactive) {
      return;
    }
    m_userSwitchTimer.stop();
    // The command did not get anyone to the seat: the reader may come back right away.
    m_readerWaitsForInput = false;
    // A password typed since is being checked: its outcome speaks for itself.
    if (m_authenticating) {
      startFingerprint();
      return;
    }
    showUserSwitchFailed();
  };
}

void LockScreen::awaitUserSwitch(UserSwitcher::Result result) {
  m_userSwitchResult = result;
  // A request accepted is not a seat that moved: only logind can tell. Without a logind session
  // there is nothing to wait for, and nothing to say when this session is back in front: the reader
  // stays with the login screen until someone uses this lock screen again.
  if (m_authPolicy.activity() == lockscreen::SessionActivity::Untracked) {
    m_readerWaitsForInput = true;
    // Nobody answered: allow the request the same time as with logind before saying it could not be
    // confirmed (typing or Escape meanwhile cancels the wait, as usual).
    if (result == UserSwitcher::Result::Uncertain) {
      m_userSwitchTimer.start(kUserSwitchConfirmTimeout, [this] {
        if (m_locked && !m_unlocking) {
          showUserSwitchFailed(UserSwitcher::Result::Uncertain);
        }
      });
    }
    return;
  }
  m_userSwitchTimer.start(kUserSwitchConfirmTimeout, [this] {
    if (!m_locked || m_unlocking) {
      return;
    }
    // An Active reported before the request proves nothing: ask again, and decide on that answer.
    if (m_refreshActivity) {
      m_confirmingUserSwitch = true;
      m_refreshActivity();
      return;
    }
    if (m_authPolicy.activity() == lockscreen::SessionActivity::Active) {
      showUserSwitchFailed(m_userSwitchResult);
    }
  });
}

bool LockScreen::userSwitchInProgress() const { return m_switchUserWhenLocked || userSwitchPending(); }

bool LockScreen::sessionMayHaveSeat() const { return m_authPolicy.activity() != lockscreen::SessionActivity::Inactive; }

bool LockScreen::userSwitchPending() const {
  return m_userSwitchBusy || m_userSwitchTimer.active() || m_userSwitchLookupTimer.active() || m_confirmingUserSwitch;
}

void LockScreen::cancelPendingUserSwitch() {
  const bool wasQueued = std::exchange(m_switchUserWhenLocked, false);
  m_pendingUserSwitchCommand.reset();
  if (!userSwitchPending()) {
    // Only queued, nobody asked yet: it ends here, and so does its lookup allowance. Nothing was
    // handed over, and a command that may still fail keeps its report. The reader was held back for
    // the queued switch, though (startFingerprint() at handleLocked): it may listen now. Where it
    // already does, startFingerprint() leaves it alone.
    m_userSwitchLookupDeadline.reset();
    if (wasQueued && m_locked && !m_unlocking) {
      startFingerprint();
    }
    return;
  }
  // Answers still due belong to a request that no longer exists.
  dropUserSwitch();
  // The request may already be with the display manager. A password typed now still counts, but the
  // reader stays released until logind says this session still has the seat.
  if (m_authPolicy.activity() == lockscreen::SessionActivity::Untracked || !m_refreshActivity) {
    startFingerprint();
    return;
  }
  m_readerWaitsForActivity = true;
  m_refreshActivity();
}

void LockScreen::noticeUserBack() {
  if (std::exchange(m_readerWaitsForInput, false) && m_locked && !m_unlocking) {
    startFingerprint();
  }
}

void LockScreen::showUserSwitchFailed(UserSwitcher::Result why) {
  switch (why) {
  case UserSwitcher::Result::Denied:
    reportUserSwitchFailure("lockscreen.switch-user.denied");
    return;
  case UserSwitcher::Result::Uncertain:
    reportUserSwitchFailure("lockscreen.switch-user.unconfirmed");
    return;
  case UserSwitcher::Result::Accepted:
  case UserSwitcher::Result::Failed:
    reportUserSwitchFailure("lockscreen.switch-user.failed");
    return;
  }
}

void LockScreen::showUserSwitchNotReady() { reportUserSwitchFailure("lockscreen.switch-user.not-ready"); }

void LockScreen::reportUserSwitchFailure(const char* translationKey) {
  // A reader "ready" held back behind an earlier error must not replace this message.
  clearFingerprintErrorHold();
  m_userSwitchTimer.stop();
  m_userSwitchLookupTimer.stop();
  m_userSwitchLookupDeadline.reset();
  m_confirmingUserSwitch = false;
  m_status = i18n::tr(translationKey);
  m_statusIsError = true;
  // The reader taken back below says "ready" at once: that must not wipe out why the switch failed.
  m_statusIsLockError = true;
  updatePromptOnSurfaces();
  // Still here: take the reader back (released when the switch was requested).
  if (m_locked && !m_unlocking) {
    startFingerprint();
  }
}

void LockScreen::setActivityRefresh(std::function<void()> refresh) {
  m_refreshActivity = std::move(refresh);
  // With logind there, nothing says this session has the seat until it answers: no reader before
  // that (a lock right at startup, a session logind cannot identify). Without it, nothing will.
  using lockscreen::SessionActivity;
  if (m_refreshActivity && m_authPolicy.activity() == SessionActivity::Untracked) {
    m_authPolicy.setActivity(SessionActivity::Unknown);
  } else if (!m_refreshActivity && m_authPolicy.activity() == SessionActivity::Unknown) {
    m_authPolicy.setActivity(SessionActivity::Untracked);
  }
}

void LockScreen::onSessionActiveChanged(std::optional<bool> active) {
  using lockscreen::SessionActivity;
  const SessionActivity next =
      !active.has_value() ? SessionActivity::Unknown : (*active ? SessionActivity::Active : SessionActivity::Inactive);
  // The answer to the query made when a switch request timed out: still ours means it failed (or, when
  // nobody answered the request, that it could not be confirmed).
  const bool confirming = std::exchange(m_confirmingUserSwitch, false) && m_locked && !m_unlocking;
  if (confirming && next == SessionActivity::Active) {
    m_activityRetryTimer.stop();
    m_authPolicy.setActivity(next);
    showUserSwitchFailed(m_userSwitchResult);
    return;
  }
  applySessionActivity(next);
  // logind silent: whether the seat moved cannot be told. Say so rather than end the wait quietly.
  if (confirming && next == SessionActivity::Unknown && m_locked && !m_unlocking) {
    showUserSwitchFailed(UserSwitcher::Result::Uncertain);
  }
}

void LockScreen::applySessionActivity(lockscreen::SessionActivity next) {
  using lockscreen::SessionActivity;
  m_activityRetryTimer.stop();
  if (next == SessionActivity::Unknown && m_refreshActivity && isActive()) {
    m_activityRetryTimer.start(kActivityRetryInterval, [this] {
      if (m_refreshActivity) {
        m_refreshActivity();
      }
    });
  }
  // The answer awaited after a cancelled switch: still ours, so the reader may come back.
  const bool readerWasWaiting = next == SessionActivity::Active && std::exchange(m_readerWaitsForActivity, false);
  if (m_authPolicy.activity() == next) {
    if (readerWasWaiting && m_locked && !m_unlocking) {
      startFingerprint();
    }
    return;
  }
  const SessionActivity previous = m_authPolicy.activity();
  m_authPolicy.setActivity(next);
  // No longer known to have the seat: a request made while it had it must not go on (nor a fallback
  // be asked, nor a late answer land on a newer request). The reader is not taken back here.
  if (next == SessionActivity::Inactive || (previous == SessionActivity::Active && next == SessionActivity::Unknown)) {
    dropUserSwitch();
  }
  if (!isActive()) {
    return;
  }
  if (next == SessionActivity::Inactive || next == SessionActivity::Unknown) {
    // Another session may have the seat: nothing typed or scanned before may count, and the reader
    // belongs to whoever is in front of it. While logind is silent a new password is still accepted.
    resetGracePeriod();
    invalidatePendingAuthentication();
    stopFingerprint();
    clearSensitiveString(m_password);
    concealPasswordOnSurfaces();
    m_status.clear();
    m_statusIsError = false;
    m_statusIsLockError = false;
    updatePromptOnSurfaces();
    updateUserSwitchOnSurfaces();
    return;
  }
  // Back from another session: whatever was awaited is over. From Unknown, a lookup or a confirmation
  // still running keeps going (it decides on its own answer).
  if (previous == SessionActivity::Inactive) {
    m_userSwitchTimer.stop();
  }
  if (m_locked && !m_unlocking) {
    // A password check accepted while logind was silent, or its failure, keeps its message.
    if (!m_authenticating && !m_statusIsLockError) {
      m_status.clear();
      m_statusIsError = false;
      updatePromptOnSurfaces();
    }
    startFingerprint();
  }
}

void LockScreen::onUserSwitchAvailabilityChanged() {
  if (isActive()) {
    updateUserSwitchOnSurfaces();
  }
}

void LockScreen::applyUserSwitchToSurface(LockSurface& surface) const {
  surface.setSwitchUserSupport(switchUserSupport());
}

void LockScreen::concealPasswordOnSurfaces() {
  for (auto& instance : m_instances) {
    if (instance.surface != nullptr) {
      instance.surface->concealPassword();
    }
  }
}

void LockScreen::updateUserSwitchOnSurfaces() {
  for (auto& instance : m_instances) {
    if (instance.surface != nullptr) {
      applyUserSwitchToSurface(*instance.surface);
    }
  }
}

void LockScreen::clearSensitiveString(std::string& value) {
  volatile char* ptr = value.empty() ? nullptr : value.data();
  for (std::size_t i = 0; i < value.size(); ++i) {
    ptr[i] = '\0';
  }
  value.clear();
}
