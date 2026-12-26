#include "compositors/niri/niri_workspace_backend.h"

#include "compositors/niri/niri_runtime.h"
#include "util/string_utils.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <limits>
#include <nlohmann/json.hpp>
#include <unordered_set>
#include <utility>

namespace {

  std::optional<std::uint64_t> jsonUnsigned(const nlohmann::json& json) {
    if (json.is_number_unsigned()) {
      return json.get<std::uint64_t>();
    }
    if (json.is_number_integer()) {
      const auto value = json.get<std::int64_t>();
      if (value >= 0) {
        return static_cast<std::uint64_t>(value);
      }
    }
    return std::nullopt;
  }

  std::optional<std::int32_t> jsonInt32(const nlohmann::json& json) {
    if (json.is_number_integer()) {
      const auto value = json.get<std::int64_t>();
      if (value < std::numeric_limits<std::int32_t>::min() || value > std::numeric_limits<std::int32_t>::max()) {
        return std::nullopt;
      }
      return static_cast<std::int32_t>(value);
    }
    if (json.is_number_unsigned()) {
      const auto value = json.get<std::uint64_t>();
      if (value > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) {
        return std::nullopt;
      }
      return static_cast<std::int32_t>(value);
    }
    return std::nullopt;
  }

  std::optional<std::uint64_t> jsonOptionalUnsigned(const nlohmann::json& json, const char* key) {
    const auto it = json.find(key);
    if (it == json.end() || it->is_null()) {
      return std::nullopt;
    }
    return jsonUnsigned(*it);
  }

  std::string jsonOptionalString(const nlohmann::json& json, const char* key) {
    const auto it = json.find(key);
    if (it == json.end() || !it->is_string()) {
      return {};
    }
    return it->get<std::string>();
  }

  const nlohmann::json* arrayPayload(const nlohmann::json& payload, const char* key) {
    if (payload.is_array()) {
      return &payload;
    }
    const auto it = payload.find(key);
    if (payload.is_object() && it != payload.end() && it->is_array()) {
      return &(*it);
    }
    return nullptr;
  }

  const nlohmann::json* objectPayload(const nlohmann::json& payload, const char* key) {
    if (payload.is_object()) {
      const auto it = payload.find(key);
      if (it != payload.end() && it->is_object()) {
        return &(*it);
      }
      if (payload.contains("id")) {
        return &payload;
      }
    }
    return nullptr;
  }

  std::optional<bool> jsonOptionalBool(const nlohmann::json& payload, const char* key) {
    if (!payload.is_object()) {
      return std::nullopt;
    }
    const auto it = payload.find(key);
    if (it == payload.end()) {
      return std::nullopt;
    }
    if (it->is_boolean()) {
      return it->get<bool>();
    }
    if (it->is_string()) {
      const auto value = it->get<std::string>();
      if (value == "open" || value == "opened" || value == "true") {
        return true;
      }
      if (value == "closed" || value == "false") {
        return false;
      }
    }
    return std::nullopt;
  }

} // namespace

NiriWorkspaceBackend::NiriWorkspaceBackend(compositors::niri::NiriRuntime& runtime)
    : compositors::niri::NiriEventHandler(runtime) {}

NiriWorkspaceBackend::~NiriWorkspaceBackend() { cleanup(); }

void NiriWorkspaceBackend::setChangeCallback(ChangeCallback callback) { m_changeCallback = std::move(callback); }

void NiriWorkspaceBackend::setOverviewChangeCallback(ChangeCallback callback) {
  m_overviewChangeCallback = std::move(callback);
}

bool NiriWorkspaceBackend::canTrackOverviewState() const noexcept { return m_runtime.available(); }

int NiriWorkspaceBackend::pollFd() const noexcept { return m_runtime.pollFd(); }

short NiriWorkspaceBackend::pollEvents() const noexcept { return m_runtime.pollEvents(); }

int NiriWorkspaceBackend::pollTimeoutMs() const noexcept { return m_runtime.pollTimeoutMs(); }

