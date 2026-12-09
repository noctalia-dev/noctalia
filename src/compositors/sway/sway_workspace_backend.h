#pragma once

#include "compositors/sway/sway_event_handler.h"
#include "compositors/workspace_backend.h"

#include <cstdint>
#include <functional>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

class SwayWorkspaceBackend final : public WorkspaceBackend,
                                   public WorkspaceOutputNameResolver,
                                   public WorkspaceSocketConnector,
                                   public compositors::sway::SwayEventHandler {
public:
  using OutputNameResolver = WorkspaceOutputNameResolver::Resolver;

  SwayWorkspaceBackend(OutputNameResolver outputNameResolver, compositors::sway::SwayRuntime& runtime);

  bool connectSocket() override;
  void setOutputNameResolver(OutputNameResolver outputNameResolver) override;

  const char* backendName() const override { return "sway-ipc"; }
  bool isAvailable() const noexcept override;
  void setChangeCallback(ChangeCallback callback) override;
  void activate(const std::string& id) override;
  void activateForOutput(wl_output* output, const std::string& id) override;
  void activateForOutput(wl_output* output, const Workspace& workspace) override;
  std::vector<Workspace> all() const override;
  std::vector<Workspace> forOutput(wl_output* output) const override;
  std::unordered_map<std::string, std::vector<std::string>> appIdsByWorkspace(wl_output* output) const override;
  TaskbarAssignmentMode taskbarAssignmentMode() const noexcept override {
    return TaskbarAssignmentMode::WorkspaceOccurrenceTitle;
  }
  std::unordered_map<std::uintptr_t, WorkspaceWindow>
  assignTaskbarWindows(const std::vector<TaskbarWindowCandidate>& windows, wl_output* output) const override;
  // Public for tests: feed a sway GET_TREE payload and inspect the parsed state. Production
  // code reaches this only through requestTree() on the IPC socket.
  void parseTree(std::string_view payload);
  // Public for tests: the on-screen views of a GET_TREE reply, topmost first. Views without an
  // ext-foreign-toplevel identifier are left out, since window capture finds windows by it.
  // skipWorkspace names a workspace whose views are left out (Scroll: scaled or in overview).
  static std::vector<WindowGeometry>
  windowGeometriesFromTree(const nlohmann::json& tree, std::string_view skipWorkspace = {});
  std::vector<WindowGeometry> visibleWindowGeometries() const override;
  bool providesWindowGeometry() const noexcept override { return isAvailable(); }
  std::vector<WorkspaceWindow> workspaceWindows(wl_output* output) const override;
  void focusWindow(const std::string& windowId) override;
  std::optional<std::string> focusedExtToplevelIdentifier() const override {
    if (!m_publishesExtToplevelIdentity || m_focusedExtToplevelIdentifier.empty()) {
      return std::nullopt;
    }
    return m_focusedExtToplevelIdentifier;
  }
  // isAvailable() keeps the capability tied to a live sway IPC socket. m_swayBackend is
  // constructed on every compositor, so the latch alone could arm under a stale SWAYSOCK
  // in a non-sway session and leave screenshot-window with no fallback.
  bool publishesExtToplevelIdentity() const noexcept override {
    return isAvailable() && m_publishesExtToplevelIdentity;
  }
  void cleanup() override;

  int pollFd() const noexcept override;
  void dispatchPoll(short revents) override;

  void handleMessage(std::uint32_t type, std::string_view payload) override;
  void handleCleanup() override;
  void handleDisconnect() override;

private:
  struct SwayWorkspace {
    std::string name;
    std::string output;
    bool visible = false;
    bool urgent = false;
    bool occupied = false;
    int num = -1;
    std::size_t ordinal = 0;
  };

  void requestSnapshot();
  void parseWorkspaceList(std::string_view payload);
  void requestTree();
  void refreshFromWorkspaceEvent();
  static Workspace toWorkspace(const SwayWorkspace& workspace);

  OutputNameResolver m_outputNameResolver;
  std::vector<SwayWorkspace> m_workspaces;
  std::unordered_map<std::string, std::size_t> m_workspaceOccupancy;
  std::unordered_map<std::string, std::vector<std::string>> m_workspaceApps;
  std::vector<WorkspaceWindow> m_workspaceWindows;
  // sway publishes ext-foreign-toplevel identifier per view, kept for the focused one
  // only. Empty until a snapshot names it. m_publishesExtToplevelIdentity records that the field
  // was seen.
  std::string m_focusedExtToplevelIdentifier;
  bool m_publishesExtToplevelIdentity = false;
  // Whether the compositor is Scroll, asked once on the first window geometry request.
  mutable std::optional<bool> m_isScroll;
  // Scroll: the focused workspace when it is scaled or in overview, else empty.
  std::string scaledScrollWorkspace() const;
  ChangeCallback m_changeCallback;
};
