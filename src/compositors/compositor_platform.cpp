#include "compositors/compositor_platform.h"

#include "compositors/compositor_detect.h"
#include "compositors/compositor_event_subscriptions.h"
#include "compositors/compositor_runtime.h"
#include "compositors/ext_workspace/ext_workspace_output_backend.h"
#include "compositors/hyprland/hyprland_event_handler.h"
#include "compositors/hyprland/hyprland_keyboard_backend.h"
#include "compositors/hyprland/hyprland_output_backend.h"
#include "compositors/hyprland/hyprland_runtime.h"
#include "compositors/hyprland/hyprland_toplevel_mapping.h"
#include "compositors/hyprland/hyprland_window_id.h"
#include "compositors/kde/kwin_active_window.h"
#include "compositors/labwc/labwc_workspace_backend.h"
#include "compositors/mango/mango_keyboard_backend.h"
#include "compositors/mango/mango_output_backend.h"
#include "compositors/niri/niri_keyboard_backend.h"
#include "compositors/niri/niri_output_backend.h"
#include "compositors/niri/niri_runtime.h"
#include "compositors/niri/niri_workspace_backend.h"
#include "compositors/sway/sway_keyboard_backend.h"
#include "compositors/sway/sway_output_backend.h"
#include "compositors/sway/sway_runtime.h"
#include "compositors/umbriel/umbriel_event_handler.h"
#include "compositors/umbriel/umbriel_keyboard_backend.h"
#include "compositors/umbriel/umbriel_output_backend.h"
#include "compositors/umbriel/umbriel_runtime.h"
#include "compositors/umbriel/umbriel_workspace_backend.h"
#include "compositors/wayland_workspaces.h"
#include "compositors/workspace_alert_service.h"
#include "core/deferred_call.h"
#include "core/log.h"
#include "shell/wayland/compositor_globals.h"
#include "shell/wayland/foreign_toplevels.h"
#include "shell/wayland/hyprland/focus_grab_service.h"
#include "shell/wayland/layer_shell.h"
#include "shell/wayland/output_power_globals.h"
#include "shell/wayland/output_probe.h"
#include "shell/wayland/shell_globals.h"
#include "system/process.h"
#include "util/string_utils.h"
#include "wayland/wayland_connection.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <functional>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <sys/types.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace compositors {

  class FocusedOutputBackend {
  public:
    virtual ~FocusedOutputBackend() = default;
    virtual std::optional<std::string> focusedOutputName() const = 0;
    virtual std::unordered_map<std::string, bool> outputPowerStates() const = 0;
    virtual void setOutputPowerChangeCallback(CompositorPlatform::ChangeCallback callback) = 0;
  };

  class OutputPowerBackend {
  public:
    virtual ~OutputPowerBackend() = default;
    virtual bool setOutputPower(WaylandConnection& wayland, bool on) const = 0;
    virtual bool isPerOutputTargeted(WaylandConnection& /*wayland*/) const { return false; }
  };

} // namespace compositors

namespace {

  constexpr Logger kLog("compositor_platform");

  std::unordered_set<std::string> windowIdsFromAssignments(const std::vector<WorkspaceWindowAssignment>& assignments) {
    std::unordered_set<std::string> windowIds;
    windowIds.reserve(assignments.size());
    for (const auto& assignment : assignments) {
      if (!assignment.windowId.empty()) {
        windowIds.insert(assignment.windowId);
      }
    }
    return windowIds;
  }

  void
  retainToplevelsWithWindowIds(std::vector<ToplevelInfo>& windows, const std::unordered_set<std::string>& windowIds) {
    std::erase_if(windows, [&](const ToplevelInfo& window) { return !windowIds.contains(window.identifier); });
  }

  // Whether wlr-foreign-toplevel handles give the minimized state and take set_minimized and activation by wlr
  // identity: on labwc and on compositors Noctalia doesn't recognize.
  bool usesWlrToplevelState() {
    const auto kind = compositors::detect();
    return kind == compositors::CompositorKind::Labwc || kind == compositors::CompositorKind::Unknown;
  }

  const char* valueOrUnset(const char* value) { return value != nullptr && value[0] != '\0' ? value : "<unset>"; }

  void logSessionExitContext(compositors::CompositorKind compositor) {
    kLog.info(
        "logout requested: compositor={} env_hint=\"{}\" xdg_session_id={} user={}", compositors::name(compositor),
        compositors::envHint(), valueOrUnset(std::getenv("XDG_SESSION_ID")), valueOrUnset(std::getenv("USER"))
    );
  }

  void logLabwcExitFailure(std::string_view command, const process::RunResult& result) {
    if (!result.err.empty()) {
      kLog.warn("logout: {} failed with code {}: {}", command, result.exitCode, result.err);
    } else if (!result.out.empty()) {
      kLog.warn("logout: {} failed with code {}: {}", command, result.exitCode, result.out);
    } else {
      kLog.warn("logout: {} failed with code {}", command, result.exitCode);
    }
  }

  [[nodiscard]] bool terminateLabwcPid() {
    const char* pidEnv = std::getenv("LABWC_PID");
    if (pidEnv == nullptr || pidEnv[0] == '\0') {
      kLog.warn("logout: LABWC_PID is not set");
      return false;
    }

    errno = 0;
    char* end = nullptr;
    const long pid = std::strtol(pidEnv, &end, 10);
    if (errno != 0 || end == pidEnv || (end != nullptr && *end != '\0') || pid <= 1) {
      kLog.warn("logout: LABWC_PID has invalid value \"{}\"", pidEnv);
      return false;
    }

    if (::kill(static_cast<pid_t>(pid), SIGTERM) != 0) {
      kLog.warn("logout: failed to terminate LABWC_PID={}", pidEnv);
      return false;
    }
    return true;
  }

  [[nodiscard]] bool requestLabwcSessionExit() {
    if (process::commandExists("labwc")) {
      const process::RunResult longResult = process::runSync({"labwc", "--exit"});
      if (longResult) {
        return true;
      }
      logLabwcExitFailure("labwc --exit", longResult);

      const process::RunResult shortResult = process::runSync({"labwc", "-e"});
      if (shortResult) {
        return true;
      }
      logLabwcExitFailure("labwc -e", shortResult);
    } else {
      kLog.warn("logout: labwc executable not found");
    }

    return terminateLabwcPid();
  }

  [[nodiscard]] bool requestLoginSessionExit() {
    if (const char* sessionId = std::getenv("XDG_SESSION_ID"); sessionId != nullptr
        && sessionId[0] != '\0'
        && process::launchFirstAvailable({{"loginctl", "terminate-session", sessionId}})) {
      return true;
    }

    if (process::launchFirstAvailable({{"systemctl", "--user", "stop", "graphical-session.target"}})) {
      return true;
    }
    if (const char* user = std::getenv("USER");
        user != nullptr && user[0] != '\0' && process::launchFirstAvailable({{"loginctl", "terminate-user", user}})) {
      return true;
    }

    return false;
  }

  std::unordered_set<std::string> outputScopedWindowIds(const WaylandWorkspaces* workspaces, wl_output* output) {
    std::unordered_set<std::string> ids;
    if (output == nullptr || workspaces == nullptr) {
      return ids;
    }
    for (const auto& row : workspaces->workspaceWindows(output)) {
      const auto normalized = compositors::hyprland::normalizeWindowId(row.windowId);
      if (!normalized.empty()) {
        ids.insert(normalized);
      }
    }
    return ids;
  }

  // Toplevels whose output the compositor never announced stay in every output-scoped wlr list, so
  // the IPC window list is what actually places them: drop the ones owned by another output.
  void dropWindowsOnOtherOutputs(
      std::vector<ToplevelInfo>& windows, const compositors::hyprland::HyprlandToplevelMapping& mapping,
      const std::unordered_set<std::string>& outputWindowIds
  ) {
    if (outputWindowIds.empty()) {
      return;
    }
    std::erase_if(windows, [&](const ToplevelInfo& window) {
      if (window.outputAnnounced || window.handle == nullptr) {
        return false;
      }
      const auto windowId = mapping.windowIdForWlrHandle(window.handle);
      if (!windowId.has_value()) {
        return false;
      }
      const auto normalized = compositors::hyprland::normalizeWindowId(*windowId);
      return !normalized.empty() && !outputWindowIds.contains(normalized);
    });
  }

  void mergeHyprlandExtWindows(
      std::vector<ToplevelInfo>& windows, const std::vector<ToplevelInfo>& extWindows,
      const compositors::hyprland::HyprlandToplevelMapping& mapping,
      const std::unordered_set<std::string>* outputWindowIds
  ) {
    std::unordered_map<std::string, std::size_t> wlrIndexByWindowId;
    wlrIndexByWindowId.reserve(windows.size());
    for (std::size_t i = 0; i < windows.size(); ++i) {
      const auto& window = windows[i];
      if (window.handle == nullptr) {
        continue;
      }
      const auto windowId = mapping.windowIdForWlrHandle(window.handle);
      if (!windowId.has_value()) {
        continue;
      }
      const auto normalized = compositors::hyprland::normalizeWindowId(*windowId);
      if (!normalized.empty()) {
        wlrIndexByWindowId.try_emplace(normalized, i);
      }
    }

    for (const auto& extWindow : extWindows) {
      if (extWindow.extHandle == nullptr) {
        continue;
      }
      const auto windowId = mapping.windowIdForExtHandle(extWindow.extHandle);
      if (windowId.has_value()) {
        const auto normalized = compositors::hyprland::normalizeWindowId(*windowId);
        if (const auto wlr = wlrIndexByWindowId.find(normalized); wlr != wlrIndexByWindowId.end()) {
          windows[wlr->second].extHandle = extWindow.extHandle;
          continue;
        }
        // ext_foreign_toplevel_list has no per-output metadata; scope to this bar's monitor via IPC.
        if (outputWindowIds != nullptr && (normalized.empty() || !outputWindowIds->contains(normalized))) {
          continue;
        }
      } else if (outputWindowIds != nullptr) {
        continue;
      }
      windows.push_back(extWindow);
    }
  }

  template <typename BackendT> class FocusedOutputAdapter final : public compositors::FocusedOutputBackend {
  public:
    FocusedOutputAdapter() = default;

    template <typename... Args>
    explicit FocusedOutputAdapter(Args&&... args) : m_backend(std::forward<Args>(args)...) {}

    std::optional<std::string> focusedOutputName() const override { return m_backend.focusedOutputName(); }

    std::unordered_map<std::string, bool> outputPowerStates() const override {
      if constexpr (requires { m_backend.outputPowerStates(); }) {
        return m_backend.outputPowerStates();
      }
      return {};
    }

    void setOutputPowerChangeCallback(CompositorPlatform::ChangeCallback callback) override {
      if constexpr (requires { m_backend.setOutputPowerChangeCallback(std::move(callback)); }) {
        m_backend.setOutputPowerChangeCallback(std::move(callback));
      }
    }

  private:
    BackendT m_backend;
  };

