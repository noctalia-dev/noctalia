#pragma once

#include "system/window_state.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <poll.h>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

struct wl_output;
struct ext_workspace_manager_v1;
struct org_kde_plasma_virtual_desktop_management;
struct zdwl_ipc_manager_v2;

struct Workspace {
  std::string id;
  std::string name;
  std::vector<std::uint32_t> coordinates;
  std::optional<std::uint32_t> index;
  bool active = false;
  bool urgent = false;
  bool occupied = false;
};

struct WorkspaceWindow {
  std::string windowId;
  std::string workspaceKey;
  std::string appId;
  std::string title;
  std::int32_t x = 0;
  std::int32_t y = 0;
  std::string outputName;
  std::optional<WindowMinimizeState> minimizeState;
};

// A window's on-screen rectangle in global logical coordinates.
struct WindowGeometry {
  std::string windowId;
  std::int32_t x = 0;
  std::int32_t y = 0;
  std::int32_t width = 0;
  std::int32_t height = 0;
  // ext-foreign-toplevel identifier, when the compositor names it next to windowId. Window capture
  // looks the window up by it; otherwise by windowId.
  std::string extIdentifier;
};

struct ToplevelIconPixels;

struct WorkspaceWindowAssignment {
  std::string windowId;
  std::string workspaceKey;
  std::string appId;
  std::string title;
  std::int32_t x = 0;
  std::int32_t y = 0;
  std::string iconName;
  std::shared_ptr<const ToplevelIconPixels> iconPixels;
  std::optional<WindowMinimizeState> minimizeState;
};

struct TaskbarWindowCandidate {
  std::uintptr_t handleKey = 0;
  std::vector<std::string> appIds;
  std::string title;
};

enum class TaskbarAssignmentMode {
  Generic,
  WorkspaceOccurrenceTitle,
};

class WorkspaceBackend {
public:
  using ChangeCallback = std::function<void()>;

  virtual ~WorkspaceBackend() = default;

  virtual const char* backendName() const = 0;
  virtual bool isAvailable() const noexcept = 0;
  virtual void setChangeCallback(ChangeCallback callback) = 0;
  virtual void activate(const std::string& id) = 0;
  virtual void activateForOutput(wl_output* output, const std::string& id) = 0;
  virtual void activateForOutput(wl_output* output, const Workspace& workspace) = 0;
  virtual std::vector<Workspace> all() const = 0;
  virtual std::vector<Workspace> forOutput(wl_output* output) const = 0;
  virtual std::unordered_map<std::string, std::vector<std::string>> appIdsByWorkspace(wl_output* /*output*/) const {
    return {};
  }
  virtual TaskbarAssignmentMode taskbarAssignmentMode() const noexcept { return TaskbarAssignmentMode::Generic; }
  virtual std::unordered_map<std::uintptr_t, WorkspaceWindow>
  assignTaskbarWindows(const std::vector<TaskbarWindowCandidate>& /*windows*/, wl_output* /*output*/) const {
    return {};
  }
  virtual std::vector<WorkspaceWindow> workspaceWindows(wl_output* /*output*/) const { return {}; }
  // Windows currently on screen, topmost first, in global logical coordinates. Empty when the
  // compositor reports no window geometry.
  virtual std::vector<WindowGeometry> visibleWindowGeometries() const { return {}; }
  virtual bool providesWindowGeometry() const noexcept { return false; }
  // Workspace keys of the overlay workspaces currently open on `output` (nullptr = every
  // output), such as Hyprland special workspaces, which backends hide from all()/forOutput().
  // Non-empty means the overlay supersedes the reported active workspace. Keys use the
  // WorkspaceWindow::workspaceKey namespace.
  virtual std::vector<std::string> openOverlayWorkspaceKeys(wl_output* /*output*/) const { return {}; }
  virtual void focusWindow(const std::string& /*windowId*/) {}
  // Ext-foreign-toplevel identifier of the focused window, for compositors that publish one in
  // their IPC tree. Window capture itself needs sway >= 1.12, where
  // ext_foreign_toplevel_image_capture_source_manager_v1 landed. Separate namespace from
  // focusedWindowId(): sway's node ids drive focus/close actions, while this joins the
  // compositor-assigned ext capture source. Read together with publishesExtToplevelIdentity():
  // a nullopt here with true there means the compositor publishes one but has none right now,
  // whereas false there means it never will and callers may fall back.
  virtual std::optional<std::string> focusedExtToplevelIdentifier() const { return std::nullopt; }
  // True only when this compositor is connected and observed publishing the identifier.
  virtual bool publishesExtToplevelIdentity() const noexcept { return false; }
  virtual void cleanup() = 0;

