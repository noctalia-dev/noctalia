#include "shell/control_center/shortcut_registry.h"

#include "compositors/compositor_platform.h"
#include "config/config_service.h"
#include "dbus/bluetooth/bluetooth_service.h"
#include "dbus/mpris/mpris_service.h"
#include "dbus/network/inetwork_service.h"
#include "dbus/network/network_display.h"
#include "dbus/power/power_profiles_service.h"
#include "i18n/i18n.h"
#include "idle/idle_inhibitor.h"
#include "notification/notification_manager.h"
#include "pipewire/pipewire_service.h"
#include "scripting/plugin_manifest.h"
#include "scripting/plugin_registry.h"
#include "scripting/plugin_runtime_context.h"
#include "shell/control_center/plugin_shortcut.h"
#include "shell/control_center/shortcut_services.h"
#include "shell/keyboard_layout_label.h"
#include "shell/panel/panel_manager.h"
#include "system/gamma_service.h"
#include "system/weather_service.h"
#include "theme/theme_service.h"

#include <array>
#include <cmath>
#include <format>
#include <optional>
#include <ranges>
#include <vector>

namespace {
  void openTab(std::string_view tab) {
    PanelManager::instance().togglePanel("control-center", PanelOpenRequest{.context = tab});
  }

  // ── Toggle shortcuts ────────────────────────────────────────────────────────

  class WifiShortcut final : public Shortcut {
  public:
    explicit WifiShortcut(INetworkService* svc) : m_svc(svc) {}
    std::string_view id() const override { return "wifi"; }
    std::string defaultLabel() const override { return i18n::tr("control-center.shortcuts.wifi"); }
    std::string displayLabel() const override {
      if (m_svc != nullptr) {
        const NetworkState& state = m_svc->state();
        if (state.kind == NetworkConnectivity::Wireless && state.connected && !state.ssid.empty()) {
          return state.ssid;
        }
      }
      return defaultLabel();
    }
    static constexpr std::string_view kIconOn = "wifi";
    static constexpr std::string_view kIconOff = "wifi-off";
    std::string_view iconOn() const override { return kIconOn; }
    std::string_view iconOff() const override { return kIconOff; }
    std::string displayIcon() const override {
      if (m_svc == nullptr || !m_svc->available()) {
        return "wifi-question";
      }
      return network_display::wifiGlyphForState(m_svc->state());
    }
    bool isToggle() const override { return true; }
    bool active() const override { return m_svc != nullptr && m_svc->state().wirelessEnabled; }
    void onClick() override {
      if (m_svc != nullptr) {
        m_svc->setWirelessEnabled(!m_svc->state().wirelessEnabled);
      }
    }
    void onRightClick() override { openTab("network"); }

  private:
    INetworkService* m_svc;
  };

  class BluetoothShortcut final : public Shortcut {
  public:
    explicit BluetoothShortcut(BluetoothService* svc) : m_svc(svc) {}
    std::string_view id() const override { return "bluetooth"; }
    std::string defaultLabel() const override { return i18n::tr("control-center.shortcuts.bluetooth"); }
    static constexpr std::string_view kIconOn = "bluetooth";
    static constexpr std::string_view kIconOff = "bluetooth-off";
    std::string_view iconOn() const override { return kIconOn; }
    std::string_view iconOff() const override { return kIconOff; }
    bool isToggle() const override { return true; }
    bool active() const override { return m_svc != nullptr && m_svc->state().powered; }
    void onClick() override {
      if (m_svc != nullptr) {
        m_svc->setPowered(!m_svc->state().powered);
      }
    }
    void onRightClick() override { openTab("bluetooth"); }

  private:
    BluetoothService* m_svc;
  };

