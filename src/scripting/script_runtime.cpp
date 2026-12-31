#include "scripting/script_runtime.h"

#include "core/deferred_call.h"
#include "core/log.h"
#include "i18n/i18n.h"
#include "net/url_open.h"
#include "notification/notifications.h"
#include "scripting/luau_host.h"
#include "scripting/plugin_bindings.h"
#include "scripting/plugin_id.h"
#include "scripting/plugin_state_store.h"
#include "scripting/script_api_context.h"
#include "scripting/script_worker_pool.h"
#include "scripting/ui_prelude.h"
#include "shell/wayland/clipboard_service.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace scripting {
  namespace {
    constexpr Logger kLog("script-runtime");
    constexpr std::size_t kMaxQueuedEvents = 64;
    std::atomic<int> g_shutdownSignal{0};

    // True when `path` resolves to the same value (or to nothing) in both snapshots.
    bool configValueEqual(const toml::table* previous, const toml::table* current, std::string_view path) {
      const toml::node* before = previous != nullptr ? previous->at_path(path).node() : nullptr;
      const toml::node* after = current != nullptr ? current->at_path(path).node() : nullptr;
      if (before == nullptr || after == nullptr) {
        return before == after;
      }
      return toml::node_view<const toml::node>(before) == toml::node_view<const toml::node>(after);
    }

    // Unique per-State id, used to tag and clean up this runtime's state-store watchers.
    std::uint64_t nextStateToken() {
      static std::atomic<std::uint64_t> counter{1};
      return counter.fetch_add(1, std::memory_order_relaxed);
    }

    // Per-call budgets, spent in worker-thread CPU time (see threadCpuTime() in
    // luau_host.cpp).
    constexpr auto kLoadBudget = std::chrono::milliseconds(100);
    // Regular plugin calls share one CPU ceiling regardless of their event source.
    constexpr auto kCallBudget = std::chrono::milliseconds(25);
    // Error/crash budget: too many timeouts or hard errors in a window marks the
    // runtime unhealthy, which stops feeding it events until the next reload.
    constexpr auto kTimeoutWindow = std::chrono::seconds(60);
    constexpr int kMaxConsecutiveTimeouts = 3;
    constexpr std::size_t kMaxTimeoutsPerWindow = 5;
    constexpr auto kCrashWindow = std::chrono::seconds(60);
    constexpr std::size_t kMaxHardErrorsPerWindow = 5;
    std::mutex g_pluginExitReasonsMutex;
    std::unordered_map<std::string, ScriptExitReason> g_pluginExitReasons;

    std::optional<ScriptExitReason> pluginExitReasonFor(std::string_view runtimeName) {
      const auto separator = runtimeName.find(':');
      if (separator == std::string_view::npos) {
        return std::nullopt;
      }
      std::scoped_lock lock(g_pluginExitReasonsMutex);
      const auto it = g_pluginExitReasons.find(std::string(runtimeName.substr(0, separator)));
      return it != g_pluginExitReasons.end() ? std::optional(it->second) : std::nullopt;
    }

    void mergePatch(ScriptPatch& dest, const ScriptPatch& src) {
      if (src.text.has_value()) {
        dest.text = src.text;
      }
      if (src.glyph.has_value()) {
        dest.glyph = src.glyph;
      }
      if (src.image.has_value()) {
        dest.image = src.image;
      }
      if (src.tooltip.has_value()) {
        dest.tooltip = src.tooltip;
      }
      if (src.fontFamily.has_value()) {
        dest.fontFamily = src.fontFamily;
      }
      if (src.fontBaseline.has_value()) {
        dest.fontBaseline = src.fontBaseline;
      }
      if (src.textColor.has_value()) {
        dest.textColor = src.textColor;
      }
      if (src.glyphColor.has_value()) {
        dest.glyphColor = src.glyphColor;
      }
      if (src.visible.has_value()) {
        dest.visible = src.visible;
      }
      if (src.updateIntervalMs.has_value()) {
        dest.updateIntervalMs = src.updateIntervalMs;
      }
      if (src.label.has_value()) {
        dest.label = src.label;
      }
      if (src.iconOn.has_value()) {
        dest.iconOn = src.iconOn;
      }
      if (src.iconOff.has_value()) {
        dest.iconOff = src.iconOff;
      }
      if (src.active.has_value()) {
        dest.active = src.active;
      }
      if (src.enabled.has_value()) {
        dest.enabled = src.enabled;
      }
      if (src.launcherResults.has_value()) {
        dest.launcherResults = src.launcherResults;
      }
      if (src.uiTree.has_value()) {
        dest.uiTree = src.uiTree;
      }
      if (src.wantsSecondTicks.has_value()) {
        dest.wantsSecondTicks = src.wantsSecondTicks;
      }
      if (src.needsFrameTick.has_value()) {
        dest.needsFrameTick = src.needsFrameTick;
      }
    }

    void mergeResult(ScriptResult& dest, const ScriptResult& src) {
      mergePatch(dest.patch, src.patch);
      dest.sideEffects.insert(dest.sideEffects.end(), src.sideEffects.begin(), src.sideEffects.end());
      dest.ok = dest.ok && src.ok;
      dest.timedOut = dest.timedOut || src.timedOut;
      if (!src.error.empty()) {
        dest.error = src.error;
      }
      if (src.hasOnIpcKnown) {
        dest.hasOnIpc = src.hasOnIpc;
        dest.hasOnIpcKnown = true;
      }
      if (src.modulePathsKnown) {
        dest.modulePathsKnown = true;
        dest.modulePaths = src.modulePaths;
      }
      dest.unhealthy = dest.unhealthy || src.unhealthy;
    }

    // Posts a plugin notification. Buttons route back through `actionHandler`, which is empty for a plain one.
    void showScriptNotification(const ScriptSideEffect& effect, InternalNotificationActionHandler actionHandler) {
      auto* manager = notify::instance();
      if (manager == nullptr) {
        return;
      }
      manager->addOrReplace(
          NotificationRequest{
              .appName = "Noctalia",
              .summary = effect.title,
              .body = effect.body,
              .urgency = effect.kind == ScriptSideEffectKind::NotifyError ? Urgency::Critical : Urgency::Normal,
              .origin = NotificationOrigin::Internal,
              .actions = effect.notificationActions,
              .actionHandler = std::move(actionHandler),
          }
      );
    }

    template <
        typename SoundLoadCompletion, typename AsyncFileCompletion, typename IdleDeliveryFactory,
        typename NightLightDeliveryFactory, typename CompositorDeliveryFactory,
        typename NotificationActionHandlerFactory>
    void dispatchSideEffects(
        const std::vector<ScriptSideEffect>& effects, ClipboardService* clipboard, ScriptApiContext& api,
        const ScriptRuntime::TogglePanelCallback& togglePanelCallback, const SoundLoadCompletion& soundLoadCompletion,
        const AsyncFileCompletion& asyncFileCompletion, const IdleDeliveryFactory& idleDelivery,
        const NightLightDeliveryFactory& nightLightDelivery, const CompositorDeliveryFactory& compositorDelivery,
        const NotificationActionHandlerFactory& notificationActionHandler
    ) {
      for (const auto& effect : effects) {
        switch (effect.kind) {
        case ScriptSideEffectKind::Log:
          kLog.info("{}", effect.title);
          break;
        case ScriptSideEffectKind::NotifyInfo:
        case ScriptSideEffectKind::NotifyError:
          showScriptNotification(
              effect,
              effect.notificationActions.empty() ? InternalNotificationActionHandler{}
                                                 : notificationActionHandler(effect.extra, effect.notificationContext)
          );
          break;
        case ScriptSideEffectKind::OpenPath:
          (void)net::openFile(effect.title, effect.extra);
          break;
        case ScriptSideEffectKind::RevealPath:
          (void)net::revealFile(effect.title, effect.extra);
          break;
        case ScriptSideEffectKind::CopyToClipboard:
          if (clipboard == nullptr || !clipboard->copyText(effect.title, effect.body)) {
            kLog.warn("scripted clipboard copy failed");
          }
          break;
        case ScriptSideEffectKind::SetWallpaperEnabled:
          api.invokeWallpaperEnabled(effect.title, effect.flag);
          break;
        case ScriptSideEffectKind::SetWallpaper:
          api.invokeSetWallpaper(effect.title, effect.body);
          break;
        case ScriptSideEffectKind::SetWallpaperMask:
          api.invokeSetWallpaperMask(effect.hostId, effect.title, effect.body, effect.extra);
          break;
        case ScriptSideEffectKind::TogglePanel:
          if (togglePanelCallback) {
            togglePanelCallback(effect.title);
          } else {
            api.invokeTogglePanel(effect.title);
          }
          break;
        case ScriptSideEffectKind::OpenPluginSettings:
          api.invokeOpenPluginSettings(effect.title);
          break;
        case ScriptSideEffectKind::LoadSound: {
          auto error = api.invokeLoadSound(effect.hostId, effect.title, effect.body);
          if (error.has_value()) {
            soundLoadCompletion(effect.hostId, effect.callbackRef, false, std::move(*error));
          } else {
            soundLoadCompletion(effect.hostId, effect.callbackRef, true, {});
          }
          break;
        }
        case ScriptSideEffectKind::ClipboardEntryText: {
          // Decrypting a payload touches ClipboardService, which belongs to the main thread; the text
          // travels back to the plugin through the async file callback.
          if (clipboard == nullptr || api.clipboardHistory() == nullptr) {
            asyncFileCompletion(effect.hostId, effect.callbackRef, false, {}, "clipboard history is disabled");
            break;
          }
          const auto index = clipboard->indexOfStorageId(effect.title);
          if (!index.has_value()) {
            asyncFileCompletion(effect.hostId, effect.callbackRef, false, {}, "no such clipboard entry");
            break;
          }
          if (!clipboard->history()[*index].hasTextPayload()) {
            asyncFileCompletion(effect.hostId, effect.callbackRef, false, {}, "clipboard entry is an image");
            break;
          }
          auto text = clipboard->entryText(*index);
          if (!text.has_value()) {
            asyncFileCompletion(effect.hostId, effect.callbackRef, false, {}, "cannot read clipboard entry");
            break;
          }
          asyncFileCompletion(effect.hostId, effect.callbackRef, true, std::move(*text), {});
          break;
        }
        case ScriptSideEffectKind::ClipboardCopyEntry: {
          // Same steps as choosing an entry in the clipboard panel: load the payload, move an unpinned entry
          // to the top, then own the selection again.
          const auto index = clipboard == nullptr || api.clipboardHistory() == nullptr
              ? std::nullopt
              : clipboard->indexOfStorageId(effect.title);
          if (!index.has_value() || !clipboard->ensureEntryLoaded(*index)) {
            kLog.warn("scripted clipboard entry copy failed: no such entry");
            break;
          }
          const ClipboardEntry entry = clipboard->history()[*index];
          if (!entry.pinned) {
            (void)clipboard->promoteEntry(*index);
          }
          if (!clipboard->copyEntry(entry)) {
            kLog.warn("scripted clipboard entry copy failed");
          }
          break;
        }
        case ScriptSideEffectKind::PlaySound:
          api.invokePlaySound(effect.hostId, effect.title);
          break;
        case ScriptSideEffectKind::IdleWatch:
          api.invokeIdleWatch(
              effect.hostId, effect.callbackRef, effect.timeoutMs, effect.flag,
              idleDelivery(effect.hostId, effect.callbackRef)
          );
          break;
        case ScriptSideEffectKind::IdleUnwatch:
          api.invokeIdleUnwatch(effect.hostId, effect.callbackRef);
          break;
        case ScriptSideEffectKind::LayerCommand:
          api.invokeLayerCommand(effect.layerCommand, effect.title, effect.layerPatch);
          break;
        case ScriptSideEffectKind::ShowOsd:
          api.invokeShowOsd(effect.title, effect.body, effect.number, effect.flag);
          break;
        case ScriptSideEffectKind::NightLightCommand:
          api.invokeNightLightCommand(effect.nightLightCommand, effect.flag);
          break;
        case ScriptSideEffectKind::NightLightWatch:
          api.watchNightLight(effect.hostId, effect.callbackRef, nightLightDelivery(effect.hostId, effect.callbackRef));
          break;
        case ScriptSideEffectKind::NightLightUnwatch:
          api.unwatchNightLight(effect.hostId, effect.callbackRef);
          break;
        case ScriptSideEffectKind::CompositorSubscribe:
          api.invokeCompositorSubscribe(
              effect.hostId, effect.callbackRef, effect.compositorEvents,
              compositorDelivery(effect.hostId, effect.callbackRef)
          );
          break;
        case ScriptSideEffectKind::CompositorUnsubscribe:
          api.invokeCompositorUnsubscribe(effect.hostId, effect.callbackRef);
          break;
        case ScriptSideEffectKind::NightLightTemperature:
          api.invokeNightLightTemperature(
              effect.hostId, effect.number.has_value() ? std::optional(static_cast<int>(*effect.number)) : std::nullopt
          );
          break;
        }
      }
    }

  } // namespace

  struct ScriptRuntime::State : public std::enable_shared_from_this<ScriptRuntime::State> {
    explicit State(
        std::string name, ScriptSettings widgetSettings, ScriptApiContext& api, std::filesystem::path dir,
        HttpClient* httpClientPtr, ClipboardService* clipboardService, TogglePanelCallback panelToggleCallback
    )
        : runtimeName(std::move(name)), settings(std::move(widgetSettings)), scriptApi(api), pluginDir(std::move(dir)),
          httpClient(httpClientPtr), clipboard(clipboardService), togglePanelCallback(std::move(panelToggleCallback)) {}

    mutable std::mutex mutex;
    std::condition_variable stopCv;
    std::string runtimeName;
    ScriptSettings settings;
    ScriptApiContext& scriptApi;
    std::filesystem::path pluginDir;
    HttpClient* httpClient = nullptr;
    const std::uint64_t stateToken = nextStateToken();
    std::deque<ScriptEvent> queue;
    std::unordered_map<SubscriberId, ScriptResultCallback> subscribers;
    std::unique_ptr<LuauHost> host;
    PluginBindingContext bindingContext;
    ClipboardService* clipboard = nullptr;
    TogglePanelCallback togglePanelCallback;
    SubscriberId nextSubscriberId = 1;
    std::uint64_t generation = 0;
    std::chrono::milliseconds updateInterval{250};
    std::chrono::steady_clock::time_point lastUpdateAccepted;
    std::vector<std::chrono::steady_clock::time_point> timeoutHistory;
    std::vector<std::chrono::steady_clock::time_point> errorHistory;
    // Modules already published to subscribers; a fresh host resets it to 0.
    std::size_t reportedModuleCount = 0;
    ScriptResult replayState;
    bool replayStateReady = false;
    bool scheduled = false;
    bool stopping = false;
    bool stopped = false;
    bool updateQueued = false;
    bool updateRunning = false;
    bool hasOnIpc = false;
    bool hasOnIpcKnown = false;
    bool hasOnActivate = false;
    bool hasOnActivateKnown = false;
    bool hasOnConfigChanged = false;
    bool hasOnConfigChangedKnown = false;
    bool hasOnScroll = false;
    bool hasOnScrollKnown = false;
    bool hasOnKey = false;
    bool hasOnKeyKnown = false;
    bool hasUpdate = false;
    bool hasUpdateKnown = false;
    bool unhealthy = false;
    int consecutiveTimeouts = 0;
    // Shell config paths the current load read via noctalia.getSetting. Written on the
    // worker thread, read on the main thread when the config snapshot changes.
    std::unordered_set<std::string> settingDependencies;
    // Last loaded source, so a getSetting dependency change can reload the script in place.
    std::string lastChunkName;
    std::string lastSource;
    std::uint64_t configListenerId = 0;

    // A shell config value this runtime read via getSetting changed: call onConfigChanged
    // when the script defines it, otherwise re-run the script from its last source.
    void onConfigSnapshotChanged(
        const std::shared_ptr<const toml::table>& previous, const std::shared_ptr<const toml::table>& current
    ) {
      ScriptEvent event;
      {
        std::scoped_lock lock(mutex);
        if (stopping || stopped) {
          return;
        }
        const bool changed = std::ranges::any_of(settingDependencies, [&](const std::string& path) {
          return !configValueEqual(previous.get(), current.get(), path);
        });
        if (!changed) {
          return;
        }
        if (hasOnConfigChangedKnown && hasOnConfigChanged) {
          event.kind = ScriptEventKind::SettingsChanged;
          event.budget = kCallBudget;
        } else {
          if (lastSource.empty()) {
            return;
          }
          event.kind = ScriptEventKind::Reload;
          event.chunkName = lastChunkName;
          event.source = lastSource;
          event.budget = kLoadBudget;
        }
      }
      kLog.info(
          "plugin {}: shell setting read via getSetting changed, {}", runtimeName,
          event.kind == ScriptEventKind::Reload ? "reloading" : "calling onConfigChanged"
      );
      enqueue(std::move(event));
    }

    SubscriberId subscribe(ScriptResultCallback callback) {
      if (!callback) {
        return 0;
      }
      SubscriberId id = 0;
      ScriptResult replay;
      bool hasReplay = false;
      {
        std::scoped_lock lock(mutex);
        id = nextSubscriberId++;
        subscribers[id] = std::move(callback);
        if (replayStateReady) {
          replay = replayState;
          hasReplay = true;
        }
      }

      if (!hasReplay) {
        return id;
      }

      auto self = shared_from_this();
      DeferredCall::callLater([self, id, replay = std::move(replay)] mutable {
        ScriptResultCallback subscriber;
        {
          std::scoped_lock replayLock(self->mutex);
          if (self->stopped || replay.generation != self->generation) {
            return;
          }
          auto it = self->subscribers.find(id);
          if (it == self->subscribers.end()) {
            return;
          }
          subscriber = it->second;
        }

        if (subscriber) {
          subscriber(std::move(replay));
        }
      });

      return id;
    }

    void unsubscribe(SubscriberId id) {
      std::scoped_lock lock(mutex);
      subscribers.erase(id);
    }

    void stop(int exitSignal, ScriptExitReason exitReason) {
      bool shouldSchedule = false;
      {
        std::scoped_lock lock(mutex);
        if (stopped) {
          return;
        }
        if (!stopping) {
          stopping = true;
          queue.clear();
          updateQueued = false;
          subscribers.clear();

          ScriptEvent event;
          event.kind = ScriptEventKind::Stop;
          event.generation = generation;
          event.exitSignal = exitSignal;
          event.exitReason = exitReason;
          queue.push_back(std::move(event));
          if (!scheduled) {
            scheduled = true;
            shouldSchedule = true;
          }
        }
      }

      if (shouldSchedule) {
        auto self = shared_from_this();
        ScriptWorkerPool::instance().post([self] { self->drain(); });
      }

      std::unique_lock lock(mutex);
      stopCv.wait(lock, [this] { return stopped; });
    }

    bool enqueue(ScriptEvent&& event) {
      bool shouldSchedule = false;
      {
        std::scoped_lock lock(mutex);
        if (stopped || stopping) {
          return false;
        }
        if (unhealthy
            && event.kind != ScriptEventKind::Reload
            && event.kind != ScriptEventKind::Load
            && event.kind != ScriptEventKind::SoundLoadResult
            && event.kind != ScriptEventKind::Stop) {
          return false;
        }

        // Supersede an already-queued coalescing CallArgs on the same stream
        // with the newer payload instead of appending. Bounds the queue to a
        // single pending event per stream (e.g. onAudioSpectrum at 60Hz), so a
        // slow script can never accumulate stale spectrum frames, and callbacks
        // sharing a stream stay in true order: the newest state wins.
        if (event.kind == ScriptEventKind::CallArgs && event.coalesce) {
          const auto existing = std::ranges::find_if(queue, [&event](const auto& queued) {
            return queued.kind == ScriptEventKind::CallArgs
                && queued.coalesce
                && queued.coalesceKey == event.coalesceKey;
          });
          if (existing != queue.end()) {
            event.generation = generation;
            *existing = std::move(event);
            return true;
          }
        }

        if (event.kind == ScriptEventKind::Update) {
          const auto now = std::chrono::steady_clock::now();
          if (updateQueued || updateRunning) {
            return true;
          }
          if (lastUpdateAccepted.time_since_epoch().count() != 0
              && now - lastUpdateAccepted
                  < std::max(updateInterval - std::chrono::milliseconds(5), std::chrono::milliseconds(1))) {
            return true;
          }
          updateQueued = true;
          lastUpdateAccepted = now;
        }

        if (queue.size() >= kMaxQueuedEvents && event.kind != ScriptEventKind::SoundLoadResult) {
          if (event.kind == ScriptEventKind::Update) {
            updateQueued = false;
            return false;
          }
          if (event.droppable) {
            return false;
          }
          const auto droppable = std::ranges::find_if(queue, [](const auto& queued) {
            return queued.kind == ScriptEventKind::Update || queued.droppable;
          });
          if (droppable != queue.end()) {
            if (droppable->kind == ScriptEventKind::Update) {
              updateQueued = false;
            }
            queue.erase(droppable);
          } else {
            return false;
          }
        }

        if (event.kind == ScriptEventKind::Load || event.kind == ScriptEventKind::Reload) {
          ++generation;
          event.generation = generation;
          queue.clear();
          updateQueued = false;
          updateRunning = false;
          lastUpdateAccepted = {};
          replayState = {};
          replayStateReady = false;
          unhealthy = false;
          consecutiveTimeouts = 0;
          timeoutHistory.clear();
          errorHistory.clear();
        } else {
          event.generation = generation;
        }

        queue.push_back(std::move(event));
        if (!scheduled) {
          scheduled = true;
          shouldSchedule = true;
        }
      }

      if (shouldSchedule) {
        auto self = shared_from_this();
        ScriptWorkerPool::instance().post([self] { self->drain(); });
      }
      return true;
    }

    void enqueueAsyncResult(std::uint64_t hostId, int callbackRef, process::RunResult result) {
      ScriptEvent event;
      event.kind = ScriptEventKind::AsyncCommandResult;
      event.hostId = hostId;
      event.callbackRef = callbackRef;
      event.commandResult = std::move(result);
      event.budget = kCallBudget;
      enqueue(std::move(event));
    }

    void enqueueAsyncFileResult(std::uint64_t hostId, int callbackRef, bool ok, std::string data, std::string error) {
      ScriptEvent event;
      event.kind = ScriptEventKind::AsyncFileResult;
      event.hostId = hostId;
      event.callbackRef = callbackRef;
      event.fileOk = ok;
      event.fileData = std::move(data);
      event.fileError = std::move(error);
      event.budget = kCallBudget;
      enqueue(std::move(event));
    }

    void enqueueAsyncProcessMatchResult(std::uint64_t hostId, int callbackRef, bool matched) {
      ScriptEvent event;
      event.kind = ScriptEventKind::AsyncProcessMatchResult;
      event.hostId = hostId;
      event.callbackRef = callbackRef;
      event.processMatchResult = matched;
      event.budget = kCallBudget;
      enqueue(std::move(event));
    }

    void enqueueAsyncHttpResult(
        std::uint64_t hostId, int callbackRef, bool ok, int status, std::string body, bool isDownload
    ) {
      ScriptEvent event;
      event.kind = ScriptEventKind::AsyncHttpResult;
      event.hostId = hostId;
      event.callbackRef = callbackRef;
      event.httpOk = ok;
      event.httpStatus = status;
      event.httpBody = std::move(body);
      event.httpIsDownload = isDownload;
      event.budget = kCallBudget;
      enqueue(std::move(event));
    }

    void enqueueSoundLoadResult(std::uint64_t hostId, int callbackRef, bool ok, std::string error) {
      ScriptEvent event;
      event.kind = ScriptEventKind::SoundLoadResult;
      event.hostId = hostId;
      event.callbackRef = callbackRef;
      event.soundLoadOk = ok;
      event.soundLoadError = std::move(error);
      event.budget = kCallBudget;
      enqueue(std::move(event));
    }

    void enqueueColorPickerResult(std::uint64_t hostId, int callbackRef, std::optional<std::string> color) {
      enqueue({
          .kind = ScriptEventKind::ColorPickerResult,
          .hostId = hostId,
          .callbackRef = callbackRef,
          .colorPickerResult = std::move(color),
          .budget = kCallBudget,
      });
    }

    void enqueueUmbrielActionResult(std::uint64_t hostId, int callbackRef, std::optional<std::string> error) {
      enqueue({
          .kind = ScriptEventKind::UmbrielActionResult,
          .hostId = hostId,
          .callbackRef = callbackRef,
          .umbrielActionError = std::move(error),
          .budget = kCallBudget,
      });
    }

    void enqueueStateWatchResult(int callbackRef, std::string json) {
      ScriptEvent event;
      event.kind = ScriptEventKind::StateWatchResult;
      event.callbackRef = callbackRef;
      event.stateJson = std::move(json);
      event.budget = kCallBudget;
      enqueue(std::move(event));
    }

    void enqueueIdleWatchResult(std::uint64_t hostId, int callbackRef, bool idle) {
      ScriptEvent event;
      event.kind = ScriptEventKind::IdleWatchResult;
      event.hostId = hostId;
      event.callbackRef = callbackRef;
      event.idle = idle;
      event.budget = kCallBudget;
      enqueue(std::move(event));
    }

    void enqueueNightLightWatchResult(std::uint64_t hostId, int callbackRef, scripting::ScriptNightLightState state) {
      ScriptEvent event;
      event.kind = ScriptEventKind::NightLightWatchResult;
      event.hostId = hostId;
      event.callbackRef = callbackRef;
      event.nightLightState = std::move(state);
      event.budget = kCallBudget;
      enqueue(std::move(event));
    }

    // A notification button click: calls the entry's onAction global by name, so it survives a hot reload.
    bool enqueueNotificationAction(std::string functionName, ScriptArgs args, std::string activationToken) {
      ScriptEvent event;
      event.kind = ScriptEventKind::CallArgs;
      event.functionName = std::move(functionName);
      event.args = std::move(args);
      event.snapshot.activationToken = std::move(activationToken);
      event.hostOriginated = true;
      event.budget = kCallBudget;
      event.coalesceKey = event.functionName;
      return enqueue(std::move(event));
    }

    bool enqueueCompositorEvent(
        std::uint64_t hostId, int callbackRef, std::string_view compositorEvent,
        std::shared_ptr<const compositors::CompositorEventPayload> data
    ) {
      ScriptEvent event;
      event.kind = ScriptEventKind::CompositorEvent;
      event.hostId = hostId;
      event.callbackRef = callbackRef;
      event.compositorEvent = std::string(compositorEvent);
      event.compositorEventData = std::move(data);
      event.budget = kCallBudget;
      return enqueue(std::move(event));
    }

    void enqueueStreamLine(std::uint64_t hostId, int callbackRef, std::string line) {
      ScriptEvent event;
      event.kind = ScriptEventKind::StreamLine;
      event.hostId = hostId;
      event.callbackRef = callbackRef;
      event.first = std::move(line);
      event.budget = kCallBudget;
      enqueue(std::move(event));
    }

    void
    enqueueHttpStreamEvent(std::uint64_t hostId, int streamKey, bool closed, std::string line, bool ok, int status) {
      ScriptEvent event;
      event.kind = closed ? ScriptEventKind::HttpStreamClosed : ScriptEventKind::HttpStreamLine;
      event.hostId = hostId;
      event.callbackRef = streamKey;
      event.first = std::move(line);
      event.httpOk = ok;
      event.httpStatus = status;
      event.budget = kCallBudget;
      enqueue(std::move(event));
    }

    void drain() {
      for (;;) {
        ScriptEvent event;
        {
          std::scoped_lock lock(mutex);
          if (queue.empty() || stopped) {
            scheduled = false;
            return;
          }
          event = std::move(queue.front());
          queue.pop_front();
          if (event.kind == ScriptEventKind::Update) {
            updateQueued = false;
            updateRunning = true;
          }
        }

        if (event.kind == ScriptEventKind::Stop) {
          teardownHost(event.exitSignal, event.exitReason);
          {
            std::scoped_lock lock(mutex);
            queue.clear();
            stopped = true;
            scheduled = false;
          }
          stopCv.notify_all();
          return;
        }

        auto result = processEvent(event);

        {
          std::scoped_lock lock(mutex);
          if (event.kind == ScriptEventKind::Update) {
            updateRunning = false;
          }
        }

        if (result.has_value()) {
          postResult(std::move(*result));
        }
      }
    }

    std::optional<ScriptResult> processEvent(const ScriptEvent& event) {
      if (event.kind == ScriptEventKind::Stop) {
        return std::nullopt;
      }

      if (event.kind == ScriptEventKind::Load || event.kind == ScriptEventKind::Reload) {
        return processLoad(event);
      }

      if (host == nullptr) {
        return std::nullopt;
      }

      if (event.kind == ScriptEventKind::AsyncCommandResult) {
        if (event.hostId != host->hostId() || !host->hasAsyncCommandCallback(event.callbackRef)) {
          return std::nullopt;
        }
        bindingContext.beginCallback();
        const bool ok = host->callAsyncCommandCallback(event.callbackRef, event.commandResult, event.budget);
        return collectResult(event, "async command callback", ok);
      }

      if (event.kind == ScriptEventKind::AsyncFileResult) {
        if (event.hostId != host->hostId() || !host->hasAsyncFileCallback(event.callbackRef)) {
          return std::nullopt;
        }
        bindingContext.beginCallback();
        const bool ok =
            host->callAsyncFileCallback(event.callbackRef, event.fileOk, event.fileData, event.fileError, event.budget);
        return collectResult(event, "async file callback", ok);
      }

      if (event.kind == ScriptEventKind::AsyncProcessMatchResult) {
        if (event.hostId != host->hostId() || !host->hasAsyncProcessMatchCallback(event.callbackRef)) {
          return std::nullopt;
        }
        bindingContext.beginCallback();
        const bool ok = host->callAsyncProcessMatchCallback(event.callbackRef, event.processMatchResult, event.budget);
        return collectResult(event, "process match callback", ok);
      }

      if (event.kind == ScriptEventKind::AsyncHttpResult) {
        if (event.hostId != host->hostId() || !host->hasAsyncHttpCallback(event.callbackRef)) {
          return std::nullopt;
        }
        bindingContext.beginCallback();
        const bool ok = event.httpIsDownload
            ? host->callAsyncDownloadCallback(event.callbackRef, event.httpOk, event.budget)
            : host->callAsyncHttpCallback(
                  event.callbackRef, event.httpOk, event.httpStatus, event.httpBody, event.budget
              );
        return collectResult(event, "http callback", ok);
      }

      if (event.kind == ScriptEventKind::SoundLoadResult) {
        if (event.hostId != host->hostId() || !host->hasSoundLoadCallback(event.callbackRef)) {
          return std::nullopt;
        }
        bindingContext.beginCallback();
        const bool ok =
            host->callSoundLoadCallback(event.callbackRef, event.soundLoadOk, event.soundLoadError, event.budget);
        return collectResult(event, "sound load callback", ok);
      }

      if (event.kind == ScriptEventKind::ColorPickerResult) {
        if (event.hostId != host->hostId() || !host->hasColorPickerCallback(event.callbackRef)) {
          return std::nullopt;
        }
        bindingContext.beginCallback();
        const bool ok = host->callColorPickerCallback(event.callbackRef, event.colorPickerResult, event.budget);
        return collectResult(event, "color picker callback", ok);
      }

      if (event.kind == ScriptEventKind::UmbrielActionResult) {
        if (event.hostId != host->hostId() || !host->hasUmbrielActionCallback(event.callbackRef)) {
          return std::nullopt;
        }
        bindingContext.beginCallback();
        const bool ok = host->callUmbrielActionCallback(event.callbackRef, event.umbrielActionError, event.budget);
        return collectResult(event, "umbriel action callback", ok);
      }

      if (event.kind == ScriptEventKind::StateWatchResult) {
        if (!host->hasStateWatchCallback(event.callbackRef)) {
          return std::nullopt;
        }
        bindingContext.beginCallback();
        const bool ok = host->callStateWatchCallback(event.callbackRef, event.stateJson, event.budget);
        return collectResult(event, "state watch callback", ok);
      }

      if (event.kind == ScriptEventKind::IdleWatchResult) {
        if (event.hostId != host->hostId() || !host->hasIdleWatchCallback(event.callbackRef)) {
          return std::nullopt;
        }
        bindingContext.beginCallback();
        const bool ok = host->callIdleWatchCallback(event.callbackRef, event.idle, event.budget);
        return collectResult(event, "idle watch callback", ok);
      }

      if (event.kind == ScriptEventKind::NightLightWatchResult) {
        if (event.hostId != host->hostId() || !host->hasNightLightWatchCallback(event.callbackRef)) {
          return std::nullopt;
        }
        bindingContext.beginCallback();
        const bool ok = host->callNightLightWatchCallback(event.callbackRef, event.nightLightState, event.budget);
        return collectResult(event, "night light watch callback", ok);
      }

      if (event.kind == ScriptEventKind::CompositorEvent) {
        if (event.hostId != host->hostId() || !host->hasCompositorSubscriptionCallback(event.callbackRef)) {
          return std::nullopt;
        }
        bindingContext.beginCallback();
        const bool ok = host->callCompositorEventCallback(
            event.callbackRef, event.compositorEvent, event.compositorEventData.get(), event.budget
        );
        return collectResult(event, "compositor event callback", ok);
      }

      if (event.kind == ScriptEventKind::StreamLine) {
        if (event.hostId != host->hostId() || !host->hasStreamCallback(event.callbackRef)) {
          return std::nullopt; // stale (reloaded host) or unregistered
        }
        bindingContext.beginCallback();
        const bool ok = host->callStreamCallback(event.callbackRef, event.first, event.budget);
        return collectResult(event, "stream callback", ok);
      }

      if (event.kind == ScriptEventKind::HttpStreamLine) {
        if (event.hostId != host->hostId() || !host->hasHttpStream(event.callbackRef)) {
          return std::nullopt; // stale (reloaded host) or stopped stream
        }
        bindingContext.beginCallback();
        const bool ok = host->callHttpStreamLineCallback(event.callbackRef, event.first, event.budget);
        return collectResult(event, "http stream callback", ok);
      }

      if (event.kind == ScriptEventKind::HttpStreamClosed) {
        if (event.hostId != host->hostId() || !host->hasHttpStream(event.callbackRef)) {
          return std::nullopt;
        }
        bindingContext.beginCallback();
        const bool ok =
            host->callHttpStreamCloseCallback(event.callbackRef, event.httpOk, event.httpStatus, event.budget);
        return collectResult(event, "http stream close callback", ok);
      }

      if (event.kind == ScriptEventKind::SettingsChanged) {
        // Swap the live snapshot first, so getConfig() returns the new values
        // both inside onConfigChanged and on the next update().
        if (event.newSettings.has_value()) {
          settings = *event.newSettings;
        }
        if (!host->hasGlobal("onConfigChanged")) {
          return std::nullopt;
        }
        bindingContext.beginCall(event.snapshot);
        const bool ok = host->callGlobalWithBudget("onConfigChanged", event.budget);
        return collectResult(event, "onConfigChanged", ok);
      }

      if (event.hostOriginated) {
        bindingContext.beginCallback();
        bindingContext.snapshot.activationToken = event.snapshot.activationToken;
      } else {
        bindingContext.beginCall(event.snapshot);
      }
      bool ok = false;
      switch (event.kind) {
      case ScriptEventKind::Update:
      case ScriptEventKind::Call:
        if (!host->hasGlobal(event.functionName.c_str())) {
          return std::nullopt;
        }
        ok = host->callGlobalWithBudget(event.functionName.c_str(), event.budget);
        break;
      case ScriptEventKind::CallArgs:
        if (!host->hasGlobal(event.functionName.c_str())) {
          return std::nullopt;
        }
        ok = host->callGlobalWithArgsAndBudget(event.functionName.c_str(), event.args, event.budget);
        break;
      default:
        break;
      }
      return collectResult(event, event.functionName, ok);
    }

    ScriptResult processLoad(const ScriptEvent& event) {
      teardownHost(0, ScriptExitReason::Reload);
      // The host requires a canonical entry id. Refuse the load loudly here rather than
      // letting the constructor throw on a worker thread.
      if (!isValidPluginEntryId(runtimeName)) {
        kLog.error("refusing to load '{}': not a canonical author/plugin:entry id", runtimeName);
        ScriptResult failed;
        failed.generation = generation;
        failed.ok = false;
        failed.error = "invalid entry id";
        failed.unhealthy = true;
        return failed;
      }

      host = std::make_unique<LuauHost>(scriptApi, runtimeName);
      reportedModuleCount = 0;
      {
        std::scoped_lock lock(mutex);
        settingDependencies.clear();
      }
      bindingContext.settings = &settings;
      bindingContext.host = host.get();
      bindingContext.ownerId = runtimeName;
      host->setPluginDir(pluginDir);
      host->setSettingReadRecorder([this](std::string_view path) {
        std::scoped_lock lock(mutex);
        settingDependencies.emplace(path);
      });
      host->loadTranslations();
      host->setHttpClient(httpClient);
      host->setScriptContext(&bindingContext);
      registerPluginBindings(host->state(), &bindingContext);

      std::weak_ptr<State> weak = shared_from_this();
      const std::string pluginId = runtimeName.substr(0, runtimeName.find(':'));
      const std::uint64_t token = stateToken;
      host->setStateWatchHandler([weak, pluginId, token](const std::string& key, int callbackRef) {
        PluginStateStore::instance().watch(pluginId, key, token, [weak, callbackRef](const std::string& json) {
          if (auto state = weak.lock()) {
            state->enqueueStateWatchResult(callbackRef, json);
          }
        });
      });
      host->setAsyncCommandResultHandler([weak](std::uint64_t hostId, int callbackRef, process::RunResult result) {
        if (auto state = weak.lock()) {
          state->enqueueAsyncResult(hostId, callbackRef, std::move(result));
        }
      });
      host->setAsyncFileResultHandler(
          [weak](std::uint64_t hostId, int callbackRef, bool ok, std::string data, std::string error) {
            if (auto state = weak.lock()) {
              state->enqueueAsyncFileResult(hostId, callbackRef, ok, std::move(data), std::move(error));
            }
          }
      );
      host->setAsyncProcessMatchResultHandler([weak](std::uint64_t hostId, int callbackRef, bool matched) {
        if (auto state = weak.lock()) {
          state->enqueueAsyncProcessMatchResult(hostId, callbackRef, matched);
        }
      });
      host->setAsyncHttpResultHandler(
          [weak](std::uint64_t hostId, int callbackRef, bool ok, int status, std::string body, bool isDownload) {
            if (auto state = weak.lock()) {
              state->enqueueAsyncHttpResult(hostId, callbackRef, ok, status, std::move(body), isDownload);
            }
          }
      );
      host->setColorPickerResultHandler(
          [weak](std::uint64_t hostId, int callbackRef, std::optional<std::string> color) {
            if (auto state = weak.lock()) {
              state->enqueueColorPickerResult(hostId, callbackRef, std::move(color));
            }
          }
      );
      host->setUmbrielActionResultHandler(
          [weak](std::uint64_t hostId, int callbackRef, std::optional<std::string> error) {
            if (auto state = weak.lock()) {
              state->enqueueUmbrielActionResult(hostId, callbackRef, std::move(error));
            }
          }
      );
      host->setStreamLineHandler([weak](std::uint64_t hostId, int callbackRef, std::string line) {
        if (auto state = weak.lock()) {
          state->enqueueStreamLine(hostId, callbackRef, std::move(line));
        }
      });
      host->setHttpStreamEventHandler(
          [weak](std::uint64_t hostId, int streamKey, bool closed, std::string line, bool ok, int status) {
            if (auto state = weak.lock()) {
              state->enqueueHttpStreamEvent(hostId, streamKey, closed, std::move(line), ok, status);
            }
          }
      );

      ScriptResult result;
      result.generation = event.generation;
      result.callbackName = "load";

      bindingContext.beginCall(event.snapshot);
      if (!host->exec("=ui-prelude", kUiPrelude)) {
        kLog.warn("plugin {}: failed to install ui prelude", runtimeName);
      }
      bool ok = host->loadString(event.chunkName, event.source) && host->run();
      mergeResult(result, collectResult(event, "load", ok));
      // A load with no modules must still publish an empty set, so a watcher drops
      // the dependencies of the previous revision.
      result.modulePathsKnown = true;

      if (ok) {
        ScriptEvent updateEvent = event;
        updateEvent.kind = ScriptEventKind::Update;
        updateEvent.functionName = "update";
        updateEvent.budget = kCallBudget;
        if (host->hasGlobal("update")) {
          bindingContext.beginCall(event.snapshot);
          ok = host->callGlobalWithBudget("update", kCallBudget);
          mergeResult(result, collectResult(updateEvent, "update", ok));
        }
      }

      result.hasOnIpc = host != nullptr && host->hasGlobal("onIpc");
      result.hasOnIpcKnown = true;
      const bool onActivatePresent = host != nullptr && host->hasGlobal("onActivate");
      const bool onConfigChangedPresent = host != nullptr && host->hasGlobal("onConfigChanged");
      const bool onScrollPresent = host != nullptr && host->hasGlobal("onScroll");
      const bool onKeyPresent = host != nullptr && host->hasGlobal("onKey");
      const bool updatePresent = host != nullptr && host->hasGlobal("update");
      {
        std::scoped_lock lock(mutex);
        hasOnIpc = result.hasOnIpc;
        hasOnIpcKnown = true;
        hasOnActivate = onActivatePresent;
        hasOnActivateKnown = true;
        hasOnConfigChanged = onConfigChangedPresent;
        hasOnConfigChangedKnown = true;
        hasOnScroll = onScrollPresent;
        hasOnScrollKnown = true;
        hasOnKey = onKeyPresent;
        hasOnKeyKnown = true;
        hasUpdate = updatePresent;
        hasUpdateKnown = true;
      }
      return result;
    }

    void teardownHost(int signal, ScriptExitReason exitReason = ScriptExitReason::Reload) {
      // Prevent old or newly registered watchers from outliving this VM.
      PluginStateStore::instance().removeWatchers(stateToken);
      if (host != nullptr && host->hasGlobal("onExit")) {
        bindingContext.beginCallback();
        const char* reason = "reload";
        switch (exitReason) {
        case ScriptExitReason::Reload:
          break;
        case ScriptExitReason::Disable:
          reason = "disable";
          break;
        case ScriptExitReason::Uninstall:
          reason = "uninstall";
          break;
        case ScriptExitReason::Shutdown:
          reason = "shutdown";
          break;
        }
        const ScriptArgs args{static_cast<double>(signal), std::string(reason)};
        host->callGlobalWithArgsAndBudget("onExit", args, kCallBudget);
      }
      PluginStateStore::instance().removeWatchers(stateToken);
      host.reset();
    }

    ScriptResult collectResult(const ScriptEvent& event, std::string_view callbackName, bool ok) {
      ScriptResult result;
      result.generation = event.generation;
      result.callbackName = std::string(callbackName);
      result.ok = ok;
      result.timedOut = host != nullptr && host->lastCallTimedOut();
      result.patch = bindingContext.patch;
      result.sideEffects = bindingContext.sideEffects;
      result.contextMenuRequest = bindingContext.contextMenuRequest;
      result.hasOnIpcKnown = false;
      if (!ok) {
        // The VM's own message names the failing chunk and line, which for a bad
        // require() is the whole diagnosis.
        result.error = "script callback failed";
        if (result.timedOut) {
          result.error = "script callback exceeded its CPU budget";
        } else if (host != nullptr && !host->lastError().empty()) {
          result.error = host->lastError();
        }
      }

      // require() can pull in a module from any callback, not just the load chunk,
      // so the dependency set is republished whenever it grows.
      if (host != nullptr && host->loadedModuleCount() != reportedModuleCount) {
        reportedModuleCount = host->loadedModuleCount();
        result.modulePathsKnown = true;
        result.modulePaths = host->loadedModulePaths();
      }

      if (result.patch.updateIntervalMs.has_value()) {
        std::scoped_lock lock(mutex);
        updateInterval = std::chrono::milliseconds(*result.patch.updateIntervalMs);
      }

      updateHealth(result);
      return result;
    }

    // Health verdict for a finished call. Two independent budgets feed `unhealthy`:
    // repeated CPU-budget overruns (a script that won't yield) and repeated hard
    // errors (a script that keeps throwing, including hitting the VM memory ceiling). When
    // either trips, the runtime is auto-disabled (enqueue() drops further events
    // until reload) and the user is notified once.
    void updateHealth(ScriptResult& result) {
      const char* reason = nullptr;
      {
        std::scoped_lock lock(mutex);
        const bool wasUnhealthy = unhealthy;
        const auto now = std::chrono::steady_clock::now();

        if (result.timedOut) {
          ++consecutiveTimeouts;
          timeoutHistory.push_back(now);
          std::erase_if(timeoutHistory, [now](const auto& ts) { return now - ts > kTimeoutWindow; });
          if (consecutiveTimeouts >= kMaxConsecutiveTimeouts || timeoutHistory.size() >= kMaxTimeoutsPerWindow) {
            unhealthy = true;
          }
        } else {
          consecutiveTimeouts = 0;
          if (!result.ok) {
            errorHistory.push_back(now);
            std::erase_if(errorHistory, [now](const auto& ts) { return now - ts > kCrashWindow; });
            if (errorHistory.size() >= kMaxHardErrorsPerWindow) {
              unhealthy = true;
            }
          }
        }

        result.unhealthy = unhealthy;
        if (unhealthy && !wasUnhealthy) {
          reason = result.timedOut ? "timeouts" : "errors";
        }
      }

      if (reason != nullptr) {
        notifyUnhealthy(reason);
      }
    }

    // Surface the auto-disable to the user. Runs on the main thread (notify is not
    // worker-thread safe); fired once per unhealthy episode.
    void notifyUnhealthy(std::string reason) {
      const std::string name = runtimeName;
      DeferredCall::callLater([name, reason = std::move(reason)] {
        const std::string bodyKey =
            reason == "timeouts" ? "plugins.auto-disabled.body-timeouts" : "plugins.auto-disabled.body-errors";
        notify::error("Noctalia", i18n::tr("plugins.auto-disabled.title"), i18n::tr(bodyKey, "plugin", name));
      });
    }

    void postResult(ScriptResult result) {
      auto self = shared_from_this();
      DeferredCall::callLater([self, result = std::move(result)] mutable { self->deliverResult(std::move(result)); });
    }

    void deliverResult(ScriptResult result) {
      std::vector<ScriptResultCallback> callbacks;
      {
        std::scoped_lock lock(mutex);
        if (result.generation != generation || stopped) {
          return;
        }

        if (replayState.generation != generation) {
          replayState = {};
          replayState.generation = generation;
        }

        mergePatch(replayState.patch, result.patch);
        replayState.hasOnIpcKnown = result.hasOnIpcKnown || replayState.hasOnIpcKnown;
        if (result.hasOnIpcKnown) {
          replayState.hasOnIpc = result.hasOnIpc;
        }
        if (result.modulePathsKnown) {
          replayState.modulePathsKnown = true;
          replayState.modulePaths = result.modulePaths;
        }
        replayState.unhealthy = result.unhealthy;
        replayState.ok = replayState.ok && result.ok;
        replayState.timedOut = replayState.timedOut || result.timedOut;
        replayState.error = result.error;
        replayState.callbackName = result.callbackName;
        replayState.sideEffects.clear();
        replayStateReady = !replayState.patch.empty() || replayState.hasOnIpcKnown || replayState.modulePathsKnown;

        callbacks.reserve(subscribers.size());
        for (const auto& [id, callback] : subscribers) {
          (void)id;
          callbacks.push_back(callback);
        }
      }

      std::weak_ptr<State> weak = weak_from_this();
      dispatchSideEffects(
          result.sideEffects, clipboard, scriptApi, togglePanelCallback,
          [weak](std::uint64_t hostId, int callbackRef, bool ok, std::string error) {
            if (auto state = weak.lock()) {
              state->enqueueSoundLoadResult(hostId, callbackRef, ok, std::move(error));
            }
          },
          [weak](std::uint64_t hostId, int callbackRef, bool ok, std::string data, std::string error) {
            if (auto state = weak.lock()) {
              state->enqueueAsyncFileResult(hostId, callbackRef, ok, std::move(data), std::move(error));
            }
          },
          [weak](std::uint64_t hostId, int callbackRef) {
            return [weak, hostId, callbackRef](bool idle) {
              if (auto state = weak.lock()) {
                state->enqueueIdleWatchResult(hostId, callbackRef, idle);
              }
            };
          },
          [weak](std::uint64_t hostId, int callbackRef) {
            return [weak, hostId, callbackRef](scripting::ScriptNightLightState state) {
              if (auto runtimeState = weak.lock()) {
                runtimeState->enqueueNightLightWatchResult(hostId, callbackRef, std::move(state));
              }
            };
          },
          [weak](std::uint64_t hostId, int callbackRef) {
            return [weak, hostId, callbackRef](
                       std::string_view compositorEvent, std::shared_ptr<const compositors::CompositorEventPayload> data
                   ) {
              // A runtime that is already gone has nothing to resync; its subscriptions are released with the host.
              auto runtimeState = weak.lock();
              return runtimeState == nullptr
                  || runtimeState->enqueueCompositorEvent(hostId, callbackRef, compositorEvent, std::move(data));
            };
          },
          [weak](std::string onAction, std::optional<ScriptArg> context) -> InternalNotificationActionHandler {
            return [weak, onAction = std::move(onAction),
                    context = std::move(context)](const std::string& actionKey, const std::string& activationToken) {
              auto runtimeState = weak.lock();
              if (runtimeState == nullptr) {
                return; // runtime stopped or plugin disabled: the click does nothing
              }
              ScriptArgs args{actionKey};
              if (context.has_value()) {
                args.push_back(*context);
              }
              (void)runtimeState->enqueueNotificationAction(onAction, std::move(args), activationToken);
            };
          }
      );
      for (const auto& effect : result.sideEffects) {
        if (effect.kind == ScriptSideEffectKind::CopyToClipboard) {
          result.copiedToClipboard = true;
          break;
        }
      }
      result.sideEffects.clear();

      for (auto& callback : callbacks) {
        if (callback) {
          callback(result);
        }
      }
    }
  };

  PluginExitReasonScope::PluginExitReasonScope(std::string_view pluginId, ScriptExitReason reason)
      : m_pluginId(pluginId) {
    std::scoped_lock lock(g_pluginExitReasonsMutex);
    if (const auto it = g_pluginExitReasons.find(m_pluginId); it != g_pluginExitReasons.end()) {
      m_previous = it->second;
    }
    g_pluginExitReasons[m_pluginId] = reason;
  }

  PluginExitReasonScope::~PluginExitReasonScope() {
    std::scoped_lock lock(g_pluginExitReasonsMutex);
    if (m_previous.has_value()) {
      g_pluginExitReasons[m_pluginId] = *m_previous;
    } else {
      g_pluginExitReasons.erase(m_pluginId);
    }
  }

  ScriptRuntime::ScriptRuntime(
      std::string runtimeName, ScriptSettings settings, ScriptApiContext& api, std::filesystem::path pluginDir,
      HttpClient* httpClient, ClipboardService* clipboard, TogglePanelCallback togglePanelCallback
  )
      : m_state(
            std::make_shared<State>(
                std::move(runtimeName), std::move(settings), api, std::move(pluginDir), httpClient, clipboard,
                std::move(togglePanelCallback)
            )
        ) {
    std::weak_ptr<State> weak = m_state;
    m_state->configListenerId = api.addConfigSnapshotListener(
        [weak](const std::shared_ptr<const toml::table>& previous, const std::shared_ptr<const toml::table>& current) {
          if (auto state = weak.lock()) {
            state->onConfigSnapshotChanged(previous, current);
          }
        }
    );
  }

  ScriptRuntime::~ScriptRuntime() {
    if (m_state != nullptr) {
      m_state->scriptApi.removeConfigSnapshotListener(m_state->configListenerId);
    }
    stop();
  }

  ScriptRuntime::SubscriberId ScriptRuntime::subscribe(ScriptResultCallback callback) {
    return m_state != nullptr ? m_state->subscribe(std::move(callback)) : 0;
  }

  void ScriptRuntime::unsubscribe(SubscriberId id) {
    if (m_state != nullptr) {
      m_state->unsubscribe(id);
    }
  }

  void ScriptRuntime::stop(ScriptExitReason exitReason) {
    if (m_state != nullptr) {
      const int signal = g_shutdownSignal.load(std::memory_order_relaxed);
      if (signal != 0) {
        exitReason = ScriptExitReason::Shutdown;
      } else if (exitReason == ScriptExitReason::Reload) {
        exitReason = pluginExitReasonFor(m_state->runtimeName).value_or(ScriptExitReason::Reload);
      }
      m_state->stop(signal, exitReason);
    }
  }

  void ScriptRuntime::setShutdownSignal(int signal) noexcept {
    g_shutdownSignal.store(signal, std::memory_order_relaxed);
  }

  void ScriptRuntime::start(std::string chunkName, std::string source, ScriptSnapshot snapshot) {
    reload(std::move(chunkName), std::move(source), std::move(snapshot));
  }

  void ScriptRuntime::reload(std::string chunkName, std::string source, ScriptSnapshot snapshot) {
    if (m_state == nullptr) {
      return;
    }
    {
      std::scoped_lock lock(m_state->mutex);
      m_state->lastChunkName = chunkName;
      m_state->lastSource = source;
    }
    ScriptEvent event;
    event.kind = ScriptEventKind::Reload;
    event.chunkName = std::move(chunkName);
    event.source = std::move(source);
    event.snapshot = std::move(snapshot);
    event.budget = kLoadBudget;
    m_state->enqueue(std::move(event));
  }

  bool ScriptRuntime::enqueueUpdate(ScriptSnapshot snapshot) {
    ScriptEvent event;
    event.kind = ScriptEventKind::Update;
    event.functionName = "update";
    event.snapshot = std::move(snapshot);
    event.budget = kCallBudget;
    return m_state != nullptr && m_state->enqueue(std::move(event));
  }

  bool ScriptRuntime::enqueueCall(std::string functionName, ScriptSnapshot snapshot) {
    ScriptEvent event;
    event.kind = ScriptEventKind::Call;
    event.functionName = std::move(functionName);
    event.snapshot = std::move(snapshot);
    event.budget = kCallBudget;
    return m_state != nullptr && m_state->enqueue(std::move(event));
  }

  bool ScriptRuntime::enqueueCallArgs(
      std::string functionName, ScriptArgs args, ScriptSnapshot snapshot, ScriptCallOptions options
  ) {
    ScriptEvent event;
    event.kind = ScriptEventKind::CallArgs;
    event.functionName = std::move(functionName);
    event.args = std::move(args);
    event.snapshot = std::move(snapshot);
    event.budget = kCallBudget;
    event.coalesce = options.coalesce;
    event.coalesceKey = options.coalesceKey.empty() ? event.functionName : std::move(options.coalesceKey);
    event.droppable = options.droppable;
    return m_state != nullptr && m_state->enqueue(std::move(event));
  }

  bool ScriptRuntime::enqueueCallBool(std::string functionName, bool value, ScriptSnapshot snapshot) {
    // Hover-style state echoes: a queue-full drop only loses an edge the next
    // event supersedes anyway.
    return enqueueCallArgs(std::move(functionName), {value}, std::move(snapshot), {.droppable = true});
  }

  bool ScriptRuntime::enqueueCallStrings(
      std::string functionName, std::string first, std::string second, ScriptSnapshot snapshot, bool coalesce,
      std::string coalesceKey
  ) {
    return enqueueCallArgs(
        std::move(functionName), {std::move(first), std::move(second)}, std::move(snapshot),
        {.coalesce = coalesce, .coalesceKey = std::move(coalesceKey)}
    );
  }

  bool ScriptRuntime::enqueueSettingsChanged(ScriptSettings newSettings, ScriptSnapshot snapshot) {
    return m_state != nullptr
        && m_state->enqueue({
            .kind = ScriptEventKind::SettingsChanged,
            .newSettings = std::move(newSettings),
            .snapshot = std::move(snapshot),
            .budget = kCallBudget,
        });
  }

  bool ScriptRuntime::hasOnIpc() const {
    if (m_state == nullptr) {
      return false;
    }
    std::scoped_lock lock(m_state->mutex);
    return m_state->hasOnIpcKnown && m_state->hasOnIpc;
  }

  bool ScriptRuntime::hasOnActivate() const {
    if (m_state == nullptr) {
      return false;
    }
    std::scoped_lock lock(m_state->mutex);
    return m_state->hasOnActivateKnown && m_state->hasOnActivate;
  }

  bool ScriptRuntime::hasOnConfigChanged() const {
    if (m_state == nullptr) {
      return false;
    }
    std::scoped_lock lock(m_state->mutex);
    return m_state->hasOnConfigChangedKnown && m_state->hasOnConfigChanged;
  }

  bool ScriptRuntime::hasOnScroll() const {
    if (m_state == nullptr) {
      return false;
    }
    std::scoped_lock lock(m_state->mutex);
    return m_state->hasOnScrollKnown && m_state->hasOnScroll;
  }

  bool ScriptRuntime::hasOnKey() const {
    if (m_state == nullptr) {
      return false;
    }
    std::scoped_lock lock(m_state->mutex);
    return m_state->hasOnKeyKnown && m_state->hasOnKey;
  }

  bool ScriptRuntime::loadedWithoutUpdate() const {
    if (m_state == nullptr) {
      return false;
    }
    std::scoped_lock lock(m_state->mutex);
    return m_state->hasUpdateKnown && !m_state->hasUpdate;
  }

  bool ScriptRuntime::unhealthy() const {
    if (m_state == nullptr) {
      return true;
    }
    std::scoped_lock lock(m_state->mutex);
    return m_state->unhealthy;
  }

} // namespace scripting