void NiriWorkspaceBackend::dispatchPoll(short revents) { m_runtime.dispatchPoll(revents); }

void NiriWorkspaceBackend::apply(std::vector<Workspace>& workspaces, const std::string& outputName) const {
  if (!m_runtime.available() || workspaces.empty() || m_workspaces.empty()) {
    return;
  }

  const std::vector<const WorkspaceState*> candidates = sortedWorkspaceCandidatesForOutput(outputName);

  std::vector<const WorkspaceState*> matches(workspaces.size(), nullptr);
  std::unordered_map<std::uint64_t, bool> used;

  for (std::size_t i = 0; i < workspaces.size(); ++i) {
    const auto parsedId = parseUnsigned(workspaces[i].id);
    std::optional<std::size_t> parsedIndex = parseLeadingNumber(workspaces[i].id);
    if (!parsedIndex.has_value()) {
      parsedIndex = parseLeadingNumber(workspaces[i].name);
    }

    auto pickCandidate = [&](auto&& predicate) -> const WorkspaceState* {
      for (const auto* candidate : candidates) {
        if (used.contains(candidate->id) || !predicate(*candidate)) {
          continue;
        }
        used.emplace(candidate->id, true);
        return candidate;
      }
      return nullptr;
    };

    if (parsedId.has_value()) {
      matches[i] = pickCandidate([&](const WorkspaceState& candidate) { return candidate.id == *parsedId; });
    }
    if (matches[i] == nullptr && !workspaces[i].name.empty()) {
      matches[i] = pickCandidate([&](const WorkspaceState& candidate) { return candidate.name == workspaces[i].name; });
    }
    if (matches[i] == nullptr && parsedIndex.has_value()) {
      matches[i] = pickCandidate([&](const WorkspaceState& candidate) {
        return static_cast<std::size_t>(candidate.idx) == *parsedIndex;
      });
    }
  }

  if (!outputName.empty()) {
    std::size_t nextCandidate = 0;
    for (auto& match : matches) {
      if (match != nullptr) {
        continue;
      }
      while (nextCandidate < candidates.size() && used.contains(candidates[nextCandidate]->id)) {
        ++nextCandidate;
      }
      if (nextCandidate >= candidates.size()) {
        break;
      }
      match = candidates[nextCandidate];
      used.emplace(candidates[nextCandidate]->id, true);
      ++nextCandidate;
    }
  }

  for (std::size_t i = 0; i < workspaces.size(); ++i) {
    if (matches[i] != nullptr) {
      if (matches[i]->idx > 0) {
        workspaces[i].index = matches[i]->idx;
      }
      workspaces[i].occupied = m_occupancy.contains(matches[i]->id) && m_occupancy.at(matches[i]->id) > 0;
    } else {
      workspaces[i].index = std::nullopt;
      workspaces[i].occupied = false;
    }
  }
}

std::vector<const NiriWorkspaceBackend::WorkspaceState*>
NiriWorkspaceBackend::sortedWorkspaceCandidatesForOutput(const std::string& outputName) const {
  std::vector<const WorkspaceState*> candidates;
  candidates.reserve(m_workspaces.size());
  for (const auto& [workspaceId, workspace] : m_workspaces) {
    (void)workspaceId;
    if (!outputName.empty() && workspace.output != outputName) {
      continue;
    }
    candidates.push_back(&workspace);
  }

  std::ranges::sort(candidates, [](const WorkspaceState* lhs, const WorkspaceState* rhs) {
    if (lhs->idx != rhs->idx) {
      return lhs->idx < rhs->idx;
    }
    return lhs->id < rhs->id;
  });
  return candidates;
}

std::vector<std::string> NiriWorkspaceBackend::workspaceKeys(const std::string& outputName) const {
  const std::vector<const WorkspaceState*> candidates = sortedWorkspaceCandidatesForOutput(outputName);

  std::vector<std::string> result;
  result.reserve(candidates.size());
  for (const auto* workspace : candidates) {
    result.push_back(workspaceKey(*workspace));
  }
  return result;
}

