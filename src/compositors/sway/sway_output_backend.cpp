#include "compositors/sway/sway_output_backend.h"

#include "compositors/sway/sway_runtime.h"
#include "core/log.h"
#include "system/process.h"
#include "util/string_utils.h"

#include <algorithm>
#include <chrono>
#include <nlohmann/json.hpp>
#include <string_view>

namespace {

  constexpr Logger kLog("sway_output");

  std::optional<std::string> parseFocusedOutputName(std::string_view payload) {
    if (payload.empty()) {
      return std::nullopt;
    }

    try {
      const auto json = nlohmann::json::parse(payload);
      if (!json.is_array()) {
        return std::nullopt;
      }

      for (const auto& item : json) {
        if (!item.is_object() || !item.value("focused", false)) {
          continue;
        }
        if (auto it = item.find("name"); it != item.end() && it->is_string()) {
          auto value = StringUtils::trim(it->get<std::string>());
          if (!value.empty()) {
            return value;
          }
        }
      }
    } catch (const nlohmann::json::exception&) {
      return std::nullopt;
    }

    return std::nullopt;
  }

} // namespace

SwayOutputBackend::SwayOutputBackend(compositors::sway::SwayRuntime& runtime)
    : compositors::sway::SwayEventHandler(runtime) {}

// Track the focused output and output power states from the shared sway IPC connection:
//  - workspace "focus" events (current.output) and GET_WORKSPACES replies requested by
//    SwayWorkspaceBackend (the workspace with focused == true) give the focused output;
//  - output events (hot-plug, enable/disable, power on/off, mode changes) trigger one GET_OUTPUTS
//    request per read batch; its reply refreshes both the focused output and the power states.
// GET_OUTPUTS is also requested once after (re)connecting, when the first GET_WORKSPACES reply
// shows the connection is up. No other handler consumes GET_OUTPUTS replies.
void SwayOutputBackend::handleMessage(std::uint32_t type, std::string_view payload) {
  namespace ipc = compositors::sway::ipc;

  if (type == ipc::kOutputEvent) {
    m_outputsDirty = true;
    return;
  }

  if (type == ipc::kGetOutputs) {
    m_outputsRequested = false;
    if (auto focused = parseFocusedOutputName(payload); focused.has_value() && !focused->empty()) {
      m_focusedOutput = std::move(*focused);
    }
    try {
      const auto json = nlohmann::json::parse(payload);
      if (!json.is_array()) {
        return;
      }
      std::unordered_map<std::string, bool> states;
      for (const auto& item : json) {
        if (!item.is_object()) {
          continue;
        }
        const auto name = item.find("name");
        const auto power = item.find("power");
        if (name != item.end()
            && name->is_string()
            && !name->get_ref<const std::string&>().empty()
            && power != item.end()
            && power->is_boolean()) {
          states.emplace(name->get<std::string>(), power->get<bool>());
        }
      }
      m_powerStates = std::move(states);
      m_powerStatesKnown = true;
    } catch (const nlohmann::json::exception&) {
    }
    return;
  }

  if (type != ipc::kWorkspaceEvent && type != ipc::kGetWorkspaces) {
    return;
  }

  if (type == ipc::kGetWorkspaces && !m_powerStatesKnown && !m_outputsRequested) {
    m_outputsDirty = true;
  }

  try {
    const auto json = nlohmann::json::parse(payload);

    if (type == ipc::kWorkspaceEvent) {
      if (!json.is_object() || json.value("change", std::string{}) != "focus") {
        return;
      }
      const auto current = json.find("current");
      if (current != json.end() && current->is_object()) {
        const auto output = current->find("output");
        if (output != current->end() && output->is_string() && !output->get_ref<const std::string&>().empty()) {
          m_focusedOutput = output->get<std::string>();
        }
      }
      return;
    }

    if (!json.is_array()) {
      return;
    }
    for (const auto& workspace : json) {
      if (!workspace.is_object() || !workspace.value("focused", false)) {
        continue;
      }
      const auto output = workspace.find("output");
      if (output != workspace.end() && output->is_string() && !output->get_ref<const std::string&>().empty()) {
        m_focusedOutput = output->get<std::string>();
      }
      break;
    }
  } catch (const nlohmann::json::exception&) {
  }
}

void SwayOutputBackend::handleBatchEnd() {
  if (!m_outputsDirty || m_outputsRequested) {
    return;
  }
  m_outputsDirty = false;
  if (!m_runtime.connected()) {
    return;
  }
  m_outputsRequested = true;
  m_runtime.sendMessage(compositors::sway::ipc::kGetOutputs, "");
}

void SwayOutputBackend::handleCleanup() {
  m_focusedOutput.clear();
  m_powerStates.clear();
  m_powerStatesKnown = false;
  m_outputsDirty = false;
  m_outputsRequested = false;
}

std::optional<std::string> SwayOutputBackend::focusedOutputName() const {
  if (!m_focusedOutput.empty()) {
    return m_focusedOutput;
  }

  // Fallback until the first IPC frame arrives, or while the IPC connection is down.
  const auto& msgCommand = m_runtime.outputCommand();
  if (msgCommand.empty()) {
    return std::nullopt;
  }

  const auto result = process::runSync({msgCommand, "-t", "get_outputs", "-r"});
  if (!result) {
    kLog.debug("failed to resolve focused output via {}", msgCommand);
    return std::nullopt;
  }
  return parseFocusedOutputName(result.out);
}

std::unordered_map<std::string, bool> SwayOutputBackend::outputPowerStates() const {
  if (m_powerStatesKnown) {
    return m_powerStates;
  }

  // Fallback until the first GET_OUTPUTS reply arrives, or while the IPC connection is down.
  const auto& msgCommand = m_runtime.outputCommand();
  if (msgCommand.empty()) {
    return {};
  }
  const auto result =
      process::runSyncWithTimeout({msgCommand, "-t", "get_outputs", "-r"}, std::chrono::milliseconds(500));
  if (!result) {
    kLog.debug("failed to query output power via {}", msgCommand);
    return {};
  }
  std::unordered_map<std::string, bool> states;
  try {
    const auto json = nlohmann::json::parse(result.out);
    if (!json.is_array()) {
      return {};
    }
    for (const auto& item : json) {
      if (!item.is_object()) {
        continue;
      }
      const auto name = item.find("name");
      const auto power = item.find("power");
      if (name != item.end()
          && name->is_string()
          && !name->get_ref<const std::string&>().empty()
          && power != item.end()
          && power->is_boolean()) {
        states.emplace(name->get<std::string>(), power->get<bool>());
      }
    }
  } catch (const nlohmann::json::exception&) {
    kLog.debug("invalid output power response from {}", msgCommand);
    return {};
  }
  return states;
}

namespace compositors::sway {

  bool setOutputPower(const SwayRuntime& runtime, bool on) {
    const auto& msgCommand = runtime.outputCommand();
    if (msgCommand.empty()) {
      return false;
    }
    const auto result = process::runSyncWithTimeout(
        {msgCommand, "-r", "output", "*", "power", on ? "on" : "off"}, std::chrono::milliseconds(500)
    );
    if (!result) {
      return false;
    }
    try {
      const auto json = nlohmann::json::parse(result.out);
      if (!json.is_array() || json.empty()) {
        return false;
      }
      return std::ranges::all_of(json, [&](const nlohmann::json& item) {
        if (!item.is_object()) {
          return false;
        }
        const auto success = item.find("success");
        return success != item.end() && success->is_boolean() && success->get<bool>();
      });
    } catch (const nlohmann::json::exception&) {
      return false;
    }
  }

} // namespace compositors::sway
