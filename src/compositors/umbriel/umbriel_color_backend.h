#pragma once

#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <unordered_map>

namespace compositors::umbriel {

  class UmbrielRuntime;

  struct OutputColorState {
    std::string hdrMode; // "off", "on", "auto" or "fullscreen"
    bool hdrActive = false;
    float sdrWhite = 0.0F;
  };

  using ColorStates = std::unordered_map<std::string, OutputColorState>;

  // Any mode that can render HDR, not only the output rendering it right now.
  [[nodiscard]] bool controlsBrightness(const OutputColorState& state) noexcept;
  [[nodiscard]] bool rendersHdrNow(const OutputColorState& state) noexcept;

  [[nodiscard]] ColorStates parseColorStates(const nlohmann::json& ok);
  // Empty when the session has no compositor colour manager.
  [[nodiscard]] ColorStates requestColorStates(const UmbrielRuntime& runtime);

  inline constexpr float kDefaultSdrWhiteMinNits = 80.0F;
  inline constexpr float kDefaultSdrWhiteMaxNits = 203.0F;

  [[nodiscard]] float sdrWhiteFromBrightness(
      float brightness, float minNits = kDefaultSdrWhiteMinNits, float maxNits = kDefaultSdrWhiteMaxNits
  ) noexcept;
  [[nodiscard]] float brightnessFromSdrWhite(
      float whiteLevel, float minNits = kDefaultSdrWhiteMinNits, float maxNits = kDefaultSdrWhiteMaxNits
  ) noexcept;

  // An empty connector selects the compositor's focused output.
  [[nodiscard]] bool setOutputBrightness(
      const UmbrielRuntime& runtime, std::string_view connector, float brightness,
      float minNits = kDefaultSdrWhiteMinNits, float maxNits = kDefaultSdrWhiteMaxNits
  );

} // namespace compositors::umbriel