  template <typename BackendT> class KeyboardLayoutBackendAdapter final : public KeyboardLayoutBackend {
  public:
    KeyboardLayoutBackendAdapter() = default;

    template <typename... Args>
    explicit KeyboardLayoutBackendAdapter(Args&&... args) : m_backend(std::forward<Args>(args)...) {}

    bool isAvailable() const noexcept override { return m_backend.isAvailable(); }
    bool cycleLayout() const override { return m_backend.cycleLayout(); }
    std::optional<KeyboardLayoutState> layoutState() const override { return m_backend.layoutState(); }
    std::optional<std::string> currentLayoutName() const override { return m_backend.currentLayoutName(); }

    bool connectSocket() override {
      if constexpr (requires { m_backend.connectSocket(); }) {
        return m_backend.connectSocket();
      }
      return false;
    }
    void setChangeCallback(ChangeCallback callback) override {
      if constexpr (requires { m_backend.setChangeCallback(std::move(callback)); }) {
        m_backend.setChangeCallback(std::move(callback));
      }
    }
    int pollFd() const noexcept override {
      if constexpr (requires { m_backend.pollFd(); }) {
        return m_backend.pollFd();
      }
      return -1;
    }
    void dispatchPoll(short revents) override {
      if constexpr (requires { m_backend.dispatchPoll(revents); }) {
        m_backend.dispatchPoll(revents);
      }
    }
    void cleanup() override {
      if constexpr (requires { m_backend.cleanup(); }) {
        m_backend.cleanup();
      }
    }

  private:
    BackendT m_backend;
  };

  class LambdaOutputPowerBackend final : public compositors::OutputPowerBackend {
  public:
    using Callback = std::function<bool(WaylandConnection&, bool)>;

    explicit LambdaOutputPowerBackend(Callback callback, bool perOutputTargeted = false)
        : m_callback(std::move(callback)), m_perOutputTargeted(perOutputTargeted) {}

    bool setOutputPower(WaylandConnection& wayland, bool on) const override {
      return m_callback && m_callback(wayland, on);
    }
    bool isPerOutputTargeted(WaylandConnection& /*wayland*/) const override { return m_perOutputTargeted; }

  private:
    Callback m_callback;
    bool m_perOutputTargeted = false;
  };

  // wlr-output-power-management when the compositor provides it, wlr-randr otherwise.
  class GenericOutputPowerBackend final : public compositors::OutputPowerBackend {
  public:
    bool setOutputPower(WaylandConnection& wayland, bool on) const override {
      if (auto& outputPower = wayland.extension<OutputPowerGlobals>(); outputPower.available()) {
        return outputPower.setMode(on);
      }
      return compositors::ext_workspace::setOutputPower(on);
    }

    // Only the protocol reaches a monitor connected while the others are off; wlr-randr isn't run again on hotplug.
    bool isPerOutputTargeted(WaylandConnection& wayland) const override {
      return wayland.extension<OutputPowerGlobals>().available();
    }
  };

  [[nodiscard]] std::unique_ptr<compositors::OutputPowerBackend>
  createOutputPowerBackend(compositors::CompositorRuntimeRegistry& runtimeRegistry) {
    switch (compositors::detect()) {
    case compositors::CompositorKind::Hyprland:
      return std::make_unique<LambdaOutputPowerBackend>(
          [&runtime = runtimeRegistry.hyprland()](WaylandConnection& /*wayland*/, bool on) {
            return compositors::hyprland::setOutputPower(runtime, on);
          }
      );
    case compositors::CompositorKind::Niri:
      return std::make_unique<LambdaOutputPowerBackend>([&runtime = runtimeRegistry.niri()](
                                                            WaylandConnection& /*wayland*/, bool on
                                                        ) { return compositors::niri::setOutputPower(runtime, on); });
    case compositors::CompositorKind::Sway:
      return std::make_unique<LambdaOutputPowerBackend>(
          [&runtime = runtimeRegistry.sway()](WaylandConnection& wayland, bool on) {
            (void)wayland;
            return compositors::sway::setOutputPower(runtime, on);
          }
      );
    case compositors::CompositorKind::Mango:
      return std::make_unique<LambdaOutputPowerBackend>(
          [&runtime = runtimeRegistry.mango()](WaylandConnection& wayland, bool on) {
            return compositors::mango::setOutputPower(runtime, wayland, on);
          },
          true
      );
    case compositors::CompositorKind::Umbriel:
      return std::make_unique<LambdaOutputPowerBackend>(
          [&runtime = runtimeRegistry.umbriel()](WaylandConnection& /*wayland*/, bool on) {
            return compositors::umbriel::setOutputPower(runtime, on);
          }
      );
    case compositors::CompositorKind::Dwl:
    case compositors::CompositorKind::Labwc:
    case compositors::CompositorKind::Kde:
    case compositors::CompositorKind::Unknown:
      return std::make_unique<GenericOutputPowerBackend>();
    }
    return nullptr;
  }

  [[nodiscard]] std::unique_ptr<compositors::FocusedOutputBackend>
  createFocusedOutputBackend(compositors::CompositorRuntimeRegistry& runtimeRegistry) {
    switch (compositors::detect()) {
    case compositors::CompositorKind::Hyprland:
      return std::make_unique<FocusedOutputAdapter<HyprlandOutputBackend>>(runtimeRegistry.hyprland());
    case compositors::CompositorKind::Niri:
      return std::make_unique<FocusedOutputAdapter<NiriOutputBackend>>(runtimeRegistry.niri());
    case compositors::CompositorKind::Sway:
      return std::make_unique<FocusedOutputAdapter<SwayOutputBackend>>(runtimeRegistry.sway());
    case compositors::CompositorKind::Umbriel:
      return std::make_unique<FocusedOutputAdapter<UmbrielOutputBackend>>(runtimeRegistry.umbriel());
    case compositors::CompositorKind::Dwl:
    case compositors::CompositorKind::Labwc:
    case compositors::CompositorKind::Kde:
    case compositors::CompositorKind::Mango:
    case compositors::CompositorKind::Unknown:
      break;
    }
    return nullptr;
  }

  [[nodiscard]] std::unique_ptr<compositors::WorkspaceMetadataBackend>
  createWorkspaceMetadataBackend(compositors::CompositorRuntimeRegistry& runtimeRegistry) {
    switch (compositors::detect()) {
    case compositors::CompositorKind::Niri:
      return std::make_unique<NiriWorkspaceBackend>(runtimeRegistry.niri());
    case compositors::CompositorKind::Umbriel:
      return std::make_unique<UmbrielWorkspaceBackend>(runtimeRegistry.umbriel());
    case compositors::CompositorKind::Hyprland:
    case compositors::CompositorKind::Sway:
    case compositors::CompositorKind::Mango:
    case compositors::CompositorKind::Dwl:
    case compositors::CompositorKind::Kde:
    case compositors::CompositorKind::Unknown:
      break;
    case compositors::CompositorKind::Labwc:
      return std::make_unique<LabwcWorkspaceBackend>();
    }
    return nullptr;
  }

  [[nodiscard]] std::unique_ptr<KeyboardLayoutBackend>
  createKeyboardLayoutBackend(compositors::CompositorRuntimeRegistry& runtimeRegistry) {
    switch (compositors::detect()) {
    case compositors::CompositorKind::Niri:
      return std::make_unique<KeyboardLayoutBackendAdapter<NiriKeyboardBackend>>(runtimeRegistry.niri());
    case compositors::CompositorKind::Hyprland:
      return std::make_unique<KeyboardLayoutBackendAdapter<HyprlandKeyboardBackend>>(runtimeRegistry.hyprland());
    case compositors::CompositorKind::Mango:
      return std::make_unique<KeyboardLayoutBackendAdapter<MangoKeyboardBackend>>(runtimeRegistry.mango());
    case compositors::CompositorKind::Sway:
      return std::make_unique<KeyboardLayoutBackendAdapter<SwayKeyboardBackend>>(runtimeRegistry.sway());
    case compositors::CompositorKind::Umbriel:
      return std::make_unique<KeyboardLayoutBackendAdapter<UmbrielKeyboardBackend>>(runtimeRegistry.umbriel());
    case compositors::CompositorKind::Dwl:
    case compositors::CompositorKind::Labwc:
    case compositors::CompositorKind::Kde:
    case compositors::CompositorKind::Unknown:
      break;
    }
    return nullptr;
  }

  std::string resolveKdeWorkspaceKey(const std::string& rawKey, const std::vector<Workspace>& workspaces) {
    if (rawKey.empty()) {
      return {};
    }
    for (const auto& workspace : workspaces) {
      if (!workspace.id.empty() && workspace.id == rawKey) {
        return workspace.id;
      }
    }
    for (const auto& workspace : workspaces) {
      if (!workspace.name.empty() && workspace.name == rawKey) {
        return workspace.id;
      }
    }
    const bool numeric =
        !rawKey.empty() && std::ranges::all_of(rawKey, [](unsigned char ch) { return std::isdigit(ch) != 0; });
    if (numeric) {
      const auto value = std::stoul(rawKey);
      for (const auto& workspace : workspaces) {
        if (workspace.index.has_value() && *workspace.index == value) {
          return workspace.id;
        }
      }
      for (const auto& workspace : workspaces) {
        if (workspace.index.has_value() && *workspace.index == value + 1) {
          return workspace.id;
        }
      }
    }
    return rawKey;
  }

  std::vector<std::string> kdeWorkspaceDisplayIds(const std::vector<Workspace>& workspaces) {
    std::vector<Workspace> sorted = workspaces;
    std::ranges::sort(sorted, [](const Workspace& a, const Workspace& b) {
      if (a.coordinates != b.coordinates) {
        return a.coordinates < b.coordinates;
      }
      return a.index < b.index;
    });
    std::vector<std::string> ids;
    ids.reserve(sorted.size());
    for (const auto& workspace : sorted) {
      if (!workspace.id.empty()) {
        ids.push_back(workspace.id);
      }
    }
    return ids;
  }

  std::vector<WorkspaceWindowAssignment> kdeWorkspaceAssignmentsFromTracked(
      const std::vector<WorkspaceWindow>& tracked, const std::vector<Workspace>& workspaces
  ) {
    const auto allDesktopIds = kdeWorkspaceDisplayIds(workspaces);

    std::vector<WorkspaceWindowAssignment> assignments;
    assignments.reserve(tracked.size());
    for (const auto& window : tracked) {
      if (window.workspaceKey.empty()) {
        if (allDesktopIds.empty()) {
          assignments.push_back(
              WorkspaceWindowAssignment{
                  .windowId = window.windowId,
                  .workspaceKey = {},
                  .appId = window.appId,
                  .title = window.title,
                  .x = window.x,
                  .y = window.y,
                  .minimizeState = window.minimizeState,
              }
          );
          continue;
        }
        for (const auto& desktopId : allDesktopIds) {
          assignments.push_back(
              WorkspaceWindowAssignment{
                  .windowId = window.windowId,
                  .workspaceKey = desktopId,
                  .appId = window.appId,
                  .title = window.title,
                  .x = window.x,
                  .y = window.y,
                  .minimizeState = window.minimizeState,
              }
          );
        }
        continue;
      }

      assignments.push_back(
          WorkspaceWindowAssignment{
              .windowId = window.windowId,
              .workspaceKey = resolveKdeWorkspaceKey(window.workspaceKey, workspaces),
              .appId = window.appId,
              .title = window.title,
              .x = window.x,
              .y = window.y,
              .minimizeState = window.minimizeState,
          }
      );
    }
    return assignments;
  }