std::unordered_map<std::string, std::vector<std::string>>
NiriWorkspaceBackend::appIdsByWorkspace(const std::string& outputName) const {
  std::unordered_map<std::uint64_t, const WorkspaceState*> workspacesById;
  for (const auto& [id, workspace] : m_workspaces) {
    if (!outputName.empty() && workspace.output != outputName) {
      continue;
    }
    workspacesById.emplace(id, &workspace);
  }

  std::unordered_map<std::string, std::vector<std::string>> result;
  std::unordered_map<std::string, std::unordered_set<std::string>> seen;
  for (const auto& [windowId, window] : m_windows) {
    if (!window.workspaceId.has_value() || window.appId.empty()) {
      continue;
    }
    const auto workspaceIt = workspacesById.find(*window.workspaceId);
    if (workspaceIt == workspacesById.end()) {
      continue;
    }

    const auto key = workspaceKey(*workspaceIt->second);
    auto& workspaceSeen = seen[key];
    if (workspaceSeen.insert(window.appId).second) {
      result[key].push_back(window.appId);
    }
  }
  return result;
}

std::vector<WorkspaceWindow> NiriWorkspaceBackend::workspaceWindows(const std::string& outputName) const {
  std::unordered_map<std::uint64_t, const WorkspaceState*> workspacesById;
  for (const auto& [id, workspace] : m_workspaces) {
    if (!outputName.empty() && workspace.output != outputName) {
      continue;
    }
    workspacesById.emplace(id, &workspace);
  }

  std::vector<WorkspaceWindow> result;
  result.reserve(m_windows.size());
  for (const auto& [windowId, window] : m_windows) {
    (void)windowId;
    if (!window.workspaceId.has_value()) {
      continue;
    }
    const auto workspaceIt = workspacesById.find(*window.workspaceId);
    if (workspaceIt == workspacesById.end()) {
      continue;
    }
    result.push_back(
        WorkspaceWindow{
            .windowId = std::to_string(windowId),
            .workspaceKey = workspaceKey(*workspaceIt->second),
            .appId = window.appId,
            .title = window.title,
            .x = window.x,
            .y = window.y,
            .outputName = {},
        }
    );
  }
  return result;
}

bool NiriWorkspaceBackend::focusWindowById(const std::string& windowId, bool /*warpPointer*/) {
  const auto id = parseUnsigned(windowId);
  if (!id.has_value()) {
    return false;
  }
  return m_runtime.requestAction(
      nlohmann::json{
          {"FocusWindow", nlohmann::json{{"id", *id}}},
      }
  );
}

std::optional<std::string> NiriWorkspaceBackend::focusedWindowId() const {
  if (!m_focusedWindowId.has_value()) {
    return std::nullopt;
  }
  return std::to_string(*m_focusedWindowId);
}

bool NiriWorkspaceBackend::closeWindowById(const std::string& windowId) {
  const auto id = parseUnsigned(windowId);
  if (!id.has_value()) {
    return false;
  }
  return m_runtime.requestAction(
      nlohmann::json{
          {"CloseWindow", nlohmann::json{{"id", *id}}},
      }
  );
}

void NiriWorkspaceBackend::cleanup() { m_runtime.cleanup(); }

void NiriWorkspaceBackend::handleStreamReset() {
  const bool overviewWasOpen = m_overviewKnown && m_overviewOpen;
  m_windows.clear();
  m_workspaces.clear();
  m_focusedWindowId.reset();
  m_overviewKnown = false;
  m_overviewOpen = false;
  if (overviewWasOpen) {
    notifyOverviewChanged();
  }
}

