#include "app/main_loop.h"
#include "application.h"
#include "application_internal.h"
#include "cli/schema_msg.h"
#include "config/config_types.h"
#include "core/log.h"
#include "dbus/bluetooth/bluetooth_service.h"
#include "dbus/mpris/mpris_service.h"
#include "dbus/network/inetwork_service.h"
#include "dbus/notification/kde_notification_client.h"
#include "dbus/notification/notification_service.h"
#include "dbus/power/power_profiles_service.h"
#include "debug/debug_service.h"
#include "ipc/ipc_arg_parse.h"
#include "launcher/app_provider.h"
#include "launcher/dmenu_provider.h"
#include "launcher/emoji_provider.h"
#include "launcher/math_provider.h"
#include "launcher/plugin_launcher_provider.h"
#include "launcher/session_provider.h"
#include "launcher/wallpaper_provider.h"
#include "launcher/window_provider.h"
#include "pipewire/pipewire_service.h"
#include "pipewire/pipewire_spectrum.h"
#include "scripting/plugin_ipc.h"
#include "scripting/plugin_runtime_context.h"
#include "shell/clipboard/clipboard_panel.h"
#include "shell/control_center/control_center_panel.h"
#include "shell/greeter/greeter_appearance_sync.h"
#include "shell/launcher/launcher_panel.h"
#include "shell/panel/plugin_panel.h"
#include "shell/polkit/polkit_panel.h"
#include "shell/session/session_ipc.h"
#include "shell/session/session_panel.h"
#include "shell/setup_wizard/setup_wizard_panel.h"
#include "shell/tooltip/tooltip_manager.h"
#include "shell/tray/tray_drawer_panel.h"
#include "shell/wallpaper/panel/wallpaper_panel.h"
#include "system/brightness_service.h"
#include "system/easyeffects_service.h"
#include "system/keyboard_backlight_service.h"
#include "system/process.h"
#include "util/string_utils.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <limits>
#include <nlohmann/json.hpp>
#include <optional>
#include <ranges>
#include <string_view>
#include <utility>

namespace {
  constexpr Logger kLog("app");
} // namespace