  std::vector<WorkspaceWindow>
  kdeTrackedWindowsForOutput(const std::vector<WorkspaceWindow>& tracked, std::string_view outputName) {
    if (outputName.empty()) {
      return tracked;
    }
    std::vector<WorkspaceWindow> filtered;
    filtered.reserve(tracked.size());
    for (const auto& window : tracked) {
      if (!outputName.empty()) {
        if (window.outputName.empty() || window.outputName != outputName) {
          continue;
        }
      }
      filtered.push_back(window);
    }
    return filtered;
  }

  void applyKdeWorkspaceOccupancy(
      std::vector<Workspace>& workspaces, const std::vector<WorkspaceWindow>& tracked, std::string_view outputName
  ) {
    const auto filtered = kdeTrackedWindowsForOutput(tracked, outputName);
    if (workspaces.empty() || filtered.empty()) {
      return;
    }

    std::unordered_set<std::string> occupiedIds;
    occupiedIds.reserve(filtered.size());
    for (const auto& window : filtered) {
      if (window.workspaceKey.empty()) {
        continue;
      }
      const std::string resolved = resolveKdeWorkspaceKey(window.workspaceKey, workspaces);
      if (!resolved.empty()) {
        occupiedIds.insert(resolved);
      }
    }

    for (auto& workspace : workspaces) {
      if (!workspace.id.empty() && occupiedIds.contains(workspace.id)) {
        workspace.occupied = true;
      }
    }
  }

} // namespace

namespace {

  std::optional<compositors::UmbrielCornerShape> parseUmbrielCornerShape(const std::optional<nlohmann::json>& value) {
    if (!value.has_value() || !value->is_string()) {
      return std::nullopt;
    }
    if (value->get<std::string_view>() == "circular") {
      return compositors::UmbrielCornerShape::Circular;
    }
    return compositors::UmbrielCornerShape::Smooth;
  }

  std::optional<float> parseCornerNumber(const nlohmann::json& value) {
    if (value.is_number()) {
      const float parsed = value.get<float>();
      if (std::isfinite(parsed)) {
        return parsed;
      }
    }
    return std::nullopt;
  }

} // namespace

class CompositorPlatform::UmbrielCornerListener final : public compositors::umbriel::UmbrielEventHandler {
public:
  UmbrielCornerListener(compositors::umbriel::UmbrielRuntime& runtime, CompositorPlatform& owner)
      : UmbrielEventHandler(runtime), m_owner(owner) {}

  void handleEvent(std::string_view event, const nlohmann::json& data) override {
    if (event != "theme" || !data.is_object()) {
      return;
    }
    auto next = m_owner.m_cornerStyle;
    if (const auto it = data.find("corner_radius"); it != data.end()) {
      if (const auto r = parseCornerNumber(*it); r.has_value()) {
        next.radius = r;
      }
    }
    if (const auto shape = parseUmbrielCornerShape(m_runtime.requestConfigGet("appearance.corner_shape"));
        shape.has_value()) {
      next.umbrielShape = *shape;
    }
    m_owner.applyCornerStyle(next, true);
  }

private:
  CompositorPlatform& m_owner;
};

class CompositorPlatform::HyprlandCornerListener final : public compositors::hyprland::HyprlandEventHandler {
public:
  HyprlandCornerListener(compositors::hyprland::HyprlandRuntime& runtime, CompositorPlatform& owner)
      : HyprlandEventHandler(runtime), m_owner(owner) {}

  void handleEvent(std::string_view event, std::string_view /*data*/) override {
    if (event == "configreloaded") {
      m_owner.refreshCompositorCornerStyle(true);
    }
  }

private:
  CompositorPlatform& m_owner;
};

CompositorPlatform::CompositorPlatform(WaylandConnection& wayland)
    : m_wayland(wayland), m_shellGlobals(wayland.extension<ShellGlobals>()),
      m_focusGrab(wayland.extension<FocusGrabService>()), m_toplevels(wayland.extension<ForeignToplevels>()),
      m_compositorGlobals(wayland.extension<CompositorGlobals>()), m_layerShell(wayland.extension<LayerShell>()),
      m_runtimeRegistry(std::make_unique<compositors::CompositorRuntimeRegistry>()),
      m_eventSubscriptions(std::make_unique<compositors::CompositorEventSubscriptions>(*m_runtimeRegistry)),
      m_workspaces(std::make_unique<WaylandWorkspaces>(*m_runtimeRegistry)) {
  m_workspaceMetadataBackend = createWorkspaceMetadataBackend(*m_runtimeRegistry);
  if (m_workspaceMetadataBackend != nullptr) {
    m_workspaceMetadataBackend->setWindowChangeCallback([this] { notifyToplevelsChanged(); });
  }
  if (auto* labwcBackend = dynamic_cast<LabwcWorkspaceBackend*>(m_workspaceMetadataBackend.get());
      labwcBackend != nullptr) {
    // labwc exposes workspaces via ext-workspace but no per-window desktop
    // info: feed the metadata backend with the ext workspace list plus the
    // wlr-foreign-toplevel snapshots so it can derive occupancy.
    labwcBackend->setProviders(
        [this] -> std::vector<Workspace> {
          return m_workspaces != nullptr ? m_workspaces->all() : std::vector<Workspace>{};
        },
        [this](const std::function<void(const WlrToplevelSnapshot&)>& visit) { m_toplevels.visitWlrToplevels(visit); }
    );
  }
  if (auto focusedOutputBackend = createFocusedOutputBackend(*m_runtimeRegistry); focusedOutputBackend != nullptr) {
    m_focusedOutputBackends.push_back(std::move(focusedOutputBackend));
  }
  m_outputPowerBackend = createOutputPowerBackend(*m_runtimeRegistry);
  m_keyboardLayoutBackend = createKeyboardLayoutBackend(*m_runtimeRegistry);

  m_workspaces->setOutputNameResolver([this](wl_output* output) { return connectorNameForOutput(output); });

  m_compositorGlobals.setWorkspaceManagerCallbacks(
      [this](ext_workspace_manager_v1* manager) { bindExtWorkspace(manager); },
      [this](zdwl_ipc_manager_v2* manager) { bindDwlIpcWorkspace(manager); }
  );
  m_compositorGlobals.setKdeVirtualDesktopManagerCallback(
      [this](org_kde_plasma_virtual_desktop_management* management) { bindKdeVirtualDesktop(management); }
  );
  m_compositorGlobals.setHyprlandToplevelMappingManagerCallback([this](hyprland_toplevel_mapping_manager_v1* manager) {
    bindHyprlandToplevelMappingManager(manager);
  });
  m_toplevels.setChangeCallback([this] { notifyToplevelsChanged(); });
  m_wayland.setOutputLifecycleCallbacks(
      [this](wl_output* output) { onOutputAdded(output); }, [this](wl_output* output) { onOutputRemoved(output); }
  );
}

CompositorPlatform::~CompositorPlatform() {
  m_toplevelChangeCallback = {};
  m_workspaceChangeCallback = {};
  if (m_workspaceMetadataBackend != nullptr) {
    m_workspaceMetadataBackend->setChangeCallback({});
    m_workspaceMetadataBackend->setWindowChangeCallback({});
    m_workspaceMetadataBackend->setOverviewChangeCallback({});
  }
  cleanup();
  m_wayland.setOutputLifecycleCallbacks({}, {});
  m_compositorGlobals.setWorkspaceManagerCallbacks({}, {});
  m_compositorGlobals.setKdeVirtualDesktopManagerCallback({});
  m_compositorGlobals.setHyprlandToplevelMappingManagerCallback({});
  m_toplevels.setChangeCallback({});
  m_wayland.setKeyboardLayoutChangeCallback({});
}

void CompositorPlatform::startKdeActiveWindow(SessionBus& bus) {
  if (!compositors::isKde() || m_kwinActiveWindow != nullptr) {
    return;
  }

  m_kwinActiveWindow = std::make_unique<compositors::kde::KwinActiveWindow>(bus);
  m_kwinActiveWindow->setChangeCallback([this] { notifyToplevelsChanged(); });
  m_kwinActiveWindow->start();
}

void CompositorPlatform::initialize() {
  if (m_initialized) {
    return;
  }
  m_initialized = true;

  m_workspaces->initialize();
  for (const auto& output : m_wayland.outputs()) {
    if (output.output != nullptr) {
      m_workspaces->onOutputAdded(output.output);
    }
  }
}

void CompositorPlatform::cleanup() {
  if (m_kwinActiveWindow != nullptr) {
    m_kwinActiveWindow->stop();
    m_kwinActiveWindow.reset();
  }
  if (m_hyprlandToplevelMapping != nullptr) {
    m_hyprlandToplevelMapping->cleanup();
    m_hyprlandToplevelMapping.reset();
  }
  if (m_workspaceMetadataBackend != nullptr) {
    m_workspaceMetadataBackend->cleanup();
  }
  if (m_workspaces != nullptr) {
    m_workspaces->cleanup();
  }
  m_umbrielCornerListener.reset();
  m_hyprlandCornerListener.reset();
  m_initialized = false;
}

wl_display* CompositorPlatform::display() const noexcept { return m_wayland.display(); }

void CompositorPlatform::setCornerStyleChangeCallback(ChangeCallback callback) {
  m_cornerStyleChangeCallback = std::move(callback);
  if (!m_cornerStyleChangeCallback) {
    setCornerStyleTrackingEnabled(false);
  }
}

void CompositorPlatform::setCornerStyleTrackingEnabled(bool enabled) {
  if (enabled) {
    if (compositors::isUmbriel() && m_umbrielCornerListener == nullptr) {
      m_umbrielCornerListener = std::make_unique<UmbrielCornerListener>(m_runtimeRegistry->umbriel(), *this);
    } else if (compositors::isHyprland() && m_hyprlandCornerListener == nullptr) {
      m_hyprlandCornerListener = std::make_unique<HyprlandCornerListener>(m_runtimeRegistry->hyprland(), *this);
    }
    refreshCompositorCornerStyle(false);
  } else {
    m_umbrielCornerListener.reset();
    m_hyprlandCornerListener.reset();
  }
}

compositors::ResolvedCornerGeometry CompositorPlatform::resolveScreenCornerGeometry(
    bool alignWithCompositor, std::int32_t configuredSize, std::uint32_t outputWidth, std::uint32_t outputHeight
) const noexcept {
  return compositors::resolveCornerGeometry(
      alignWithCompositor, configuredSize, compositors::detect(), m_cornerStyle, outputWidth, outputHeight
  );
}

