#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <wayland-util.h>

class WaylandConnection;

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

  bool profilingEnabled();
} // namespace night_light

class NightLightBackend {
public:
  virtual ~NightLightBackend() = default;

  virtual void apply(int kelvin, const night_light::RgbMultipliers& rgb, bool outputsChanged) = 0;
  virtual void reset() = 0;
  virtual void beginAdjustment() {}
};

std::unique_ptr<NightLightBackend> createNightLightBackend(WaylandConnection& wayland);
