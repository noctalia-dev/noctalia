#pragma once

#include "config/config_types.h"
#include "wayland/surface.h"

#include <algorithm>
#include <cstdint>
#include <vector>

inline constexpr std::int32_t kBarAutoHideTriggerPx = 3;

/// Computes the layer-surface input region for an auto-hide bar.
/// When `fullSurface` is true (bar shown, hovered, popup open, or smart-pinned),
/// the entire surface takes input. When hidden (`fullSurface` is false), `autoShow`
/// keeps a thin trigger strip along the anchored edge; disabling `autoShow` returns
/// an empty input region so pointer motion passes through to windows underneath.
inline std::vector<InputRect>
barAutoHideSurfaceInputRegion(const BarConfig& cfg, int surfW, int surfH, bool fullSurface) {
  if (surfW <= 0 || surfH <= 0) {
    return {};
  }
  if (fullSurface) {
    return {InputRect{0, 0, surfW, surfH}};
  }
  if (!cfg.autoShow) {
    return {};
  }

  const int strip =
      std::min(kBarAutoHideTriggerPx, (cfg.position == "left" || cfg.position == "right") ? surfW : surfH);
  if (cfg.position == "bottom") {
    return {InputRect{0, surfH - strip, surfW, strip}};
  }
  if (cfg.position == "left") {
    return {InputRect{0, 0, strip, surfH}};
  }
  if (cfg.position == "right") {
    return {InputRect{surfW - strip, 0, strip, surfH}};
  }
  return {InputRect{0, 0, surfW, strip}};
}

/// Decision for handling pointer-enter on an auto-hide bar.
enum class BarAutoHidePointerEnterAction : std::uint8_t {
  None,
  StopHideDelay,
  Reveal,
};

/// Determines how pointer-enter interacts with an auto-hide bar: when `autoShow`
/// is enabled, edge/surface hover reveals the bar; when disabled, hover never
/// reveals a hidden or hiding bar, only stopping an active hide-delay timer if
/// the bar is already fully visible (`hideOpacity >= 0.999F`).
inline BarAutoHidePointerEnterAction barAutoHidePointerEnterAction(const BarConfig& cfg, float hideOpacity) noexcept {
  if (cfg.autoShow) {
    return BarAutoHidePointerEnterAction::Reveal;
  }
  constexpr float kSettledThreshold = 0.999F;
  return hideOpacity >= kSettledThreshold ? BarAutoHidePointerEnterAction::StopHideDelay
                                          : BarAutoHidePointerEnterAction::None;
}