  virtual int pollFd() const noexcept { return -1; }
  virtual short pollEvents() const noexcept { return POLLIN | POLLHUP | POLLERR; }
  virtual int pollTimeoutMs() const noexcept { return -1; }
  virtual void dispatchPoll(short /*revents*/) {}
};

class ExtWorkspaceProtocolBinder {
public:
  virtual ~ExtWorkspaceProtocolBinder() = default;
  virtual void bindExtWorkspace(ext_workspace_manager_v1* manager) = 0;
};

class DwlIpcWorkspaceProtocolBinder {
public:
  virtual ~DwlIpcWorkspaceProtocolBinder() = default;
  virtual void bindDwlIpcWorkspace(zdwl_ipc_manager_v2* manager) = 0;
};

class KdeVirtualDesktopProtocolBinder {
public:
  virtual ~KdeVirtualDesktopProtocolBinder() = default;
  virtual void bindKdeVirtualDesktop(org_kde_plasma_virtual_desktop_management* management) = 0;
};

class WorkspaceOutputNameResolver {
public:
  using Resolver = std::function<std::string(wl_output*)>;

  virtual ~WorkspaceOutputNameResolver() = default;
  virtual void setOutputNameResolver(Resolver resolver) = 0;
};

class WorkspaceSocketConnector {
public:
  virtual ~WorkspaceSocketConnector() = default;
  [[nodiscard]] virtual bool connectSocket() = 0;
};

namespace compositors {

  class WorkspaceMetadataBackend {
  public:
    using ChangeCallback = std::function<void()>;

    virtual ~WorkspaceMetadataBackend() = default;
    virtual void setChangeCallback(ChangeCallback callback) = 0;
    // Overrides take ownership of the callback.
    // NOLINTNEXTLINE(performance-unnecessary-value-param)
    virtual void setWindowChangeCallback(ChangeCallback callback) { (void)callback; }
    // Overrides take ownership of the callback.
    // NOLINTNEXTLINE(performance-unnecessary-value-param)
    virtual void setOverviewChangeCallback(ChangeCallback callback) { (void)callback; }
    virtual int pollFd() const noexcept { return -1; }
    virtual short pollEvents() const noexcept { return POLLIN | POLLHUP | POLLERR; }
    virtual int pollTimeoutMs() const noexcept { return -1; }
    virtual void dispatchPoll(short /*revents*/) {}
    virtual void apply(std::vector<Workspace>& /*workspaces*/, const std::string& /*outputName*/ = {}) const {}
    virtual std::vector<std::string> workspaceKeys(const std::string& /*outputName*/ = {}) const { return {}; }
    // Overlays this backend hides from all()/forOutput() report their presence here instead of through a
    // workspace key: they hold windows without being workspace members. Umbriel's scratchpad answers
    // here; a Hyprland special workspace does not, so a backend that reports neither leaves its overlays
    // invisible to smart auto-hide.
    virtual bool hasOnScreenOverlay(const std::string& /*outputName*/ = {}) const { return false; }
    virtual std::unordered_map<std::string, std::vector<std::string>>
    appIdsByWorkspace(const std::string& /*outputName*/ = {}) const {
      return {};
    }
    virtual std::vector<WorkspaceWindow> workspaceWindows(const std::string& /*outputName*/ = {}) const { return {}; }
    // Windows currently on screen, topmost first. Empty when the compositor reports no window geometry.
    virtual std::vector<WindowGeometry> visibleWindowGeometries() const { return {}; }
    virtual bool providesWindowGeometry() const noexcept { return false; }
    // True when ext-foreign-toplevel identifiers produced by this compositor
    // are exact compositor window IDs suitable for focus/close actions and
    // stable taskbar identity. Backends return true when they can join those
    // identifiers with their own IPC window model.
    virtual bool hasExactWindowIdentity() const noexcept { return false; }
    virtual std::optional<std::string> focusedWindowId() const { return std::nullopt; }
    // Focus a window by its compositor-specific id. Returns true if the backend
    // handled the request (so the caller can skip other focus paths). Named
    // distinctly from WorkspaceBackend::focusWindow so backends that implement
    // both interfaces don't hit a conflicting-return-type override.
    virtual bool focusWindowById(const std::string& /*windowId*/, bool /*warpPointer*/ = false) { return false; }
    virtual bool closeWindowById(const std::string& /*windowId*/) { return false; }
    virtual std::optional<WindowMinimizeState> windowMinimizeState(std::string_view /*windowId*/) const {
      return std::nullopt;
    }
    virtual bool minimizeWindowById(const std::string& /*windowId*/) { return false; }
    virtual bool canTrackOverviewState() const noexcept { return false; }
    virtual bool hasOverviewState() const noexcept { return false; }
    virtual bool isOverviewOpen() const noexcept { return true; }
    virtual void cleanup() = 0;
  };

} // namespace compositors