  class NightlightShortcut final : public Shortcut {
  public:
    NightlightShortcut(GammaService* svc, CompositorPlatform* platform) : m_svc(svc), m_platform(platform) {}
    std::string_view id() const override { return "nightlight"; }
    std::string defaultLabel() const override { return i18n::tr("control-center.shortcuts.nightlight"); }
    bool enabled() const override { return m_platform != nullptr && m_platform->hasGammaControl(); }
    std::string displayLabel() const override {
      if (m_svc == nullptr) {
        return defaultLabel();
      }
      if (m_svc->forceEnabled()) {
        return i18n::tr("control-center.shortcuts.nightlight-states.forced");
      }
      if (!m_svc->enabled()) {
        return i18n::tr("control-center.shortcuts.nightlight-states.off");
      }
      // Scheduled and currently warming the screen.
      if (m_svc->active()) {
        return i18n::tr("control-center.shortcuts.nightlight-states.scheduled-night");
      }
      // Scheduled but in the day phase: surface that the click "took" even
      // though the service is in day phase.
      return i18n::tr("control-center.shortcuts.nightlight-states.scheduled-day");
    }
    std::string_view iconOn() const override {
      return m_svc != nullptr && m_svc->forceEnabled() ? "nightlight-forced" : "nightlight-on";
    }
    static constexpr std::string_view kIconOff = "nightlight-off";
    std::string_view iconOff() const override { return kIconOff; }
    bool isToggle() const override { return true; }
    bool active() const override { return m_svc != nullptr && (m_svc->forceEnabled() || m_svc->active()); }
    void onClick() override {
      if (!enabled() || m_svc == nullptr) {
        return;
      }
      m_svc->toggleEnabled();
    }
    void onRightClick() override {
      if (enabled() && m_svc != nullptr) {
        m_svc->toggleForceEnabled();
      }
    }

  private:
    GammaService* m_svc;
    CompositorPlatform* m_platform;
  };

  class NotificationShortcut final : public Shortcut {
  public:
    explicit NotificationShortcut(NotificationManager* svc) : m_svc(svc) {}
    std::string_view id() const override { return "notification"; }
    std::string defaultLabel() const override { return i18n::tr("control-center.shortcuts.notification"); }
    static constexpr std::string_view kIconOn = "bell-off";
    static constexpr std::string_view kIconOff = "bell";
    std::string_view iconOn() const override { return kIconOn; }
    std::string_view iconOff() const override { return kIconOff; }
    bool isToggle() const override { return true; }
    bool active() const override { return m_svc != nullptr && m_svc->doNotDisturb(); }
    void onClick() override {
      if (m_svc != nullptr) {
        m_svc->toggleDoNotDisturb();
      }
    }
    void onRightClick() override { openTab("notifications"); }

  private:
    NotificationManager* m_svc;
  };

  class DarkModeShortcut final : public Shortcut {
  public:
    explicit DarkModeShortcut(noctalia::theme::ThemeService* svc) : m_svc(svc) {}
    std::string_view id() const override { return "dark_mode"; }
    std::string defaultLabel() const override { return i18n::tr("control-center.shortcuts.dark-mode.dark"); }
    std::string displayLabel() const override {
      if (m_svc == nullptr) {
        return defaultLabel();
      }
      switch (m_svc->configuredMode()) {
      case ThemeMode::Dark:
        return i18n::tr("control-center.shortcuts.dark-mode.dark");
      case ThemeMode::Light:
        return i18n::tr("control-center.shortcuts.dark-mode.light");
      case ThemeMode::Auto:
        return i18n::tr("control-center.shortcuts.dark-mode.auto");
      }
      return defaultLabel();
    }
    static constexpr std::string_view kIcon = "theme-mode";
    std::string_view iconOn() const override { return kIcon; }
    std::string_view iconOff() const override { return kIcon; }
    bool isToggle() const override { return true; }
    bool active() const override { return m_svc != nullptr && m_svc->configuredMode() != ThemeMode::Light; }
    void onClick() override {
      if (m_svc != nullptr) {
        m_svc->cycleMode();
      }
    }

  private:
    noctalia::theme::ThemeService* m_svc;
  };

