#include "app/main_loop.h"
#include "application.h"
#include "application_internal.h"
#include "compositors/compositor_detect.h"
#include "compositors/compositor_event_subscriptions.h"
#include "compositors/umbriel/umbriel_audio_provider.h"
#include "config/config_types.h"
#include "core/deferred_call.h"
#include "core/input/keybind_matcher.h"
#include "core/log.h"
#include "dbus/accounts/accounts_service.h"
#include "dbus/bluetooth/bluetooth_agent.h"
#include "dbus/bluetooth/bluetooth_service.h"
#include "dbus/idle/screensaver_service.h"
#include "dbus/logind/logind_service.h"
#include "dbus/modem/modem_manager_service.h"
#include "dbus/mpris/mpris_service.h"
#include "dbus/network/inetwork_service.h"
#include "dbus/network/iwd_secret_agent.h"
#include "dbus/network/iwd_service.h"
#include "dbus/network/network_manager_service.h"
#include "dbus/network/network_secret_agent.h"
#include "dbus/network/wpa_supplicant_service.h"
#include "dbus/notification/kde_notification_client.h"
#include "dbus/notification/notification_dbus_host.h"
#include "dbus/notification/notification_service.h"
#include "dbus/polkit/polkit_agent.h"
#include "dbus/polkit/polkit_poll_source.h"
#include "dbus/polkit/polkit_session_support.h"
#include "dbus/power/power_profiles_service.h"
#include "dbus/secret/secret_collection_probe.h"
#include "dbus/session_bus.h"
#include "dbus/system_bus.h"
#include "dbus/tray/tray_service.h"
#include "dbus/upower/upower_service.h"
#include "debug/debug_service.h"
#include "i18n/i18n.h"
#include "i18n/i18n_service.h"
#include "launcher/app_provider.h"
#include "launcher/dmenu_provider.h"
#include "launcher/emoji_provider.h"
#include "launcher/math_provider.h"
#include "launcher/plugin_launcher_provider.h"
#include "launcher/session_provider.h"
#include "launcher/wallpaper_provider.h"
#include "launcher/window_provider.h"
#include "notification/notifications.h"
#include "pipewire/pipewire_service.h"
#include "pipewire/pipewire_spectrum.h"
#include "pipewire/sound_player.h"
#include "pipewire/wireplumber_mixer.h"
#include "render/animation/motion_service.h"
#include "render/backend/render_backend.h"
#include "render/core/texture_manager.h"
#include "scripting/plugin_ipc.h"
#include "scripting/plugin_runtime_context.h"
#include "scripting/script_runtime.h"
#include "shell/app_icon_colorization_settings.h"
#include "shell/clipboard/clipboard_panel.h"
#include "shell/control_center/control_center_panel.h"
#include "shell/greeter/greeter_appearance_sync.h"
#include "shell/launcher/launcher_panel.h"
#include "shell/panel/plugin_panel.h"
#include "shell/polkit/polkit_panel.h"
#include "shell/session/session_ipc.h"
#include "shell/session/session_panel.h"
#include "shell/setup_wizard/setup_wizard_panel.h"
#include "shell/test/test_panel.h"
#include "shell/tooltip/tooltip_manager.h"
#include "shell/tray/tray_drawer_panel.h"
#include "shell/wallpaper/panel/wallpaper_panel.h"
#include "shell/wallpaper/wallpaper_paths.h"
#include "shell/wayland/background_effect_globals.h"
#include "shell/wayland/clipboard_globals.h"
#include "shell/wayland/compositor_globals.h"
#include "shell/wayland/layer_shell.h"
#include "shell/wayland/output_management_globals.h"
#include "shell/wayland/output_power_globals.h"
#include "shell/wayland/shell_globals.h"
#include "system/brightness_service.h"
#include "system/distro_info.h"
#include "system/easyeffects_service.h"
#include "system/keyboard_backlight_service.h"
#include "system/process.h"
#include "system/system_monitor_service.h"
#include "ui/controls/input.h"
#include "ui/style.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <gio/gio.h>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace {
  constexpr Logger kLog("app");
  constexpr std::string_view kPolkitAuthorityBusName = "org.freedesktop.PolicyKit1";
  constexpr std::string_view kSecretServiceBusName = "org.freedesktop.secrets";
  constexpr auto kSecretServiceObjectPath = "/org/freedesktop/secrets";
  constexpr auto kSecretServiceInterface = "org.freedesktop.Secret.Service";
  constexpr auto kSystemBusReconnectMinDelay = std::chrono::seconds(1);
  constexpr auto kSystemBusReconnectMaxDelay = std::chrono::seconds(30);
  constexpr auto kSystemBusStableAfter = std::chrono::seconds(60);
  constexpr auto kTemplateHoldPoll = std::chrono::milliseconds(100);
  // Bounds the hold so a stream of redirected transitions cannot starve template application.
  constexpr auto kTemplateHoldLimit = std::chrono::seconds(10);

  void signal_handler(int signum) {
    if (signum == SIGTERM || signum == SIGINT) {
      scripting::ScriptRuntime::setShutdownSignal(signum);
      Application::s_shutdownRequested = true;
    }
  }

  void syncGSettingsColorScheme(std::string_view mode) {
    if (mode.empty()) {
      return;
    }
    const std::string pref = mode == "light" ? "prefer-light" : "prefer-dark";
    if (process::commandExists("gsettings")) {
      std::string cmd = "gsettings set org.gnome.desktop.interface color-scheme \"";
      cmd += pref;
      cmd += '\"';
      (void)process::runAsync(cmd);
    } else if (process::commandExists("dconf")) {
      std::string cmd = "dconf write /org/gnome/desktop/interface/color-scheme \"'";
      cmd += pref;
      cmd += "'\"";
      (void)process::runAsync(cmd);
    }
  }
} // namespace

void Application::scheduleNotificationShellRefresh() {
  if (m_notificationShellRefreshScheduled) {
    return;
  }
  m_notificationShellRefreshScheduled = true;
  DeferredCall::callLater([this] {
    m_notificationShellRefreshScheduled = false;
    m_bar.refresh();
    if (m_panelManager.isOpenPanel("control-center")) {
      m_panelManager.refresh();
    }
  });
}

void Application::holdTemplatesForWallpaperChange() {
  if (!m_wallpaper.changeInProgress()) {
    return;
  }
  m_templateApplyService.setHeld(true);
  if (m_templateHoldTimer.active()) {
    return; // the cap counts from the first change of the hold
  }
  const auto deadline = std::chrono::steady_clock::now() + kTemplateHoldLimit;
  m_templateHoldTimer.startRepeating(kTemplateHoldPoll, [this, deadline] {
    if (m_wallpaper.changeInProgress() && std::chrono::steady_clock::now() < deadline) {
      return;
    }
    m_templateHoldTimer.stop();
    m_templateApplyService.setHeld(false);
  });
}

void Application::syncLockScreenDoNotDisturb() {
  const bool shouldEnable = m_lockScreen.isActive() && m_configService.config().lockscreen.dnd;
  if (shouldEnable) {
    if (!m_notificationManager.doNotDisturb()) {
      m_lockScreenAutoDnd = true;
      m_notificationManager.setDoNotDisturb(true);
    }
    return;
  }
  if (m_lockScreenAutoDnd) {
    m_lockScreenAutoDnd = false;
    m_notificationManager.setDoNotDisturb(false);
  }
}

void Application::syncNotificationDaemon() {
  if (m_bus == nullptr) {
    m_notificationPollSource.setDbusService(nullptr);
    m_notificationDbus.reset();
    m_notificationDaemonEnabled.reset();
    m_notificationDaemonInitFailed = false;
    return;
  }

  const bool enabled = m_configService.config().notification.enableDaemon;
  const bool enabledChanged = !m_notificationDaemonEnabled.has_value() || *m_notificationDaemonEnabled != enabled;
  m_notificationDaemonEnabled = enabled;

  if (!enabled) {
    if (m_notificationDbus != nullptr) {
      kLog.info("notification daemon disabled by config");
    }
    m_notificationPollSource.setDbusService(nullptr);
    m_notificationDbus.reset();
    m_notificationDaemonInitFailed = false;
    return;
  }

  if (m_notificationDbus != nullptr) {
    if (m_notificationDbus->isHealthy()) {
      m_notificationDaemonInitFailed = false;
      return;
    }
    kLog.info("notification daemon connection lost; re-registering");
    m_notificationPollSource.setDbusService(nullptr);
    m_notificationDbus.reset();
  }

  if (m_notificationDaemonInitFailed && !enabledChanged) {
    return;
  }

  try {
    m_notificationDbus = std::make_unique<NotificationService>(*m_bus, m_notificationManager);
    m_notificationPollSource.setDbusService(m_notificationDbus.get());
    m_notificationDaemonInitFailed = false;
    kLog.info("listening on org.freedesktop.Notifications");
  } catch (const std::exception& ownerError) {
    if (compositors::isKde()) {
      try {
        m_notificationDbus = std::make_unique<KdeNotificationClient>(*m_bus, m_notificationManager);
        m_notificationPollSource.setDbusService(m_notificationDbus.get());
        m_notificationDaemonInitFailed = false;
        kLog.info("listening on KDE Plasma notifications via NotificationWatcher");
        return;
      } catch (const std::exception& kdeError) {
        kLog.warn("notifications disabled: {}", kdeError.what());
        m_notificationDbus.reset();
        m_notificationPollSource.setDbusService(nullptr);
        m_notificationDaemonInitFailed = true;
        m_notificationManager.addInternal(
            "Noctalia", i18n::tr("notifications.internal.dbus-disabled"), kdeError.what(), Urgency::Low
        );
        return;
      }
    }

    kLog.warn("notifications disabled: {}", ownerError.what());
    m_notificationDbus.reset();
    m_notificationPollSource.setDbusService(nullptr);
    m_notificationDaemonInitFailed = true;
    m_notificationManager.addInternal(
        "Noctalia", i18n::tr("notifications.internal.dbus-disabled"), ownerError.what(), Urgency::Low
    );
  }
}

void Application::installNotificationBusNameWatch() {
  if (m_notificationBusNameWatchInstalled || m_bus == nullptr) {
    return;
  }

  m_notificationBusNameWatchProxy = sdbus::createProxy(
      m_bus->connection(), sdbus::ServiceName{"org.freedesktop.DBus"}, sdbus::ObjectPath{"/org/freedesktop/DBus"}
  );
  m_notificationBusNameWatchProxy->uponSignal("NameOwnerChanged")
      .onInterface("org.freedesktop.DBus")
      .call([this](const std::string& name, const std::string& /*oldOwner*/, const std::string& /*newOwner*/) {
        if (name != notification_dbus::kFreedesktopNotificationsBusName) {
          return;
        }
        DeferredCall::callLater([this] {
          m_notificationDaemonInitFailed = false;
          syncNotificationDaemon();
        });
      });
  m_notificationBusNameWatchInstalled = true;
}