void CompositorPlatform::refreshCompositorCornerStyle(bool notify) {
  auto next = m_cornerStyle;
  if (compositors::isUmbriel()) {
    auto& runtime = m_runtimeRegistry->umbriel();
    if (const auto radiusVal = runtime.requestConfigGet("appearance.corner_radius"); radiusVal.has_value()) {
      if (const auto r = parseCornerNumber(*radiusVal); r.has_value()) {
        next.radius = r;
      }
    }
    if (const auto shape = parseUmbrielCornerShape(runtime.requestConfigGet("appearance.corner_shape"));
        shape.has_value()) {
      next.umbrielShape = *shape;
    }
  } else if (compositors::isHyprland()) {
    auto& runtime = m_runtimeRegistry->hyprland();
    if (const auto rounding = runtime.requestJson("j/getoption decoration:rounding");
        rounding.has_value() && rounding->is_object()) {
      if (const auto it = rounding->find("int"); it != rounding->end()) {
        if (const auto r = parseCornerNumber(*it); r.has_value()) {
          next.radius = r;
        }
      }
    }
    if (const auto power = runtime.requestJson("j/getoption decoration:rounding_power");
        power.has_value() && power->is_object()) {
      if (const auto it = power->find("float"); it != power->end()) {
        if (const auto p = parseCornerNumber(*it); p.has_value()) {
          next.exponent = p;
        }
      }
    }
  }
  applyCornerStyle(next, notify);
}

void CompositorPlatform::applyCornerStyle(const compositors::CompositorCornerStyle& nextStyle, bool notify) {
  if (nextStyle == m_cornerStyle) {
    return;
  }
  m_cornerStyle = nextStyle;
  if (notify && m_cornerStyleChangeCallback) {
    m_cornerStyleChangeCallback();
  }
}

compositors::niri::NiriRuntime& CompositorPlatform::niriRuntime() noexcept { return m_runtimeRegistry->niri(); }

const compositors::niri::NiriRuntime& CompositorPlatform::niriRuntime() const noexcept {
  return m_runtimeRegistry->niri();
}

compositors::umbriel::UmbrielRuntime& CompositorPlatform::umbrielRuntime() noexcept {
  return m_runtimeRegistry->umbriel();
}

const compositors::umbriel::UmbrielRuntime& CompositorPlatform::umbrielRuntime() const noexcept {
  return m_runtimeRegistry->umbriel();
}

bool CompositorPlatform::hasXdgShell() const noexcept { return m_wayland.hasXdgShell(); }

bool CompositorPlatform::hasXdgActivation() const noexcept { return m_wayland.hasXdgActivation(); }

std::string CompositorPlatform::requestActivationToken(wl_surface* surface) const {
  return m_wayland.requestActivationToken(surface);
}

std::string CompositorPlatform::requestActivationToken(wl_surface* surface, std::uint32_t serial) const {
  return m_wayland.requestActivationToken(surface, serial);
}

bool CompositorPlatform::hasGammaControl() const noexcept { return m_shellGlobals.gammaControlManager() != nullptr; }

const std::vector<WaylandOutput>& CompositorPlatform::outputs() const noexcept { return m_wayland.outputs(); }

const WaylandOutput* CompositorPlatform::findOutputByWl(wl_output* output) const {
  return m_wayland.findOutputByWl(output);
}

wl_output* CompositorPlatform::outputForSurface(wl_surface* surface) const noexcept {
  return m_wayland.outputForSurface(surface);
}

bool CompositorPlatform::hasPointerPosition() const noexcept { return m_wayland.hasPointerPosition(); }

wl_surface* CompositorPlatform::lastPointerSurface() const noexcept { return m_wayland.lastPointerSurface(); }

wl_surface* CompositorPlatform::lastKeyboardSurface() const noexcept { return m_wayland.lastKeyboardSurface(); }

double CompositorPlatform::lastPointerX() const noexcept { return m_wayland.lastPointerX(); }

double CompositorPlatform::lastPointerY() const noexcept { return m_wayland.lastPointerY(); }

std::uint32_t CompositorPlatform::lastInputSerial() const noexcept { return m_wayland.lastInputSerial(); }

zwlr_layer_surface_v1* CompositorPlatform::layerSurfaceFor(wl_surface* surface) const noexcept {
  return m_layerShell.layerSurfaceFor(surface);
}

void CompositorPlatform::stopKeyRepeat() { m_wayland.stopKeyRepeat(); }

void CompositorPlatform::setCursorShape(std::uint32_t serial, std::uint32_t shape) {
  m_wayland.setCursorShape(serial, shape);
}

wl_output* CompositorPlatform::focusedInteractiveOutput(std::chrono::milliseconds pointerMaxAge) const {
  const auto outputReady = [this](wl_output* output) {
    const auto* info = m_wayland.findOutputByWl(output);
    return info != nullptr && info->done && info->output != nullptr && info->hasUsableGeometry();
  };

  if (compositors::detect() == compositors::CompositorKind::Mango && m_workspaces != nullptr) {
    if (wl_output* ipc = m_workspaces->mangoIpcSelectedOutput(); ipc != nullptr && outputReady(ipc)) {
      return ipc;
    }
  }
  if (compositors::detect() == compositors::CompositorKind::Dwl && m_workspaces != nullptr) {
    if (wl_output* ipc = m_workspaces->dwlIpcSelectedOutput(); ipc != nullptr && outputReady(ipc)) {
      return ipc;
    }
  }

  if (compositors::isKde() && m_kwinActiveWindow != nullptr) {
    if (const auto focusedName = m_kwinActiveWindow->focusedOutputName(); focusedName.has_value()) {
      if (wl_output* output = resolveOutputName(*focusedName); output != nullptr && outputReady(output)) {
        return output;
      }
    }
  }

  for (const auto& backend : m_focusedOutputBackends) {
    if (backend == nullptr) {
      continue;
    }
    if (const auto focusedName = backend->focusedOutputName(); focusedName.has_value()) {
      if (wl_output* output = resolveOutputName(*focusedName); output != nullptr && outputReady(output)) {
        return output;
      }
    }
  }

  if (wl_output* output = m_toplevels.activeToplevelOutput(); output != nullptr && outputReady(output)) {
    return output;
  }

  if (wl_surface* keyboardSurface = m_wayland.lastKeyboardSurface(); keyboardSurface != nullptr) {
    if (wl_output* output = m_wayland.outputForSurface(keyboardSurface); output != nullptr && outputReady(output)) {
      return output;
    }
  }

  if (m_wayland.hasFreshPointerOutput(pointerMaxAge)) {
    if (wl_output* output = m_wayland.lastPointerOutput(); outputReady(output)) {
      return output;
    }
  }

  return nullptr;
}

wl_output* CompositorPlatform::preferredInteractiveOutput(std::chrono::milliseconds pointerMaxAge) const {
  if (wl_output* focused = focusedInteractiveOutput(pointerMaxAge); focused != nullptr) {
    return focused;
  }

  const auto& outputs = m_wayland.outputs();
  const auto it = std::ranges::find_if(outputs, [](const WaylandOutput& output) {
    return output.done && output.output != nullptr && output.hasUsableGeometry();
  });
  return it != outputs.end() ? it->output : nullptr;
}

bool CompositorPlatform::prefersOutputProbe() const noexcept { return compositors::isLabwc(); }

void CompositorPlatform::probeFocusedOutput(
    std::function<void(wl_output*)> callback, std::chrono::milliseconds timeout
) {
  // Replace any in-flight probe; only the latest request matters. A finished
  // probe goes inert (surface torn down, timer stopped) and lingers here until
  // the next probe or destruction replaces it.
  m_outputProbe = std::make_unique<OutputProbe>(m_wayland, timeout, std::move(callback));
}

std::optional<ActiveToplevel> CompositorPlatform::activeToplevel() const {
  if (compositors::isKde() && m_kwinActiveWindow != nullptr && m_kwinActiveWindow->isAvailable()) {
    return m_kwinActiveWindow->current();
  }
  if (compositors::detect() == compositors::CompositorKind::Mango && m_workspaces != nullptr) {
    wl_output* const selected = m_workspaces->mangoIpcSelectedOutput();
    if (selected != nullptr) {
      const auto hints = m_workspaces->mangoIpcFocusedClientOnOutput(selected);
      if (hints.has_value()) {
        const auto& [title, appId] = *hints;
        if (title.empty() && appId.empty()) {
          return std::nullopt;
        }
        if (auto matched = m_toplevels.matchToplevelByTitleAndAppId(title, appId, selected); matched.has_value()) {
          return matched;
        }
        return ActiveToplevel{
            .title = title,
            .appId = appId,
            .identifier = appId + ":" + title,
            .handle = nullptr,
        };
      }
    }
  }
  if (compositors::detect() == compositors::CompositorKind::Dwl && m_workspaces != nullptr) {
    wl_output* const selected = m_workspaces->dwlIpcSelectedOutput();
    if (selected != nullptr) {
      const auto hints = m_workspaces->dwlIpcFocusedClientOnOutput(selected);
      if (hints.has_value()) {
        const auto& [title, appId] = *hints;
        if (title.empty() && appId.empty()) {
          return std::nullopt;
        }
        if (auto matched = m_toplevels.matchToplevelByTitleAndAppId(title, appId, selected); matched.has_value()) {
          return matched;
        }
        return ActiveToplevel{
            .title = title,
            .appId = appId,
            .identifier = appId + ":" + title,
            .handle = nullptr,
        };
      }
    }
  }
  return m_toplevels.activeToplevel();
}

wl_output* CompositorPlatform::activeToplevelOutput() const {
  if (compositors::isKde() && m_kwinActiveWindow != nullptr) {
    if (const auto focusedName = m_kwinActiveWindow->focusedOutputName(); focusedName.has_value()) {
      if (wl_output* output = resolveOutputName(*focusedName); output != nullptr) {
        return output;
      }
    }
  }
  if (compositors::detect() == compositors::CompositorKind::Mango && m_workspaces != nullptr) {
    if (wl_output* selected = m_workspaces->mangoIpcSelectedOutput(); selected != nullptr) {
      return selected;
    }
  }
  if (compositors::detect() == compositors::CompositorKind::Dwl && m_workspaces != nullptr) {
    if (wl_output* selected = m_workspaces->dwlIpcSelectedOutput(); selected != nullptr) {
      return selected;
    }
  }
  return m_toplevels.activeToplevelOutput();
}

std::vector<std::string> CompositorPlatform::runningAppIds(wl_output* outputFilter) const {
  if (compositors::isUmbriel() && hasExactWindowIdentity()) {
    std::vector<std::string> ids;
    for (const auto& window : m_workspaceMetadataBackend->workspaceWindows(connectorNameForOutput(outputFilter))) {
      if (!window.appId.empty() && m_toplevels.extHandleForIdentifier(window.windowId) != nullptr) {
        ids.push_back(window.appId);
      }
    }
    return ids;
  }
  if (compositors::isKde() && m_kwinActiveWindow != nullptr && m_kwinActiveWindow->isAvailable()) {
    // Per-monitor taskbar: KWin tags every window with its output, so filter here. When a filter is
    // set the (possibly empty) KWin answer is authoritative; falling through would list every window.
    const std::string outputName = connectorNameForOutput(outputFilter);
    const auto ids = m_kwinActiveWindow->runningAppIds(outputName);
    if (!ids.empty() || !outputName.empty()) {
      return ids;
    }
  }
  return m_toplevels.runningAppIds(outputFilter);
}