  class IdleInhibitorShortcut final : public Shortcut {
  public:
    explicit IdleInhibitorShortcut(IdleInhibitor* svc) : m_svc(svc) {}
    std::string_view id() const override { return "caffeine"; }
    std::string defaultLabel() const override { return i18n::tr("control-center.shortcuts.caffeine"); }
    static constexpr std::string_view kIconOn = "caffeine-on";
    static constexpr std::string_view kIconOff = "caffeine-off";
    std::string_view iconOn() const override { return kIconOn; }
    std::string_view iconOff() const override { return kIconOff; }
    bool isToggle() const override { return true; }
    bool active() const override { return m_svc != nullptr && m_svc->enabled(); }
    void onClick() override {
      if (m_svc != nullptr) {
        m_svc->toggle();
      }
    }

  private:
    IdleInhibitor* m_svc;
  };

  class AudioShortcut final : public Shortcut {
  public:
    explicit AudioShortcut(PipeWireService* svc) : m_svc(svc) {}
    std::string_view id() const override { return "audio"; }
    std::string defaultLabel() const override { return i18n::tr("control-center.shortcuts.audio"); }
    static constexpr std::string_view kIconOn = "volume-x";
    static constexpr std::string_view kIconOff = "volume-high";
    std::string_view iconOn() const override { return kIconOn; }
    std::string_view iconOff() const override { return kIconOff; }
    bool isToggle() const override { return true; }
    bool active() const override {
      if (m_svc == nullptr) {
        return false;
      }
      const AudioNode* sink = m_svc->defaultSink();
      return sink != nullptr && sink->muted;
    }
    void onClick() override {
      if (m_svc != nullptr) {
        if (const AudioNode* sink = m_svc->defaultSink(); sink != nullptr) {
          m_svc->setMuted(!sink->muted);
        }
      }
    }
    void onRightClick() override { openTab("audio"); }

  private:
    PipeWireService* m_svc;
  };

  class MicMuteShortcut final : public Shortcut {
  public:
    explicit MicMuteShortcut(PipeWireService* svc) : m_svc(svc) {}
    std::string_view id() const override { return "mic_mute"; }
    std::string defaultLabel() const override { return i18n::tr("control-center.shortcuts.mic-mute"); }
    static constexpr std::string_view kIconOn = "microphone-mute";
    static constexpr std::string_view kIconOff = "microphone";
    std::string_view iconOn() const override { return kIconOn; }
    std::string_view iconOff() const override { return kIconOff; }
    bool isToggle() const override { return true; }
    bool active() const override {
      if (m_svc == nullptr) {
        return false;
      }
      const AudioNode* source = m_svc->defaultSource();
      return source != nullptr && source->muted;
    }
    void onClick() override {
      if (m_svc != nullptr) {
        if (const AudioNode* source = m_svc->defaultSource(); source != nullptr) {
          m_svc->setMicMuted(!source->muted);
        }
      }
    }
    void onRightClick() override { openTab("audio"); }

  private:
    PipeWireService* m_svc;
  };

  class PowerProfileShortcut final : public Shortcut {
  public:
    explicit PowerProfileShortcut(PowerProfilesService* svc) : m_svc(svc) {}
    std::string_view id() const override { return "power_profile"; }
    std::string defaultLabel() const override { return i18n::tr("control-center.shortcuts.power-profile"); }
    std::string displayLabel() const override {
      if (m_svc != nullptr && !m_svc->activeProfile().empty()) {
        return profileLabel(m_svc->activeProfile());
      }
      return defaultLabel();
    }
    std::string_view iconOn() const override {
      return profileGlyphName(m_svc != nullptr ? m_svc->activeProfile() : "");
    }
    static constexpr std::string_view kIconOff = "balanced";
    std::string_view iconOff() const override { return kIconOff; }
    bool isToggle() const override { return true; }
    bool active() const override {
      return m_svc != nullptr && !m_svc->activeProfile().empty() && m_svc->activeProfile() != "balanced";
    }
    void onClick() override { cycle(1); }
    void onRightClick() override { cycle(-1); }
    void onScroll(int direction) override { cycle(direction); }