void Application::installSecretServiceNameWatch() {
  if (m_secretServiceNameWatchInstalled || m_bus == nullptr) {
    return;
  }

  m_secretServiceNameWatchProxy = sdbus::createProxy(
      m_bus->connection(), sdbus::ServiceName{"org.freedesktop.DBus"}, sdbus::ObjectPath{"/org/freedesktop/DBus"}
  );
  m_secretServiceNameWatchProxy->uponSignal("NameOwnerChanged")
      .onInterface("org.freedesktop.DBus")
      .call([this](const std::string& name, const std::string& /*oldOwner*/, const std::string& newOwner) {
        if (name != kSecretServiceBusName) {
          return;
        }
        if (m_secretServiceCollectionProbe != nullptr) {
          m_secretServiceCollectionProbe->invalidate();
        }
        m_secretServiceOwned = !newOwner.empty();
        if (!m_secretServiceOwned) {
          return;
        }
        // A provider that just showed up is a fresh chance for every consumer that gave up.
        m_storageKeyAutoRetried = false;
        m_calendarCredentialAutoRetried = false;
        kLog.info("secret service provider appeared on {}", kSecretServiceBusName);
        DeferredCall::callLater([this] {
          const bool retryWillProbeCollection =
              m_storageKeyProvider.state() == security::StorageKeyState::DeniedOrLocked;
          retrySecretServiceConsumers();
          if (!retryWillProbeCollection) {
            onSecretServiceCollectionChanged();
          }
        });
      });
  m_secretServiceNameWatchInstalled = true;

  // The provider may have claimed the name between our first lookup and this watch. Consumers are
  // still opening at this point, so their change callbacks drive the actual retry.
  try {
    bool hasOwner = false;
    m_secretServiceNameWatchProxy->callMethod("NameHasOwner")
        .onInterface("org.freedesktop.DBus")
        .withArguments(std::string{kSecretServiceBusName})
        .storeResultsTo(hasOwner);
    m_secretServiceOwned = hasOwner;
  } catch (const sdbus::Error& e) {
    kLog.debug("secret service NameHasOwner failed: {}", e.what());
  }
}

void Application::installSecretServiceCollectionWatch() {
  if (m_secretServiceCollectionWatchInstalled || m_bus == nullptr) {
    return;
  }
  try {
    m_secretServiceCollectionWatchProxy = sdbus::createProxy(
        m_bus->connection(), sdbus::ServiceName{std::string{kSecretServiceBusName}},
        sdbus::ObjectPath{kSecretServiceObjectPath}
    );
    m_secretServiceCollectionProbe = std::make_unique<SecretCollectionProbe>(*m_bus, [this](bool unlocked) {
      if (!unlocked || !m_secretServiceOwned) {
        return;
      }
      // Reachable and unlocked now: give every consumer that gave up at startup a fresh attempt. The
      // follow-up lookup reads the unlocked collection without raising a prompt.
      m_storageKeyAutoRetried = false;
      m_calendarCredentialAutoRetried = false;
      kLog.info("secret service default collection unlocked; reopening consumers");
      retrySecretServiceConsumers(true);
    });
    // A collection appearing or changing is our cue that the default one may have just unlocked.
    const auto onCollectionEvent = [this](const sdbus::ObjectPath& /*collection*/) {
      DeferredCall::callLater([this] { onSecretServiceCollectionChanged(); });
    };
    m_secretServiceCollectionWatchProxy->uponSignal("CollectionChanged")
        .onInterface(kSecretServiceInterface)
        .call(onCollectionEvent);
    m_secretServiceCollectionWatchProxy->uponSignal("CollectionCreated")
        .onInterface(kSecretServiceInterface)
        .call(onCollectionEvent);
    m_secretServiceCollectionWatchInstalled = true;
    // The collection can unlock during startup before this watch exists (the first lookup then
    // loses that race), and that transition emits no further signal. Check the current state once
    // so a consumer that already gave up is re-driven immediately.
    DeferredCall::callLater([this] { onSecretServiceCollectionChanged(); });
  } catch (const sdbus::Error& e) {
    kLog.debug("secret service collection watch setup failed: {}", e.what());
    m_secretServiceCollectionProbe.reset();
    m_secretServiceCollectionWatchProxy.reset();
  }
}

void Application::onSecretServiceCollectionChanged() {
  if (!m_secretServiceOwned || m_secretServiceCollectionProbe == nullptr) {
    return;
  }
  m_secretServiceCollectionProbe->request();
}

void Application::retrySecretServiceConsumers(bool defaultCollectionUnlocked) {
  if (!m_secretServiceOwned) {
    return;
  }
  // A locked storage key is only worth reopening once the collection is actually unlocked: a lookup
  // then reads silently, whereas retrying while still locked would raise a second keyring prompt.
  const security::StorageKeyState storageKeyState = m_storageKeyProvider.state();
  if (!m_storageKeyAutoRetried
      && (storageKeyState == security::StorageKeyState::Unavailable
          || (storageKeyState == security::StorageKeyState::DeniedOrLocked && defaultCollectionUnlocked))) {
    m_storageKeyAutoRetried = true;
    kLog.info("secret service is running; reopening encrypted storage");
    DeferredCall::callLater([this] { m_storageKeyProvider.retry(); });
  } else if (!m_storageKeyAutoRetried && storageKeyState == security::StorageKeyState::DeniedOrLocked) {
    onSecretServiceCollectionChanged();
  }
  const calendar::CredentialState calendarCredentialState = m_calendarService.credentialState();
  const bool calendarRetryNeeded = calendarCredentialState == calendar::CredentialState::Unavailable
      || calendarCredentialState == calendar::CredentialState::DeniedOrLocked
      || m_calendarService.hasMissingRefreshTokens();
  if (!m_calendarCredentialAutoRetried && calendarRetryNeeded) {
    m_calendarCredentialAutoRetried = true;
    kLog.info("secret service is running; reopening calendar credentials");
    DeferredCall::callLater([this] { m_calendarService.retryCredentialMigration(); });
  }
}

bool Application::likelySupportsInSessionPolkit() const noexcept {
  return polkit_session::likelySupportsInSessionPolkitAgent(m_logindService != nullptr);
}

void Application::syncPolkitAgent() {
  m_polkitIdleCloseTimer.stop();
  if (m_systemBus == nullptr) {
    m_polkitPollSource.reset();
    m_polkitAgent.reset();
    return;
  }

  if (!m_configService.config().shell.polkitAgent) {
    if (m_polkitAgent != nullptr) {
      kLog.info("polkit agent disabled by config");
    }
    m_polkitPollSource.reset();
    m_polkitAgent.reset();
    return;
  }

  if (m_polkitAgent != nullptr) {
    return;
  }

  try {
    if (!m_systemBus->nameHasOwner(kPolkitAuthorityBusName)) {
      kLog.warn("polkit agent disabled: {} is not running", kPolkitAuthorityBusName);
      m_polkitPollSource.reset();
      m_polkitAgent.reset();
      return;
    }
  } catch (const std::exception& e) {
    kLog.warn("polkit agent disabled: failed to query {} owner: {}", kPolkitAuthorityBusName, e.what());
    m_polkitPollSource.reset();
    m_polkitAgent.reset();
    return;
  }

  m_polkitAgent = std::make_unique<PolkitAgent>(*m_systemBus);
  m_polkitAgent->setReadyCallback([this](bool ok, const std::string& error) {
    if (!ok) {
      kLog.warn("polkit agent disabled: {}", error);
      DeferredCall::callLater([this, error] {
        if (polkit_session::isNoSessionForPidError(error)) {
          notify::error(
              "Noctalia", i18n::tr("notifications.internal.polkit-agent"),
              i18n::tr("notifications.internal.polkit-no-session")
          );
        }
        m_polkitPollSource.reset();
        m_polkitAgent.reset();
      });
      return;
    }
    kLog.info("polkit authentication agent active");
  });
  m_polkitAgent->setStateCallback([this] {
    if (m_polkitAgent == nullptr) {
      return;
    }
    if (!m_polkitAgent->hasPendingRequest()) {
      // Defer close so a follow-up BeginAuthentication in the same burst
      // (pkexec → systemd-enable, etc.) can reuse the panel instead of racing
      // teardown.
      if (m_panelManager.isOpenPanel("polkit")) {
        m_polkitIdleCloseTimer.start(std::chrono::milliseconds(150), [this] {
          if (m_polkitAgent != nullptr && !m_polkitAgent->hasPendingRequest() && m_panelManager.isOpenPanel("polkit")) {
            m_panelManager.close();
          }
        });
      }
      return;
    }
    m_polkitIdleCloseTimer.stop();
    // BeginAuthentication alone has no prompt yet; show-info and request both do.
    const bool hasContent = m_polkitAgent->isResponseRequired() || !m_polkitAgent->supplementaryMessage().empty();
    if (!hasContent && !m_panelManager.isOpenPanel("polkit")) {
      return;
    }
    if (!m_panelManager.isOpenPanel("polkit")) {
      wl_output* output = m_compositorPlatform.preferredInteractiveOutput(std::chrono::milliseconds(1200));
      m_panelManager.openPanel("polkit", PanelOpenRequest{.output = output});
    } else {
      m_panelManager.refresh();
    }
  });
  m_polkitPollSource = std::make_unique<PolkitPollSource>(*m_polkitAgent);
  m_polkitAgent->start();
}

void Application::syncScreenTimeService() {
  m_screenTimeService.setEnabled(m_configService.config().shell.screenTimeEnabled);
}

void Application::syncClipboardService() {
  const bool enabled = m_configService.config().shell.clipboardEnabled;
  const auto shouldRefreshControlCenter = [this] { return m_panelManager.isOpenPanel("control-center"); };

  // The live clipboard transport (read current selection + set selection)
  // stays active regardless of config so basic copy/paste keeps working in
  // every text field. The toggle only controls history retention/persistence
  // and the history UI.
  m_wayland.extension<ClipboardGlobals>().setClipboardService(&m_clipboardService);
  Input::setTextClipboard(&m_clipboardService);
  m_clipboardService.setHistoryRetentionEnabled(enabled);
  // Taking the selection over when its owner exits belongs to that same live
  // transport, so it follows its own setting rather than history retention.
  m_clipboardService.setKeepFromClosedApps(m_configService.config().shell.clipboardKeepFromClosedApps);
  m_clipboardService.setMaxHistoryEntries(
      static_cast<std::size_t>(m_configService.config().shell.clipboardHistoryMaxEntries)
  );

  if (!enabled) {
    if (m_panelManager.isOpenPanel("clipboard")) {
      m_panelManager.close();
    }
    kLog.info("clipboard history disabled by config (live copy/paste still active)");
  }

  m_bar.refresh();
  if (shouldRefreshControlCenter()) {
    m_panelManager.refresh();
  }
}

void Application::syncStorageKeyProvider() {
  const StorageConfig& storage = m_configService.config().storage;
  const bool encryptedDataExists = m_clipboardService.hasEncryptedPersistence()
      || m_calendarService.hasEncryptedCache()
      || m_notificationManager.hasEncryptedHistory();
  m_storageKeyProvider.configure(storage.keySource, storage.keyFile, encryptedDataExists);
}

void Application::initServices() {
  if (!security::initializeSecurityPrimitives()) {
    kLog.error("libsodium initialization failed; encrypted persistence is unavailable");
  }
  m_storageKeyProvider.setChangeCallback([this] {
    m_clipboardService.syncPersistence();
    m_calendarService.syncCachePersistence();
    m_notificationManager.syncHistoryPersistence(m_storageKeyProvider);
    m_settingsWindow.onExternalOptionsChanged();
    retrySecretServiceConsumers();
  });
  syncStorageKeyProvider();
  m_configService.addReloadCallback(
      [this] {
        if (m_configService.lastChange().storage) {
          syncStorageKeyProvider();
        }
      },
      "storage-key"
  );
  m_secretStore.retryAvailabilityCheck();
  initStyleThemeAndWayland();
  // initStyleThemeAndWayland() initialized i18n, so the early session bus failure
  // can now be reported with a translated message.
  if (m_earlySessionBusError.has_value()) {
    m_notificationManager.addInternal(
        "Noctalia", i18n::tr("notifications.internal.session-bus-unavailable"), *m_earlySessionBusError, Urgency::Low
    );
    m_earlySessionBusError.reset();
  }
  initWaylandCallbacks();
  initAuxServicesAndHooks();
  initSystemBusServices();
  initBrightnessAndPipewire();
  initSessionBusServices();
}