void Application::initIpc() {
  if (m_ipcService.start()) {
    kLog.info("IPC socket at {}", m_ipcService.socketPath());
  } else {
    kLog.warn("IPC disabled: could not bind socket");
  }

  m_dmenuIpc.setLauncherPanel(m_launcherPanel);
  m_dmenuIpc.setPanelManager(&m_panelManager);
  m_dmenuIpc.start();

  m_ipcService.bind(
      noctalia::cli::msg::status,
      [this](const std::string&) -> std::string {
        const bool panelOpen = m_panelManager.isOpen();
        std::string json = "{\n";
        json += "  \"barVisible\": ";
        json += m_bar.isVisible() ? "true" : "false";
        json += ",\n  \"panelOpen\": ";
        json += panelOpen ? "true" : "false";
        json += ",\n  \"activePanelId\": ";
        json += panelOpen ? ("\"" + m_panelManager.activePanelId() + "\"") : "null";
        json += ",\n  \"locked\": ";
        json += m_lockScreen.isActive() ? "true" : "false";
        json += "\n}\n";
        return json;
      },
      IpcService::HandlerOptions{.actionEditorVisibility = IpcService::ActionEditorVisibility::Hidden}
  );

  m_ipcService.bind(
      noctalia::cli::msg::logLevelSet,
      [](const std::string& args) -> std::string {
        const auto parts = noctalia::ipc::splitWords(args);
        if (parts.size() != 1) {
          return "error: log-level-set requires <debug|info|warn|error>\n";
        }

        const auto level = parseLogLevel(parts[0]);
        if (!level.has_value()) {
          return "error: invalid log level (use debug, info, warn, or error)\n";
        }

        setLogLevel(*level);
        kLog.info("log level set to {}", logLevelName(*level));
        return "ok\n";
      },
      IpcService::HandlerOptions{.actionEditorVisibility = IpcService::ActionEditorVisibility::Hidden}
  );

  m_ipcService.bind(
      noctalia::cli::msg::logLevelStatus,
      [](const std::string&) -> std::string { return std::string(logLevelName(currentLogLevel())) + "\n"; },
      IpcService::HandlerOptions{.actionEditorVisibility = IpcService::ActionEditorVisibility::Hidden}
  );

  auto applyNotificationDnd = [this](bool enabled) {
    m_notificationManager.setDoNotDisturb(enabled);
    m_bar.refresh();
    if (m_panelManager.isOpenPanel("control-center")) {
      m_panelManager.refresh();
    }
  };

  m_ipcService.bind(
      noctalia::cli::msg::notificationDndSet, [this, applyNotificationDnd](const std::string& args) -> std::string {
        const auto parts = noctalia::ipc::splitWords(args);
        if (parts.size() != 1) {
          return "error: notification-dnd-set requires <on|off|true|false|1|0>\n";
        }
        const std::string& value = parts[0];
        std::optional<bool> nextState;
        if (value == "on" || value == "true" || value == "1") {
          nextState = true;
        } else if (value == "off" || value == "false" || value == "0") {
          nextState = false;
        } else {
          return "error: invalid value (use on/off, true/false, 1/0)\n";
        }

        const bool currentState = m_notificationManager.doNotDisturb();
        if (currentState == *nextState) {
          return "ok\n";
        }
        applyNotificationDnd(*nextState);
        m_osdOverlay.show(dndOsdContent(*nextState));
        return "ok\n";
      }
  );

  m_ipcService.bind(
      noctalia::cli::msg::notificationDndToggle, [this, applyNotificationDnd](const std::string&) -> std::string {
        const bool nextState = !m_notificationManager.doNotDisturb();
        applyNotificationDnd(nextState);
        m_osdOverlay.show(dndOsdContent(nextState));
        return "ok\n";
      }
  );

  m_ipcService.bind(
      noctalia::cli::msg::notificationDndStatus,
      [this](const std::string&) -> std::string { return m_notificationManager.doNotDisturb() ? "on\n" : "off\n"; },
      IpcService::HandlerOptions{.actionEditorVisibility = IpcService::ActionEditorVisibility::Hidden}
  );

  m_ipcService.bind(noctalia::cli::msg::notificationClearActive, [this](const std::string&) -> std::string {
    std::vector<uint32_t> activeIds;
    activeIds.reserve(m_notificationManager.all().size());
    for (const auto& notification : m_notificationManager.all()) {
      activeIds.push_back(notification.id);
    }
    for (const uint32_t id : activeIds) {
      m_notificationManager.close(id, CloseReason::Dismissed);
    }
    if (m_panelManager.isOpenPanel("control-center")) {
      m_panelManager.refresh();
    }
    return "ok\n";
  });

  m_ipcService.bind(noctalia::cli::msg::notificationInvokeLatest, [this](const std::string&) -> std::string {
    // Mirror the toast left-click behavior for the most recent active notification:
    // invoke its "default" action so the source application raises/focuses its window.
    // all() stores notifications oldest-first (push_back), so iterate in reverse for newest.
    const auto& notifications = m_notificationManager.all();
    for (const auto& notification : std::views::reverse(notifications)) {
      const auto& actions = notification.actions; // pairs: [key, label, ...]; "default" must be first.
      if (actions.size() >= 2 && actions[0] == "default") {
        if (!m_notificationManager.invokeAction(notification.id, "default", true)) {
          return "error: invokeAction failed\n";
        }
        if (m_panelManager.isOpenPanel("control-center")) {
          m_panelManager.refresh();
        }
        return "ok\n";
      }
    }
    return "ok\n"; // No active notification carries a default action; nothing to do.
  });

  m_ipcService.bind(noctalia::cli::msg::notificationClearHistory, [this](const std::string&) -> std::string {
    m_notificationManager.clearHistory();
    if (m_panelManager.isOpenPanel("control-center")) {
      m_panelManager.refresh();
    }
    return "ok\n";
  });

  m_ipcService.bind(noctalia::cli::msg::notificationShow, [this](const std::string& args) -> std::string {
    const std::string input = StringUtils::trim(args);
    if (input.empty()) {
      return "error: notification-show requires <summary> or <json-payload>\n";
    }

    std::string appName = "Noctalia";
    std::string summary;
    std::string body;
    Urgency urgency = Urgency::Normal;
    int32_t timeoutMs = kDefaultNotificationTimeout;
    std::optional<std::string> icon;
    std::optional<std::string> category;
    std::optional<std::string> desktopEntry;

    auto parseUrgency = [](const std::string& value, Urgency& outUrgency) -> bool {
      if (value == "low") {
        outUrgency = Urgency::Low;
        return true;
      }
      if (value == "normal") {
        outUrgency = Urgency::Normal;
        return true;
      }
      if (value == "critical") {
        outUrgency = Urgency::Critical;
        return true;
      }
      return false;
    };

    if (!input.empty() && input.front() == '{') {
      const nlohmann::json payload = nlohmann::json::parse(input, nullptr, false);
      if (payload.is_discarded() || !payload.is_object()) {
        return "error: notification-show JSON payload must be an object\n";
      }

      if (const auto it = payload.find("app_name"); it != payload.end()) {
        if (!it->is_string()) {
          return "error: notification-show field 'app_name' must be a string\n";
        }
        appName = it->get<std::string>();
      }

      if (const auto it = payload.find("summary"); it != payload.end()) {
        if (!it->is_string()) {
          return "error: notification-show field 'summary' must be a string\n";
        }
        summary = it->get<std::string>();
      }

      if (const auto it = payload.find("body"); it != payload.end()) {
        if (!it->is_string()) {
          return "error: notification-show field 'body' must be a string\n";
        }
        body = it->get<std::string>();
      }

      if (const auto it = payload.find("urgency"); it != payload.end()) {
        if (!it->is_string()) {
          return "error: notification-show field 'urgency' must be low, normal, or critical\n";
        }
        const std::string urgencyValue = StringUtils::toLower(it->get<std::string>());
        if (!parseUrgency(urgencyValue, urgency)) {
          return "error: notification-show field 'urgency' must be low, normal, or critical\n";
        }
      }

      if (const auto it = payload.find("timeout_ms"); it != payload.end()) {
        if (!it->is_number_integer()) {
          return "error: notification-show field 'timeout_ms' must be an integer\n";
        }
        const auto timeoutValue = it->get<std::int64_t>();
        if (timeoutValue < 0 || timeoutValue > std::numeric_limits<std::int32_t>::max()) {
          return "error: notification-show field 'timeout_ms' must be between 0 and 2147483647\n";
        }
        timeoutMs = static_cast<std::int32_t>(timeoutValue);
      }

      if (const auto it = payload.find("icon"); it != payload.end()) {
        if (!it->is_string()) {
          return "error: notification-show field 'icon' must be a string\n";
        }
        icon = it->get<std::string>();
      }

      if (const auto it = payload.find("category"); it != payload.end()) {
        if (!it->is_string()) {
          return "error: notification-show field 'category' must be a string\n";
        }
        category = it->get<std::string>();
      }

      if (const auto it = payload.find("desktop_entry"); it != payload.end()) {
        if (!it->is_string()) {
          return "error: notification-show field 'desktop_entry' must be a string\n";
        }
        desktopEntry = it->get<std::string>();
      }
    } else {
      constexpr std::string_view kBodyDelimiter = " -- ";
      const std::size_t delimiterPos = input.find(kBodyDelimiter);
      if (delimiterPos == std::string::npos) {
        summary = input;
      } else {
        summary = StringUtils::trim(input.substr(0, delimiterPos));
        body = StringUtils::trim(input.substr(delimiterPos + kBodyDelimiter.size()));
      }
    }

    summary = StringUtils::trim(summary);
    if (summary.empty()) {
      return "error: notification-show requires a non-empty summary\n";
    }

    if (icon.has_value()) {
      const std::string& iconValue = *icon;
      const bool hasExplicitPrefix = iconValue.starts_with("noctalia-glyph:");
      const bool looksLikePath = iconValue.starts_with('/') || iconValue.starts_with("~/") || iconValue.contains('/');
      const bool looksLikeFileUri = iconValue.starts_with("file:");
      const bool looksLikeRemoteUrl = iconValue.starts_with("http://") || iconValue.starts_with("https://");
      if (!hasExplicitPrefix && !looksLikePath && !looksLikeFileUri && !looksLikeRemoteUrl) {
        icon = "noctalia-glyph:" + iconValue;
      }
    }

    m_notificationManager.addInternal(
        std::move(appName), std::move(summary), std::move(body), urgency, timeoutMs, std::move(icon), std::nullopt,
        std::move(category), std::move(desktopEntry)
    );
    return "ok\n";
  });

  m_ipcService.bind(noctalia::cli::msg::clipboardClear, [this](const std::string&) -> std::string {
    // Pinned entries survive; with nothing pinned this clears the whole history.
    m_clipboardService.clearUnpinnedHistory();
    return "ok\n";
  });

  m_ipcService.bind(noctalia::cli::msg::clipboardCopy, [this](const std::string& args) -> std::string {
    if (args.empty()) {
      return "error: clipboard-copy requires <text>\n";
    }
    if (!m_clipboardService.copyText(args)) {
      return "error: failed to set the clipboard selection\n";
    }
    return "ok\n";
  });

  // History dump for scripts (#3947). The list carries metadata and the short preview only, so it
  // never decrypts payloads; clipboard-get decrypts the one entry asked for.
  m_ipcService.bind(
      noctalia::cli::msg::clipboardList,
      [this](const std::string&) -> std::string {
        if (!m_configService.config().shell.clipboardEnabled) {
          return "error: clipboard history is disabled\n";
        }
        nlohmann::json entries = nlohmann::json::array();
        const auto& history = m_clipboardService.history();
        for (std::size_t i = 0; i < history.size(); ++i) {
          const ClipboardEntry& entry = history[i];
          entries.push_back({
              {"index", i},
              {"id", entry.storageId},
              {"mime", entry.dataMimeType},
              {"bytes", entry.byteSize},
              {"image", !entry.hasTextPayload()},
              {"pinned", entry.pinned},
              {"capturedAtMs",
               std::chrono::duration_cast<std::chrono::milliseconds>(entry.capturedAt.time_since_epoch()).count()},
              {"preview", entry.hasTextPayload() ? entry.textPreview : std::string{}},
          });
        }
        // Previews are cut on a UTF-8 boundary, but payloads from arbitrary apps are not guaranteed
        // to be valid UTF-8: replace rather than throw.
        return entries.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
      },
      IpcService::HandlerOptions{.actionEditorVisibility = IpcService::ActionEditorVisibility::Hidden}
  );

  m_ipcService.bind(
      noctalia::cli::msg::clipboardGet, // The response is the entry payload itself, so it carries no trailing newline.
      [this](const std::string& args) -> std::string {
        if (!m_configService.config().shell.clipboardEnabled) {
          return "error: clipboard history is disabled\n";
        }
        const std::string key = StringUtils::trim(args);
        if (key.empty()) {
          return "error: clipboard-get requires <entry>\n";
        }
        std::optional<std::size_t> index;
        if (std::ranges::all_of(key, [](unsigned char ch) { return std::isdigit(ch) != 0; })) {
          std::size_t parsed = 0;
          const auto [end, ec] = std::from_chars(key.data(), key.data() + key.size(), parsed);
          if (ec == std::errc{} && end == key.data() + key.size()) {
            index = parsed;
          }
        } else {
          index = m_clipboardService.indexOfStorageId(key);
        }
        if (!index.has_value() || *index >= m_clipboardService.history().size()) {
          return "error: no clipboard entry " + key + "\n";
        }
        if (!m_clipboardService.history()[*index].hasTextPayload()) {
          return "error: clipboard entry " + key + " is an image\n";
        }
        auto text = m_clipboardService.entryText(*index);
        if (!text.has_value()) {
          return "error: failed to read clipboard entry " + key + "\n";
        }
        return std::move(*text);
      },
      IpcService::HandlerOptions{.actionEditorVisibility = IpcService::ActionEditorVisibility::Hidden}
  );

  m_ipcService.bind(
      noctalia::cli::msg::clipboardText, // The response is the clipboard payload itself, so it carries no trailing
                                         // newline.
      [this](const std::string&) -> std::string { return m_clipboardService.clipboardText().value_or(""); },
      IpcService::HandlerOptions{.actionEditorVisibility = IpcService::ActionEditorVisibility::Hidden}
  );

  m_ipcService.bind(noctalia::cli::msg::dpmsOn, [this](const std::string&) -> std::string {
    if (!setOutputPower(true)) {
      return "error: failed to execute dpms-on command\n";
    }
    return "ok\n";
  });

  m_ipcService.bind(noctalia::cli::msg::dpmsOff, [this](const std::string&) -> std::string {
    if (!setOutputPower(false)) {
      return "error: failed to execute dpms-off command\n";
    }
    return "ok\n";
  });

  m_ipcService.bindCycle(noctalia::cli::msg::workspaceSwitch, [this](const std::string& args) -> std::string {
    const auto parts = noctalia::ipc::splitWords(args);
    if (parts.size() != 1 || (parts[0] != "next" && parts[0] != "prev")) {
      return "error: workspace-switch requires <next|prev>\n";
    }
    // A bar widget gesture targets its own monitor; a keybind targets the focused one.
    wl_output* output = nullptr;
    if (const auto& context = m_ipcService.invocationContext(); context.has_value()) {
      output = context->output;
    }
    if (output == nullptr) {
      output = m_compositorPlatform.preferredInteractiveOutput();
    }
    const auto workspaces = m_compositorPlatform.workspaces(output);
    if (workspaces.empty()) {
      return "error: no workspaces on the target monitor\n";
    }

    const bool forward = parts[0] == "next";
    const auto active = std::ranges::find(workspaces, true, &Workspace::active);
    std::size_t target = 0;
    if (active == workspaces.end()) {
      target = forward ? 0 : workspaces.size() - 1;
    } else {
      const auto current = static_cast<std::size_t>(std::ranges::distance(workspaces.begin(), active));
      if (forward) {
        if (current + 1 >= workspaces.size()) {
          return "ok\n";
        }
        target = current + 1;
      } else {
        if (current == 0) {
          return "ok\n";
        }
        target = current - 1;
      }
    }
    m_compositorPlatform.activateWorkspace(output, workspaces[target]);
    return "ok\n";
  });

  m_ipcService.bindCycle(noctalia::cli::msg::keyboardLayoutCycle, [this](const std::string& args) -> std::string {
    if (!noctalia::ipc::splitWords(args).empty()) {
      return "error: keyboard-layout-cycle takes no arguments\n";
    }
    if (!m_compositorPlatform.hasKeyboardLayoutBackend()) {
      return "error: this compositor has no keyboard layout backend\n";
    }
    if (!m_compositorPlatform.cycleKeyboardLayout()) {
      return "error: failed to cycle the keyboard layout\n";
    }
    return "ok\n";
  });

  auto workspaceAlertStatus = [this] {
    const auto tokens = m_workspaceAlertService.tokens();
    if (tokens.empty()) {
      return std::string{"(no workspace alerts)\n"};
    }
    return StringUtils::join(tokens, "\n") + "\n";
  };

  m_ipcService.bind(noctalia::cli::msg::workspaceAlertAdd, [this](const std::string& args) -> std::string {
    const std::string workspace = StringUtils::trim(args);
    if (workspace.empty()) {
      return "error: workspace-alert-add requires <workspace>\n";
    }
    if (!m_compositorPlatform.isKnownWorkspaceAlertKey(workspace)) {
      return "error: unknown workspace '" + workspace + "'\n";
    }
    // Store unconditionally. The overlay only marks inactive rows, so
    // alerting the active workspace simply shows once the user leaves it and
    // auto-clears on return; on per-output compositors this also lets an
    // inactive duplicate alert even when the same workspace is active elsewhere.
    m_workspaceAlertService.add(workspace);
    m_bar.refresh();
    return "ok\n";
  });
  m_ipcService.bind(noctalia::cli::msg::workspaceAlertAddWindow, [this](const std::string& args) -> std::string {
    const auto parts = noctalia::ipc::splitWords(args);
    if (parts.size() != 1) {
      return "error: workspace-alert-add-window requires <window-id>\n";
    }
    const auto workspace = m_compositorPlatform.workspaceAlertKeyForWindow(parts[0]);
    if (!workspace.has_value()) {
      return "error: could not resolve workspace for window id '" + parts[0] + "'\n";
    }
    m_workspaceAlertService.add(*workspace);
    m_bar.refresh();
    return "ok\n";
  });
  m_ipcService.bind(noctalia::cli::msg::workspaceAlertClear, [this](const std::string& args) -> std::string {
    const std::string workspace = StringUtils::trim(args);
    if (workspace.empty()) {
      return "error: workspace-alert-clear requires <workspace>\n";
    }
    m_workspaceAlertService.clear(workspace);
    m_bar.refresh();
    return "ok\n";
  });
  m_ipcService.bind(noctalia::cli::msg::workspaceAlertClearAll, [this](const std::string& args) -> std::string {
    if (!noctalia::ipc::splitWords(args).empty()) {
      return "error: workspace-alert-clear-all takes no arguments\n";
    }
    m_workspaceAlertService.clearAll();
    m_bar.refresh();
    return "ok\n";
  });
  m_ipcService.bind(
      noctalia::cli::msg::workspaceAlertStatus,
      [workspaceAlertStatus](const std::string& args) -> std::string {
        if (!noctalia::ipc::splitWords(args).empty()) {
          return "error: workspace-alert-status takes no arguments\n";
        }
        return workspaceAlertStatus();
      },
      IpcService::HandlerOptions{.actionEditorVisibility = IpcService::ActionEditorVisibility::Hidden}
  );

  registerSessionIpc(m_ipcService, m_sessionActionRunner, m_lockScreen, m_configService);

  if (m_powerProfilesService != nullptr) {
    m_powerProfilesService->registerIpc(m_ipcService, [this](std::string_view profile) {
      m_osdOverlay.show(powerProfileOsdContent(profile));
    });
  }
  if (m_networkService != nullptr) {
    m_networkService->registerIpc(m_ipcService, [this](bool enabled) { m_osdOverlay.show(wifiOsdContent(enabled)); });
  }
  if (m_bluetoothService != nullptr) {
    m_bluetoothService->registerIpc(m_ipcService, [this](bool enabled) {
      m_osdOverlay.show(bluetoothOsdContent(enabled));
    });
  }

  m_osdOverlay.registerIpc(m_ipcService);

  if (m_brightnessService != nullptr) {
    m_brightnessService->registerIpc(m_ipcService, [this](BrightnessService::BatchChangePhase phase) {
      if (phase == BrightnessService::BatchChangePhase::Begin) {
        m_brightnessOsd.beginBatch();
      } else {
        m_brightnessOsd.endBatch();
      }
    });
  }
  if (m_keyboardBacklightService != nullptr) {
    m_keyboardBacklightService->registerIpc(m_ipcService);
  }
  m_ipcService.bind(noctalia::cli::msg::keyboardBacklightOsd, [this](const std::string& args) -> std::string {
    const auto parts = noctalia::ipc::splitWords(args);
    if (parts.size() != 1) {
      return "error: keyboard-backlight-osd requires <value>\n";
    }
    const auto value = noctalia::ipc::parseNormalizedOrPercent(parts[0]);
    if (!value.has_value()) {
      return "error: invalid keyboard backlight value (use percent like 65 or 65%, or normalized like 0.65)\n";
    }
    m_keyboardBacklightOsd.showValue(*value);
    return "ok\n";
  });
  m_ipcService.bind(noctalia::cli::msg::brightnessOsd, [this](const std::string& args) -> std::string {
    const auto parts = noctalia::ipc::splitWords(args);
    if (parts.size() != 1) {
      return "error: brightness-osd requires <value>\n";
    }
    const auto value = noctalia::ipc::parseNormalizedOrPercent(parts[0]);
    if (!value.has_value()) {
      return "error: invalid brightness value (use percent like 65 or 65%, or normalized like 0.65)\n";
    }
    m_brightnessOsd.showValue(*value);
    return "ok\n";
  });
  m_ipcService.bind(noctalia::cli::msg::volumeOsd, [this](const std::string& args) -> std::string {
    const auto parts = noctalia::ipc::splitWords(args);
    if (parts.size() > 1) {
      return "error: volume-osd accepts at most one optional [value]\n";
    }
    if (m_pipewireService == nullptr) {
      return "error: audio unavailable\n";
    }
    const auto* sink = m_pipewireService->defaultSink();
    if (sink == nullptr) {
      return "error: no default output\n";
    }
    float volume = sink->volume;
    if (parts.size() == 1) {
      const auto value =
          noctalia::ipc::parseNormalizedOrPercent(parts[0], maxAudioVolume(m_configService.config().audio) * 100.0F);
      if (!value.has_value()) {
        return "error: invalid volume value (use percent like 65 or 65%, or normalized like 0.65)\n";
      }
      volume = *value;
    }
    m_audioOsd.showOutputValue(volume, sink->muted);
    return "ok\n";
  });
  m_ipcService.bind(noctalia::cli::msg::micVolumeOsd, [this](const std::string& args) -> std::string {
    const auto parts = noctalia::ipc::splitWords(args);
    if (parts.size() > 1) {
      return "error: mic-volume-osd accepts at most one optional [value]\n";
    }
    if (m_pipewireService == nullptr) {
      return "error: audio unavailable\n";
    }
    const auto* source = m_pipewireService->defaultSource();
    if (source == nullptr) {
      return "error: no default input\n";
    }
    float volume = source->volume;
    if (parts.size() == 1) {
      const auto value =
          noctalia::ipc::parseNormalizedOrPercent(parts[0], maxAudioVolume(m_configService.config().audio) * 100.0F);
      if (!value.has_value()) {
        return "error: invalid mic volume value (use percent like 65 or 65%, or normalized like 0.65)\n";
      }
      volume = *value;
    }
    m_audioOsd.showInputValue(volume, source->muted);
    return "ok\n";
  });
  m_configService.registerIpc(m_ipcService);
  scripting::PluginIpcRouter::instance().setPlatform(&m_compositorPlatform);
  m_ipcService.bind(noctalia::cli::msg::plugin, [](const std::string& args) -> std::string {
    return scripting::PluginIpcRouter::instance().dispatch(args);
  });
  m_ipcService.bind(
      noctalia::cli::msg::plugins,
      [this](const std::string& args) -> std::string {
        const auto parts = noctalia::ipc::splitWords(args);
        if (parts.empty()) {
          return "error: plugins <list|enable|disable> [author/plugin]\n";
        }
        const std::string& cmd = parts[0];
        if (cmd == "list") {
          std::string out;
          // Local-only: IPC handlers run on the main loop, so the listing must never
          // clone or lazy-fetch; it reflects the last-fetched local catalog.
          for (const auto& s : m_pluginManager.list(scripting::CatalogAccess::LocalOnly)) {
            const std::string dependencies =
                s.dependencies.empty() ? std::string{} : " requires " + StringUtils::join(s.dependencies, ", ");
            const std::string heldBack = s.heldBack
                ? std::format(" held-back (v{} needs plugin API {})", s.latestVersion, s.latestPluginApiVersion)
                : std::string{};
            out += std::format(
                "{} [{}] {} {}{}{}{}{}\n", s.id, s.source, s.version.empty() ? "-" : s.version,
                s.enabled ? "enabled" : "disabled", s.compatible ? "" : " incompatible", heldBack,
                s.deprecated ? " deprecated" : "", dependencies
            );
          }
          return out.empty() ? "(no plugins)\n" : out;
        }
        if (cmd == "enable") {
          if (parts.size() != 2) {
            return "error: plugins enable <author/plugin>\n";
          }
          const auto res = m_pluginManager.enable(parts[1]);
          if (!res.ok) {
            return "error: " + res.error + "\n";
          }
          return m_pluginManager.isEnabling(parts[1]) ? "ok (exporting in background)\n" : "ok\n";
        }
        if (cmd == "disable") {
          if (parts.size() != 2) {
            return "error: plugins disable <author/plugin>\n";
          }
          m_pluginManager.disable(parts[1]);
          return "ok\n";
        }
        if (cmd == "update") {
          if (parts.size() != 2) {
            return "error: plugins update <source-name>\n";
          }
          m_pluginManager.update(parts[1]);
          return "ok (updating in background)\n";
        }
        if (cmd == "source") {
          if (parts.size() < 2) {
            return "error: plugins source <list|add|remove> ...\n";
          }
          const std::string& sub = parts[1];
          if (sub == "list") {
            std::string out;
            for (const auto& s : m_configService.config().plugins.sources) {
              out += std::format("{} {} {}\n", s.name, enumToKey(kPluginSourceKinds, s.kind), s.location);
            }
            return out.empty() ? "(no sources)\n" : out;
          }
          if (sub == "add") {
            if (parts.size() < 5) {
              return "error: plugins source add <name> <git|path> <location>\n";
            }
            const auto kind = enumFromKey(kPluginSourceKinds, parts[3]);
            if (!kind.has_value()) {
              return "error: source kind must be 'git' or 'path'\n";
            }
            if (!isValidPluginSourceName(parts[2])) {
              return "error: source name must use letters, digits, '.', '_' or '-', starting with a letter or digit\n";
            }
            PluginSourceConfig source{
                .kind = *kind,
                .name = parts[2],
                .location = parts[4],
            };
            m_pluginManager.addSource(source);
            return "ok\n";
          }
          if (sub == "remove") {
            if (parts.size() != 3) {
              return "error: plugins source remove <name>\n";
            }
            if (isDefaultPluginSourceName(parts[2])) {
              return "error: built-in plugin sources cannot be removed from IPC\n";
            }
            m_pluginManager.removeSource(parts[2]);
            return "ok\n";
          }
          return "error: unknown plugins source subcommand '" + sub + "'\n";
        }
        return "error: unknown plugins subcommand '" + cmd + "'\n";
      },
      IpcService::HandlerOptions{.actionEditorVisibility = IpcService::ActionEditorVisibility::Hidden}
  );
  m_bar.registerIpc(m_ipcService);
  m_desktopWidgetsController.registerIpc(m_ipcService);
  m_lockscreenWidgetsController.registerIpc(m_ipcService);
  m_panelManager.registerIpc(m_ipcService);
  m_idleInhibitor.registerIpc(m_ipcService);
  m_gammaService.registerIpc(m_ipcService);
  m_themeService.registerIpc(m_ipcService);
  m_templateApplyService.registerIpc(m_ipcService);
  m_dock.registerIpc(m_ipcService);
  m_wallpaper.registerIpc(m_ipcService);
  greeter::registerIpc(
      m_ipcService, m_configService, [this] { return m_themeService.resolvedShellMode(); }, &m_compositorPlatform,
      [this] { return m_logindService != nullptr; }
  );
  if (m_mprisService) {
    m_mprisService->registerIpc(m_ipcService);
  }
  if (m_pipewireService) {
    m_pipewireService->registerIpc(m_ipcService, m_configService);
  }
  if (m_easyEffectsService) {
    m_easyEffectsService->registerIpc(
        m_ipcService, m_configService, [this](AudioEffectsProfileKind kind, std::string_view profile) {
          m_osdOverlay.show(effectsProfileOsdContent(kind, profile));
        }
    );
  }
  m_screenshotService.registerIpc(m_ipcService, m_configService);
  m_windowSwitcher.registerIpc(m_ipcService);
  for (const noctalia::cli::Command& command : noctalia::cli::kMsgCmd.subcommands) {
    if (!m_ipcService.hasHandler(command.name)) {
      kLog.debug("IPC schema command '{}' has no registered handler", command.name);
    }
  }
}

