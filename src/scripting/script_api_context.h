#pragma once

#include "config/toml.h"
#include "scripting/plugin_layer_config.h"
#include "scripting/script_runtime_types.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

// Pointer-only use; keeps the scripting layer off the system layer's header.
class SystemMonitorService;

namespace scripting {

  // A connected output as exposed to plugin scripts via noctalia.outputs().
  struct ScriptOutputInfo {
    std::string name; // DRM connector name, e.g. "DP-1"
    std::string description;
    int width = 0; // logical size
    int height = 0;
    int x = 0; // position in logical output space
    int y = 0;
    int scale = 1;      // integer wl_output scale
    int pixelWidth = 0; // displayed (post-transform) size in pixels at scaleFactor
    int pixelHeight = 0;
    double scaleFactor = 1.0; // effective, possibly fractional, render scale
    bool focused = false;
  };

  // A calendar event as exposed to plugin scripts via noctalia.calendarEvents().
  // Mirrors CalendarEvent, but with wall-clock milliseconds instead of a chrono time_point so the
  // scripting layer stays off the calendar layer's headers.
  struct ScriptCalendarEvent {
    std::string id;
    std::string title;
    std::string calendarName;
    std::string colorHex;
    std::string location;
    std::string url; // resolved http(s) meeting link, empty when the event has none
    double startMs = 0.0;
    double endMs = 0.0;
    bool allDay = false;
  };

  // The shell's active MPRIS player as exposed to plugin scripts via noctalia.mediaPlayer().
  // `positionMs` is the position at `sampledAt`; the binding projects it to call time while playing.
  struct ScriptMediaPlayer {
    std::string busName;
    std::string identity;
    std::string desktopEntry;
    std::string status; // "Playing" | "Paused" | "Stopped"
    std::string trackId;
    std::string title;
    std::vector<std::string> artists;
    std::string album;
    std::string url; // xesam:url, empty when absent
    std::string artUrl;
    double positionMs = 0.0;
    double lengthMs = 0.0; // 0 when unknown
    double rate = 1.0;
    std::chrono::steady_clock::time_point sampledAt;
  };

  // A clipboard history entry as exposed to plugin scripts via noctalia.clipboardHistory(). Metadata and
  // the short list preview only: payloads are encrypted at rest and decrypted lazily, so the full text is
  // fetched on demand with noctalia.clipboardEntryText().
  struct ScriptClipboardEntry {
    std::string id; // storage id, stable while the entry stays in history
    std::string mimeType;
    std::string preview; // first ~200 bytes of text on one line (newlines and tabs become spaces); empty for images
    double byteSize = 0.0;
    double capturedAtMs = 0.0; // wall-clock milliseconds, same base as nowMs()
    bool isImage = false;
    bool pinned = false;
  };

  class ScriptApiContext {
  public:
    using LoadSoundHook =
        std::function<std::optional<std::string>(std::uint64_t, const std::string&, const std::string&)>;
    using PlaySoundHook = std::function<void(std::uint64_t, const std::string&)>;
    using UnloadPluginSoundsHook = std::function<void(std::uint64_t)>;
    using SetWallpaperMaskHook =
        std::function<void(std::uint64_t, const std::string&, const std::string&, const std::string&)>;
    using ClearWallpaperMasksHook = std::function<void(std::uint64_t)>;
    using IdleWatchDelivery = std::function<void(bool idle)>;
    using IdleWatchHook = std::function<void(
        std::uint64_t hostId, int watchId, std::uint32_t timeoutMs, bool ignoreInhibitors, IdleWatchDelivery delivery
    )>;
    using IdleUnwatchHook = std::function<void(std::uint64_t hostId, int watchId)>;
    using ReleaseIdleWatchesHook = std::function<void(std::uint64_t hostId)>;
    // `data` is null for the "reset" event. Returns false when the runtime's event queue refused the message.
    using CompositorEventDelivery =
        std::function<bool(std::string_view event, std::shared_ptr<const compositors::CompositorEventPayload> data)>;
    using CompositorSubscribeHook = std::function<void(
        std::uint64_t hostId, int subscriptionId, std::vector<std::string> events, CompositorEventDelivery delivery
    )>;
    using CompositorUnsubscribeHook = std::function<void(std::uint64_t hostId, int subscriptionId)>;
    using ReleaseCompositorSubscriptionsHook = std::function<void(std::uint64_t hostId)>;
    using NightLightWatchDelivery = std::function<void(ScriptNightLightState state)>;
    using NightLightCommandHook = std::function<void(ScriptNightLightCommand command, bool value)>;
    using NightLightTemperatureHook = std::function<void(std::uint64_t hostId, std::optional<int> kelvin)>;
    using ReleaseNightLightTemperatureHook = std::function<void(std::uint64_t hostId)>;
    using LayerCommandHook = std::function<
        void(PluginLayerCommand command, const std::string& entryId, const PluginLayerConfigPatch& patch)>;
    using ShowOsdHook = std::function<void(const std::string&, const std::string&, std::optional<double>, bool)>;