  private:
    void cycle(int direction) {
      if (m_svc != nullptr) {
        (void)m_svc->cycleActiveProfile(direction);
      }
    }

    PowerProfilesService* m_svc;
  };

  class WeatherShortcut final : public Shortcut {
  public:
    explicit WeatherShortcut(WeatherService* svc) : m_svc(svc) {}
    std::string_view id() const override { return "weather"; }
    std::string defaultLabel() const override { return i18n::tr("control-center.shortcuts.weather"); }
    std::string displayLabel() const override {
      if (m_svc != nullptr && m_svc->enabled() && m_svc->hasData()) {
        const auto& snapshot = m_svc->snapshot();
        const int temp = static_cast<int>(std::lround(m_svc->displayTemperature(snapshot.current.temperatureC)));
        return std::format("{}{}", temp, m_svc->displayTemperatureUnit());
      }
      return defaultLabel();
    }
    std::string displayIcon() const override {
      if (m_svc == nullptr || !m_svc->enabled()) {
        return "weather-cloud-off";
      }
      if (m_svc->hasData()) {
        const auto& snapshot = m_svc->snapshot();
        return std::string(WeatherService::glyphForCode(snapshot.current.weatherCode, snapshot.current.isDay));
      }
      return "weather-cloud";
    }
    static constexpr std::string_view kIcon = "weather-cloud-sun";
    std::string_view iconOn() const override { return kIcon; }
    std::string_view iconOff() const override { return kIcon; }
    void onClick() override { openTab("weather"); }
    void onRightClick() override { openTab("weather"); }

  private:
    WeatherService* m_svc;
  };

  class KeyboardLayoutShortcut final : public Shortcut {
  public:
    KeyboardLayoutShortcut(CompositorPlatform* platform, ConfigService* config)
        : m_platform(platform), m_config(config) {}
    std::string_view id() const override { return "keyboard_layout"; }
    std::string defaultLabel() const override { return i18n::tr("control-center.shortcuts.keyboard-layout"); }
    std::string displayLabel() const override {
      const std::string layoutName = resolvedLayoutName();
      if (m_config == nullptr) {
        return formatKeyboardLayoutLabel(layoutName, KeyboardLayoutDisplayMode::Short);
      }
      return resolveKeyboardLayoutLabel(
          layoutName, KeyboardLayoutDisplayMode::Short, m_config->config().shell.keyboardLayout.customLabels
      );
    }
    static constexpr std::string_view kIcon = "keyboard";
    std::string_view iconOn() const override { return kIcon; }
    std::string_view iconOff() const override { return kIcon; }
    void onClick() override {
      if (m_platform != nullptr) {
        m_platform->cycleKeyboardLayout();
      }
      PanelManager::instance().refresh();
    }

  private:
    std::string resolvedLayoutName() const {
      const auto state = m_platform != nullptr ? m_platform->keyboardLayoutState() : std::nullopt;
      if (state.has_value()
          && state->currentIndex >= 0
          && state->currentIndex < static_cast<int>(state->names.size())) {
        return state->names[static_cast<std::size_t>(state->currentIndex)];
      }

      if (m_platform != nullptr) {
        return m_platform->currentKeyboardLayoutName();
      }

      return {};
    }

    CompositorPlatform* m_platform = nullptr;
    ConfigService* m_config = nullptr;
  };

  // ── Action-only shortcuts ────��──────────────────────────────────────────────

  class MediaShortcut final : public Shortcut {
  public:
    explicit MediaShortcut(MprisService* svc) : m_svc(svc) {}
    std::string_view id() const override { return "media"; }
    std::string defaultLabel() const override { return i18n::tr("control-center.shortcuts.media"); }
    static constexpr std::string_view kIconOn = "media-pause";
    static constexpr std::string_view kIconOff = "media-play";
    std::string_view iconOn() const override { return kIconOn; }
    std::string_view iconOff() const override { return kIconOff; }
    bool isToggle() const override { return true; }
    bool active() const override {
      if (m_svc == nullptr) {
        return false;
      }
      const auto active = m_svc->activePlayer();
      return active.has_value() && active->playbackStatus == "Playing";
    }
    void onClick() override {
      if (m_svc != nullptr) {
        m_svc->playPauseActive();
      }
    }
    void onRightClick() override { openTab("media"); }

