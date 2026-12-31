#include "compositors/mango/mango_workspace_backend.h"

#include "compositors/mango/mango_runtime.h"
#include "compositors/unix_socket.h"
#include "core/log.h"
#include "util/string_utils.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>

namespace {

  constexpr Logger kLog("workspace_mango");
  constexpr auto kReconnectInterval = std::chrono::seconds(2);

  std::string jsonString(const nlohmann::json& json, const char* key) {
    const auto it = json.find(key);
    return it != json.end() && it->is_string() ? it->get<std::string>() : std::string{};
  }

  std::int32_t jsonInt(const nlohmann::json& json, const char* key) {
    const auto it = json.find(key);
    if (it == json.end()) {
      return 0;
    }
    if (it->is_number_integer()) {
      return it->get<std::int32_t>();
    }
    if (it->is_number_unsigned()) {
      return static_cast<std::int32_t>(it->get<std::uint32_t>());
    }
    return 0;
  }

  bool jsonBool(const nlohmann::json& json, const char* key) {
    const auto it = json.find(key);
    return it != json.end() && it->is_boolean() && it->get<bool>();
  }

  std::string jsonIdString(const nlohmann::json& json, const char* key) {
    const auto it = json.find(key);
    if (it == json.end() || it->is_null()) {
      return {};
    }
    if (it->is_string()) {
      return it->get<std::string>();
    }
    if (it->is_number_unsigned()) {
      return std::to_string(it->get<std::uint64_t>());
    }
    if (it->is_number_integer()) {
      return std::to_string(it->get<std::int64_t>());
    }
    return {};
  }

  std::vector<std::uint32_t> jsonTagArray(const nlohmann::json& json, const char* key) {
    std::vector<std::uint32_t> result;
    const auto it = json.find(key);
    if (it == json.end() || !it->is_array()) {
      return result;
    }
    result.reserve(it->size());
    for (const auto& item : *it) {
      if (item.is_number_unsigned()) {
        result.push_back(item.get<std::uint32_t>());
      } else if (item.is_number_integer()) {
        const auto value = item.get<std::int32_t>();
        if (value > 0) {
          result.push_back(static_cast<std::uint32_t>(value));
        }
      }
    }
    return result;
  }

} // namespace

MangoWorkspaceBackend::MangoWorkspaceBackend(compositors::mango::MangoRuntime& runtime) : m_runtime(runtime) {}

bool MangoWorkspaceBackend::isAvailable() const noexcept { return m_watchFd >= 0; }

void MangoWorkspaceBackend::setChangeCallback(ChangeCallback callback) { m_changeCallback = std::move(callback); }

void MangoWorkspaceBackend::setOutputNameResolver(WorkspaceOutputNameResolver::Resolver resolver) {
  m_outputNameResolver = std::move(resolver);
}

bool MangoWorkspaceBackend::connectSocket() {
  if (m_watchFd >= 0) {
    return true;
  }
  if (!openWatchSocket()) {
    m_nextReconnectAt = std::chrono::steady_clock::now() + kReconnectInterval;
    return false;
  }
  m_nextReconnectAt = {};
  refreshClients();
  syncFocusedClientTags();
  return true;
}

void MangoWorkspaceBackend::activate(const std::string& id) {
  if (const auto* active = activeOutputState(); active != nullptr && !active->name.empty()) {
    m_runtime.dispatch("viewcrossmon," + id + "," + active->name);
    return;
  }
  m_runtime.dispatch("view," + id);
}

void MangoWorkspaceBackend::activateForOutput(wl_output* output, const std::string& id) {
  const std::string name = outputName(output);
  if (!name.empty()) {
    m_runtime.dispatch("viewcrossmon," + id + "," + name);
    return;
  }
  activate(id);
}

void MangoWorkspaceBackend::activateForOutput(wl_output* output, const Workspace& workspace) {
  const auto index = parseTagIndex(workspace);
  if (!index.has_value()) {
    return;
  }
  activateForOutput(output, std::to_string(*index + 1));
}

std::vector<Workspace> MangoWorkspaceBackend::all() const {
  const auto* state = activeOutputState();
  return state != nullptr ? forOutput(nullptr) : std::vector<Workspace>{};
}