std::vector<ToplevelInfo> CompositorPlatform::windowsForApp(
    const std::string& idLower, const std::string& wmClassLower, wl_output* outputFilter
) const {
  if (compositors::isUmbriel() && hasExactWindowIdentity()) {
    return enrichedWindowsForApp(idLower, wmClassLower, outputFilter);
  }
  if (compositors::isKde() && m_kwinActiveWindow != nullptr && m_kwinActiveWindow->isAvailable()) {
    const std::string outputName = connectorNameForOutput(outputFilter);
    const auto kdeWindows = m_kwinActiveWindow->windowsForApp(idLower, wmClassLower, outputName);
    if (!kdeWindows.empty() || !outputName.empty()) {
      return kdeWindows;
    }
  }

  auto windows = m_toplevels.windowsForApp(idLower, wmClassLower, outputFilter);
  for (auto& window : windows) {
    window.minimizeState = windowMinimizeState(window);
  }
  if (!compositors::isHyprland() || m_hyprlandToplevelMapping == nullptr || !m_hyprlandToplevelMapping->available()) {
    return windows;
  }

  const auto outputWindowIds = outputScopedWindowIds(m_workspaces.get(), outputFilter);
  dropWindowsOnOtherOutputs(windows, *m_hyprlandToplevelMapping, outputWindowIds);

  if (!m_toplevels.hasExtList()) {
    return windows;
  }
  mergeHyprlandExtWindows(
      windows, m_toplevels.extWindowsForApp(idLower, wmClassLower), *m_hyprlandToplevelMapping,
      outputFilter != nullptr ? &outputWindowIds : nullptr
  );
  return windows;
}

std::vector<ToplevelInfo> CompositorPlatform::windowsWithoutAppId(wl_output* outputFilter) const {
  if (compositors::isUmbriel() && hasExactWindowIdentity()) {
    return enrichedWindowsWithoutAppId(outputFilter);
  }
  auto windows = m_toplevels.windowsWithoutAppId(outputFilter);
  for (auto& window : windows) {
    window.minimizeState = windowMinimizeState(window);
  }
  if (!compositors::isHyprland() || m_hyprlandToplevelMapping == nullptr || !m_hyprlandToplevelMapping->available()) {
    return windows;
  }
  const auto outputWindowIds = outputScopedWindowIds(m_workspaces.get(), outputFilter);
  dropWindowsOnOtherOutputs(windows, *m_hyprlandToplevelMapping, outputWindowIds);

  if (!m_toplevels.hasExtList()) {
    return windows;
  }
  mergeHyprlandExtWindows(
      windows, m_toplevels.extWindowsWithoutAppId(), *m_hyprlandToplevelMapping,
      outputFilter != nullptr ? &outputWindowIds : nullptr
  );
  return windows;
}

std::vector<ToplevelInfo> CompositorPlatform::enrichedWindowsForApp(
    const std::string& idLower, const std::string& wmClassLower, wl_output* outputFilter
) const {
  if (m_workspaceMetadataBackend != nullptr
      && m_workspaceMetadataBackend->hasExactWindowIdentity()
      && m_toplevels.hasExtList()) {
    auto windows = m_toplevels.extWindowsForApp(idLower, wmClassLower);
    for (auto& w : windows) {
      w.exactIdentity = true;
      w.minimizeState = windowMinimizeState(w);
    }
    if (!windows.empty()) {
      retainToplevelsWithWindowIds(windows, windowIdsFromAssignments(workspaceWindowAssignments(outputFilter)));
    }
    // Do not fall back to title/app-id matching while one side of the exact
    // identity join is still pending. The ext `done` or IPC update will retry.
    return windows;
  }
  return windowsForApp(idLower, wmClassLower, outputFilter);
}

std::vector<ToplevelInfo> CompositorPlatform::enrichedWindowsWithoutAppId(wl_output* outputFilter) const {
  if (m_workspaceMetadataBackend != nullptr
      && m_workspaceMetadataBackend->hasExactWindowIdentity()
      && m_toplevels.hasExtList()) {
    auto windows = m_toplevels.extWindowsWithoutAppId();
    for (auto& w : windows) {
      w.exactIdentity = true;
      w.minimizeState = windowMinimizeState(w);
    }
    if (!windows.empty()) {
      retainToplevelsWithWindowIds(windows, windowIdsFromAssignments(workspaceWindowAssignments(outputFilter)));
    }
    return windows;
  }
  return windowsWithoutAppId(outputFilter);
}

bool CompositorPlatform::hasExactWindowIdentity() const noexcept {
  return m_workspaceMetadataBackend != nullptr
      && m_workspaceMetadataBackend->hasExactWindowIdentity()
      && m_toplevels.hasExtList();
}

void CompositorPlatform::activateToplevel(zwlr_foreign_toplevel_handle_v1* handle) {
  m_toplevels.activateToplevel(handle);
}

void CompositorPlatform::activateToplevelForAppId(std::string_view appId) {
  if (appId.empty()) {
    return;
  }
  const std::string idLower = StringUtils::toLower(appId);
  const auto windows = windowsForApp(idLower, idLower);
  if (windows.empty()) {
    return;
  }
  activateToplevelInfo(windows.back());
}

void CompositorPlatform::activateToplevelInfo(const ToplevelInfo& window) {
  if (window.exactIdentity && !window.identifier.empty() && m_workspaceMetadataBackend != nullptr) {
    m_workspaceMetadataBackend->focusWindowById(window.identifier);
    return;
  }
  if (window.handle != nullptr) {
    activateToplevel(window.handle);
    return;
  }
  if (compositors::isKde() && m_kwinActiveWindow != nullptr && m_kwinActiveWindow->isAvailable()) {
    activateKdeWindow(window.title, window.appId, window.identifier);
    return;
  }
  if (!window.identifier.empty()) {
    focusCompositorWindow(window.identifier);
  }
}

std::optional<WindowMinimizeState> CompositorPlatform::windowMinimizeState(const ToplevelInfo& window) const {
  if (compositors::isUmbriel()
      && m_workspaceMetadataBackend != nullptr
      && window.exactIdentity
      && m_toplevels.extHandleForIdentifier(window.identifier) != nullptr) {
    return m_workspaceMetadataBackend->windowMinimizeState(window.identifier);
  }
  if (compositors::isKde() && m_kwinActiveWindow != nullptr && m_kwinActiveWindow->isAvailable()) {
    return m_kwinActiveWindow->windowMinimizeState(window.identifier);
  }
  if (usesWlrToplevelState()) {
    if (const auto minimized = m_toplevels.toplevelMinimized(window.handle); minimized.has_value()) {
      return WindowMinimizeState{.minimized = *minimized, .minimizable = true};
    }
  }
  return std::nullopt;
}

bool CompositorPlatform::minimizeToplevelInfo(const ToplevelInfo& window) {
  const auto state = windowMinimizeState(window);
  if (!state.has_value() || !state->minimizable || state->minimized) {
    return false;
  }
  if (compositors::isUmbriel()) {
    return m_workspaceMetadataBackend->minimizeWindowById(window.identifier);
  }
  if (compositors::isKde()) {
    return m_kwinActiveWindow->minimizeWindow(window.identifier);
  }
  return usesWlrToplevelState() && m_toplevels.minimizeToplevel(window.handle);
}

void CompositorPlatform::activateOrMinimizeToplevelInfo(const ToplevelInfo& window) {
  const auto state = windowMinimizeState(window);
  const auto active = activeToplevel();
  const bool focused = window.handle != nullptr ? active.has_value() && active->handle == window.handle
      : window.exactIdentity
      ? focusedCompositorWindowId() == std::optional(window.identifier)
      : active.has_value() && !window.identifier.empty() && active->identifier == window.identifier;
  if (state.has_value() && !state->minimized && state->minimizable && focused) {
    (void)minimizeToplevelInfo(window);
    return;
  }
  activateToplevelInfo(window);
}

std::optional<bool> CompositorPlatform::hasUnminimizedToplevels(wl_output* outputFilter) const {
  bool sawWindow = false;
  bool unknown = false;
  const auto inspect = [&](const std::vector<ToplevelInfo>& windows) {
    for (const auto& window : windows) {
      sawWindow = true;
      if (!window.minimizeState.has_value()) {
        unknown = true;
      } else if (!window.minimizeState->minimized) {
        return true;
      }
    }
    return false;
  };
  for (const auto& appId : runningAppIds(outputFilter)) {
    const auto lower = StringUtils::toLower(appId);
    if (inspect(enrichedWindowsForApp(lower, lower, outputFilter))) {
      return true;
    }
  }
  if (inspect(enrichedWindowsWithoutAppId(outputFilter))) {
    return true;
  }
  return sawWindow && !unknown ? std::optional(false) : std::nullopt;
}

void CompositorPlatform::closeToplevel(zwlr_foreign_toplevel_handle_v1* handle) { m_toplevels.closeToplevel(handle); }

void CompositorPlatform::closeToplevelInfo(const ToplevelInfo& window) {
  if (window.handle != nullptr) {
    closeToplevel(window.handle);
    return;
  }
  if (window.exactIdentity && !window.identifier.empty() && m_workspaceMetadataBackend != nullptr) {
    m_workspaceMetadataBackend->closeWindowById(window.identifier);
    return;
  }
  if (compositors::isKde() && m_kwinActiveWindow != nullptr && m_kwinActiveWindow->isAvailable()) {
    m_kwinActiveWindow->closeWindow(window.title, window.appId, window.identifier);
  }
}

bool CompositorPlatform::containsWlrToplevelHandle(zwlr_foreign_toplevel_handle_v1* handle) const {
  return m_toplevels.containsWlrToplevelHandle(handle);
}

void CompositorPlatform::setToplevelChangeCallback(ChangeCallback callback) {
  m_toplevelChangeCallback = std::move(callback);
}

void CompositorPlatform::bindHyprlandToplevelMappingManager(hyprland_toplevel_mapping_manager_v1* manager) {
  if (manager == nullptr) {
    if (m_hyprlandToplevelMapping != nullptr) {
      m_hyprlandToplevelMapping->cleanup();
      m_hyprlandToplevelMapping.reset();
    }
    return;
  }
  if (m_hyprlandToplevelMapping == nullptr) {
    m_hyprlandToplevelMapping = std::make_unique<compositors::hyprland::HyprlandToplevelMapping>();
    m_hyprlandToplevelMapping->setChangeCallback([this] { notifyToplevelsChanged(); });
  }
  m_hyprlandToplevelMapping->initialize(manager);
  syncHyprlandToplevelMappings();
}

void CompositorPlatform::syncHyprlandToplevelMappings() {
  if (m_hyprlandToplevelMapping == nullptr || !m_hyprlandToplevelMapping->available()) {
    return;
  }
  std::vector<zwlr_foreign_toplevel_handle_v1*> wlrHandles;
  m_toplevels.visitWlrToplevelHandles([&](zwlr_foreign_toplevel_handle_v1* handle) { wlrHandles.push_back(handle); });
  m_hyprlandToplevelMapping->syncWlrHandles(wlrHandles);

  if (compositors::isHyprland() && m_toplevels.hasExtList()) {
    std::vector<ext_foreign_toplevel_handle_v1*> extHandles;
    m_toplevels.visitExtToplevelHandles([&](ext_foreign_toplevel_handle_v1* handle) { extHandles.push_back(handle); });
    m_hyprlandToplevelMapping->syncExtHandles(extHandles);
  }
}

void CompositorPlatform::notifyToplevelsChanged() {
  if (m_toplevelNotifyPending) {
    return;
  }
  m_toplevelNotifyPending = true;
  DeferredCall::callLater([this, alive = std::weak_ptr<int>(m_lifetime)] {
    if (alive.expired()) {
      return;
    }
    m_toplevelNotifyPending = false;
    dispatchToplevelsChanged();
  });
}