void Application::initStyleThemeAndWayland() {
  std::signal(SIGTERM, signal_handler);
  std::signal(SIGINT, signal_handler);

  auto applyMotionConfig = [this] {
    auto& motion = MotionService::instance();
    motion.setSpeed(m_configService.config().shell.animation.speed);
    motion.setEnabled(m_configService.config().shell.animation.enabled);
  };
  auto applyStyleConfig = [this] {
    Style::setCornerRadiusScale(m_configService.config().shell.cornerRadiusScale);
    Style::setButtonBordersEnabled(m_configService.config().shell.buttonBorders);
    Style::setInputBordersEnabled(m_configService.config().shell.inputBorders);
    Style::setPopupBordersEnabled(m_configService.config().shell.popupBorders);
    Style::setPopupShadowsEnabled(m_configService.config().shell.popupShadows);
    Style::setCardBordersEnabled(m_configService.config().shell.cardBorders);
    Style::setCloseButtonsEnabled(m_configService.config().shell.showCloseButtons);
  };
  auto applyPasswordMaskStyle = [this] {
    const auto style = m_configService.config().shell.passwordMaskStyle == PasswordMaskStyle::RandomIcons
        ? Input::PasswordMaskStyle::RandomIcons
        : Input::PasswordMaskStyle::CircleFilled;
    Input::setPasswordMaskStyle(style);
  };
  auto applyInputConfig = [this] {
    Input::setReadlineShortcutsEnabled(m_configService.config().shell.readlineShortcuts);
  };
  applyMotionConfig();
  applyStyleConfig();
  applyPasswordMaskStyle();
  applyInputConfig();
  m_cornerRadiusConn = Style::cornerRadiusChanged().connect([this] {
    // Radius changes need a repaint everywhere; panels, bar, and desktop widgets also
    // recompute derived geometry or custom-node radii during layout.
    m_bar.refresh();
    m_desktopWidgetsController.requestLayout();
    m_notificationToast.requestLayout();
    m_osdOverlay.requestLayout();
    m_panelManager.requestLayout();
    m_panelManager.refresh();
  });
  m_httpClient.setOfflineMode(m_configService.config().shell.offlineMode);
  m_scriptApi.setConfigSnapshot(m_configService.configTable());
  m_configService.addReloadCallback(applyMotionConfig);
  m_configService.addReloadCallback(applyStyleConfig);
  m_configService.addReloadCallback(applyPasswordMaskStyle);
  m_configService.addReloadCallback(applyInputConfig);
  m_configService.addReloadCallback([this] {
    m_httpClient.setOfflineMode(m_configService.config().shell.offlineMode);
    m_scriptApi.setConfigSnapshot(m_configService.configTable());
  });
  m_configService.addReloadCallback([this] { syncClipboardService(); });
  m_configService.addReloadCallback([this] { syncScreenTimeService(); });
  m_communityPaletteService.setReadyCallback([this] {
    // A refreshed catalog may carry a new md5 for the selected palette; re-resolve
    // so a stale cached palette gets re-downloaded and faded in.
    m_themeService.onConfigReload();
    m_settingsWindow.onExternalOptionsChanged();
  });
  m_communityPaletteService.sync();
  m_configService.addReloadCallback(
      [this] {
        if (m_configService.lastChange().theme) {
          m_communityPaletteService.sync();
        }
      },
      "community-palette-sync"
  );
  m_communityTemplateService.setReadyCallback([this] {
    if (m_configService.config().theme.templates.enableCommunityTemplates) {
      m_themeService.onConfigReload();
      m_settingsWindow.onExternalOptionsChanged();
    }
  });
  m_communityTemplateService.sync(m_configService.config().theme.templates);
  m_configService.addReloadCallback(
      [this] {
        if (m_configService.lastChange().theme) {
          m_communityTemplateService.sync(m_configService.config().theme.templates);
        }
      },
      "community-template-sync"
  );

  // i18n has no dependencies on other services and must be ready before any
  // UI construction reads a translated string.
  i18n::Service::instance().init(m_configService.config().shell.lang);
  setDesktopEntryLanguage(i18n::Service::instance().requestedLanguage());
  m_configService.addReloadCallback([this] {
    i18n::Service::instance().setLanguage(m_configService.config().shell.lang);
    setDesktopEntryLanguage(i18n::Service::instance().requestedLanguage());
  });

  // Apply theme before any UI constructs palette-dependent scene nodes.
  auto syncScriptApiWallpaperDirectory = [this] {
    // Wallpapers are a shell surface, so they follow Noctalia's own mode.
    const ThemeMode mode = m_themeService.isLightMode() ? ThemeMode::Light : ThemeMode::Dark;
    m_scriptApi.setWallpaperDirectory(
        wallpaper::resolveGlobalWallpaperDirectory(m_configService.config().wallpaper, mode)
    );
  };

  auto syncScriptApiShellTimeFormats = [this] {
    m_scriptApi.setTimeFormat(m_configService.config().shell.timeFormat);
    m_scriptApi.setDateFormat(m_configService.config().shell.dateFormat);
  };

  // Publish the connected outputs to plugin scripts (noctalia.outputs()), refreshed on every
  // output change so the worker-thread binding reads a race-free copy.
  m_syncScriptApiOutputs = [this] {
    std::vector<scripting::ScriptOutputInfo> infos;
    std::unordered_map<std::string, std::string> wallpaperPaths;
    wl_output* const focused = m_compositorPlatform.preferredInteractiveOutput();
    for (const auto& out : m_wayland.outputs()) {
      if (!out.done || out.connectorName.empty()) {
        continue;
      }
      infos.push_back({
          .name = out.connectorName,
          .description = out.description,
          .width = out.effectiveLogicalWidth(),
          .height = out.effectiveLogicalHeight(),
          .x = out.logicalX,
          .y = out.logicalY,
          .scale = out.scale,
          .pixelWidth = out.effectivePixelWidth(),
          .pixelHeight = out.effectivePixelHeight(),
          .scaleFactor = out.configuredScale(),
          .focused = out.output == focused,
      });
      wallpaperPaths.insert_or_assign(out.connectorName, m_configService.getWallpaperPath(out.connectorName));
    }
    const auto* focusedInfo = m_compositorPlatform.findOutputByWl(focused);
    m_scriptApi.setFocusedOutputName(focusedInfo != nullptr ? focusedInfo->connectorName : std::string{});
    m_scriptApi.setOutputs(std::move(infos));
    m_scriptApi.setWallpaperPaths(std::move(wallpaperPaths));
  };
  m_syncScriptApiOutputs();

  // Let a plugin (e.g. mpvpaper) take over an output's wallpaper surface.
  m_scriptApi.setWallpaperEnabledHook([this](const std::string& connector, bool enabled) {
    m_wallpaper.setOutputExternallyManaged(connector, !enabled);
  });

  // Let a plugin apply a wallpaper image (e.g. wallhaven)
  m_scriptApi.setWallpaperHook([this](const std::string& connector, const std::string& path) {
    const std::optional<std::string> target = connector.empty() ? std::nullopt : std::optional<std::string>{connector};
    if (!m_wallpaper.applyWallpaperImage(target, path)) {
      kLog.warn("plugin setWallpaper failed for \"{}\"", path);
    }
  });

  m_scriptApi.setWallpaperMaskHook([this](
                                       std::uint64_t ownerId, const std::string& outputName, const std::string& path,
                                       const std::string& wallpaperPath
                                   ) {
    if (path.empty()) {
      m_desktopWidgetsController.setWallpaperMask(ownerId, outputName, std::nullopt);
      return;
    }
    m_desktopWidgetsController.setWallpaperMask(
        ownerId, outputName, OutputWallpaperMask{.ownerId = ownerId, .path = path, .wallpaperPath = wallpaperPath}
    );
  });
  m_scriptApi.setClearWallpaperMasksHook([this](std::uint64_t ownerId) {
    m_desktopWidgetsController.clearWallpaperMasks(ownerId);
  });

  // Let a plugin toggle one of its own panels.
  m_scriptApi.setTogglePanelHook([this](const std::string& panelId) { m_panelManager.togglePanel(panelId); });

  m_scriptApi.setIdleWatchHook([this](
                                   std::uint64_t hostId, int watchId, std::uint32_t timeoutMs, bool ignoreInhibitors,
                                   scripting::ScriptApiContext::IdleWatchDelivery delivery
                               ) {
    m_pluginIdleWatches.watch(hostId, watchId, timeoutMs, ignoreInhibitors, std::move(delivery));
  });
  m_scriptApi.setIdleUnwatchHook([this](std::uint64_t hostId, int watchId) {
    m_pluginIdleWatches.unwatch(hostId, watchId);
  });
  m_scriptApi.setReleaseIdleWatchesHook([this](std::uint64_t hostId) { m_pluginIdleWatches.release(hostId); });
  m_scriptApi.setCompositorSubscribeHook([this](
                                             std::uint64_t hostId, int subscriptionId, std::vector<std::string> events,
                                             scripting::ScriptApiContext::CompositorEventDelivery delivery
                                         ) {
    m_compositorPlatform.eventSubscriptions().subscribe(hostId, subscriptionId, std::move(events), std::move(delivery));
  });
  m_scriptApi.setCompositorUnsubscribeHook([this](std::uint64_t hostId, int subscriptionId) {
    m_compositorPlatform.eventSubscriptions().unsubscribe(hostId, subscriptionId);
  });
  m_scriptApi.setReleaseCompositorSubscriptionsHook([this](std::uint64_t hostId) {
    m_compositorPlatform.eventSubscriptions().release(hostId);
  });
  m_scriptApi.setLayerCommandHook([this](
                                      scripting::PluginLayerCommand command, const std::string& entryId,
                                      const scripting::PluginLayerConfigPatch& patch
                                  ) { m_pluginLayerHost.command(command, entryId, patch); });

  m_scriptApi.setOpenPluginSettingsHook([this](const std::string& pluginId) {
    if (!m_panelManager.openPluginSettings(pluginId)) {
      kLog.warn("plugin openSettings ignored: \"{}\" has no settings", pluginId);
    }
  });

  // Runs once per applied generation: the gsettings color-scheme write has to land after the
  // gtk-theme templates, and colors_changed only concerns a palette that actually changed.
  m_templateApplyService.setAfterApplyCallback([this](std::string_view appliedMode, bool paletteChanged) {
    if (m_configService.config().theme.syncColorScheme) {
      syncGSettingsColorScheme(appliedMode);
    }
    if (paletteChanged) {
      m_hookManager.fire(HookKind::ColorsChanged);
    }
  });
  m_templateApplyService.setWarningCallback([this](std::string_view warning) {
    m_settingsWindow.showTransientStatus(std::string(warning), true);
  });

  m_themeService.setResolvedCallback([this, lastResolvedThemeMode = std::optional<std::string>{},
                                      lastGeneratedPalette = std::optional<noctalia::theme::GeneratedPalette>{},
                                      syncScriptApiWallpaperDirectory](
                                         const noctalia::theme::GeneratedPalette& generated, std::string_view mode
                                     ) mutable {
    const std::string resolvedMode(mode);
    const std::string configuredMode(enumToKey(kThemeModes, m_themeService.configuredMode()));
    m_scriptApi.setDarkMode(!m_themeService.isLightMode());
    syncScriptApiWallpaperDirectory();
    const std::optional<std::string> previousMode = lastResolvedThemeMode;
    lastResolvedThemeMode = resolvedMode;
    const bool colorsChanged = !lastGeneratedPalette.has_value() || *lastGeneratedPalette != generated;
    lastGeneratedPalette = generated;
    m_settingsWindow.setResolvedPalette(generated, mode);
    m_templateApplyService.apply(generated, mode, /*force=*/false, /*paletteChanged=*/colorsChanged);
    if (previousMode.has_value() && *previousMode != resolvedMode) {
      m_hookManager.fire(
          HookKind::ThemeModeChanged,
          {{"NOCTALIA_THEME_MODE", resolvedMode},
           {"NOCTALIA_THEME_MODE_PREVIOUS", *previousMode},
           {"NOCTALIA_THEME_MODE_CONFIGURED", configuredMode}}
      );
    }
  });
  m_themeService.apply();
  {
    // Enabling the key alone leaves the template inputs unchanged, so no application would
    // carry the write; sync the current mode directly.
    static bool lastSyncColorScheme = m_configService.config().theme.syncColorScheme;
    m_configService.addReloadCallback(
        [this] {
          const bool current = m_configService.config().theme.syncColorScheme;
          if (current == lastSyncColorScheme) {
            return;
          }
          lastSyncColorScheme = current;
          if (current) {
            syncGSettingsColorScheme(m_themeService.resolvedMode());
          }
        },
        "theme-color-scheme-sync"
    );
  }
  syncScriptApiWallpaperDirectory();
  syncScriptApiShellTimeFormats();
  m_configService.addReloadCallback([this] { m_themeService.onConfigReload(); }, "theme");
  m_configService.addReloadCallback(syncScriptApiWallpaperDirectory, "wallpaper");
  m_configService.addReloadCallback(syncScriptApiShellTimeFormats, "shell-time-formats");
  {
    static ShellAppIconColorizationSettings lastAppIconColorization =
        shellAppIconColorizationSettings(m_configService.config().shell);
    m_configService.addReloadCallback(
        [this] {
          const auto current = shellAppIconColorizationSettings(m_configService.config().shell);
          if (current == lastAppIconColorization) {
            return;
          }
          lastAppIconColorization = current;
          notifyShellAppIconColorizationChanged();
        },
        "app-icon-colorization"
    );
  }

  // Bound during the initial registry roundtrip: layer surfaces, their blur capability, and the clipboard and paste
  // services attach after connect, and head metadata must reach the outputs before the first surfaces read their
  // configured scale.
  m_wayland.extension<LayerShell>();
  m_wayland.extension<BackgroundEffectGlobals>();
  m_wayland.extension<ClipboardGlobals>();
  m_wayland.extension<OutputManagementGlobals>();
  m_wayland.extension<OutputPowerGlobals>();
  if (!m_wayland.connect()) {
    throw std::runtime_error("failed to connect to Wayland display");
  }
  {
    const auto& compositorGlobals = m_wayland.extension<CompositorGlobals>();
    const auto& shellGlobals = m_wayland.extension<ShellGlobals>();
    kLog.info(
        "shell globals layer-shell={} ext-workspace={} kde-vd={} dwl-ipc={} session-lock={} gamma-control={} "
        "output-management={} output-power={}",
        m_wayland.extension<LayerShell>().manager() != nullptr ? "yes" : "no",
        compositorGlobals.hasExtWorkspaceManager() ? "yes" : "no",
        compositorGlobals.hasKdeVirtualDesktopManager() ? "yes" : "no",
        compositorGlobals.hasDwlIpcManager() ? "yes" : "no",
        shellGlobals.sessionLockManager() != nullptr ? "yes" : "no",
        shellGlobals.gammaControlManager() != nullptr ? "yes" : "no",
        m_wayland.extension<OutputManagementGlobals>().available() ? "yes" : "no",
        m_wayland.extension<OutputPowerGlobals>().available() ? "yes" : "no"
    );
  }
  m_compositorPlatform.initialize();
  m_screenTimeService.initialize(&m_compositorPlatform);
  syncScreenTimeService();
  m_screenTimeService.setChangeCallback([this] {
    if (m_panelManager.isOpenPanel("control-center") && m_panelManager.isActivePanelContext("screen-time")) {
      m_panelManager.refresh();
    }
  });
  if (m_configService.config().shell.disableMipmaps) {
    TextureManager::setGlobalMipmapsEnabled(false);
  }
  m_glShared.initialize(m_wayland.display(), m_configService.config().shell.sharedGlContext);
  auto* sharedGlPtr = m_glShared.hasSharedContext() ? &m_glShared : nullptr;
  m_sharedTextureCache.initialize(sharedGlPtr);
  m_asyncTextureCache.initialize(sharedGlPtr);
  m_wayland.setTextInputService(&m_textInputService);
  m_wayland.extension<ClipboardGlobals>().setVirtualKeyboardService(&m_virtualKeyboardService);

  auto bindKeybind = [this](KeybindAction action) {
    return [this, action](std::uint32_t sym, std::uint32_t modifiers) {
      return m_configService.matchesKeybind(action, sym, modifiers);
    };
  };
  KeybindMatcher::setMatcher(KeybindAction::Validate, bindKeybind(KeybindAction::Validate));
  KeybindMatcher::setMatcher(KeybindAction::Cancel, bindKeybind(KeybindAction::Cancel));
  KeybindMatcher::setMatcher(KeybindAction::Left, bindKeybind(KeybindAction::Left));
  KeybindMatcher::setMatcher(KeybindAction::Right, bindKeybind(KeybindAction::Right));
  KeybindMatcher::setMatcher(KeybindAction::Up, bindKeybind(KeybindAction::Up));
  KeybindMatcher::setMatcher(KeybindAction::Down, bindKeybind(KeybindAction::Down));
  KeybindMatcher::setMatcher(KeybindAction::TabNext, bindKeybind(KeybindAction::TabNext));
  KeybindMatcher::setMatcher(KeybindAction::TabPrevious, bindKeybind(KeybindAction::TabPrevious));
  KeybindMatcher::setMatcher(KeybindAction::CategoryNext, bindKeybind(KeybindAction::CategoryNext));
  KeybindMatcher::setMatcher(KeybindAction::CategoryPrevious, bindKeybind(KeybindAction::CategoryPrevious));
  KeybindMatcher::setMatcher(KeybindAction::Copy, bindKeybind(KeybindAction::Copy));
  KeybindMatcher::setMatcher(KeybindAction::Save, bindKeybind(KeybindAction::Save));
  KeybindMatcher::setMatcher(KeybindAction::SelectAll, bindKeybind(KeybindAction::SelectAll));
  KeybindMatcher::setMatcher(KeybindAction::Delete, bindKeybind(KeybindAction::Delete));

  Input::setValidateKeyMatcher([this](std::uint32_t sym, std::uint32_t modifiers) {
    return m_configService.matchesKeybind(KeybindAction::Validate, sym, modifiers);
  });
}