std::vector<Workspace> MangoWorkspaceBackend::forOutput(wl_output* output) const {
  const auto* state = output != nullptr ? outputStateFor(output) : activeOutputState();
  if (state == nullptr) {
    return {};
  }

  std::vector<Workspace> result;
  result.reserve(state->tags.size());
  for (const auto& tag : state->tags) {
    result.push_back(makeWorkspace(tag));
  }
  return result;
}

std::unordered_map<std::string, std::vector<std::string>>
MangoWorkspaceBackend::appIdsByWorkspace(wl_output* output) const {
  std::unordered_map<std::string, std::vector<std::string>> result;
  const auto* state = output != nullptr ? outputStateFor(output) : nullptr;
  const std::string outputFilter = state != nullptr ? state->name : std::string{};
  for (const auto& client : m_clients) {
    if (!outputFilter.empty() && client.monitorName != outputFilter) {
      continue;
    }
    if (client.appId.empty()) {
      continue;
    }
    for (const std::uint32_t tag : client.tags) {
      if (tag == 0) {
        continue;
      }
      auto& apps = result[std::to_string(tag)];
      if (!std::ranges::contains(apps, client.appId)) {
        apps.push_back(client.appId);
      }
    }
  }
  return result;
}

std::vector<WorkspaceWindow> MangoWorkspaceBackend::workspaceWindows(wl_output* output) const {
  std::vector<WorkspaceWindow> result;
  const auto* state = output != nullptr ? outputStateFor(output) : nullptr;
  const std::string outputFilter = state != nullptr ? state->name : std::string{};
  for (const auto& client : m_clients) {
    if (!outputFilter.empty() && client.monitorName != outputFilter) {
      continue;
    }
    for (const std::uint32_t tag : client.tags) {
      if (tag == 0) {
        continue;
      }
      result.push_back(
          WorkspaceWindow{
              .windowId = client.id,
              .workspaceKey = std::to_string(tag),
              .appId = client.appId,
              .title = client.title,
              .x = client.x,
              .y = client.y,
              .outputName = {},
          }
      );
    }
  }
  return result;
}

void MangoWorkspaceBackend::focusWindow(const std::string& windowId) {
  if (!windowId.empty()) {
    m_runtime.dispatch("focusid client," + windowId);
  }
}

void MangoWorkspaceBackend::cleanup() {
  closeWatchSocket();
  m_knownOutputs.clear();
  m_outputsByName.clear();
  m_clients.clear();
}

void MangoWorkspaceBackend::onOutputAdded(wl_output* output) {
  if (output == nullptr || std::ranges::contains(m_knownOutputs, output)) {
    return;
  }
  m_knownOutputs.push_back(output);
}

void MangoWorkspaceBackend::onOutputRemoved(wl_output* output) { std::erase(m_knownOutputs, output); }

int MangoWorkspaceBackend::pollFd() const noexcept { return m_watchFd; }

int MangoWorkspaceBackend::pollTimeoutMs() const noexcept {
  if (m_watchFd >= 0) {
    return -1;
  }
  const auto remaining =
      std::chrono::ceil<std::chrono::milliseconds>(m_nextReconnectAt - std::chrono::steady_clock::now()).count();
  return static_cast<int>(std::max<std::int64_t>(0, remaining));
}