void CompositorPlatform::dispatchToplevelsChanged() {
  syncHyprlandToplevelMappings();
  if (syncLabwcMetadata() && m_workspaceChangeCallback) {
    // Window open/close/focus changes occupancy on labwc: re-evaluate
    // workspace widgets and smart auto-hide.
    m_workspaceChangeCallback();
  }
  if (m_toplevelChangeCallback) {
    m_toplevelChangeCallback();
  }
}

bool CompositorPlatform::syncLabwcMetadata() const {
  auto* labwcBackend = dynamic_cast<LabwcWorkspaceBackend*>(m_workspaceMetadataBackend.get());
  if (labwcBackend == nullptr) {
    return false;
  }
  return labwcBackend->sync();
}

std::optional<std::string>
CompositorPlatform::compositorWindowIdForToplevel(zwlr_foreign_toplevel_handle_v1* handle) const {
  if (m_hyprlandToplevelMapping == nullptr) {
    return std::nullopt;
  }
  return m_hyprlandToplevelMapping->windowIdForWlrHandle(handle);
}

std::optional<std::string>
CompositorPlatform::compositorWindowIdForExtToplevel(ext_foreign_toplevel_handle_v1* handle) const {
  if (m_hyprlandToplevelMapping == nullptr) {
    return std::nullopt;
  }
  return m_hyprlandToplevelMapping->windowIdForExtHandle(handle);
}

std::optional<std::string> CompositorPlatform::compositorWindowIdForToplevelInfo(const ToplevelInfo& info) const {
  if (info.handle != nullptr) {
    if (const auto id = compositorWindowIdForToplevel(info.handle); id.has_value() && !id->empty()) {
      return id;
    }
  }
  if (info.extHandle != nullptr) {
    if (const auto id = compositorWindowIdForExtToplevel(info.extHandle); id.has_value() && !id->empty()) {
      return id;
    }
  }
  return std::nullopt;
}

zwlr_foreign_toplevel_handle_v1*
CompositorPlatform::toplevelHandleForCompositorWindowId(const std::string_view windowId) const {
  if (m_hyprlandToplevelMapping == nullptr) {
    return nullptr;
  }
  return m_hyprlandToplevelMapping->wlrHandleForWindowId(windowId);
}

bool CompositorPlatform::isCompositorWindowIdKnown(const std::string_view windowId) const {
  if (m_hyprlandToplevelMapping == nullptr || !m_hyprlandToplevelMapping->available()) {
    return false;
  }

  const auto normalized = compositors::hyprland::normalizeWindowId(windowId);
  if (normalized.empty()) {
    return false;
  }

  if (const auto* wlrHandle = m_hyprlandToplevelMapping->wlrHandleForWindowId(normalized)) {
    bool live = false;
    m_toplevels.visitWlrToplevelHandles([&](zwlr_foreign_toplevel_handle_v1* handle) {
      if (handle == wlrHandle) {
        live = true;
      }
    });
    if (live) {
      return true;
    }
  }

  if (const auto* extHandle = m_hyprlandToplevelMapping->extHandleForWindowId(normalized);
      extHandle && extToplevelIsLive(extHandle)) {
    return true;
  }

  return false;
}

std::optional<std::string> CompositorPlatform::focusedCompositorWindowId() const {
  if (m_workspaces != nullptr) {
    if (auto id = m_workspaces->focusedWindowId(); id.has_value() && !id->empty()) {
      return id;
    }
  }
  if (m_workspaceMetadataBackend != nullptr) {
    if (auto id = m_workspaceMetadataBackend->focusedWindowId(); id.has_value() && !id->empty()) {
      return id;
    }
  }
  return std::nullopt;
}

ext_foreign_toplevel_handle_v1*
CompositorPlatform::extHandleForCompositorWindowId(const std::string_view windowId) const {
  ext_foreign_toplevel_handle_v1* extHandle = nullptr;
  if (m_hyprlandToplevelMapping != nullptr && m_hyprlandToplevelMapping->available()) {
    const auto normalized = compositors::hyprland::normalizeWindowId(windowId);
    if (normalized.empty()) {
      return nullptr;
    }
    extHandle = m_hyprlandToplevelMapping->extHandleForWindowId(normalized);
  } else if (hasExactExtToplevelIdentity()) {
    extHandle = m_toplevels.extHandleForIdentifier(windowId);
  }
  if (extHandle == nullptr) {
    return nullptr;
  }
  return extToplevelIsLive(extHandle) ? extHandle : nullptr;
}

bool CompositorPlatform::extToplevelIsLive(const ext_foreign_toplevel_handle_v1* handle) const {
  bool live = false;
  m_toplevels.visitExtToplevelHandles([&](ext_foreign_toplevel_handle_v1* candidate) {
    if (candidate == handle) {
      live = true;
    }
  });
  return live;
}

std::optional<std::string> CompositorPlatform::focusedExtToplevelIdentifier() const {
  const auto id = m_workspaces != nullptr ? m_workspaces->focusedExtToplevelIdentifier() : std::nullopt;
  return id && !id->empty() ? id : std::nullopt;
}

bool CompositorPlatform::hasExactExtToplevelIdentity() const noexcept {
  return hasExactWindowIdentity()
      || (m_hyprlandToplevelMapping != nullptr && m_hyprlandToplevelMapping->available() && m_toplevels.hasExtList())
      || (m_workspaces != nullptr && m_toplevels.hasExtList() && m_workspaces->publishesExtToplevelIdentity());
}

void CompositorPlatform::setWorkspaceChangeCallback(ChangeCallback callback) {
  m_workspaceChangeCallback = std::move(callback);
  m_lastWorkspaceModelSnapshot = workspaceModelSnapshot();
  m_lastFocusedCompositorWindowId = focusedCompositorWindowId();
  auto wrapper = [this] {
    auto nextSnapshot = workspaceModelSnapshot();
    auto nextFocused = focusedCompositorWindowId();
    if (sameWorkspaceModelSnapshot(nextSnapshot, m_lastWorkspaceModelSnapshot)
        && nextFocused == m_lastFocusedCompositorWindowId) {
      return;
    }
    m_lastWorkspaceModelSnapshot = std::move(nextSnapshot);
    m_lastFocusedCompositorWindowId = std::move(nextFocused);
    if (m_workspaceChangeCallback) {
      m_workspaceChangeCallback();
    }
  };

  if (m_workspaces != nullptr) {
    m_workspaces->setChangeCallback(wrapper);
  }
  if (m_workspaceMetadataBackend != nullptr) {
    m_workspaceMetadataBackend->setChangeCallback(wrapper);
  }
}

void CompositorPlatform::setOverviewChangeCallback(ChangeCallback callback) {
  m_overviewChangeCallback = std::move(callback);
  if (m_workspaceMetadataBackend != nullptr) {
    m_workspaceMetadataBackend->setOverviewChangeCallback(m_overviewChangeCallback);
  }
}

void CompositorPlatform::activateWorkspace(const std::string& id) {
  if (m_workspaces != nullptr) {
    m_workspaces->activate(id);
  }
}

void CompositorPlatform::activateWorkspace(wl_output* output, const std::string& id) {
  if (m_workspaces != nullptr) {
    m_workspaces->activateForOutput(output, id);
  }
}

void CompositorPlatform::activateWorkspace(wl_output* output, const Workspace& workspace) {
  if (m_workspaces != nullptr) {
    m_workspaces->activateForOutput(output, workspace);
  }
}

std::size_t CompositorPlatform::addWorkspacePollFds(std::vector<pollfd>& fds) const {
  const auto start = fds.size();
  if (m_workspaces != nullptr && m_workspaces->pollFd() >= 0) {
    fds.push_back({.fd = m_workspaces->pollFd(), .events = m_workspaces->pollEvents(), .revents = 0});
  }
  if (m_workspaceMetadataBackend != nullptr && m_workspaceMetadataBackend->pollFd() >= 0) {
    fds.push_back(
        {.fd = m_workspaceMetadataBackend->pollFd(), .events = m_workspaceMetadataBackend->pollEvents(), .revents = 0}
    );
  }
  return start;
}

int CompositorPlatform::workspacePollTimeoutMs() const noexcept {
  int timeout = m_workspaces != nullptr ? m_workspaces->pollTimeoutMs() : -1;
  if (m_workspaceMetadataBackend != nullptr) {
    const int trackerTimeout = m_workspaceMetadataBackend->pollTimeoutMs();
    if (trackerTimeout >= 0 && (timeout < 0 || trackerTimeout < timeout)) {
      timeout = trackerTimeout;
    }
  }
  return timeout;
}

void CompositorPlatform::dispatchWorkspacePoll(const std::vector<pollfd>& fds, std::size_t startIdx) {
  std::size_t index = startIdx;
  if (m_workspaces != nullptr) {
    short revents = 0;
    if (m_workspaces->pollFd() >= 0 && index < fds.size() && fds[index].fd == m_workspaces->pollFd()) {
      revents = fds[index].revents;
      ++index;
    }
    m_workspaces->dispatchPoll(revents);
  }

  if (m_workspaceMetadataBackend != nullptr) {
    short revents = 0;
    if (m_workspaceMetadataBackend->pollFd() >= 0
        && index < fds.size()
        && fds[index].fd == m_workspaceMetadataBackend->pollFd()) {
      revents = fds[index].revents;
    }
    m_workspaceMetadataBackend->dispatchPoll(revents);
  }
}

std::vector<Workspace> CompositorPlatform::workspaces() const {
  syncLabwcMetadata();
  auto current = m_workspaces != nullptr ? m_workspaces->all() : std::vector<Workspace>{};
  if (m_workspaceMetadataBackend != nullptr) {
    m_workspaceMetadataBackend->apply(current);
  }
  if (compositors::isKde() && m_kwinActiveWindow != nullptr && m_kwinActiveWindow->isAvailable()) {
    applyKdeWorkspaceOccupancy(current, m_kwinActiveWindow->trackedWorkspaceWindows(), {});
  }
  if (m_workspaceAlertService != nullptr) {
    m_workspaceAlertService->applyOverlay(current);
  }
  return current;
}

std::vector<Workspace> CompositorPlatform::workspaces(wl_output* output) const {
  syncLabwcMetadata();
  auto current = m_workspaces != nullptr ? m_workspaces->forOutput(output) : std::vector<Workspace>{};
  if (m_workspaceMetadataBackend != nullptr) {
    m_workspaceMetadataBackend->apply(current, connectorNameForOutput(output));
  }
  if (compositors::isKde() && m_kwinActiveWindow != nullptr && m_kwinActiveWindow->isAvailable()) {
    applyKdeWorkspaceOccupancy(current, m_kwinActiveWindow->trackedWorkspaceWindows(), connectorNameForOutput(output));
  }
  if (m_workspaceAlertService != nullptr) {
    m_workspaceAlertService->applyOverlay(current);
  }
  return current;
}

void CompositorPlatform::setWorkspaceAlertService(WorkspaceAlertService* service) noexcept {
  m_workspaceAlertService = service;
}