bool Application::runShellCommand(const std::string& command, const std::vector<process::EnvOverride>& env) {
  if (!process::runAsync(command, env)) {
    kLog.warn("command failed to launch: {}", command);
    return false;
  }
  return true;
}

bool Application::runShellCommandBlocking(const std::string& command) {
  // Bounded so a hung hook can't block logout, reboot, or shutdown forever.
  const auto result = process::runSync(command, process::RunOptions{.timeout = std::chrono::seconds(30)});
  if (!result) {
    kLog.warn("command failed: {} exit_code={} stderr={}", command, result.exitCode, result.err);
    return false;
  }
  return true;
}

bool Application::setOutputPower(bool on) {
  const auto generation = ++m_outputPowerRequestGeneration;
  m_lockScreen.cancelOutputPowerOff();
  m_compositorPlatform.setOutputPowerOffPending(!on);
  if (on) {
    m_lockScreen.markOutputsWoke();
    return m_compositorPlatform.setOutputPower(true);
  }
  const auto result = std::make_shared<std::optional<bool>>();
  m_lockScreen.prepareForOutputPowerOff([this, generation, result](bool ready) {
    if (generation != m_outputPowerRequestGeneration) {
      return;
    }
    const bool success = ready && m_compositorPlatform.setOutputPower(false);
    if (ready && !success) {
      kLog.warn("failed to turn outputs off after preparing the lock frame");
    }
    m_compositorPlatform.setOutputPowerOffPending(false);
    *result = success;
  });
  return result->has_value() ? **result : true;
}

bool Application::runIdleAction(const IdleActionRequest& action) {
  switch (action.kind) {
  case IdleActionKind::None:
    return true;
  case IdleActionKind::Command:
    return runShellCommand(action.command);
  case IdleActionKind::Lock:
    if (!m_configService.isLockScreenEnabled()) {
      return true;
    }
    return m_sessionActionRunner.lock();
  case IdleActionKind::ScreenOff:
    return setOutputPower(false);
  case IdleActionKind::ScreenOn:
    return setOutputPower(true);
  case IdleActionKind::Suspend:
    return m_sessionActionRunner.requestSuspendDetached();
  case IdleActionKind::LockAndSuspend:
    if (!m_configService.isLockScreenEnabled()) {
      return m_sessionActionRunner.requestSuspendDetached();
    }
    return m_sessionActionRunner.lockThenSuspendDetached();
  }
  return false;
}