void Application::reconcileOutputSurfaces() {
  // Canonical bottom-to-top (re)creation order for per-output layer surfaces.
  // This is the ONLY place this order is defined: it runs once after initUi()
  // wiring for first creation and again on every output change, so same-layer
  // stacking (e.g. screen corners above the dock) is identical in both cases.
  // Each owner's onOutputChange() reconciles idempotently against the current
  // output set, so re-running it is safe. initialize() only wires dependencies.
  m_backdrop.onOutputChange();
  m_wallpaper.onOutputChange();
  m_bar.onOutputChange();
  m_dock.onOutputChange();
  m_desktopWidgetsController.onOutputChange();
  m_lockScreen.onOutputChange();
  m_lockscreenWidgetsController.onOutputChange();
  m_screenCorners.onOutputChange();
  m_hotCorners.onOutputChange();
  m_idleGraceOverlay.onOutputChange();
  m_idleInhibitor.onOutputChange();
  m_overviewLauncherCapture.onOutputChange();
  m_screenshotService.onOutputChange();
  m_notificationToast.onOutputChange();
  m_osdOverlay.onOutputChange();
  m_windowSwitcher.onOutputChange();
  m_pluginLayerHost.onOutputChange();
}

void Application::initWaylandCallbacks() {
  auto shouldRefreshControlCenter = [this] { return m_panelManager.isOpenPanel("control-center"); };

  m_wayland.setOutputChangeCallback([this] {
    if (m_syncScriptApiOutputs) {
      m_syncScriptApiOutputs();
    }
    if (m_brightnessService != nullptr) {
      m_brightnessService->onOutputsChanged();
    }
    m_gammaService.onOutputsChanged();
    m_pluginServiceHost.onOutputChange();
    reconcileOutputSurfaces();
  });
  m_clipboardService.setChangeCallback([this] {
    m_scriptApi.setClipboardText(m_clipboardService.clipboardText());
    if (m_panelManager.isOpenPanel("clipboard")) {
      m_panelManager.refresh();
    }
  });
  m_scriptApi.setClipboardText(m_clipboardService.clipboardText());
  m_compositorPlatform.setWorkspaceAlertService(&m_workspaceAlertService);
  m_compositorPlatform.setWorkspaceChangeCallback([this] {
    // Clear alerts for the workspace the user just switched to. Limit to the
    // focused output so activity on one monitor doesn't dismiss alerts on
    // another; fall back to all outputs when no focused output is known.
    wl_output* const output = m_compositorPlatform.preferredInteractiveOutput();
    if (output != nullptr) {
      m_compositorPlatform.clearActiveWorkspaceAlerts(output);
    } else {
      m_compositorPlatform.clearActiveWorkspaceAlerts();
    }
    // Workspace switches follow focus moves across outputs; reuse the lookup for scripts.
    const auto* focusedInfo = m_compositorPlatform.findOutputByWl(output);
    m_scriptApi.setFocusedOutputName(focusedInfo != nullptr ? focusedInfo->connectorName : std::string{});
    m_bar.onWorkspaceChanged();
    m_dock.onWorkspaceChanged();
    m_bar.refresh();
    m_windowSwitcher.onToplevelChange();
  });
  m_compositorPlatform.setKeyboardLayoutChangeCallback([this] {
    m_bar.refresh();
    if (m_configService.config().osd.kinds.keyboardLayout) {
      m_keyboardLayoutOsd.onLayoutChanged(m_compositorPlatform, m_configService.config());
    }
    if (m_lockScreen.isActive()) {
      m_lockScreen.onKeyboardLayoutChanged();
    }
  });
  m_compositorPlatform.setToplevelChangeCallback([this] {
    m_screenTimeService.onFocusChange();
    m_bar.scheduleSmartAutoHideReevaluation();
    m_dock.scheduleSmartAutoHideReevaluation();
    m_bar.refresh();
    m_dock.refresh();
    m_windowSwitcher.onToplevelChange();
  });
  if constexpr (kLockKeysEnabled) {
    if (lockKeysConsumersEnabled(m_configService.config())) {
      m_lockKeysService.refreshNow();
    }
    m_lockKeysService.setChangeCallback(
        [this](const WaylandSeat::LockKeysState& previous, const WaylandSeat::LockKeysState& current) {
          const Config& config = m_configService.config();
          if (config.osd.kinds.lockKeys) {
            m_lockKeysOsd.onLockKeysChanged(previous, current);
          }
          if (configHasLockKeysWidget(config)) {
            m_bar.refresh();
          }
        }
    );
  }
  m_idleInhibitor.initialize(m_wayland);
  m_idleInhibitor.setChangeCallback([this, shouldRefreshControlCenter] {
    if (m_configService.config().osd.kinds.caffeine) {
      m_osdOverlay.show(caffeineOsdContent(m_idleInhibitor.enabled()));
    }
    m_bar.refresh();
    if (shouldRefreshControlCenter()) {
      m_panelManager.refresh();
    }
  });
}

