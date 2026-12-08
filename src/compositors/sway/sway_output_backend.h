#pragma once

#include "compositors/sway/sway_event_handler.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace compositors::sway {
  class SwayRuntime;
} // namespace compositors::sway

class SwayOutputBackend : public compositors::sway::SwayEventHandler {
public:
  explicit SwayOutputBackend(compositors::sway::SwayRuntime& runtime);

  std::optional<std::string> focusedOutputName() const;
  std::unordered_map<std::string, bool> outputPowerStates() const;

  void handleMessage(std::uint32_t type, std::string_view payload) override;
  void handleBatchEnd() override;
  void handleCleanup() override;

private:
  // State tracked from the shared sway IPC connection.
  std::string m_focusedOutput;                         // empty until known
  std::unordered_map<std::string, bool> m_powerStates; // valid once m_powerStatesKnown
  bool m_powerStatesKnown = false;
  bool m_outputsDirty = false;     // a GET_OUTPUTS request should be sent at the end of this batch
  bool m_outputsRequested = false; // a GET_OUTPUTS request is in flight
};

namespace compositors::sway {

  [[nodiscard]] bool setOutputPower(const SwayRuntime& runtime, bool on);

} // namespace compositors::sway