  private:
    MprisService* m_svc;
  };

  class SystemShortcut final : public Shortcut {
  public:
    std::string_view id() const override { return "system"; }
    std::string defaultLabel() const override { return i18n::tr("control-center.shortcuts.system"); }
    static constexpr std::string_view kIcon = "activity";
    std::string_view iconOn() const override { return kIcon; }
    std::string_view iconOff() const override { return kIcon; }
    void onClick() override { openTab("system"); }
    void onRightClick() override { openTab("system"); }
  };

  class ScreenTimeShortcut final : public Shortcut {
  public:
    std::string_view id() const override { return "screen_time"; }
    std::string defaultLabel() const override { return i18n::tr("control-center.shortcuts.screen-time"); }
    static constexpr std::string_view kIcon = "hourglass";
    std::string_view iconOn() const override { return kIcon; }
    std::string_view iconOff() const override { return kIcon; }
    void onClick() override { openTab("screen-time"); }
    void onRightClick() override { openTab("screen-time"); }
  };

  class WallpaperShortcut final : public Shortcut {
  public:
    std::string_view id() const override { return "wallpaper"; }
    std::string defaultLabel() const override { return i18n::tr("control-center.shortcuts.wallpaper"); }
    static constexpr std::string_view kIcon = "wallpaper-selector";
    std::string_view iconOn() const override { return kIcon; }
    std::string_view iconOff() const override { return kIcon; }
    void onClick() override { PanelManager::instance().togglePanel("wallpaper"); }
  };

  class SessionShortcut final : public Shortcut {
  public:
    std::string_view id() const override { return "session"; }
    std::string defaultLabel() const override { return i18n::tr("control-center.shortcuts.session"); }
    static constexpr std::string_view kIcon = "shutdown";
    std::string_view iconOn() const override { return kIcon; }
    std::string_view iconOff() const override { return kIcon; }
    void onClick() override { PanelManager::instance().togglePanel("session"); }
  };

  class ClipboardShortcut final : public Shortcut {
  public:
    std::string_view id() const override { return "clipboard"; }
    std::string defaultLabel() const override { return i18n::tr("control-center.shortcuts.clipboard"); }
    static constexpr std::string_view kIcon = "clipboard";
    std::string_view iconOn() const override { return kIcon; }
    std::string_view iconOff() const override { return kIcon; }
    void onClick() override { PanelManager::instance().togglePanel("clipboard"); }
  };

  // Settings > Security: authentication, security keys, the OpenPGP card and resident SSH keys.
  class SecurityShortcut final : public Shortcut {
  public:
    std::string_view id() const override { return "security"; }
    std::string defaultLabel() const override { return i18n::tr("control-center.shortcuts.security"); }
    std::string_view iconOn() const override { return "shield-lock"; }
    std::string_view iconOff() const override { return "shield-lock"; }
    void onClick() override { PanelManager::instance().openSettingsWindow("security"); }
  };

  using ShortcutCreator = std::unique_ptr<Shortcut> (*)(const ShortcutServices& services);
  using ShortcutAvailability = bool (*)(const Config& config);

  struct BuiltinShortcutDescriptor {
    std::string_view type;
    std::string_view labelKey;
    std::string_view icon;
    ShortcutAvailability isAvailable = nullptr;
    ShortcutCreator create = nullptr;
  };

  template <typename T, auto... ServiceMembers>
  constexpr BuiltinShortcutDescriptor builtinShortcut(BuiltinShortcutDescriptor descriptor) {
    descriptor.create = [](const ShortcutServices& services) -> std::unique_ptr<Shortcut> {
      return std::make_unique<T>((services.*ServiceMembers)...);
    };
    return descriptor;
  }