void Application::initAuxServicesAndHooks() {
  auto shouldRefreshControlCenter = [this] { return m_panelManager.isOpenPanel("control-center"); };

  m_hookManager.setCommandRunner([this](const std::string& command, const std::vector<process::EnvOverride>& env) {
    return runShellCommand(command, env);
  });
  // Blocking hooks (logout/reboot/shutdown) never carry env vars.
  m_hookManager.setBlockingCommandRunner([this](const std::string& command, const std::vector<process::EnvOverride>&) {
    return runShellCommandBlocking(command);
  });
  m_hookManager.reload(m_configService.config().hooks);
  m_configService.addReloadCallback(
      [this] {
        if (m_configService.lastChange().hooks) {
          m_hookManager.reload(m_configService.config().hooks);
        }
      },
      "hooks"
  );
  m_gammaService.setLocationResolving(m_locationService.resolving());
  m_gammaService.reload(m_configService.config().nightlight, m_configService.config().location);
  m_gammaService.setChangeCallback([this, shouldRefreshControlCenter] {
    m_bar.refresh();
    if (shouldRefreshControlCenter()) {
      m_panelManager.refresh();
    }
  });
  m_gammaService.setStateFeedbackCallback([this] {
    if (m_configService.config().osd.kinds.nightlight) {
      m_osdOverlay.show(nightLightOsdContent(m_gammaService));
    }
  });
  const auto syncScriptApiNightLight = [this] {
    m_scriptApi.setNightLightState({
        .enabled = m_gammaService.enabled(),
        .force = m_gammaService.forceEnabled(),
        .active = m_gammaService.active(),
        .transitioning = m_gammaService.transitioning(),
        .phase = m_gammaService.nightPhase() ? "night" : "day",
        .currentTemperature = m_gammaService.currentKelvin(),
        .targetTemperature = m_gammaService.targetKelvin(),
        .dayTemperature = m_gammaService.dayTemperature(),
        .nightTemperature = m_gammaService.nightTemperature(),
        .temperatureOverride = m_gammaService.temperatureOverride().value_or(-1),
    });
  };
  m_gammaService.setStateSnapshotCallback(syncScriptApiNightLight);
  syncScriptApiNightLight();
  m_scriptApi.setNightLightCommandHook([this](scripting::ScriptNightLightCommand command, bool value) {
    switch (command) {
    case scripting::ScriptNightLightCommand::SetEnabled:
      m_gammaService.setEnabled(value);
      break;
    case scripting::ScriptNightLightCommand::Toggle:
      m_gammaService.toggleEnabled();
      break;
    case scripting::ScriptNightLightCommand::SetForce:
      m_gammaService.setForceEnabled(value);
      break;
    case scripting::ScriptNightLightCommand::ToggleForce:
      m_gammaService.toggleForceEnabled();
      break;
    }
  });
  m_scriptApi.setNightLightTemperatureHook([this](std::uint64_t hostId, std::optional<int> kelvin) {
    m_gammaService.setTemperatureOverride(kelvin, hostId);
  });
  m_scriptApi.setReleaseNightLightTemperatureHook([this](std::uint64_t hostId) {
    m_gammaService.releaseTemperatureOverride(hostId);
  });
  m_configService.addReloadCallback([this] {
    m_gammaService.reload(m_configService.config().nightlight, m_configService.config().location);
  });

  // Register all wallpaper consumers in the single-callback slot.
  m_configService.setWallpaperChangeCallback([this] {
    const auto wallpaperChanges = m_wallpaper.onStateChange();
    holdTemplatesForWallpaperChange();
    if (m_syncScriptApiOutputs) {
      m_syncScriptApiOutputs();
    }
    m_backdrop.onStateChange();
    m_lockScreen.onWallpaperChanged();
    m_themeService.onWallpaperChange();
    m_settingsWindow.onWallpaperChanged();
    if (m_panelManager.isOpenPanel("wallpaper")) {
      m_wallpaperPanel->onWallpaperChanged();
      m_panelManager.refresh();
    }
    if (m_panelManager.isOpenPanel("control-center")) {
      m_panelManager.refresh();
    }
    scheduleGreeterAutoSync();
    const auto fireWallpaperChangedHook = [this](const std::string& path, const std::string& connector) {
      m_hookManager.fire(
          HookKind::WallpaperChanged, {{"NOCTALIA_WALLPAPER_PATH", path}, {"NOCTALIA_WALLPAPER_CONNECTOR", connector}}
      );
    };
    if (wallpaperChanges.empty()) {
      fireWallpaperChangedHook(m_configService.getPaletteWallpaperPath(), {});
    } else {
      for (const auto& change : wallpaperChanges) {
        fireWallpaperChangedHook(change.path, change.connector);
      }
    }
    if (compositors::isKde()) {
      const auto applyKdeWallpaper = [](const std::string& path, const std::string& connector) {
        if (path.empty()) {
          return;
        }
        std::vector<std::string> cmd{"plasma-apply-wallpaperimage"};
        if (!connector.empty()) {
          cmd.insert(cmd.end(), {"--screen", connector});
        }
        cmd.push_back(path);
        (void)process::runAsync(cmd);
      };
      if (wallpaperChanges.empty()) {
        applyKdeWallpaper(m_configService.getPaletteWallpaperPath(), {});
      } else {
        for (const auto& change : wallpaperChanges) {
          applyKdeWallpaper(change.path, change.connector);
        }
      }
    }
  });

  m_themeService.setChangeCallback([this] {
    requestAllSurfacesRedraw();
    m_bar.refresh();
    m_lockScreen.onThemeChanged();
    m_trayMenu.onThemeChanged();
    if (!m_themeService.transitioning() || m_compositorPlatform.isOverviewOpen()) {
      m_backdrop.onThemeChanged();
    }
    m_settingsWindow.onThemeChanged();
    scheduleGreeterAutoSync();
    // Icons that follow the color scheme re-render once the palette settles, not on every fade frame.
    if (!m_themeService.transitioning() && updateIconColorScheme()) {
      refreshIconConsumers();
    }
  });
  updateIconColorScheme();

  if (const auto distro = DistroDetector::detect(); distro.has_value()) {
    const auto& label = !distro->prettyName.empty() ? distro->prettyName
        : !distro->name.empty()                     ? distro->name
                                                    : distro->id;
    kLog.info("distro: {}", label);
  } else {
    kLog.info("distro: unknown");
  }

  try {
    m_systemMonitor = std::make_unique<SystemMonitorService>(m_configService.config().system.monitor);
    m_scriptApi.setSystemMonitor(m_systemMonitor.get());
    if (m_systemMonitor->isRunning()) {
      kLog.info("system monitor service active");
    } else {
      kLog.info("system monitor service disabled by config");
    }
    m_configService.addReloadCallback([this, shouldRefreshControlCenter] {
      if (m_systemMonitor == nullptr) {
        return;
      }

      const bool wasRunning = m_systemMonitor->isRunning();
      try {
        m_systemMonitor->applyConfig(m_configService.config().system.monitor);
      } catch (const std::exception& e) {
        kLog.warn("system monitor service failed to start: {}", e.what());
        return;
      }

      if (wasRunning != m_systemMonitor->isRunning()) {
        kLog.info("system monitor service {}", m_systemMonitor->isRunning() ? "active" : "disabled by config");
      }
      m_bar.refresh();
      m_desktopWidgetsController.requestLayout();
      if (shouldRefreshControlCenter()) {
        m_panelManager.refresh();
      }
    });
  } catch (const std::exception& e) {
    kLog.warn("system monitor service disabled: {}", e.what());
    m_scriptApi.setSystemMonitor(nullptr);
    m_systemMonitor.reset();
  }
}

void Application::releaseSleepDelayInhibitIfPending() {
  if (!m_releaseSleepDelayWhenLocked) {
    return;
  }
  m_releaseSleepDelayWhenLocked = false;
  if (m_logindService != nullptr) {
    m_logindService->releaseSleepDelayInhibit();
  }
}

void Application::adoptGlibSystemBus() {
  m_glibSystemBus.reset();
  while (g_main_context_iteration(nullptr, FALSE) != FALSE) {
  }
  GDBusConnection* connection = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, nullptr);
  if (connection == nullptr) {
    return;
  }
  g_dbus_connection_set_exit_on_close(connection, FALSE);
  m_glibSystemBus.reset(connection, [](GDBusConnection* bus) { g_object_unref(bus); });
  if (g_dbus_connection_is_closed(connection) != FALSE) {
    kLog.warn("GLib still holds a closed system bus connection");
  }
}

void Application::scheduleSystemBusReconnect() {
  kLog.info("reconnecting to system bus in {}s", m_systemBusReconnectDelay.count());
  m_systemBusReconnectTimer.start(m_systemBusReconnectDelay, [this] { reconnectSystemBus(); });
  m_systemBusReconnectDelay = std::min(m_systemBusReconnectDelay * 2, kSystemBusReconnectMaxDelay);
}

void Application::onSystemBusDisconnected() {
  if (std::chrono::steady_clock::now() - m_systemBusConnectedAt >= kSystemBusStableAfter) {
    m_systemBusReconnectDelay = kSystemBusReconnectMinDelay;
  }
  scheduleSystemBusReconnect();
}

void Application::reconnectSystemBus() {
  try {
    m_systemBus->reconnect();
  } catch (const std::exception& e) {
    kLog.warn("system bus reconnect failed: {}", e.what());
    scheduleSystemBusReconnect();
    return;
  }
  m_systemBusConnectedAt = std::chrono::steady_clock::now();
  kLog.info("reconnected to system bus");

  m_pendingSystemBusReconnects.clear();
  const auto add = [this](std::string_view name, const auto& service) {
    if (service != nullptr) {
      m_pendingSystemBusReconnects.emplace_back(name, [&service] {
        if (service != nullptr) {
          service->reconnectBus();
        }
      });
    }
  };
  add("accounts service", m_accountsService);
  add("power profiles", m_powerProfilesService);
  add("upower", m_upowerService);
  add("keyboard backlight", m_keyboardBacklightService);
  add("brightness", m_brightnessService);
  add("network service", m_networkService);
  add("network secret agent", m_networkSecretAgent);
  add("iwd secret agent", m_iwdSecretAgent);
  add("bluetooth service", m_bluetoothService);
  add("bluetooth agent", m_bluetoothAgent);
  add("modem manager", m_modemManagerService);
  if (m_screenSaverService != nullptr) {
    m_pendingSystemBusReconnects.emplace_back("screensaver", [this] {
      m_screenSaverService->reconnectBus(*m_systemBus);
    });
  }
  m_pendingSystemBusReconnects.emplace_back("fingerprint", [this] { m_lockScreen.reconnectBus(); });
  if (m_logindService != nullptr) {
    m_pendingSystemBusReconnects.emplace_back("logind", [this] {
      m_logindService->reconnectBus();
      m_skipLockOnNextSleep = false;
      m_logindService->setLockBeforeSuspendEnabled(m_configService.shouldLockBeforeSuspend());
      m_logindService->setSessionLockedHint(m_lockScreen.isActive());
    });
  }
  m_pendingSystemBusReconnects.emplace_back("polkit agent", [this] {
    m_polkitPollSource.reset();
    m_polkitAgent.reset();
    adoptGlibSystemBus();
    syncPolkitAgent();
    if (m_configService.config().shell.polkitAgent && m_polkitAgent == nullptr) {
      throw std::runtime_error("polkit is not available");
    }
  });
  reconnectSystemBusServices();
}