    bool isDarkMode() const noexcept { return m_darkMode.load(std::memory_order_relaxed); }
    void setDarkMode(bool dark) noexcept { m_darkMode.store(dark, std::memory_order_relaxed); }

    void setWallpaperDirectory(std::string directory) {
      std::scoped_lock lock(m_mutex);
      m_wallpaperDirectory = std::move(directory);
    }

    std::string wallpaperDirectory() const {
      std::scoped_lock lock(m_mutex);
      return m_wallpaperDirectory;
    }

    void setWallpaperPaths(std::unordered_map<std::string, std::string> paths) {
      std::scoped_lock lock(m_mutex);
      m_wallpaperPaths = std::move(paths);
    }

    std::optional<std::string> wallpaperPath(const std::string& outputName) const {
      std::scoped_lock lock(m_mutex);
      const auto it = m_wallpaperPaths.find(outputName);
      return it != m_wallpaperPaths.end() ? std::optional<std::string>{it->second} : std::nullopt;
    }

    // Output snapshot, refreshed on the main thread, copied out under lock so that
    // script bindings (which run on a worker thread) read it race-free.
    void setOutputs(std::vector<ScriptOutputInfo> outputs) {
      std::scoped_lock lock(m_mutex);
      m_outputs = std::move(outputs);
    }

    std::vector<ScriptOutputInfo> outputs() const {
      std::scoped_lock lock(m_mutex);
      return m_outputs;
    }

    // Focused output connector, copied whenever the main thread already resolves it (output
    // changes, workspace changes, bar widget and shortcut calls); empty when none.
    // shortcut: no dedicated focus-change event drives it, so a focus move with no workspace
    // change, bar widget or shortcut call is missed; publish from a focus event if one exists.
    void setFocusedOutputName(std::string_view name) {
      std::scoped_lock lock(m_mutex);
      m_focusedOutputName = name;
    }

    std::string focusedOutputName() const {
      std::scoped_lock lock(m_mutex);
      return m_focusedOutputName;
    }

    using ConfigSnapshotListener = std::function<
        void(const std::shared_ptr<const toml::table>& previous, const std::shared_ptr<const toml::table>& current)>;

    // Effective shell config, serialized via config_export::serialize: published on the
    // main thread on every config (re)load, read from script worker threads. The pointed-to
    // table is immutable; bindings hold the shared_ptr for the duration of one lookup.
    // Listeners run on the publishing thread after the swap, outside the lock.
    void setConfigSnapshot(const std::shared_ptr<const toml::table>& snapshot) {
      std::shared_ptr<const toml::table> previous;
      std::vector<ConfigSnapshotListener> listeners;
      {
        std::scoped_lock lock(m_mutex);
        previous = std::exchange(m_configSnapshot, snapshot);
        listeners.reserve(m_configSnapshotListeners.size());
        for (const auto& [id, listener] : m_configSnapshotListeners) {
          listeners.push_back(listener);
        }
      }
      for (const auto& listener : listeners) {
        listener(previous, snapshot);
      }
    }

    [[nodiscard]] std::uint64_t addConfigSnapshotListener(ConfigSnapshotListener listener) {
      std::scoped_lock lock(m_mutex);
      const std::uint64_t id = m_nextConfigSnapshotListenerId++;
      m_configSnapshotListeners.emplace(id, std::move(listener));
      return id;
    }

    void removeConfigSnapshotListener(std::uint64_t id) {
      std::scoped_lock lock(m_mutex);
      m_configSnapshotListeners.erase(id);
    }