bool CompositorPlatform::isKnownWorkspaceAlertKey(std::string_view workspaceId) const {
  if (workspaceId.empty()) {
    return false;
  }
  const auto& outputs = m_wayland.outputs();
  if (outputs.empty()) {
    return WorkspaceAlertService::isKnownWorkspaceToken(workspaceId, workspaces());
  }
  return std::ranges::any_of(outputs, [&](const auto& output) {
    return WorkspaceAlertService::isKnownWorkspaceToken(workspaceId, workspaces(output.output));
  });
}

std::optional<std::string> CompositorPlatform::workspaceAlertKeyForWindow(std::string_view windowId) const {
  if (windowId.empty()) {
    return std::nullopt;
  }
  // The assignment key is the backend's own workspace handle; the alert overlay
  // matches it against a workspace's id/name/index, so store it directly once
  // it resolves to a current workspace.
  const auto resolveForOutput = [this, windowId](wl_output* output) -> std::optional<std::string> {
    auto token = WorkspaceAlertService::workspaceTokenForWindow(windowId, workspaceWindowAssignments(output));
    if (token.has_value() && WorkspaceAlertService::isKnownWorkspaceToken(*token, workspaces(output))) {
      return token;
    }
    return std::nullopt;
  };

  const auto& outputs = m_wayland.outputs();
  if (outputs.empty()) {
    return resolveForOutput(nullptr);
  }
  for (const auto& output : outputs) {
    if (auto token = resolveForOutput(output.output); token.has_value()) {
      return token;
    }
  }
  return std::nullopt;
}

std::size_t CompositorPlatform::clearActiveWorkspaceAlerts(wl_output* output) {
  if (m_workspaceAlertService == nullptr || m_workspaceAlertService->empty()) {
    return 0;
  }
  return m_workspaceAlertService->clearActive(workspaces(output));
}

std::size_t CompositorPlatform::clearActiveWorkspaceAlerts() {
  if (m_workspaceAlertService == nullptr || m_workspaceAlertService->empty()) {
    return 0;
  }
  std::size_t cleared = 0;
  const auto& outputs = m_wayland.outputs();
  if (outputs.empty()) {
    return m_workspaceAlertService->clearActive(workspaces());
  }
  for (const auto& output : outputs) {
    cleared += m_workspaceAlertService->clearActive(workspaces(output.output));
  }
  return cleared;
}

std::unordered_map<std::string, std::vector<std::string>>
CompositorPlatform::appIdsByWorkspace(wl_output* outputFilter) const {
  if (compositors::isKde() && m_kwinActiveWindow != nullptr && m_kwinActiveWindow->isAvailable()) {
    const auto tracked =
        kdeTrackedWindowsForOutput(m_kwinActiveWindow->trackedWorkspaceWindows(), connectorNameForOutput(outputFilter));
    if (!tracked.empty()) {
      const auto knownWorkspaces = this->workspaces(outputFilter);
      const auto assignments = kdeWorkspaceAssignmentsFromTracked(tracked, knownWorkspaces);
      std::unordered_map<std::string, std::vector<std::string>> grouped;
      for (const auto& row : assignments) {
        if (row.workspaceKey.empty() || row.appId.empty()) {
          continue;
        }
        grouped[row.workspaceKey].push_back(row.appId);
      }
      if (!grouped.empty()) {
        return grouped;
      }
    }
  }
  if (m_workspaceMetadataBackend != nullptr) {
    const auto fromMetadata = m_workspaceMetadataBackend->appIdsByWorkspace(connectorNameForOutput(outputFilter));
    if (!fromMetadata.empty()) {
      return fromMetadata;
    }
  }
  return m_workspaces != nullptr ? m_workspaces->appIdsByWorkspace(outputFilter)
                                 : std::unordered_map<std::string, std::vector<std::string>>{};
}

std::vector<std::string> CompositorPlatform::workspaceDisplayKeys(wl_output* outputFilter) const {
  if (m_workspaceMetadataBackend != nullptr) {
    return m_workspaceMetadataBackend->workspaceKeys(connectorNameForOutput(outputFilter));
  }
  return {};
}

std::vector<WorkspaceWindowAssignment> CompositorPlatform::workspaceWindowAssignments(wl_output* outputFilter) const {
  syncLabwcMetadata();
  if (compositors::isKde() && m_kwinActiveWindow != nullptr && m_kwinActiveWindow->isAvailable()) {
    const auto tracked =
        kdeTrackedWindowsForOutput(m_kwinActiveWindow->trackedWorkspaceWindows(), connectorNameForOutput(outputFilter));
    if (!tracked.empty()) {
      return kdeWorkspaceAssignmentsFromTracked(tracked, this->workspaces(outputFilter));
    }
  }
  std::vector<WorkspaceWindow> windows;
  if (m_workspaceMetadataBackend != nullptr) {
    windows = m_workspaceMetadataBackend->workspaceWindows(connectorNameForOutput(outputFilter));
  }
  if (windows.empty() && m_workspaces != nullptr) {
    windows = m_workspaces->workspaceWindows(outputFilter);
  }

  std::vector<WorkspaceWindowAssignment> result;
  result.reserve(windows.size());
  for (const auto& window : windows) {
    auto [iconName, iconPixels] = m_toplevels.iconForIdentifier(window.windowId);
    result.push_back(
        WorkspaceWindowAssignment{
            .windowId = window.windowId,
            .workspaceKey = window.workspaceKey,
            .appId = window.appId,
            .title = window.title,
            .x = window.x,
            .y = window.y,
            .iconName = std::move(iconName),
            .iconPixels = std::move(iconPixels),
            .minimizeState = window.minimizeState,
        }
    );
  }
  return result;
}

std::vector<std::string> CompositorPlatform::openOverlayWorkspaceKeys(wl_output* outputFilter) const {
  return m_workspaces != nullptr ? m_workspaces->openOverlayWorkspaceKeys(outputFilter) : std::vector<std::string>{};
}

bool CompositorPlatform::hasOnScreenOverlay(wl_output* outputFilter) const {
  return m_workspaceMetadataBackend != nullptr
      && m_workspaceMetadataBackend->hasOnScreenOverlay(connectorNameForOutput(outputFilter));
}

TaskbarAssignmentMode CompositorPlatform::taskbarAssignmentMode() const noexcept {
  return m_workspaces != nullptr ? m_workspaces->taskbarAssignmentMode() : TaskbarAssignmentMode::Generic;
}

bool CompositorPlatform::supportsTaskbarWorkspaceGrouping() const noexcept {
  if (taskbarAssignmentMode() == TaskbarAssignmentMode::WorkspaceOccurrenceTitle) {
    return true;
  }
  if (m_kwinActiveWindow != nullptr && m_kwinActiveWindow->isAvailable()) {
    return true;
  }
  if (m_hyprlandToplevelMapping != nullptr && m_hyprlandToplevelMapping->available()) {
    return true;
  }

  if (m_workspaces != nullptr && std::string_view(m_workspaces->backendName()) != "none") {
    return true;
  }
  if (m_workspaceMetadataBackend != nullptr && !m_workspaceMetadataBackend->workspaceKeys({}).empty()) {
    return true;
  }
  return false;
}

std::unordered_map<std::uintptr_t, WorkspaceWindow> CompositorPlatform::assignTaskbarWindows(
    const std::vector<TaskbarWindowCandidate>& windows, wl_output* outputFilter
) const {
  return m_workspaces != nullptr ? m_workspaces->assignTaskbarWindows(windows, outputFilter)
                                 : std::unordered_map<std::uintptr_t, WorkspaceWindow>{};
}

void CompositorPlatform::focusCompositorWindow(const std::string& windowId, bool warpPointer) const {
  if (usesWlrToplevelState() && toplevel_identity::isWlr(windowId)) {
    m_toplevels.visitWlrToplevels([&](const WlrToplevelSnapshot& window) {
      if (toplevel_identity::wlr(reinterpret_cast<std::uintptr_t>(window.handle)) == windowId) {
        m_toplevels.activateToplevel(window.handle);
      }
    });
    return;
  }
  if (compositors::isKde() && m_kwinActiveWindow != nullptr && m_kwinActiveWindow->isAvailable() && !windowId.empty()) {
    m_kwinActiveWindow->activateWindow({}, {}, windowId, warpPointer);
    return;
  }
  if (m_workspaceMetadataBackend != nullptr && m_workspaceMetadataBackend->focusWindowById(windowId, warpPointer)) {
    return;
  }
  if (m_workspaces != nullptr) {
    m_workspaces->focusWindow(windowId);
  }
}

void CompositorPlatform::prepareAppLaunchOnOutput(wl_output* output) {
  if (output == nullptr || m_runtimeRegistry == nullptr || !compositors::isHyprland()) {
    return;
  }
  const std::string connector = connectorNameForOutput(output);
  if (connector.empty()) {
    return;
  }
  (void)compositors::hyprland::focusOutput(m_runtimeRegistry->hyprland(), connector);
}

void CompositorPlatform::moveToplevelToOutput(const ToplevelInfo& window, wl_output* output) {
  if (output == nullptr || m_runtimeRegistry == nullptr || !compositors::isHyprland()) {
    return;
  }
  const std::string connector = connectorNameForOutput(output);
  if (connector.empty()) {
    return;
  }

  syncHyprlandToplevelMappings();
  const auto windowId = compositorWindowIdForToplevelInfo(window);
  if (!windowId.has_value() || windowId->empty()) {
    return;
  }
  const auto normalized = compositors::hyprland::normalizeWindowId(*windowId);
  if (normalized.empty()) {
    return;
  }
  const std::string selector = "address:0x" + normalized;
  (void)compositors::hyprland::moveWindowToOutput(m_runtimeRegistry->hyprland(), selector, connector);
}

void CompositorPlatform::activateKdeWindow(
    const std::string& title, const std::string& appId, const std::string& uuid
) {
  if (m_kwinActiveWindow != nullptr && m_kwinActiveWindow->isAvailable()) {
    m_kwinActiveWindow->activateWindow(title, appId, uuid);
  }
}

bool CompositorPlatform::cycleKeyboardLayout() const {
  return m_keyboardLayoutBackend != nullptr && m_keyboardLayoutBackend->cycleLayout();
}

bool CompositorPlatform::hasKeyboardLayoutBackend() const noexcept {
  return m_keyboardLayoutBackend != nullptr && m_keyboardLayoutBackend->isAvailable();
}

std::optional<KeyboardLayoutState> CompositorPlatform::keyboardLayoutState() const {
  if (m_keyboardLayoutBackend == nullptr) {
    return std::nullopt;
  }
  return m_keyboardLayoutBackend->layoutState();
}

std::string CompositorPlatform::currentKeyboardLayoutName() const {
  if (m_keyboardLayoutBackend != nullptr) {
    if (auto backendName = m_keyboardLayoutBackend->currentLayoutName();
        backendName.has_value() && !backendName->empty()) {
      return *backendName;
    }
  }
  return m_wayland.currentKeyboardLayoutName();
}

std::vector<std::string> CompositorPlatform::keyboardLayoutNames() const {
  if (m_keyboardLayoutBackend != nullptr) {
    if (const auto state = m_keyboardLayoutBackend->layoutState(); state.has_value() && !state->names.empty()) {
      if (state->names.size() > 1) {
        return state->names;
      }
      auto waylandNames = m_wayland.keyboardLayoutNames();
      return waylandNames.size() > state->names.size() ? waylandNames : state->names;
    }
  }
  return m_wayland.keyboardLayoutNames();
}