void NiriWorkspaceBackend::handleEvent(std::string_view key, const nlohmann::json& value) {
  bool changed = false;
  if (key == "WorkspacesChanged") {
    changed = handleWorkspacesChanged(value);
  } else if (key == "WindowsChanged") {
    changed = handleWindowsChanged(value);
  } else if (key == "OverviewOpenedOrClosed") {
    if (handleOverviewChanged(value)) {
      notifyOverviewChanged();
    }
    return;
  } else if (key == "OverviewOpened") {
    if (handleOverviewChanged(nlohmann::json{{"is_open", true}})) {
      notifyOverviewChanged();
    }
    return;
  } else if (key == "OverviewClosed") {
    if (handleOverviewChanged(nlohmann::json{{"is_open", false}})) {
      notifyOverviewChanged();
    }
    return;
  } else if (key == "WindowOpenedOrChanged") {
    changed = handleWindowOpenedOrChanged(value);
  } else if (key == "WindowLayoutsChanged") {
    changed = handleWindowLayoutsChanged(value);
  } else if (key == "WindowClosed") {
    changed = handleWindowClosed(value);
  } else if (key == "WindowFocusChanged") {
    changed = handleWindowFocusChanged(value);
  }

  if (changed) {
    notifyChanged();
  }
}

bool NiriWorkspaceBackend::handleWorkspacesChanged(const nlohmann::json& payload) {
  const auto* workspaces = arrayPayload(payload, "workspaces");
  if (workspaces == nullptr) {
    return false;
  }

  std::unordered_map<std::uint64_t, WorkspaceState> next;
  for (const auto& item : *workspaces) {
    if (const auto parsed = parseWorkspace(item); parsed.has_value()) {
      next.emplace(parsed->id, *parsed);
    }
  }

  if (next == m_workspaces) {
    return false;
  }

  m_workspaces = std::move(next);
  return true;
}

bool NiriWorkspaceBackend::handleWindowsChanged(const nlohmann::json& payload) {
  const auto* windows = arrayPayload(payload, "windows");
  if (windows == nullptr) {
    return false;
  }

  std::unordered_map<std::uint64_t, WindowState> next;
  for (const auto& item : *windows) {
    if (const auto parsed = parseWindow(item); parsed.has_value()) {
      next.emplace(parsed->first, parsed->second);
    }
  }

  const bool focusUpdated = updateFocusedWindowIdFromWindowsJson(*windows);
  if (next == m_windows) {
    return focusUpdated;
  }

  const bool membershipChanged = !sameWindowMembership(next, m_windows);
  m_windows = std::move(next);
  if (membershipChanged) {
    recomputeOccupancy();
  }
  return membershipChanged || focusUpdated;
}

bool NiriWorkspaceBackend::handleOverviewChanged(const nlohmann::json& payload) {
  std::optional<bool> open;
  if (payload.is_boolean()) {
    open = payload.get<bool>();
  } else if (payload.is_string()) {
    const auto value = payload.get<std::string>();
    if (value == "open" || value == "opened" || value == "true") {
      open = true;
    } else if (value == "closed" || value == "false") {
      open = false;
    }
  } else if (payload.is_object()) {
    open = jsonOptionalBool(payload, "is_open");
    if (!open.has_value()) {
      open = jsonOptionalBool(payload, "isOpen");
    }
    if (!open.has_value()) {
      open = jsonOptionalBool(payload, "open");
    }
  }

  if (!open.has_value()) {
    return false;
  }

  const bool changed = !m_overviewKnown || m_overviewOpen != *open;
  m_overviewKnown = true;
  m_overviewOpen = *open;
  return changed;
}