    std::shared_ptr<const toml::table> configSnapshot() const {
      std::scoped_lock lock(m_mutex);
      return m_configSnapshot;
    }

    // Latest text clipboard content, mirrored from ClipboardService on the
    // main thread so script bindings read it synchronously and race-free.
    void setClipboardText(std::optional<std::string> text) {
      std::scoped_lock lock(m_mutex);
      m_clipboardText = std::move(text);
    }

    std::optional<std::string> clipboardText() const {
      std::scoped_lock lock(m_mutex);
      return m_clipboardText;
    }

    // Clipboard history metadata in panel order (pinned first, then newest first), mirrored from ClipboardService on
    // the main thread whenever the history changes. Null while history retention is disabled, so a plugin can tell
    // "disabled" apart from "empty". The pointed-to list is immutable; bindings hold the shared_ptr while converting.
    void setClipboardHistory(std::shared_ptr<const std::vector<ScriptClipboardEntry>> entries) {
      std::scoped_lock lock(m_mutex);
      m_clipboardHistory = std::move(entries);
    }

    [[nodiscard]] std::shared_ptr<const std::vector<ScriptClipboardEntry>> clipboardHistory() const {
      std::scoped_lock lock(m_mutex);
      return m_clipboardHistory;
    }

    // Image source for ui.image clipboardEntry: a history entry id in, a data: URI decrypted in memory out, or
    // nullopt when history is disabled or the entry is gone or not an image. Main thread only (it reads
    // ClipboardService), which is where the reconciler runs, so it is not behind the mutex.
    using ClipboardImageSource = std::function<std::optional<std::string>(const std::string& entryId)>;
    void setClipboardImageSource(ClipboardImageSource source) { m_clipboardImageSource = std::move(source); }

    [[nodiscard]] std::optional<std::string> clipboardImage(const std::string& entryId) const {
      return m_clipboardImageSource ? m_clipboardImageSource(entryId) : std::nullopt;
    }

    // Merged, already-expanded calendar events, mirrored from CalendarService on the main thread
    // so script bindings read them synchronously and race-free, exactly like clipboard text above.
    // Null until the first successful sync, which lets a plugin tell "no events" apart from "not
    // synced yet". The pointed-to list is immutable; bindings hold the shared_ptr while converting.
    void setCalendarEvents(std::shared_ptr<const std::vector<ScriptCalendarEvent>> events) {
      std::scoped_lock lock(m_mutex);
      m_calendarEvents = std::move(events);
    }

    std::shared_ptr<const std::vector<ScriptCalendarEvent>> calendarEvents() const {
      std::scoped_lock lock(m_mutex);
      return m_calendarEvents;
    }

    // Active MPRIS player, mirrored from MprisService on the main thread on every player change and
    // position sample. Null while there is no active player or no MPRIS service.
    void setMediaPlayer(std::shared_ptr<const ScriptMediaPlayer> player) {
      std::scoped_lock lock(m_mutex);
      m_mediaPlayer = std::move(player);
    }

    std::shared_ptr<const ScriptMediaPlayer> mediaPlayer() const {
      std::scoped_lock lock(m_mutex);
      return m_mediaPlayer;
    }

    // Shell [shell].time_format / date_format: mirrored for noctalia.timeFormat() / dateFormat().
    void setTimeFormat(std::string format) {
      std::scoped_lock lock(m_mutex);
      m_timeFormat = std::move(format);
    }

    std::string timeFormat() const {
      std::scoped_lock lock(m_mutex);
      return m_timeFormat;
    }

    void setDateFormat(std::string format) {
      std::scoped_lock lock(m_mutex);
      m_dateFormat = std::move(format);
    }

    std::string dateFormat() const {
      std::scoped_lock lock(m_mutex);
      return m_dateFormat;
    }

    // Toggles the host wallpaper surface on an output. Wired to Wallpaper in Application;
    // invoked only on the main thread (from dispatchSideEffects).
    void setWallpaperEnabledHook(std::function<void(const std::string&, bool)> hook) {
      m_wallpaperEnabledHook = std::move(hook);
    }

    void invokeWallpaperEnabled(const std::string& connector, bool enabled) const {
      if (m_wallpaperEnabledHook) {
        m_wallpaperEnabledHook(connector, enabled);
      }
    }