void Application::reconnectSystemBusServices() {
  std::erase_if(m_pendingSystemBusReconnects, [](const auto& pending) {
    try {
      pending.second();
      return true;
    } catch (const std::exception& e) {
      kLog.warn("{} did not reconnect to the system bus: {}", pending.first, e.what());
      return false;
    }
  });
  if (m_pendingSystemBusReconnects.empty()) {
    m_systemBus->releaseClosedConnections();
    return;
  }
  m_systemBusReconnectTimer.start(kSystemBusReconnectMaxDelay, [this] { reconnectSystemBusServices(); });
}

void Application::initSystemBusServices() {
  auto shouldRefreshControlCenter = [this] { return m_panelManager.isOpenPanel("control-center"); };

  try {
    m_systemBus = std::make_unique<SystemBus>();
    m_systemBus->setDisconnectedCallback([this] { onSystemBusDisconnected(); });
    m_systemBusConnectedAt = std::chrono::steady_clock::now();
    adoptGlibSystemBus();
    kLog.info("connected to system bus");
  } catch (const std::exception& e) {
    kLog.warn("system dbus disabled: {}", e.what());
    m_systemBus.reset();
  }

  if (m_systemBus != nullptr) {
    if (m_systemBus->nameHasOwner("org.freedesktop.login1")) {
      try {
        m_logindService = std::make_unique<LogindService>(*m_systemBus);
        m_logindService->setPrepareForSleepCallback([this](bool sleeping) {
          // Idle grace overlay must not survive suspend; hide on both edges as a fallback when
          // fade-complete cleanup races with process freeze.
          m_idleGraceOverlay.hide();
          if (sleeping) {
            // Sleep-related locks must never offer passwordless unlock: revoke
            // before handling the transition so locks already pending or engaged
            // lose the window, and idempotently again after the lock armed below.
            m_lockScreen.resetGracePeriod();
            // Screen time must not accumulate across suspend even when lock-before-suspend is off.
            m_screenTimeService.setSuspendPaused(true);
            m_pluginServiceHost.onSleepChanged(true);
            // The readiness hook releases the delay inhibit after the revealed lock frames are acknowledged.
            if (m_skipLockOnNextSleep) {
              // Noctalia-initiated suspend: skip lock-before-sleep (plain Suspend or already locked).
              m_skipLockOnNextSleep = false;
              m_releaseSleepDelayWhenLocked = false;
              if (m_logindService != nullptr) {
                m_logindService->releaseSleepDelayInhibit();
              }
              return;
            }
            if (!m_configService.shouldLockBeforeSuspend()) {
              m_releaseSleepDelayWhenLocked = false;
              if (m_logindService != nullptr) {
                m_logindService->releaseSleepDelayInhibit();
              }
              return;
            }
            if (m_lockScreen.isReadyForSleep()) {
              m_releaseSleepDelayWhenLocked = false;
              if (m_logindService != nullptr) {
                m_logindService->releaseSleepDelayInhibit();
              }
              return;
            }
            m_releaseSleepDelayWhenLocked = true;
            if (m_lockScreen.isActive()) {
              m_lockScreen.prepareForSleep();
              return;
            }
            if (!m_lockScreen.lock()) {
              m_releaseSleepDelayWhenLocked = false;
              if (m_logindService != nullptr) {
                m_logindService->releaseSleepDelayInhibit();
              }
              return;
            }
            // Deferred lock (no outputs yet) never reaches SessionLocked; do not block sleep.
            // lock() re-armed grace above; a sleep-bound lock must never offer it.
            m_lockScreen.prepareForSleep();
            if (!m_lockScreen.isActive()) {
              m_releaseSleepDelayWhenLocked = false;
              if (m_logindService != nullptr) {
                m_logindService->releaseSleepDelayInhibit();
              }
            }
            return;
          }
          m_skipLockOnNextSleep = false;
          m_releaseSleepDelayWhenLocked = false;
          m_screenTimeService.setSuspendPaused(false);
          if (m_configService.shouldLockBeforeSuspend() && m_logindService != nullptr) {
            m_logindService->acquireSleepDelayInhibit();
          }
          kLog.info("system resumed; rechecking night light and auto theme schedules");
          // Drivers may discard glyph textures while suspended without reporting a
          // full graphics reset. Re-rasterize them before the resumed surfaces paint.
          m_renderContext.invalidateGlyphTexturesNextFrame();
          // The lock surface's Wayland frame callback can go stale across suspend
          // (the compositor stops presenting the locked surface, so the callback
          // registered before the stall never fires). That leaves kickFrameLoop()
          // blocked forever and the password field never repaints. Drop the stale
          // callback and force an immediate repaint of the lock surfaces.
          if (m_lockScreen.isActive()) {
            m_lockScreen.forceRepaintAfterResume();
            m_lockScreen.onSystemResumed();
          }
          m_weatherService.requestRefresh();
          m_pluginServiceHost.onSleepChanged(false);
          m_gammaService.reevaluateSchedule();
          // Auto theme mode schedules with steady_clock timers, which do not advance while
          // suspended. Re-resolve so a day/night boundary crossed during sleep is applied.
          m_themeService.onAutoSchemeChanged();
          // BlueZ property-change signals can be missed across the suspend window, leaving our
          // cached adapter state stale. Re-sync now and again shortly after, since BlueZ may take a
          // moment to restore the adapter on resume.
          if (m_bluetoothService != nullptr) {
            m_bluetoothService->refresh();
            m_bluetoothResumeTimer.start(std::chrono::seconds(2), [this] {
              if (m_bluetoothService != nullptr) {
                m_bluetoothService->refresh();
              }
            });
          }
          requestAllSurfacesRedraw();
          // The time poll deadline is monotonic and stalls across suspend; refresh clocks now.
          DeferredCall::callLater([this] { m_timeService.forceTick(); });
        });
        kLog.info("logind sleep monitor active");
        m_idleInhibitor.setLogindService(m_logindService.get());
      } catch (const std::exception& e) {
        kLog.warn("logind sleep monitor disabled: {}", e.what());
        m_logindService.reset();
      }
    } else {
      kLog.info("logind not available on system bus; sleep monitor disabled");
    }

    try {
      m_accountsService = std::make_unique<AccountsService>(*m_systemBus);
      m_accountsService->setChangeCallback([this] {
        m_desktopWidgetsController.requestUpdate();
        m_panelManager.refresh();
        m_settingsWindow.onExternalOptionsChanged();
      });
      kLog.info("accounts service active for uid {}", m_accountsService->sessionUid());
    } catch (const std::exception& e) {
      kLog.info("accounts service disabled: {}", e.what());
      m_accountsService.reset();
    }

    try {
      m_powerProfilesService = std::make_unique<PowerProfilesService>(*m_systemBus);
      m_powerProfilesService->setChangeCallback(
          [this, shouldRefreshControlCenter](const PowerProfilesState& state, PowerProfilesChangeOrigin origin) {
            m_bar.refresh();
            if (shouldRefreshControlCenter()) {
              m_panelManager.refresh();
            }

            const std::string& active = state.activeProfile;
            if (active.empty()) {
              return;
            }
            onPowerProfileChangedForEvents(state, origin);
          }
      );
      if (m_powerProfilesService->hasStateSnapshot() && !m_powerProfilesService->activeProfile().empty()) {
        m_prevPowerProfileActiveForEvents = m_powerProfilesService->activeProfile();
        kLog.info("power profiles active profile: {}", m_powerProfilesService->activeProfile());
      } else if (!m_powerProfilesService->hasStateSnapshot()) {
        kLog.info("power profiles service active (state loading asynchronously)");
      } else {
        kLog.info("power profiles service active");
      }
    } catch (const std::exception& e) {
      kLog.warn("power profiles disabled: {}", e.what());
      m_powerProfilesService.reset();
    }

    try {
      m_upowerService = std::make_unique<UPowerService>(*m_systemBus);
      const auto& initialPower = m_upowerService->state();
      m_batteryHookState.reset(initialPower);
      m_prevBatteryPluggedForEvents = m_upowerService->externalPowerConnected();
      m_prevBatteryPeripheralPathForEvents = m_upowerService->statePeripheralPath();
      m_batteryWarningMonitor.evaluate(m_configService.config().battery, *m_upowerService, m_notificationManager);
      m_upowerService->setChangeCallback([this, shouldRefreshControlCenter](const UPowerChange& change) {
        if (change.origin != UPowerService::ChangeOrigin::DeviceState) {
          if (shouldRefreshControlCenter()) {
            m_panelManager.refresh();
          }
          return;
        }
        onUpowerStateChangedForHooks();
        m_batteryWarningMonitor.evaluate(m_configService.config().battery, *m_upowerService, m_notificationManager);
        if (m_bluetoothService != nullptr) {
          m_bluetoothService->refreshBatteryFromUPower();
        }
        m_bar.refresh();
        if (change.deviceCatalogChanged) {
          m_settingsWindow.onExternalOptionsChanged();
        }
        if (shouldRefreshControlCenter()) {
          m_panelManager.refresh();
        }
      });
      m_configService.addReloadCallback(
          [this] {
            if (m_configService.lastChange().battery && m_upowerService != nullptr) {
              m_batteryWarningMonitor.evaluate(
                  m_configService.config().battery, *m_upowerService, m_notificationManager
              );
              m_bar.refresh();
            }
          },
          "battery"
      );
    } catch (const std::exception& e) {
      kLog.warn("upower disabled: {}", e.what());
      m_upowerService.reset();
    }

    try {
      m_keyboardBacklightService = std::make_unique<KeyboardBacklightService>(*m_systemBus);
      m_keyboardBacklightService->setChangeCallback([this] {
        m_keyboardBacklightOsd.onBrightnessChanged(*m_keyboardBacklightService);
      });
    } catch (const std::exception& e) {
      kLog.warn("keyboard backlight disabled: {}", e.what());
      m_keyboardBacklightService.reset();
    }

    // NetworkManager is preferred, and its backend follows the bus name when NetworkManager starts later
    // or restarts. When its unit is enabled but it is not running yet at startup, the backend waits for it:
    // a wpa_supplicant on the bus then is NetworkManager's own. Otherwise a usable standalone wpa_supplicant
    // or iwd takes over, and without one the NetworkManager backend still waits.
    try {
      m_networkService = std::make_unique<NetworkManagerService>(*m_systemBus);
    } catch (const std::exception& e) {
      kLog.warn("NetworkManager backend disabled: {}", e.what());
    }
    const bool nmWaiting = m_networkService != nullptr
        && !m_networkService->available()
        && m_systemBus->systemdUnitEnabled("NetworkManager.service");
    if (nmWaiting) {
      kLog.info("network service waiting for NetworkManager");
    } else if (m_networkService == nullptr || !m_networkService->available()) {
      try {
        m_networkService = std::make_unique<WpaSupplicantService>(*m_systemBus);
        kLog.info("network service active (wpa_supplicant)");
      } catch (const std::exception& e) {
        kLog.warn("wpa_supplicant unavailable ({}), trying iwd", e.what());
        try {
          m_networkService = std::make_unique<IwdService>(*m_systemBus);
          kLog.info("network service active (iwd)");
        } catch (const std::exception& e2) {
          kLog.warn("iwd unavailable ({})", e2.what());
        }
      }
    } else {
      kLog.info("network service active");
    }

    if (m_networkService != nullptr) {
      m_networkService->setChangeCallback(
          [this, shouldRefreshControlCenter](const NetworkState& state, NetworkChangeOrigin origin) {
            // NetworkManager leaving or returning is not a radio toggle.
            if (m_networkService->available()) {
              onNetworkStateChangedForEvents(state, origin);
            }
            m_externalIpService.onNetworkChanged();
            m_locationService.onNetworkChanged(state);
            m_bar.refresh();
            if (shouldRefreshControlCenter()) {
              m_panelManager.refresh();
            }
          }
      );
      if (m_networkService->hasStateSnapshot()) {
        m_prevWirelessEnabledForEvents = m_networkService->state().wirelessEnabled;
      }
      m_externalIpService.setNetworkService(m_networkService.get());
      m_externalIpService.setChangeCallback([this, shouldRefreshControlCenter] {
        m_bar.refresh();
        if (shouldRefreshControlCenter()) {
          m_panelManager.refresh();
        }
      });
      m_externalIpService.onNetworkChanged();
    }
    m_configService.addReloadCallback([this] { m_externalIpService.onConfigReload(); });

    try {
      m_networkSecretAgent = std::make_unique<NetworkSecretAgent>(*m_systemBus);
    } catch (const std::exception& e) {
      kLog.warn("network secret agent disabled: {}", e.what());
      m_networkSecretAgent.reset();
    }

    // Initialize iwd secret agent if iwd is the active network service
    if (auto* iwdService = dynamic_cast<IwdService*>(m_networkService.get())) {
      try {
        m_iwdSecretAgent = std::make_unique<IwdSecretAgent>(*m_systemBus);
        iwdService->setSecretAgent(m_iwdSecretAgent.get());
      } catch (const std::exception& e) {
        kLog.warn("iwd secret agent disabled: {}", e.what());
        m_iwdSecretAgent.reset();
      }
    }

    try {
      m_bluetoothService = std::make_unique<BluetoothService>(*m_systemBus, m_upowerService.get());
      m_bluetoothService->setConnectWhenEnabled(m_configService.config().bluetooth.connectWhenEnabled);
      m_bluetoothService->setConnectionNotifications(m_configService.config().bluetooth.connectionNotifications);
      auto refreshBluetoothUi = [this, shouldRefreshControlCenter] {
        m_bar.refresh();
        if (shouldRefreshControlCenter()) {
          m_panelManager.refresh();
        }
      };
      m_bluetoothService->setStateCallback(
          [this, refreshBluetoothUi](const BluetoothState& state, BluetoothStateChangeOrigin origin) {
            onBluetoothStateChangedForEvents(state, origin);
            refreshBluetoothUi();
          }
      );
      m_bluetoothService->setDevicesCallback([refreshBluetoothUi](const std::vector<BluetoothDeviceInfo>& /*devices*/) {
        refreshBluetoothUi();
      });
      if (m_bluetoothService->hasStateSnapshot()) {
        m_prevBluetoothPoweredForEvents = m_bluetoothService->state().powered;
      }
      kLog.info("bluetooth service active");
    } catch (const std::exception& e) {
      kLog.warn("bluetooth service disabled: {}", e.what());
      m_bluetoothService.reset();
    }

    if (m_bluetoothService != nullptr) {
      try {
        m_bluetoothAgent = std::make_unique<BluetoothAgent>(*m_systemBus);
        m_bluetoothAgent->setRequestCallback([this](const BluetoothPairingRequest& /*request*/) {
          // BlueZ cancels unanswered Agent1 requests after a few seconds, so the
          // confirm/PIN UI must appear on its own instead of waiting for the user
          // to already have the control center open on the bluetooth tab.
          if (m_panelManager.isOpenPanel("control-center") && m_panelManager.isActivePanelContext("bluetooth")) {
            m_panelManager.refresh();
          } else {
            m_panelManager.togglePanel("control-center", PanelOpenRequest{.context = "bluetooth"});
          }
        });
      } catch (const std::exception& e) {
        kLog.warn("bluetooth agent disabled: {}", e.what());
        m_bluetoothAgent.reset();
      }
    }
    m_configService.addReloadCallback([this] {
      if (m_bluetoothService != nullptr) {
        m_bluetoothService->setConnectWhenEnabled(m_configService.config().bluetooth.connectWhenEnabled);
        m_bluetoothService->setConnectionNotifications(m_configService.config().bluetooth.connectionNotifications);
      }
    });

    try {
      m_modemManagerService = std::make_unique<ModemManagerService>(*m_systemBus);
      m_modemManagerService->setChangeCallback([this, shouldRefreshControlCenter] {
        m_bar.refresh();
        if (shouldRefreshControlCenter()) {
          m_panelManager.refresh();
        }
      });
      kLog.info("modem manager service active");
    } catch (const std::exception& e) {
      kLog.warn("modem manager service disabled: {}", e.what());
      m_modemManagerService.reset();
    }

    m_configService.addReloadCallback([this] { syncPolkitAgent(); });
  }
}