  constexpr auto kBuiltinShortcuts = std::to_array<BuiltinShortcutDescriptor>({
      builtinShortcut<WifiShortcut, &ShortcutServices::network>({
          .type = "wifi",
          .labelKey = "control-center.shortcuts.wifi",
          .icon = WifiShortcut::kIconOn,
      }),
      builtinShortcut<BluetoothShortcut, &ShortcutServices::bluetooth>({
          .type = "bluetooth",
          .labelKey = "control-center.shortcuts.bluetooth",
          .icon = BluetoothShortcut::kIconOn,
      }),
      builtinShortcut<NightlightShortcut, &ShortcutServices::nightLight, &ShortcutServices::platform>({
          .type = "nightlight",
          .labelKey = "control-center.shortcuts.nightlight",
          .icon = NightlightShortcut::kIconOff,
      }),
      builtinShortcut<NotificationShortcut, &ShortcutServices::notifications>({
          .type = "notification",
          .labelKey = "control-center.shortcuts.notification",
          .icon = NotificationShortcut::kIconOff,
      }),
      builtinShortcut<DarkModeShortcut, &ShortcutServices::theme>({
          .type = "dark_mode",
          .labelKey = "control-center.shortcuts.dark-mode.dark",
          .icon = DarkModeShortcut::kIcon,
      }),
      builtinShortcut<IdleInhibitorShortcut, &ShortcutServices::idleInhibitor>({
          .type = "caffeine",
          .labelKey = "control-center.shortcuts.caffeine",
          .icon = IdleInhibitorShortcut::kIconOff,
      }),
      builtinShortcut<AudioShortcut, &ShortcutServices::audio>({
          .type = "audio",
          .labelKey = "control-center.shortcuts.audio",
          .icon = AudioShortcut::kIconOff,
      }),
      builtinShortcut<MicMuteShortcut, &ShortcutServices::audio>({
          .type = "mic_mute",
          .labelKey = "control-center.shortcuts.mic-mute",
          .icon = MicMuteShortcut::kIconOff,
      }),
      builtinShortcut<PowerProfileShortcut, &ShortcutServices::powerProfiles>({
          .type = "power_profile",
          .labelKey = "control-center.shortcuts.power-profile",
          .icon = PowerProfileShortcut::kIconOff,
      }),
      builtinShortcut<MediaShortcut, &ShortcutServices::mpris>({
          .type = "media",
          .labelKey = "control-center.shortcuts.media",
          .icon = MediaShortcut::kIconOff,
      }),
      builtinShortcut<WeatherShortcut, &ShortcutServices::weather>({
          .type = "weather",
          .labelKey = "control-center.shortcuts.weather",
          .icon = WeatherShortcut::kIcon,
          .isAvailable = [](const Config& config) { return config.weather.enabled; },
      }),
      builtinShortcut<SystemShortcut>({
          .type = "system",
          .labelKey = "control-center.shortcuts.system",
          .icon = SystemShortcut::kIcon,
          .isAvailable = [](const Config& config) { return config.system.monitor.enabled; },
      }),
      builtinShortcut<ScreenTimeShortcut>({
          .type = "screen_time",
          .labelKey = "control-center.shortcuts.screen-time",
          .icon = ScreenTimeShortcut::kIcon,
          .isAvailable = [](const Config& config) { return config.shell.screenTimeEnabled; },
      }),
      builtinShortcut<KeyboardLayoutShortcut, &ShortcutServices::platform, &ShortcutServices::config>({
          .type = "keyboard_layout",
          .labelKey = "control-center.shortcuts.keyboard-layout",
          .icon = KeyboardLayoutShortcut::kIcon,
      }),
      builtinShortcut<WallpaperShortcut>({
          .type = "wallpaper",
          .labelKey = "control-center.shortcuts.wallpaper",
          .icon = WallpaperShortcut::kIcon,
      }),
      builtinShortcut<SessionShortcut>({
          .type = "session",
          .labelKey = "control-center.shortcuts.session",
          .icon = SessionShortcut::kIcon,
      }),
      builtinShortcut<ClipboardShortcut>({
          .type = "clipboard",
          .labelKey = "control-center.shortcuts.clipboard",
          .icon = ClipboardShortcut::kIcon,
          .isAvailable = [](const Config& config) { return config.shell.clipboardEnabled; },
      }),
      builtinShortcut<SecurityShortcut>({
          .type = "security",
          .labelKey = "control-center.shortcuts.security",
      }),
  });