    // Applies and persists a wallpaper image. Empty connector targets all outputs.
    // Wired to Wallpaper in Application; invoked only on the main thread.
    void setWallpaperHook(std::function<void(const std::string&, const std::string&)> hook) {
      m_wallpaperHook = std::move(hook);
    }

    void invokeSetWallpaper(const std::string& connector, const std::string& path) const {
      if (m_wallpaperHook) {
        m_wallpaperHook(connector, path);
      }
    }

    void setWallpaperMaskHook(SetWallpaperMaskHook hook) { m_wallpaperMaskHook = std::move(hook); }

    void invokeSetWallpaperMask(
        std::uint64_t ownerId, const std::string& outputName, const std::string& path, const std::string& wallpaperPath
    ) const {
      if (m_wallpaperMaskHook) {
        m_wallpaperMaskHook(ownerId, outputName, path, wallpaperPath);
      }
    }

    void setClearWallpaperMasksHook(ClearWallpaperMasksHook hook) { m_clearWallpaperMasksHook = std::move(hook); }

    ClearWallpaperMasksHook clearWallpaperMasksHook() const { return m_clearWallpaperMasksHook; }

    // The live system monitor, or nullptr when it is unavailable. Unlike the hooks around it this
    // is read straight from a script worker thread: SystemMonitorService::latest() is mutex-guarded
    // and returns a copy, so no main-thread marshalling is needed. The pointer itself is atomic
    // because it is published, and cleared on teardown, from the main thread.
    void setSystemMonitor(SystemMonitorService* monitor) noexcept {
      m_systemMonitor.store(monitor, std::memory_order_release);
    }

    SystemMonitorService* systemMonitor() const noexcept { return m_systemMonitor.load(std::memory_order_acquire); }

    // Toggles a host panel by id. Wired to PanelManager in Application; main thread only.
    void setTogglePanelHook(std::function<void(const std::string&)> hook) { m_togglePanelHook = std::move(hook); }

    void invokeTogglePanel(const std::string& panelId) const {
      if (m_togglePanelHook) {
        m_togglePanelHook(panelId);
      }
    }

    // Opens the settings window at a plugin's settings. Wired to PanelManager in Application;
    // main thread only.
    void setOpenPluginSettingsHook(std::function<void(const std::string&)> hook) {
      m_openPluginSettingsHook = std::move(hook);
    }

    void invokeOpenPluginSettings(const std::string& pluginId) const {
      if (m_openPluginSettingsHook) {
        m_openPluginSettingsHook(pluginId);
      }
    }

    void setLoadSoundHook(LoadSoundHook hook) { m_loadSoundHook = std::move(hook); }

    [[nodiscard]] std::optional<std::string>
    invokeLoadSound(std::uint64_t ownerId, const std::string& name, const std::string& path) const {
      if (!m_loadSoundHook) {
        return "sound playback is unavailable";
      }
      return m_loadSoundHook(ownerId, name, path);
    }

    void setPlaySoundHook(PlaySoundHook hook) { m_playSoundHook = std::move(hook); }

    void invokePlaySound(std::uint64_t ownerId, const std::string& name) const {
      if (m_playSoundHook) {
        m_playSoundHook(ownerId, name);
      }
    }

    void setUnloadPluginSoundsHook(UnloadPluginSoundsHook hook) { m_unloadPluginSoundsHook = std::move(hook); }

    UnloadPluginSoundsHook unloadPluginSoundsHook() const { return m_unloadPluginSoundsHook; }

    // noctalia.idle.watch()/unwatch(). Wired to PluginIdleWatches in Application; invoked only on
    // the main thread (from dispatchSideEffects). The release hook runs when a Luau host dies.
    void setIdleWatchHook(IdleWatchHook hook) { m_idleWatchHook = std::move(hook); }

    void invokeIdleWatch(
        std::uint64_t hostId, int watchId, std::uint32_t timeoutMs, bool ignoreInhibitors, IdleWatchDelivery delivery
    ) const {
      if (m_idleWatchHook) {
        m_idleWatchHook(hostId, watchId, timeoutMs, ignoreInhibitors, std::move(delivery));
      }
    }

    void setIdleUnwatchHook(IdleUnwatchHook hook) { m_idleUnwatchHook = std::move(hook); }

    void invokeIdleUnwatch(std::uint64_t hostId, int watchId) const {
      if (m_idleUnwatchHook) {
        m_idleUnwatchHook(hostId, watchId);
      }
    }