void Application::initBrightnessAndPipewire() {
  auto shouldRefreshControlCenter = [this] { return m_panelManager.isOpenPanel("control-center"); };

  try {
    m_brightnessService = std::make_unique<BrightnessService>(
        m_systemBus.get(), m_compositorPlatform, m_configService.config().brightness, m_configService.config().location
    );
    m_brightnessService->setChangeCallback([this, shouldRefreshControlCenter] {
      if (!m_brightnessService->lastChangeWasScheduled()) {
        m_brightnessOsd.onBrightnessChanged(*m_brightnessService);
      }
      m_bar.refresh();
      if (shouldRefreshControlCenter()) {
        m_panelManager.refresh();
      }
    });
    m_configService.addReloadCallback(
        [this, shouldRefreshControlCenter] {
          if (m_brightnessService == nullptr) {
            return;
          }
          // Reload brightness service when brightness config or location config changes
          if (!m_configService.lastChange().brightness && !m_configService.lastChange().location) {
            return;
          }
          m_brightnessService->reload(m_configService.config().brightness, m_configService.config().location);
          m_bar.refresh();
          if (shouldRefreshControlCenter()) {
            m_panelManager.refresh();
          }
        },
        "brightness"
    );
  } catch (const std::exception& e) {
    kLog.warn("brightness service disabled: {}", e.what());
    m_brightnessService.reset();
  }

  try {
    m_pipewireService = std::make_unique<PipeWireService>();
    m_wirePlumberMixer = std::make_unique<WirePlumberMixer>();
    m_pipewireService->setWirePlumberMixer(m_wirePlumberMixer.get());
    m_wirePlumberMixer->setChangeCallback([svc = m_pipewireService.get()](std::uint32_t id, float volume, bool muted) {
      svc->onMixerVolumeChanged(id, volume, muted);
    });
    m_easyEffectsService = std::make_unique<EasyEffectsService>();
    m_easyEffectsService->refreshProfiles();
    m_easyEffectsService->refreshActiveEffectsProfiles();
    m_pipewireSpectrum = std::make_unique<PipeWireSpectrum>(*m_pipewireService);
    m_umbrielAudioProvider =
        std::make_unique<compositors::umbriel::UmbrielAudioProvider>(m_compositorPlatform.umbrielRuntime(), [this] {
          compositors::umbriel::UmbrielAudioProvider::Bands bands{};
          const auto& values = m_pipewireSpectrum->values(m_umbrielAudioListener);
          if (values.size() == bands.size()) {
            std::ranges::copy(values, bands.begin());
          }
          return bands;
        });
    auto applyUmbrielAudioConfig = [this] {
      const bool enabled = compositors::isUmbriel() && m_configService.config().shell.umbrielAudioProviderEnabled;
      m_umbrielAudioProvider->setEnabled(enabled);
      if (enabled && m_umbrielAudioListener == 0) {
        m_umbrielAudioListener =
            m_pipewireSpectrum->addChangeListener(64, [this] { m_umbrielAudioProvider->notifyChanged(); });
      } else if (!enabled && m_umbrielAudioListener != 0) {
        m_pipewireSpectrum->removeChangeListener(m_umbrielAudioListener);
        m_umbrielAudioListener = 0;
      }
    };
    applyUmbrielAudioConfig();
    m_configService.addReloadCallback(
        [this, applyUmbrielAudioConfig] {
          if (m_umbrielAudioProvider != nullptr) {
            applyUmbrielAudioConfig();
          }
        },
        "umbriel-audio"
    );
    m_soundPlayer = std::make_shared<SoundPlayer>();

    auto applySoundConfig = [this] {
      if (m_soundPlayer == nullptr) {
        return;
      }

      const auto& audio = m_configService.config().audio;
      m_soundPlayer->setShellSoundsEnabled(audio.enableSounds);
      m_soundPlayer->setVolume(audio.soundVolume);
      m_soundPlayer->setTheme(audio.soundTheme.empty() ? "freedesktop" : audio.soundTheme);
      m_soundPlayer->setEventEnabled(SoundPlayer::kEventVolumeChange, audio.enableVolumeSounds);
      m_soundPlayer->setEventEnabled(SoundPlayer::kEventNotification, audio.enableNotificationSounds);
      m_soundPlayer->setEventEnabled(SoundPlayer::kEventPowerPlug, audio.enablePowerSounds);
      m_soundPlayer->setEventEnabled(SoundPlayer::kEventPowerUnplug, audio.enablePowerSounds);
      m_soundPlayer->setEventEnabled(SoundPlayer::kEventScreenCapture, audio.enableScreenshotSounds);
    };
    applySoundConfig();
    m_configService.addReloadCallback(
        [this, applySoundConfig] {
          if (m_configService.lastChange().audio) {
            applySoundConfig();
          }
        },
        "sound"
    );

    auto applyPipeWireConfig = [this] {
      if (m_pipewireService == nullptr || m_pipewireSpectrum == nullptr) {
        return;
      }
      const auto& audio = m_configService.config().audio;
      m_pipewireService->setApplicationVolumeSinks(audio.applicationVolumeSinks);
      m_pipewireSpectrum->setFrameRate(audio.spectrumFrameRate);
    };
    applyPipeWireConfig();
    m_configService.addReloadCallback(
        [this, applyPipeWireConfig] {
          if (m_configService.lastChange().audio) {
            applyPipeWireConfig();
          }
        },
        "pipewire"
    );
  } catch (const std::exception& e) {
    kLog.warn("pipewire disabled: {}", e.what());
    m_soundPlayer.reset();
    m_umbrielAudioProvider.reset();
    m_umbrielAudioListener = 0;
    m_pipewireSpectrum.reset();
    m_easyEffectsService.reset();
    m_pipewireService.reset();
    m_wirePlumberMixer.reset();
  }

  const std::weak_ptr<SoundPlayer> soundPlayer = m_soundPlayer;
  m_scriptApi.setLoadSoundHook(
      [soundPlayer](
          std::uint64_t ownerId, const std::string& name, const std::string& path
      ) -> std::optional<std::string> {
        const auto player = soundPlayer.lock();
        if (player == nullptr) {
          return "sound playback is unavailable";
        }
        return player->loadPluginSound(ownerId, name, std::filesystem::path(path));
      }
  );
  m_scriptApi.setPlaySoundHook([soundPlayer](std::uint64_t ownerId, const std::string& name) {
    if (const auto player = soundPlayer.lock()) {
      player->playPluginSound(ownerId, name);
    }
  });
  m_scriptApi.setUnloadPluginSoundsHook([soundPlayer](std::uint64_t ownerId) {
    if (const auto player = soundPlayer.lock()) {
      player->unloadPluginSounds(ownerId);
    }
  });
}