bool NiriWorkspaceBackend::handleWindowOpenedOrChanged(const nlohmann::json& payload) {
  const auto* window = objectPayload(payload, "window");
  if (window == nullptr) {
    return false;
  }

  const auto id = jsonOptionalUnsigned(*window, "id");
  if (!id.has_value()) {
    return false;
  }

  bool focusUpdated = false;
  if (const auto focused = jsonOptionalBool(*window, "is_focused"); focused.has_value()) {
    if (*focused) {
      if (m_focusedWindowId != *id) {
        m_focusedWindowId = id;
        focusUpdated = true;
      }
    } else if (m_focusedWindowId == *id) {
      m_focusedWindowId.reset();
      focusUpdated = true;
    }
  }

  const auto existing = m_windows.find(*id);
  WindowState state = existing != m_windows.end() ? existing->second : WindowState{};
  if (!applyWindowFields(*window, state)) {
    return focusUpdated;
  }
  if (existing != m_windows.end() && existing->second == state) {
    return focusUpdated;
  }

  const bool membershipChanged = existing == m_windows.end() ? (state.workspaceId.has_value() || !state.appId.empty())
                                                             : !sameWindowMembership(existing->second, state);
  const bool layoutChanged = existing != m_windows.end() && !sameWindowLayout(existing->second, state);
  m_windows[*id] = state;
  if (membershipChanged) {
    recomputeOccupancy();
  }

  return membershipChanged || layoutChanged || focusUpdated;
}

bool NiriWorkspaceBackend::handleWindowLayoutsChanged(const nlohmann::json& payload) {
  const auto* changes = arrayPayload(payload, "changes");
  if (changes == nullptr) {
    return false;
  }

  bool changed = false;
  for (const auto& item : *changes) {
    if (!item.is_array() || item.size() < 2) {
      continue;
    }

    const auto idOpt = jsonUnsigned(item[0]);
    if (!idOpt.has_value()) {
      continue;
    }
    const std::uint64_t id = *idOpt;
    const auto& layout = item[1];

    auto it = m_windows.find(id);
    if (it == m_windows.end()) {
      continue;
    }

    if (layout.contains("pos_in_scrolling_layout")) {
      const auto& pos = layout["pos_in_scrolling_layout"];
      if (pos.is_array() && pos.size() >= 2) {
        const auto xOpt = jsonInt32(pos[0]);
        const auto yOpt = jsonInt32(pos[1]);
        if (!xOpt.has_value() || !yOpt.has_value()) {
          continue;
        }
        const std::int32_t x = *xOpt;
        const std::int32_t y = *yOpt;
        if (it->second.x != x || it->second.y != y) {
          it->second.x = x;
          it->second.y = y;
          changed = true;
        }
      }
    }
  }

  // Layout positions are useful when a taskbar asks for ordering, but they do
  // not affect workspace occupancy or the normal workspace indicators.
  return changed;
}

bool NiriWorkspaceBackend::handleWindowClosed(const nlohmann::json& payload) {
  std::optional<std::uint64_t> windowId = jsonUnsigned(payload);
  if (!windowId.has_value() && payload.is_object()) {
    windowId = jsonOptionalUnsigned(payload, "id");
    if (!windowId.has_value()) {
      windowId = jsonOptionalUnsigned(payload, "window_id");
    }
  }
  if (!windowId.has_value()) {
    return false;
  }

  if (m_windows.erase(*windowId) == 0) {
    return false;
  }
  if (m_focusedWindowId == *windowId) {
    m_focusedWindowId.reset();
  }
  recomputeOccupancy();
  return true;
}

bool NiriWorkspaceBackend::handleWindowFocusChanged(const nlohmann::json& payload) {
  std::optional<std::uint64_t> id;
  if (payload.is_object()) {
    if (payload.contains("id") && !payload["id"].is_null()) {
      id = jsonOptionalUnsigned(payload, "id");
    }
  } else if (!payload.is_null()) {
    id = jsonUnsigned(payload);
  }

  if (id == m_focusedWindowId) {
    return false;
  }
  m_focusedWindowId = id;
  return true;
}

bool NiriWorkspaceBackend::updateFocusedWindowIdFromWindowsJson(const nlohmann::json& windows) {
  std::optional<std::uint64_t> focused;
  for (const auto& item : windows) {
    if (!item.is_object()) {
      continue;
    }
    if (!jsonOptionalBool(item, "is_focused").value_or(false)) {
      continue;
    }
    focused = jsonOptionalUnsigned(item, "id");
    break;
  }

  if (focused == m_focusedWindowId) {
    return false;
  }
  m_focusedWindowId = focused;
  return true;
}