    void setReleaseIdleWatchesHook(ReleaseIdleWatchesHook hook) { m_releaseIdleWatchesHook = std::move(hook); }

    ReleaseIdleWatchesHook releaseIdleWatchesHook() const { return m_releaseIdleWatchesHook; }

    // noctalia.compositor.subscribe()/unsubscribe(). Wired to CompositorEventSubscriptions in Application; invoked
    // only on the main thread (from dispatchSideEffects). The release hook runs when a Luau host dies.
    void setCompositorSubscribeHook(CompositorSubscribeHook hook) { m_compositorSubscribeHook = std::move(hook); }

    void invokeCompositorSubscribe(
        std::uint64_t hostId, int subscriptionId, std::vector<std::string> events, CompositorEventDelivery delivery
    ) const {
      if (m_compositorSubscribeHook) {
        m_compositorSubscribeHook(hostId, subscriptionId, std::move(events), std::move(delivery));
      }
    }

    void setCompositorUnsubscribeHook(CompositorUnsubscribeHook hook) { m_compositorUnsubscribeHook = std::move(hook); }

    void invokeCompositorUnsubscribe(std::uint64_t hostId, int subscriptionId) const {
      if (m_compositorUnsubscribeHook) {
        m_compositorUnsubscribeHook(hostId, subscriptionId);
      }
    }

    void setReleaseCompositorSubscriptionsHook(ReleaseCompositorSubscriptionsHook hook) {
      m_releaseCompositorSubscriptionsHook = std::move(hook);
    }

    ReleaseCompositorSubscriptionsHook releaseCompositorSubscriptionsHook() const {
      return m_releaseCompositorSubscriptionsHook;
    }

    // noctalia.nightlight.state()/setEnabled()/toggle()/setForce()/toggleForce()/setTemperature()/watch().
    // The snapshot is published from GammaService on the main thread; actions are queued as side
    // effects so they run through the same runtime overrides as the bar widget and IPC.
    void setNightLightState(ScriptNightLightState state) {
      ScriptNightLightState current;
      {
        std::scoped_lock lock(m_mutex);
        if (m_nightLightState == state) {
          return;
        }
        m_nightLightState = state;
        current = std::move(state);
      }
      notifyNightLightWatches(current);
    }

    ScriptNightLightState nightLightState() const {
      std::scoped_lock lock(m_mutex);
      return m_nightLightState;
    }

    void setNightLightCommandHook(NightLightCommandHook hook) { m_nightLightCommandHook = std::move(hook); }

    void invokeNightLightCommand(ScriptNightLightCommand command, bool value) const {
      if (m_nightLightCommandHook) {
        m_nightLightCommandHook(command, value);
      }
    }

    // noctalia.nightlight.setTemperature(). Wired to GammaService in Application, which records the
    // setting host so the release hook, run when that host dies, clears only a temperature it still
    // owns. Main thread only (from dispatchSideEffects and deferred host teardown).
    void setNightLightTemperatureHook(NightLightTemperatureHook hook) { m_nightLightTemperatureHook = std::move(hook); }

    void invokeNightLightTemperature(std::uint64_t hostId, std::optional<int> kelvin) const {
      if (m_nightLightTemperatureHook) {
        m_nightLightTemperatureHook(hostId, kelvin);
      }
    }

    void setReleaseNightLightTemperatureHook(ReleaseNightLightTemperatureHook hook) {
      m_releaseNightLightTemperatureHook = std::move(hook);
    }

    ReleaseNightLightTemperatureHook releaseNightLightTemperatureHook() const {
      return m_releaseNightLightTemperatureHook;
    }

    void watchNightLight(std::uint64_t hostId, int watchId, NightLightWatchDelivery delivery) {
      ScriptNightLightState current;
      NightLightWatchDelivery initial = delivery;
      {
        std::scoped_lock lock(m_mutex);
        current = m_nightLightState;
        m_nightLightWatches[hostId][watchId] = std::move(delivery);
      }
      if (initial) {
        initial(current);
      }
    }

    void unwatchNightLight(std::uint64_t hostId, int watchId) {
      std::scoped_lock lock(m_mutex);
      const auto hostIt = m_nightLightWatches.find(hostId);
      if (hostIt == m_nightLightWatches.end()) {
        return;
      }
      hostIt->second.erase(watchId);
      if (hostIt->second.empty()) {
        m_nightLightWatches.erase(hostIt);
      }
    }

