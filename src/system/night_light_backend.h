#pragma once

#include <cstdint>
#include <optional>
#include <wayland-util.h>

namespace night_light {
  enum class Backend { None, Gamma, Ctm };

  constexpr std::uint32_t kCtmVersion = 2; // First version that reports ownership conflicts.

  constexpr Backend backend(std::uint32_t ctmVersion, bool gammaAvailable) {
    if (ctmVersion >= kCtmVersion) {
      return Backend::Ctm;
    }
    return gammaAvailable ? Backend::Gamma : Backend::None;
  }
  struct RgbMultipliers {
    double r = 1.0;
    double g = 1.0;
    double b = 1.0;
  };
  RgbMultipliers kelvinToRgb(int kelvin);

  struct CtmDiagonal {
    wl_fixed_t red;
    wl_fixed_t green;
    wl_fixed_t blue;
  };

  // The neutral point releases the manager, preserving the compositor's calibration exactly.
  std::optional<CtmDiagonal> ctmForKelvin(int kelvin);
} // namespace night_light