std::optional<NiriWorkspaceBackend::WorkspaceState> NiriWorkspaceBackend::parseWorkspace(const nlohmann::json& json) {
  if (!json.is_object()) {
    return std::nullopt;
  }

  const auto id = jsonOptionalUnsigned(json, "id");
  const auto idx = jsonOptionalUnsigned(json, "idx");
  if (!id.has_value() || !idx.has_value()) {
    return std::nullopt;
  }

  return WorkspaceState{
      .id = *id,
      .idx = static_cast<std::uint8_t>(*idx),
      .name = jsonOptionalString(json, "name"),
      .output = jsonOptionalString(json, "output"),
  };
}

std::optional<std::pair<std::uint64_t, NiriWorkspaceBackend::WindowState>>
NiriWorkspaceBackend::parseWindow(const nlohmann::json& json) {
  if (!json.is_object()) {
    return std::nullopt;
  }

  const auto id = jsonOptionalUnsigned(json, "id");
  if (!id.has_value()) {
    return std::nullopt;
  }

  WindowState state;
  applyWindowFields(json, state);
  return std::pair<std::uint64_t, WindowState>{*id, state};
}

bool NiriWorkspaceBackend::applyWindowFields(const nlohmann::json& json, WindowState& state) {
  if (!json.is_object()) {
    return false;
  }

  bool changed = false;
  if (json.contains("workspace_id")) {
    if (const auto workspaceId = jsonOptionalUnsigned(json, "workspace_id"); workspaceId.has_value()) {
      state.workspaceId = workspaceId;
      changed = true;
    }
    // Null workspace_id is common while a window is interactively moved; keep the
    // last known workspace so shell consumers do not treat the window as unassigned.
  }

  if (json.contains("app_id") || json.contains("class")) {
    auto appId = jsonOptionalString(json, "app_id");
    if (appId.empty()) {
      appId = jsonOptionalString(json, "class");
    }
    state.appId = std::move(appId);
    changed = true;
  }

  if (json.contains("title")) {
    state.title = StringUtils::windowTitleSingleLine(jsonOptionalString(json, "title"));
    changed = true;
  }

  if (json.contains("layout")) {
    const auto& layout = json["layout"];
    if (layout.is_object() && layout.contains("tile_pos_in_workspace_view") && !state.reportsTilePosition) {
      state.reportsTilePosition = true;
      changed = true;
    }
    if (layout.contains("pos_in_scrolling_layout")) {
      const auto& pos = layout["pos_in_scrolling_layout"];
      if (pos.is_array() && pos.size() >= 2) {
        state.x = pos[0].get<std::int32_t>();
        state.y = pos[1].get<std::int32_t>();
        changed = true;
      }
    }
  }

  return changed;
}

bool NiriWorkspaceBackend::providesWindowGeometry() const noexcept {
  return std::ranges::any_of(m_windows, [](const auto& entry) { return entry.second.reportsTilePosition; });
}

std::vector<WindowGeometry> NiriWorkspaceBackend::visibleWindowGeometries() const {
  // The overview shows workspaces scaled down, away from their layout positions.
  if (m_overviewOpen) {
    return {};
  }
  const auto okPayload = [this](std::string_view request, const char* key) -> std::optional<nlohmann::json> {
    const auto reply = m_runtime.requestJson(request);
    if (!reply.has_value() || !reply->is_object()) {
      return std::nullopt;
    }
    const auto okIt = reply->find("Ok");
    if (okIt == reply->end() || !okIt->is_object()) {
      return std::nullopt;
    }
    const auto it = okIt->find(key);
    return it != okIt->end() ? std::make_optional(*it) : std::nullopt;
  };
  const auto windows = okPayload("\"Windows\"\n", "Windows");
  const auto workspaces = okPayload("\"Workspaces\"\n", "Workspaces");
  const auto outputs = okPayload("\"Outputs\"\n", "Outputs");
  if (!windows.has_value() || !workspaces.has_value() || !outputs.has_value()) {
    return {};
  }
  return windowGeometriesFromJson(*windows, *workspaces, *outputs);
}