void CompositorPlatform::setKeyboardLayoutChangeCallback(ChangeCallback callback) {
  m_keyboardLayoutChangeCallback = std::move(callback);
  if (m_keyboardLayoutBackend != nullptr) {
    m_keyboardLayoutBackend->setChangeCallback(m_keyboardLayoutChangeCallback);
    m_keyboardLayoutBackend->connectSocket();
  } else {
    // No compositor IPC: the seat's xkb group is the only layout source, so it drives change events.
    m_wayland.setKeyboardLayoutChangeCallback(m_keyboardLayoutChangeCallback);
  }
}

void CompositorPlatform::addKeyboardLayoutPollFds(std::vector<pollfd>& fds) const {
  if (m_keyboardLayoutBackend != nullptr && m_keyboardLayoutBackend->pollFd() >= 0) {
    fds.push_back(
        {.fd = m_keyboardLayoutBackend->pollFd(), .events = m_keyboardLayoutBackend->pollEvents(), .revents = 0}
    );
  }
}

void CompositorPlatform::dispatchKeyboardLayoutPoll(const std::vector<pollfd>& fds, std::size_t startIdx) {
  if (m_keyboardLayoutBackend != nullptr && m_keyboardLayoutBackend->pollFd() >= 0 && startIdx < fds.size()) {
    m_keyboardLayoutBackend->dispatchPoll(fds[startIdx].revents);
  }
}

bool CompositorPlatform::requestSessionExit() const {
  const compositors::CompositorKind compositor = compositors::detect();
  logSessionExitContext(compositor);

  constexpr std::chrono::milliseconds kUwsmProbeTimeout{2000};
  if (process::commandExists("uwsm")
      && process::runSyncWithTimeout({"uwsm", "check", "is-active", "compositor-only"}, kUwsmProbeTimeout).exitCode
          == 0) {
    return process::runAsync({"uwsm", "stop"});
  }

  switch (compositor) {
  case compositors::CompositorKind::Hyprland: {
    auto& runtime = m_runtimeRegistry->hyprland();
    if (runtime.configIsLua()) {
      return runtime.request("dispatch hl.dsp.exit()") != std::nullopt;
    }
    return runtime.request("dispatch exit") != std::nullopt;
  }
  case compositors::CompositorKind::Sway: {
    const auto& command = m_runtimeRegistry->sway().msgCommand();
    if (!command.empty() && process::runAsync(std::vector<std::string>{command, "exit"})) {
      return true;
    }
    break;
  }
  case compositors::CompositorKind::Niri:
    return m_runtimeRegistry->niri().requestAction(
        nlohmann::json{{"Quit", nlohmann::json{{"skip_confirmation", true}}}}, true
    );
  case compositors::CompositorKind::Mango:
    return process::launchFirstAvailable({{"mmsg", "dispatch", "quit"}});
  case compositors::CompositorKind::Dwl:
    break;
  case compositors::CompositorKind::Labwc:
    if (requestLabwcSessionExit()) {
      return true;
    }
    break;
  case compositors::CompositorKind::Umbriel:
    // noctalia's session menu is its own confirmation, so bypass umbriel's.
    if (m_runtimeRegistry->umbriel().requestAction("session-quit", {{"skip_confirmation", true}})) {
      return true;
    }
    break;
  case compositors::CompositorKind::Kde:
  case compositors::CompositorKind::Unknown:
    break;
  }

  return requestLoginSessionExit();
}

bool CompositorPlatform::setOutputPower(bool on) const {
  if (m_outputPowerBackend == nullptr) {
    return false;
  }
  // A failed multi-output request may still have powered off some outputs.
  if (!on) {
    m_lastRequestedOutputPowerState = false;
  }
  if (!m_outputPowerBackend->setOutputPower(m_wayland, on)) {
    return false;
  }
  m_lastRequestedOutputPowerState = on;
  return true;
}

std::unordered_map<std::string, bool> CompositorPlatform::outputPowerStates() const {
  std::unordered_map<std::string, bool> states;
  for (const auto& backend : m_focusedOutputBackends) {
    states = backend->outputPowerStates();
  }
  return states;
}

bool CompositorPlatform::shouldSuppressLockTransition() const {
  if (m_outputPowerOffPending) {
    return true;
  }
  const auto states = outputPowerStates();
  bool hasOutput = false;
  bool allKnown = true;
  for (const auto& output : m_wayland.outputs()) {
    if (!output.done || output.output == nullptr || !output.hasUsableGeometry()) {
      continue;
    }
    hasOutput = true;
    const auto state = states.find(output.connectorName);
    if (state == states.end()) {
      allKnown = false;
    } else if (!state->second) {
      return true;
    }
  }
  if (hasOutput && allKnown) {
    return false;
  }
  return m_lastRequestedOutputPowerState == false;
}

void CompositorPlatform::setOutputPowerChangeCallback(const ChangeCallback& callback) {
  for (auto& backend : m_focusedOutputBackends) {
    backend->setOutputPowerChangeCallback(callback);
  }
}

bool CompositorPlatform::tracksOverviewState() const noexcept {
  return m_workspaceMetadataBackend != nullptr && m_workspaceMetadataBackend->canTrackOverviewState();
}

bool CompositorPlatform::hasOverviewState() const noexcept {
  return m_workspaceMetadataBackend != nullptr && m_workspaceMetadataBackend->hasOverviewState();
}

bool CompositorPlatform::isOverviewOpen() const noexcept {
  if (m_workspaceMetadataBackend == nullptr || !m_workspaceMetadataBackend->hasOverviewState()) {
    return true;
  }
  return m_workspaceMetadataBackend->isOverviewOpen();
}

bool CompositorPlatform::closeOverview() const {
  if (!tracksOverviewState() || !hasOverviewState() || !isOverviewOpen()) {
    return false;
  }
  if (compositors::isUmbriel()) {
    return umbrielRuntime().requestAction("overview-toggle");
  }
  if (compositors::isNiri()) {
    return niriRuntime().requestAction(nlohmann::json{{"ToggleOverview", nlohmann::json::object()}});
  }
  return false;
}

void CompositorPlatform::bindExtWorkspace(ext_workspace_manager_v1* manager) {
  if (m_workspaces != nullptr) {
    m_workspaces->bindExtWorkspace(manager);
  }
}

void CompositorPlatform::bindKdeVirtualDesktop(org_kde_plasma_virtual_desktop_management* management) {
  if (m_workspaces != nullptr) {
    m_workspaces->bindKdeVirtualDesktop(management);
  }
}

void CompositorPlatform::bindDwlIpcWorkspace(zdwl_ipc_manager_v2* manager) {
  if (m_workspaces != nullptr) {
    m_workspaces->bindDwlIpcWorkspace(manager);
  }
}

void CompositorPlatform::onOutputAdded(wl_output* output) {
  if (m_workspaces != nullptr) {
    m_workspaces->onOutputAdded(output);
  }
  if (m_outputPowerBackend != nullptr
      && m_outputPowerBackend->isPerOutputTargeted(m_wayland)
      && m_lastRequestedOutputPowerState.has_value()) {
    m_outputPowerBackend->setOutputPower(m_wayland, *m_lastRequestedOutputPowerState);
  }
}

void CompositorPlatform::onOutputRemoved(wl_output* output) {
  if (m_workspaces != nullptr) {
    m_workspaces->onOutputRemoved(output);
  }
}

wl_output* CompositorPlatform::resolveOutputName(const std::string& outputName) const {
  if (outputName.empty()) {
    return nullptr;
  }
  for (const auto& output : m_wayland.outputs()) {
    if (output.output == nullptr) {
      continue;
    }
    if (output.connectorName == outputName || output.description == outputName) {
      return output.output;
    }
  }
  return nullptr;
}

std::string CompositorPlatform::connectorNameForOutput(wl_output* output) const {
  if (output == nullptr) {
    return {};
  }
  for (const auto& candidate : m_wayland.outputs()) {
    if (candidate.output == output) {
      return candidate.connectorName;
    }
  }
  return {};
}

std::vector<CompositorPlatform::WorkspaceModelSnapshot> CompositorPlatform::workspaceModelSnapshot() const {
  auto sortedAssignments = [](std::vector<WorkspaceWindowAssignment> assignments) {
    std::ranges::sort(assignments, [](const auto& lhs, const auto& rhs) {
      if (lhs.windowId != rhs.windowId) {
        return lhs.windowId < rhs.windowId;
      }
      if (lhs.workspaceKey != rhs.workspaceKey) {
        return lhs.workspaceKey < rhs.workspaceKey;
      }
      return lhs.appId < rhs.appId;
    });
    return assignments;
  };

  auto makeSnapshot = [&](const WaylandOutput* output) {
    auto* wlOutput = output != nullptr ? output->output : nullptr;
    return WorkspaceModelSnapshot{
        .outputName = output != nullptr ? output->name : 0,
        .workspaces = workspaces(wlOutput),
        .assignments = sortedAssignments(workspaceWindowAssignments(wlOutput)),
    };
  };

  std::vector<WorkspaceModelSnapshot> snapshot;
  const auto& outputs = m_wayland.outputs();
  if (outputs.empty()) {
    snapshot.push_back(makeSnapshot(nullptr));
    return snapshot;
  }

  snapshot.reserve(outputs.size());
  for (const auto& output : outputs) {
    snapshot.push_back(makeSnapshot(&output));
  }
  return snapshot;
}

bool CompositorPlatform::sameWorkspaceModelSnapshot(
    const std::vector<WorkspaceModelSnapshot>& lhs, const std::vector<WorkspaceModelSnapshot>& rhs
) {
  auto sameWorkspace = [](const Workspace& a, const Workspace& b) {
    return a.id == b.id
        && a.name == b.name
        && a.index == b.index
        && a.coordinates == b.coordinates
        && a.active == b.active
        && a.urgent == b.urgent
        && a.occupied == b.occupied;
  };
  auto sameAssignment = [](const WorkspaceWindowAssignment& a, const WorkspaceWindowAssignment& b) {
    return a.windowId == b.windowId
        && a.workspaceKey == b.workspaceKey
        && a.appId == b.appId
        && a.title == b.title
        && a.x == b.x
        && a.y == b.y;
  };

  if (lhs.size() != rhs.size()) {
    return false;
  }
  for (std::size_t i = 0; i < lhs.size(); ++i) {
    if (lhs[i].outputName != rhs[i].outputName
        || lhs[i].workspaces.size() != rhs[i].workspaces.size()
        || lhs[i].assignments.size() != rhs[i].assignments.size()) {
      return false;
    }
    for (std::size_t w = 0; w < lhs[i].workspaces.size(); ++w) {
      if (!sameWorkspace(lhs[i].workspaces[w], rhs[i].workspaces[w])) {
        return false;
      }
    }
    for (std::size_t a = 0; a < lhs[i].assignments.size(); ++a) {
      if (!sameAssignment(lhs[i].assignments[a], rhs[i].assignments[a])) {
        return false;
      }
    }
  }
  return true;
}
