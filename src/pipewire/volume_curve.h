#pragma once

#include "config/config_types.h"

#include <algorithm>
#include <cmath>

// Converts between Noctalia's user-facing volume (0.0..1.5, where 1.0 is 100%) and PipeWire's
// linear amplitude (SPA channelVolumes, 1.0 = unity gain) according to the configured curve.
// Cubic matches the PipeWire/PulseAudio volume scale (amplitude = volume^3). Logarithmic spreads
// 1..100% evenly over 40 dB (1% = -40 dB, 100% = 0 dB, 0% = mute) and continues linearly above
// 100% so overdrive raises the amplitude by the same percentage.
inline float volumeToAmplitude(float volume, VolumeCurve curve) noexcept {
  const float clamped = std::max(0.0F, volume);
  if (curve == VolumeCurve::Logarithmic) {
    if (clamped <= 0.0F) {
      return 0.0F;
    }
    if (clamped >= 1.0F) {
      return clamped;
    }
    constexpr float kLogCurveRangeDb = 40.0F;
    return std::pow(10.0F, (clamped - 1.0F) * (kLogCurveRangeDb / 20.0F));
  }
  return clamped * clamped * clamped;
}

inline float amplitudeToVolume(float amplitude, VolumeCurve curve) noexcept {
  const float clamped = std::max(0.0F, amplitude);
  if (curve == VolumeCurve::Logarithmic) {
    if (clamped <= 0.0F) {
      return 0.0F;
    }
    if (clamped >= 1.0F) {
      return clamped;
    }
    constexpr float kLogCurveRangeDb = 40.0F;
    const float volume = 1.0F + (20.0F / kLogCurveRangeDb) * std::log10(clamped);
    // Below the -40 dB floor, keep a tiny positive volume so a later explicit 0% write is not
    // mistaken for "no change" by device write deduplication.
    return std::clamp(volume, 0.001F, 1.0F);
  }
  return std::cbrt(clamped);
}
