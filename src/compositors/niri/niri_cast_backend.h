#pragma once

#include "compositors/niri/niri_event_handler.h"

#include <cstdint>
#include <functional>
#include <map>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <vector>

class NiriCastBackend : public compositors::niri::NiriEventHandler {
public:
  using ChangeCallback = std::function<void(std::vector<std::string>)>;

  NiriCastBackend(compositors::niri::NiriRuntime& runtime, ChangeCallback callback);

  void handleEvent(std::string_view key, const nlohmann::json& value) override;
  void handleStreamReset() override;

private:
  void replace(const nlohmann::json& casts);
  void publish();

  ChangeCallback m_callback;
  std::map<std::uint64_t, nlohmann::json> m_casts;
  std::vector<std::string> m_apps;
};