std::vector<WindowGeometry> NiriWorkspaceBackend::windowGeometriesFromJson(
    const nlohmann::json& windows, const nlohmann::json& workspaces, const nlohmann::json& outputs
) {
  if (!windows.is_array() || !workspaces.is_array() || !outputs.is_object()) {
    return {};
  }
  const auto number = [](const nlohmann::json& json, std::size_t index) -> std::optional<double> {
    if (!json.is_array() || json.size() <= index || !json[index].is_number()) {
      return std::nullopt;
    }
    return json[index].get<double>();
  };

  // Logical origin of each output, by name.
  std::unordered_map<std::string, std::pair<double, double>> outputOrigins;
  for (const auto& [name, output] : outputs.items()) {
    const auto logicalIt = output.is_object() ? output.find("logical") : output.end();
    if (logicalIt == output.end() || !logicalIt->is_object()) {
      continue;
    }
    const auto x = logicalIt->find("x");
    const auto y = logicalIt->find("y");
    if (x != logicalIt->end() && x->is_number() && y != logicalIt->end() && y->is_number()) {
      outputOrigins[name] = {x->get<double>(), y->get<double>()};
    }
  }

  // Active workspace of each output, mapped to that output's origin.
  std::unordered_map<std::uint64_t, std::pair<double, double>> shownWorkspaces;
  for (const auto& workspace : workspaces) {
    if (!workspace.is_object() || !workspace.value("is_active", false)) {
      continue;
    }
    const auto id = jsonOptionalUnsigned(workspace, "id");
    const auto outputIt = workspace.find("output");
    if (!id.has_value() || outputIt == workspace.end() || !outputIt->is_string()) {
      continue;
    }
    if (const auto origin = outputOrigins.find(outputIt->get<std::string>()); origin != outputOrigins.end()) {
      shownWorkspaces[*id] = origin->second;
    }
  }

  struct Entry {
    WindowGeometry geometry;
    int layer = 0;
    bool focused = false;
    double focusTime = 0.0;
  };
  std::vector<Entry> entries;
  for (const auto& window : windows) {
    if (!window.is_object()) {
      continue;
    }
    const auto id = jsonOptionalUnsigned(window, "id");
    const auto workspaceId = jsonOptionalUnsigned(window, "workspace_id");
    const auto layoutIt = window.find("layout");
    if (!id.has_value() || !workspaceId.has_value() || layoutIt == window.end() || !layoutIt->is_object()) {
      continue;
    }
    const auto origin = shownWorkspaces.find(*workspaceId);
    if (origin == shownWorkspaces.end()) {
      continue;
    }
    // Null for tiles scrolled out of view.
    const auto tilePosIt = layoutIt->find("tile_pos_in_workspace_view");
    const auto offsetIt = layoutIt->find("window_offset_in_tile");
    const auto sizeIt = layoutIt->find("window_size");
    if (tilePosIt == layoutIt->end() || offsetIt == layoutIt->end() || sizeIt == layoutIt->end()) {
      continue;
    }
    const auto tileX = number(*tilePosIt, 0);
    const auto tileY = number(*tilePosIt, 1);
    const auto offsetX = number(*offsetIt, 0);
    const auto offsetY = number(*offsetIt, 1);
    const auto width = number(*sizeIt, 0);
    const auto height = number(*sizeIt, 1);
    if (!tileX || !tileY || !offsetX || !offsetY || !width || !height || *width <= 0.0 || *height <= 0.0) {
      continue;
    }
    double focusTime = 0.0;
    if (const auto tsIt = window.find("focus_timestamp"); tsIt != window.end() && tsIt->is_object()) {
      focusTime = tsIt->value("secs", 0.0) + (tsIt->value("nanos", 0.0) / 1e9);
    }
    entries.push_back(
        Entry{
            .geometry =
                WindowGeometry{
                    .windowId = std::to_string(*id),
                    .x = static_cast<std::int32_t>(std::lround(origin->second.first + *tileX + *offsetX)),
                    .y = static_cast<std::int32_t>(std::lround(origin->second.second + *tileY + *offsetY)),
                    .width = static_cast<std::int32_t>(std::lround(*width)),
                    .height = static_cast<std::int32_t>(std::lround(*height)),
                    .extIdentifier = {},
                },
            // Floating windows sit above the scrolling layout.
            .layer = window.value("is_floating", false) ? 0 : 1,
            .focused = window.value("is_focused", false),
            .focusTime = focusTime,
        }
    );
  }
  // Within a layer the focused window leads, then the most recently focused (niri raises floating
  // windows on focus); scrolling tiles do not overlap.
  std::ranges::stable_sort(entries, [](const Entry& a, const Entry& b) {
    if (a.layer != b.layer) {
      return a.layer < b.layer;
    }
    if (a.focused != b.focused) {
      return a.focused;
    }
    return a.focusTime > b.focusTime;
  });
  std::vector<WindowGeometry> result;
  result.reserve(entries.size());
  for (auto& entry : entries) {
    result.push_back(std::move(entry.geometry));
  }
  return result;
}