  const BuiltinShortcutDescriptor* findBuiltinShortcut(std::string_view type) {
    for (const auto& shortcut : kBuiltinShortcuts) {
      if (shortcut.type == type) {
        return &shortcut;
      }
    }
    return nullptr;
  }

} // namespace

std::vector<ShortcutRegistry::CatalogEntry> ShortcutRegistry::catalog() {
  // Built-in shortcuts plus every currently active plugin [[shortcut]] entry.
  auto result = kBuiltinShortcuts
      | std::views::transform([](const BuiltinShortcutDescriptor& shortcut) {
                  return CatalogEntry{
                      .type = std::string(shortcut.type),
                      .labelKey = std::string(shortcut.labelKey),
                      .icon = std::string(shortcut.icon),
                  };
                })
      | std::ranges::to<std::vector>();
  scripting::PluginRegistry::instance().ensureScanned();
  for (const auto& entry : scripting::PluginRegistry::instance().entriesOfKind(scripting::PluginEntryKind::Shortcut)) {
    std::string id = entry.fullId();
    std::string label = entry.manifest->name.empty() ? id : entry.manifest->name;
    std::string icon = entry.manifest->icon.empty() ? "puzzle" : entry.manifest->icon;
    result.push_back(
        CatalogEntry{
            .type = std::move(id),
            .labelKey = std::move(label),
            .literalLabel = true,
            .icon = std::move(icon),
        }
    );
  }
  return result;
}

bool ShortcutRegistry::isAvailable(std::string_view type, const Config& config) {
  const auto* shortcut = findBuiltinShortcut(type);
  return shortcut == nullptr || shortcut->isAvailable == nullptr || shortcut->isAvailable(config);
}

std::unique_ptr<Shortcut> ShortcutRegistry::create(std::string_view type, const ShortcutServices& s) {
  if (auto entry = scripting::PluginRegistry::instance().resolve(type);
      entry.has_value() && entry->entry->kind == scripting::PluginEntryKind::Shortcut) {
    if (s.scriptApi == nullptr) {
      return nullptr;
    }
    auto seeded = scripting::seedEntrySettings(*entry->entry, {});
    static const std::unordered_map<std::string, WidgetSettingValue> kNoPluginOverrides;
    const auto* overrides = &kNoPluginOverrides;
    if (s.config != nullptr) {
      const auto& pluginSettings = s.config->config().plugins.pluginSettings;
      if (const auto psIt = pluginSettings.find(entry->manifest->id); psIt != pluginSettings.end()) {
        overrides = &psIt->second;
      }
    }
    scripting::mergePluginSettings(*entry->manifest, *overrides, seeded);
    return std::make_unique<PluginShortcut>(scripting::PluginRuntimeContext{
        .entryId = entry->fullId(),
        .sourcePath = entry->sourcePath,
        .pluginDir = entry->pluginDir,
        .settings = std::move(seeded),
        .scriptApi = *s.scriptApi,
        .fileWatcher = s.fileWatcher,
        .httpClient = s.httpClient,
        .clipboard = s.clipboard,
        .platform = s.platform,
    });
  }
  const auto* shortcut = findBuiltinShortcut(type);
  if (shortcut == nullptr || (s.config != nullptr && !isAvailable(type, s.config->config()))) {
    return nullptr;
  }
  return shortcut->create(s);
}