void Application::initEarlySessionBusAndTray() {
  try {
    m_bus = std::make_unique<SessionBus>();
    kLog.info("connected to session bus");
  } catch (const std::exception& e) {
    // i18n is initialized later, in initStyleThemeAndWayland(), so hold the reason
    // and report it once translations are available.
    kLog.warn("dbus disabled: {}", e.what());
    m_earlySessionBusError = std::string(e.what());
    return;
  }

  m_trayService = std::make_unique<TrayService>(*m_bus);
  m_trayService->setChangeCallback([this] {
    m_bar.refresh();
    m_panelManager.refreshPanel("tray-drawer");
    m_trayMenu.onTrayChanged();
    m_keyboardLayoutOsd.onTrayChanged(
        *m_trayService, m_configService.config(), m_configService.config().osd.kinds.keyboardLayout
    );
  });
  m_trayService->setMenuToggleCallback([this](const std::string& itemId) { m_trayMenu.toggleForItem(itemId); });
  m_trayService->setActivationTokenProvider([this](std::uint32_t serial) {
    if (!m_compositorPlatform.hasXdgActivation()) {
      return std::string{};
    }
    wl_surface* drawerSurface = nullptr;
    if (const auto drawer = m_panelManager.popupParentContextForPanel("tray-drawer");
        drawer.has_value() && drawer->surface != nullptr) {
      drawerSurface = drawer->surface;
    }

    // Track the surface the click actually originated from. A click on a tray
    // menu popup counts as a click on the bar or drawer surface the menu was
    // anchored to, not on the transient popup itself.
    wl_surface* sourceSurface = m_compositorPlatform.lastPointerSurface();
    if (m_trayMenu.ownsSurface(sourceSurface)) {
      sourceSurface = m_trayMenu.parentSurface();
    }
    const bool clickFromDrawer = drawerSurface != nullptr && sourceSurface == drawerSurface;

    // A drawer popup (menu/submenu) can own the keyboard instead of the drawer
    // surface itself; both count as the drawer owning focus.
    wl_surface* keyboardSurface = m_compositorPlatform.lastKeyboardSurface();
    const bool drawerOwnsFocus = drawerSurface != nullptr
        && (keyboardSurface == drawerSurface
            || (m_trayMenu.ownsSurface(keyboardSurface) && m_trayMenu.parentSurface() == drawerSurface));

    if (clickFromDrawer && drawerOwnsFocus) {
      sourceSurface = drawerSurface;
    } else if (sourceSurface == nullptr || !m_bar.popupParentContextForSurface(sourceSurface).has_value()) {
      // Transient surfaces (tray menu popups, tray drawer without focus) are
      // destroyed right after dispatching the D-Bus event. On wlroots
      // compositors, destroying a token's source surface clears
      // `token->surface` before the app can redeem it, so prefer the surviving
      // bar surface on that output.
      wl_output* output = m_trayMenu.output();
      if (output == nullptr) {
        output = m_compositorPlatform.wayland().lastPointerOutput();
      }
      if (auto bar = m_bar.preferredPopupParentContext(output); bar.has_value() && bar->surface != nullptr) {
        sourceSurface = bar->surface;
      }
    }
    return m_compositorPlatform.requestActivationToken(sourceSurface, serial);
  });
  startTrayService();
}

void Application::initSessionBusServices() {
  auto shouldRefreshControlCenter = [this] { return m_panelManager.isOpenPanel("control-center"); };

  if (m_bus != nullptr) {
    try {
      m_debugService = std::make_unique<DebugService>(*m_bus, m_notificationManager);
      kLog.info("debug service active on dev.noctalia.Debug");
    } catch (const std::exception& e) {
      kLog.warn("debug service disabled: {}", e.what());
      m_debugService.reset();
    }

    try {
      m_mprisService = std::make_unique<MprisService>(*m_bus);
      auto applyMprisConfig = [this] {
        if (m_mprisService == nullptr) {
          return;
        }
        m_mprisService->setBlacklist(m_configService.config().shell.mpris.blacklist);
      };
      applyMprisConfig();
      m_configService.addReloadCallback(applyMprisConfig);
      // Mirror the active player into the script API for noctalia.mediaPlayer(), like the calendar
      // mirror below. The snapshot is stamped with the steady-clock time it was projected to, and the
      // binding projects from there, so it is refreshed on every position sample as well.
      auto pushMediaPlayer = [this] {
        const auto player = m_mprisService != nullptr ? m_mprisService->activePlayer() : std::nullopt;
        if (!player.has_value()) {
          m_scriptApi.setMediaPlayer(nullptr);
          return;
        }
        m_scriptApi.setMediaPlayer(
            std::make_shared<const scripting::ScriptMediaPlayer>(scripting::ScriptMediaPlayer{
                .busName = player->busName,
                .identity = player->identity,
                .desktopEntry = player->desktopEntry,
                .status = player->playbackStatus,
                .trackId = player->trackId,
                .title = player->title,
                .artists = player->artists,
                .album = player->album,
                .url = player->sourceUrl,
                .artUrl = player->artUrl,
                .positionMs = static_cast<double>(player->positionUs) / 1000.0,
                .lengthMs = static_cast<double>(player->lengthUs) / 1000.0,
                .rate = player->rate,
                .sampledAt = std::chrono::steady_clock::now(),
            })
        );
      };
      m_mprisService->setPositionSampleCallback(pushMediaPlayer);
      m_mprisService->setChangeCallback([this, shouldRefreshControlCenter, pushMediaPlayer] {
        pushMediaPlayer();
        m_bar.refresh();
        m_desktopWidgetsController.requestUpdate();
        m_mediaOsd.onMprisChanged(*m_mprisService);
        if (m_lockScreen.isActive()) {
          m_lockScreen.requestUpdate();
        }
        if (shouldRefreshControlCenter()) {
          m_panelManager.refresh();
        }
      });
      m_lockScreen.setLoginBoxServices(&m_sessionActionRunner, m_mprisService.get(), &m_weatherService, &m_httpClient);
      kLog.info("mpris discovery active");
    } catch (const std::exception& e) {
      kLog.warn("mpris disabled: {}", e.what());
      m_mprisService.reset();
      m_scriptApi.setMediaPlayer(nullptr);
      m_lockScreen.setLoginBoxServices(&m_sessionActionRunner, nullptr, &m_weatherService, &m_httpClient);
      m_notificationManager.addInternal(
          "Noctalia", i18n::tr("notifications.internal.mpris-disabled"), e.what(), Urgency::Low
      );
    }

    installNotificationBusNameWatch();
    syncNotificationDaemon();
    m_configService.addReloadCallback([this] { syncNotificationDaemon(); });
    installSecretServiceNameWatch();
    installSecretServiceCollectionWatch();

    m_compositorPlatform.startKdeActiveWindow(*m_bus);
  }

  m_locationService.initialize();
  if (m_networkService != nullptr && m_networkService->hasStateSnapshot()) {
    // Record the route the shell started on as the auto_locate baseline.
    m_locationService.onNetworkChanged(m_networkService->state());
  }
  m_weatherService.initialize();

  // Mirror the calendar snapshot into the script API so plugins can read it through
  // noctalia.calendarEvents(). Same pattern as the clipboard text mirror: converted once per sync on
  // the main thread, then read race-free from plugin states. Registered before initialize() so the
  // first sync is not missed.
  auto pushCalendar = [this] {
    const CalendarSnapshot& snapshot = m_calendarService.snapshot();
    if (!snapshot.valid) {
      m_scriptApi.setCalendarEvents(nullptr);
      return;
    }
    std::vector<scripting::ScriptCalendarEvent> events;
    events.reserve(snapshot.events.size());
    for (const CalendarEvent& event : snapshot.events) {
      events.push_back(
          scripting::ScriptCalendarEvent{
              .id = event.id,
              .title = event.title,
              .calendarName = event.calendarName,
              .colorHex = event.colorHex,
              .location = event.location,
              .url = event.url,
              .startMs = std::chrono::duration<double, std::milli>(event.start.time_since_epoch()).count(),
              .endMs = std::chrono::duration<double, std::milli>(event.end.time_since_epoch()).count(),
              .allDay = event.allDay,
          }
      );
    }
    m_scriptApi.setCalendarEvents(
        std::make_shared<const std::vector<scripting::ScriptCalendarEvent>>(std::move(events))
    );
  };
  (void)m_calendarService.addChangeCallback(pushCalendar);
  m_calendarService.initialize();
  pushCalendar();

  // Load the persisted fired set before the first evaluation, or a restart would re-notify.
  m_calendarReminderMonitor.initialize();
  (void)m_calendarService.addChangeCallback([this] {
    m_calendarReminderMonitor.onSnapshotChanged(m_calendarService.snapshot());
  });
  // initialize() already loaded the encrypted cache, so the snapshot can be valid before the first
  // network sync; seed from it so missed reminders fire at startup rather than after a refresh.
  m_calendarReminderMonitor.onSnapshotChanged(m_calendarService.snapshot());
  m_configService.addReloadCallback(
      [this] {
        if (m_configService.lastChange().calendar) {
          m_calendarReminderMonitor.onConfigReload();
        }
      },
      "calendar-reminders"
  );

  // LocationService is the single source of "where am I": push its resolved coordinates to the
  // weather service, night light, and theme auto mode. Manual latitude/longitude and fixed
  // sunrise/sunset live in [location] and reach night light/theme through their config reloads.
  auto pushLocation = [this] {
    m_gammaService.setLocationResolving(m_locationService.resolving());
    const auto location = m_locationService.resolvedLocation();
    if (location.has_value()) {
      m_weatherService.setLocation(
          WeatherCoordinates{.latitude = location->latitude, .longitude = location->longitude}, location->name,
          location->sourceLabel
      );
      m_gammaService.setResolvedCoordinates(location->latitude, location->longitude);
      m_themeService.setAutoCoordinates(location->latitude, location->longitude);
      if (m_brightnessService != nullptr) {
        m_brightnessService->setResolvedCoordinates(location->latitude, location->longitude);
      }
    } else {
      m_weatherService.setLocation(std::nullopt, {}, {});
      m_gammaService.setResolvedCoordinates(std::nullopt, std::nullopt);
      m_themeService.setAutoCoordinates(std::nullopt, std::nullopt);
      if (m_brightnessService != nullptr) {
        m_brightnessService->setResolvedCoordinates(std::nullopt, std::nullopt);
      }
    }
  };
  pushLocation();
  m_locationService.addChangeCallback([this, pushLocation, shouldRefreshControlCenter] {
    pushLocation();
    m_bar.refresh();
    m_desktopWidgetsController.requestLayout();
    if (shouldRefreshControlCenter()) {
      m_panelManager.refresh();
    }
  });
  m_weatherService.addChangeCallback([this, shouldRefreshControlCenter] {
    m_bar.refresh();
    m_desktopWidgetsController.requestLayout();
    if (m_lockScreen.isActive()) {
      m_lockScreen.requestUpdate();
    }
    if (shouldRefreshControlCenter()) {
      m_panelManager.refresh();
    }
  });
}

void Application::startTrayService() {
  if (m_bus == nullptr || m_trayService == nullptr) {
    return;
  }

  try {
    m_trayService->start();
  } catch (const std::exception& e) {
    kLog.warn("tray watcher disabled: {}", e.what());
  }
}

LayerShellLayer Application::hotCornerLayerForOutput(wl_output* output) const noexcept {
  return m_bar.highestLayerForOutput(output);
}

void Application::triggerShellAction(const std::string& action, wl_output* output) {
  if (action == "launcher") {
    m_panelManager.togglePanel("launcher", PanelOpenRequest{.output = output});
  } else if (action == "control_center") {
    m_panelManager.togglePanel("control-center", PanelOpenRequest{.output = output});
  } else if (action == "overview") {
    // There is no public toggle for overview in OverviewLauncherCapture.
    // Try to execute a generic compositor action, or use niri directly if using niri.
    runShellCommand("niri msg action toggle-overview");
  } else if (action == "window_switcher") {
    m_windowSwitcher.show(output);
  }
}