bool NiriWorkspaceBackend::sameWindowMembership(const WindowState& lhs, const WindowState& rhs) noexcept {
  return lhs.workspaceId == rhs.workspaceId && lhs.appId == rhs.appId;
}

bool NiriWorkspaceBackend::sameWindowMembership(
    const std::unordered_map<std::uint64_t, WindowState>& lhs, const std::unordered_map<std::uint64_t, WindowState>& rhs
) noexcept {
  if (lhs.size() != rhs.size()) {
    return false;
  }
  return std::ranges::all_of(lhs, [&](const auto& entry) {
    const auto& [id, lhsWindow] = entry;
    const auto rhsIt = rhs.find(id);
    return rhsIt != rhs.end() && sameWindowMembership(lhsWindow, rhsIt->second);
  });
}

bool NiriWorkspaceBackend::sameWindowLayout(const WindowState& lhs, const WindowState& rhs) noexcept {
  return lhs.x == rhs.x && lhs.y == rhs.y;
}

std::optional<std::uint64_t> NiriWorkspaceBackend::parseUnsigned(const std::string& value) {
  if (value.empty()) {
    return std::nullopt;
  }

  std::uint64_t parsed = 0;
  const auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), parsed);
  if (ec != std::errc{} || ptr != value.data() + value.size()) {
    return std::nullopt;
  }
  return parsed;
}

std::optional<std::size_t> NiriWorkspaceBackend::parseLeadingNumber(const std::string& value) {
  if (value.empty() || !std::isdigit(static_cast<unsigned char>(value.front()))) {
    return std::nullopt;
  }

  std::size_t parsed = 0;
  std::size_t index = 0;
  while (index < value.size() && std::isdigit(static_cast<unsigned char>(value[index]))) {
    parsed = (parsed * 10) + static_cast<std::size_t>(value[index] - '0');
    ++index;
  }
  return parsed > 0 ? std::optional<std::size_t>(parsed) : std::nullopt;
}

std::string NiriWorkspaceBackend::workspaceKey(const WorkspaceState& workspace) {
  if (!workspace.name.empty()) {
    return workspace.name;
  }
  if (workspace.idx > 0) {
    return std::to_string(workspace.idx);
  }
  if (workspace.id > 0) {
    return std::to_string(workspace.id);
  }
  return {};
}

void NiriWorkspaceBackend::recomputeOccupancy() {
  m_occupancy.clear();
  for (const auto& [windowId, window] : m_windows) {
    (void)windowId;
    if (window.workspaceId.has_value()) {
      ++m_occupancy[*window.workspaceId];
    }
  }
}

void NiriWorkspaceBackend::notifyChanged() const {
  if (m_changeCallback) {
    m_changeCallback();
  }
}

void NiriWorkspaceBackend::notifyOverviewChanged() const {
  if (m_overviewChangeCallback) {
    m_overviewChangeCallback();
  }
}
