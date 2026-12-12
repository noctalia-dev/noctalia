#include "compositors/niri/niri_cast_backend.h"

#include "compositors/niri/niri_runtime.h"

#include <algorithm>
#include <fstream>
#include <ranges>
#include <utility>

namespace {

  std::string processName(int pid) {
    std::ifstream file("/proc/" + std::to_string(pid) + "/comm");
    std::string name;
    std::getline(file, name);
    return name;
  }

  bool isPortal(std::string_view name) { return name.starts_with("xdg-desktop-por"); }

} // namespace

NiriCastBackend::NiriCastBackend(compositors::niri::NiriRuntime& runtime, ChangeCallback callback)
    : compositors::niri::NiriEventHandler(runtime), m_callback(std::move(callback)) {
  const auto response = m_runtime.requestJson("\"Casts\"\n");
  if (response.has_value()) {
    replace(response->value("/Ok/Casts"_json_pointer, nlohmann::json::array()));
  }
}

void NiriCastBackend::handleEvent(std::string_view key, const nlohmann::json& value) {
  if (!value.is_object()) {
    return;
  }
  if (key == "CastsChanged") {
    replace(value.value("casts", nlohmann::json::array()));
  } else if (key == "CastStartedOrChanged") {
    const auto cast = value.value("cast", nlohmann::json::object());
    m_casts[cast.value("stream_id", std::uint64_t{0})] = cast;
    publish();
  } else if (key == "CastStopped") {
    m_casts.erase(value.value("stream_id", std::uint64_t{0}));
    publish();
  }
}

void NiriCastBackend::handleStreamReset() { replace(nlohmann::json::array()); }

void NiriCastBackend::replace(const nlohmann::json& casts) {
  m_casts.clear();
  if (casts.is_array()) {
    for (const auto& cast : casts) {
      if (cast.is_object()) {
        m_casts[cast.value("stream_id", std::uint64_t{0})] = cast;
      }
    }
  }
  publish();
}

void NiriCastBackend::publish() {
  std::vector<std::string> apps;
  for (const auto& cast : std::views::values(m_casts)) {
    if (!cast.value("is_active", false)) {
      continue;
    }
    const std::string kind = cast.value("kind", "");
    if (kind != "WlrScreencopy" && kind != "ExtImageCopyCapture") {
      continue;
    }
    std::string name;
    if (const auto pid = cast.find("pid"); pid != cast.end() && pid->is_number_integer()) {
      name = processName(pid->get<int>());
    }
    if (!isPortal(name)) {
      apps.push_back(std::move(name));
    }
  }
  std::ranges::sort(apps);
  if (apps == m_apps) {
    return;
  }
  m_apps = apps;
  if (m_callback) {
    m_callback(std::move(apps));
  }
}