    void releaseNightLightWatches(std::uint64_t hostId) {
      std::scoped_lock lock(m_mutex);
      m_nightLightWatches.erase(hostId);
    }

    void notifyNightLightWatches(const ScriptNightLightState& state) const {
      std::vector<NightLightWatchDelivery> deliveries;
      {
        std::scoped_lock lock(m_mutex);
        for (const auto& [hostId, watches] : m_nightLightWatches) {
          (void)hostId;
          for (const auto& [watchId, delivery] : watches) {
            (void)watchId;
            deliveries.push_back(delivery);
          }
        }
      }
      for (const auto& delivery : deliveries) {
        delivery(state);
      }
    }

    // noctalia.layer.show()/hide()/configure(). Wired to PluginLayerHost in Application; main thread
    // only (from dispatchSideEffects).
    void setLayerCommandHook(LayerCommandHook hook) { m_layerCommandHook = std::move(hook); }

    void invokeLayerCommand(
        PluginLayerCommand command, const std::string& entryId, const PluginLayerConfigPatch& patch
    ) const {
      if (m_layerCommandHook) {
        m_layerCommandHook(command, entryId, patch);
      }
    }

    void setShowOsdHook(ShowOsdHook hook) { m_showOsdHook = std::move(hook); }

    void invokeShowOsd(
        const std::string& icon, const std::string& value, std::optional<double> progress, bool inactive
    ) const {
      if (m_showOsdHook) {
        m_showOsdHook(icon, value, progress, inactive);
      }
    }

  private:
    std::atomic<SystemMonitorService*> m_systemMonitor{nullptr};
    std::atomic<bool> m_darkMode{true};
    mutable std::mutex m_mutex;
    std::shared_ptr<const toml::table> m_configSnapshot;
    std::unordered_map<std::uint64_t, ConfigSnapshotListener> m_configSnapshotListeners;
    std::uint64_t m_nextConfigSnapshotListenerId = 1;
    std::string m_wallpaperDirectory;
    std::string m_timeFormat;
    std::string m_dateFormat;
    std::vector<ScriptOutputInfo> m_outputs;
    std::string m_focusedOutputName;
    std::unordered_map<std::string, std::string> m_wallpaperPaths;
    std::optional<std::string> m_clipboardText;
    std::shared_ptr<const std::vector<ScriptClipboardEntry>> m_clipboardHistory;
    ClipboardImageSource m_clipboardImageSource;
    std::shared_ptr<const std::vector<ScriptCalendarEvent>> m_calendarEvents;
    std::shared_ptr<const ScriptMediaPlayer> m_mediaPlayer;
    std::function<void(const std::string&, bool)> m_wallpaperEnabledHook;
    std::function<void(const std::string&, const std::string&)> m_wallpaperHook;
    SetWallpaperMaskHook m_wallpaperMaskHook;
    ClearWallpaperMasksHook m_clearWallpaperMasksHook;
    std::function<void(const std::string&)> m_togglePanelHook;
    std::function<void(const std::string&)> m_openPluginSettingsHook;
    LoadSoundHook m_loadSoundHook;
    PlaySoundHook m_playSoundHook;
    UnloadPluginSoundsHook m_unloadPluginSoundsHook;
    IdleWatchHook m_idleWatchHook;
    IdleUnwatchHook m_idleUnwatchHook;
    ReleaseIdleWatchesHook m_releaseIdleWatchesHook;
    CompositorSubscribeHook m_compositorSubscribeHook;
    CompositorUnsubscribeHook m_compositorUnsubscribeHook;
    ReleaseCompositorSubscriptionsHook m_releaseCompositorSubscriptionsHook;
    ScriptNightLightState m_nightLightState;
    std::unordered_map<std::uint64_t, std::unordered_map<int, NightLightWatchDelivery>> m_nightLightWatches;
    NightLightCommandHook m_nightLightCommandHook;
    NightLightTemperatureHook m_nightLightTemperatureHook;
    ReleaseNightLightTemperatureHook m_releaseNightLightTemperatureHook;
    LayerCommandHook m_layerCommandHook;
    ShowOsdHook m_showOsdHook;
  };

} // namespace scripting