void MangoWorkspaceBackend::dispatchPoll(short revents) {
  if (m_watchFd < 0) {
    if (std::chrono::steady_clock::now() >= m_nextReconnectAt && connectSocket()) {
      notifyChanged();
    }
    return;
  }
  if ((revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
    dropWatchSocket("hangup");
    return;
  }
  if ((revents & POLLIN) != 0) {
    readWatchSocket();
  }
}

wl_output* MangoWorkspaceBackend::ipcSelectedOutput() const {
  for (const auto& [name, state] : m_outputsByName) {
    if (!state.active) {
      continue;
    }
    for (wl_output* output : m_knownOutputs) {
      if (outputName(output) == name) {
        return output;
      }
    }
  }
  return nullptr;
}

std::optional<std::pair<std::string, std::string>>
MangoWorkspaceBackend::ipcFocusedClientForOutput(wl_output* output) const {
  const auto* state = outputStateFor(output);
  if (state == nullptr) {
    state = activeOutputState();
  }
  if (state == nullptr) {
    return std::nullopt;
  }
  return std::pair<std::string, std::string>{state->activeClientTitle, state->activeClientAppId};
}

bool MangoWorkspaceBackend::openWatchSocket() {
  const auto& socketPath = m_runtime.socketPath();
  if (socketPath.empty()) {
    return false;
  }

  const int fd = compositors::connectUnixSocket(socketPath);
  if (fd < 0) {
    return false;
  }

  if (!compositors::sendAll(fd, "watch all-monitors\n")) {
    ::close(fd);
    return false;
  }

  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags >= 0) {
    (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  }

  m_watchFd = fd;
  kLog.info("connected Mango IPC workspace socket={}", socketPath);
  return true;
}

void MangoWorkspaceBackend::closeWatchSocket() {
  if (m_watchFd >= 0) {
    ::close(m_watchFd);
    m_watchFd = -1;
  }
  m_readBuffer.clear();
}

void MangoWorkspaceBackend::dropWatchSocket(std::string_view reason) {
  kLog.warn("Mango IPC workspace socket lost ({}), reconnecting", reason);
  closeWatchSocket();
  m_nextReconnectAt = std::chrono::steady_clock::now() + kReconnectInterval;
  notifyChanged();
}

void MangoWorkspaceBackend::readWatchSocket() {
  char buffer[8192];
  bool changed = false;
  while (true) {
    const ssize_t count = ::recv(m_watchFd, buffer, sizeof(buffer), MSG_DONTWAIT);
    if (count > 0) {
      m_readBuffer.append(buffer, static_cast<std::size_t>(count));
      std::size_t newline = std::string::npos;
      while ((newline = m_readBuffer.find('\n')) != std::string::npos) {
        std::string line = m_readBuffer.substr(0, newline);
        m_readBuffer.erase(0, newline + 1);
        changed = handleMessage(line) || changed;
      }
      continue;
    }
    if (count == 0) {
      dropWatchSocket("closed by compositor");
      return;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno != EAGAIN && errno != EWOULDBLOCK) {
      dropWatchSocket(std::strerror(errno));
      return;
    }
    break;
  }
  if (changed) {
    // Drain every queued push before the blocking client query: Mango drops watch clients whose
    // send buffer fills up, so the socket must not sit unread behind one request per push.
    refreshClients();
    syncFocusedClientTags();
    notifyChanged();
  }
}

bool MangoWorkspaceBackend::handleMessage(std::string_view line) {
  if (line.empty()) {
    return false;
  }

  nlohmann::json parsed;
  try {
    parsed = nlohmann::json::parse(line);
  } catch (const nlohmann::json::exception&) {
    return false;
  }

  const auto monitorsIt = parsed.find("monitors");
  if (monitorsIt == parsed.end() || !monitorsIt->is_array()) {
    return false;
  }

  std::unordered_map<std::string, OutputState> nextOutputs;
  for (const auto& monitorJson : *monitorsIt) {
    auto monitor = parseMonitor(monitorJson);
    if (monitor.has_value() && !monitor->name.empty()) {
      nextOutputs.emplace(monitor->name, std::move(*monitor));
    }
  }

  m_outputsByName = std::move(nextOutputs);
  return true;
}

void MangoWorkspaceBackend::refreshClients() {
  const auto response = m_runtime.request("get all-clients");
  if (!response.has_value() || !response->is_object()) {
    return;
  }

  const auto clientsIt = response->find("clients");
  if (clientsIt == response->end() || !clientsIt->is_array()) {
    return;
  }

  std::vector<ClientState> nextClients;
  nextClients.reserve(clientsIt->size());
  for (const auto& clientJson : *clientsIt) {
    auto client = parseClient(clientJson);
    if (client.has_value()) {
      nextClients.push_back(std::move(*client));
    }
  }
  m_clients = std::move(nextClients);
  m_clientsReportToplevelId = std::ranges::any_of(*clientsIt, [](const nlohmann::json& client) {
    return client.is_object() && client.contains("foreign_toplevel_id");
  });
}

std::vector<WindowGeometry> MangoWorkspaceBackend::visibleWindowGeometries() const {
  // Read fresh: a resize or move sends no event.
  const auto response = m_runtime.request("get all-clients");
  return response.has_value() ? windowGeometriesFromJson(*response) : std::vector<WindowGeometry>{};
}

std::vector<WindowGeometry> MangoWorkspaceBackend::windowGeometriesFromJson(const nlohmann::json& reply) {
  if (!reply.is_object()) {
    return {};
  }
  const auto clientsIt = reply.find("clients");
  if (clientsIt == reply.end() || !clientsIt->is_array()) {
    return {};
  }
  struct Entry {
    WindowGeometry geometry;
    int layer = 0;
    bool focused = false;
  };
  std::vector<Entry> entries;
  for (const auto& client : *clientsIt) {
    if (!client.is_object() || !jsonBool(client, "is_visible") || jsonBool(client, "is_minimized")) {
      continue;
    }
    std::string extIdentifier = jsonString(client, "foreign_toplevel_id");
    const std::int32_t width = jsonInt(client, "width");
    const std::int32_t height = jsonInt(client, "height");
    if (extIdentifier.empty() || width <= 0 || height <= 0) {
      continue;
    }
    // Overlay windows stay above everything, then fullscreen, floating, tiles.
    int layer = 3;
    if (jsonBool(client, "is_overlay")) {
      layer = 0;
    } else if (jsonBool(client, "is_fullscreen")) {
      layer = 1;
    } else if (jsonBool(client, "is_floating")) {
      layer = 2;
    }
    entries.push_back(
        Entry{
            .geometry =
                WindowGeometry{
                    .windowId = jsonIdString(client, "id"),
                    .x = jsonInt(client, "x"),
                    .y = jsonInt(client, "y"),
                    .width = width,
                    .height = height,
                    .extIdentifier = std::move(extIdentifier),
                },
            .layer = layer,
            .focused = jsonBool(client, "is_focused"),
        }
    );
  }
  // mango reports no stacking order; within a layer the focused client leads.
  std::ranges::stable_sort(entries, [](const Entry& a, const Entry& b) {
    return a.layer != b.layer ? a.layer < b.layer : (a.focused && !b.focused);
  });
  std::vector<WindowGeometry> result;
  result.reserve(entries.size());
  for (auto& entry : entries) {
    result.push_back(std::move(entry.geometry));
  }
  return result;
}

void MangoWorkspaceBackend::syncFocusedClientTags() {
  for (auto& [monitorName, state] : m_outputsByName) {
    for (auto& tag : state.tags) {
      tag.hasFocusedClient = false;
    }

    const ClientState* focusedClient = nullptr;
    if (!state.activeClientId.empty()) {
      for (const auto& client : m_clients) {
        if (client.id == state.activeClientId && client.monitorName == monitorName) {
          focusedClient = &client;
          break;
        }
      }
    }
    if (focusedClient == nullptr) {
      for (const auto& client : m_clients) {
        if (client.focused && client.monitorName == monitorName) {
          focusedClient = &client;
          break;
        }
      }
    }
    if (focusedClient == nullptr) {
      continue;
    }

    for (const std::uint32_t tagIndex : focusedClient->tags) {
      if (tagIndex == 0) {
        continue;
      }
      for (auto& tag : state.tags) {
        if (tag.index == tagIndex) {
          tag.hasFocusedClient = true;
        }
      }
    }

    // In Mango, the overview mode is equivalent to viewing all tags. If all tags are active, this messes with tag merge
    // view, so we only show active client when all tags are "active".
    bool allActive = !state.tags.empty();
    for (const auto& tag : state.tags) {
      if (!tag.active) {
        allActive = false;
        break;
      }
    }

    if (allActive) {
      bool foundFocused = false;
      for (auto& tag : state.tags) {
        if (tag.hasFocusedClient) {
          tag.active = true;
          foundFocused = true;
        } else {
          tag.active = false;
        }
      }
      if (!foundFocused && !state.tags.empty()) {
        state.tags.front().active = true;
      }
    }
  }
}

void MangoWorkspaceBackend::notifyChanged() {
  if (m_changeCallback) {
    m_changeCallback();
  }
}

std::string MangoWorkspaceBackend::outputName(wl_output* output) const {
  return m_outputNameResolver && output != nullptr ? m_outputNameResolver(output) : std::string{};
}

MangoWorkspaceBackend::OutputState* MangoWorkspaceBackend::activeOutputState() {
  for (auto& [_, state] : m_outputsByName) {
    if (state.active) {
      return &state;
    }
  }
  return !m_outputsByName.empty() ? &m_outputsByName.begin()->second : nullptr;
}

const MangoWorkspaceBackend::OutputState* MangoWorkspaceBackend::activeOutputState() const {
  for (const auto& [_, state] : m_outputsByName) {
    if (state.active) {
      return &state;
    }
  }
  return !m_outputsByName.empty() ? &m_outputsByName.begin()->second : nullptr;
}

const MangoWorkspaceBackend::OutputState* MangoWorkspaceBackend::outputStateFor(wl_output* output) const {
  const std::string name = outputName(output);
  if (name.empty()) {
    return nullptr;
  }
  const auto it = m_outputsByName.find(name);
  return it != m_outputsByName.end() ? &it->second : nullptr;
}

std::optional<std::size_t> MangoWorkspaceBackend::parseTagIndex(const Workspace& workspace) {
  if (!workspace.coordinates.empty()) {
    return static_cast<std::size_t>(workspace.coordinates[0]);
  }
  return parseTagIndex(workspace.id.empty() ? workspace.name : workspace.id);
}

std::optional<std::size_t> MangoWorkspaceBackend::parseTagIndex(const std::string& id) {
  if (id.empty()) {
    return std::nullopt;
  }

  std::size_t value = 0;
  const char* start = id.data();
  const char* end = id.data() + id.size();
  const auto [ptr, ec] = std::from_chars(start, end, value);
  if (ec != std::errc{} || ptr != end || value == 0) {
    return std::nullopt;
  }
  return value - 1;
}

Workspace MangoWorkspaceBackend::makeWorkspace(const TagInfo& tag) {
  return Workspace{
      .id = std::to_string(tag.index),
      .name = std::to_string(tag.index),
      .coordinates = {tag.index > 0 ? tag.index - 1 : 0},
      .index = tag.index > 0 ? std::optional<std::uint32_t>(tag.index) : std::nullopt,
      .active = tag.active,
      .urgent = tag.urgent,
      .occupied = tag.occupied,
  };
}

std::optional<MangoWorkspaceBackend::OutputState> MangoWorkspaceBackend::parseMonitor(const nlohmann::json& json) {
  if (!json.is_object()) {
    return std::nullopt;
  }

  OutputState state{};
  state.name = jsonString(json, "name");
  state.active = jsonBool(json, "active");
  state.x = jsonInt(json, "x");
  state.y = jsonInt(json, "y");
  state.width = jsonInt(json, "width");
  state.height = jsonInt(json, "height");

  const auto activeClientIt = json.find("active_client");
  if (activeClientIt != json.end() && activeClientIt->is_object()) {
    state.activeClientId = jsonIdString(*activeClientIt, "id");
    state.activeClientTitle = StringUtils::windowTitleSingleLine(jsonString(*activeClientIt, "title"));
    state.activeClientAppId = jsonString(*activeClientIt, "appid");
  }

  const auto tagsIt = json.find("tags");
  if (tagsIt != json.end() && tagsIt->is_array()) {
    state.tags.reserve(tagsIt->size());
    for (const auto& tagJson : *tagsIt) {
      if (!tagJson.is_object()) {
        continue;
      }
      TagInfo tag{};
      tag.index = static_cast<std::uint32_t>(jsonInt(tagJson, "index"));
      tag.active = jsonBool(tagJson, "is_active");
      tag.urgent = jsonBool(tagJson, "is_urgent");
      tag.occupied = jsonInt(tagJson, "client_count") > 0;
      state.tags.push_back(tag);
    }
  }

  const auto activeTags = jsonTagArray(json, "active_tags");
  if (!activeTags.empty() && (activeTags.size() != 1 || activeTags.front() != 0)) {
    for (auto& tag : state.tags) {
      tag.active = std::ranges::contains(activeTags, tag.index);
    }
  }

  for (auto& tag : state.tags) {
    tag.hasFocusedClient = false;
  }

  return state;
}

std::optional<MangoWorkspaceBackend::ClientState> MangoWorkspaceBackend::parseClient(const nlohmann::json& json) {
  if (!json.is_object()) {
    return std::nullopt;
  }

  ClientState client{};
  const auto idIt = json.find("id");
  if (idIt != json.end()) {
    if (idIt->is_number_unsigned()) {
      client.id = std::to_string(idIt->get<std::uint64_t>());
    } else if (idIt->is_number_integer()) {
      client.id = std::to_string(idIt->get<std::int64_t>());
    }
  }
  client.title = StringUtils::windowTitleSingleLine(jsonString(json, "title"));
  client.appId = jsonString(json, "appid");
  client.monitorName = jsonString(json, "monitor");
  client.tags = jsonTagArray(json, "tags");
  client.focused = jsonBool(json, "is_focused");
  client.x = jsonInt(json, "x");
  client.y = jsonInt(json, "y");
  return client;
}
