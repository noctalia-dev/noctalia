#pragma once

#include "compositors/compositor_detect.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>

namespace compositors {

  inline constexpr float kDefaultScreenCornerExponent = 4.0F;
  inline constexpr float kCircleScreenCornerExponent = 2.0F;
  // Matches Umbriel's FX_SMOOTH_CORNER_EXTENT: (1 - 1/sqrt(2)) / (1 - 2^(-1/4)).
  inline constexpr float kUmbrielSmoothCornerExtent = 1.8409F;
  // 1 - 1/sqrt(2): diagonal inset of a unit circle.
  inline constexpr float kCircleDiagonalOffset = 0.29289322F;

  enum class UmbrielCornerShape : std::uint8_t {
    Smooth = 0,
    Circular = 1,
  };

  struct CompositorCornerStyle {
    std::optional<float> radius;
    std::optional<float> exponent; // Hyprland decoration:rounding_power
    UmbrielCornerShape umbrielShape = UmbrielCornerShape::Smooth;

    bool operator==(const CompositorCornerStyle&) const = default;
  };

  struct ResolvedCornerGeometry {
    // 0 indicates no corner overlay should be drawn (e.g. compositor radius is 0).
    std::uint32_t size = 0;
    float extent = 0.0F;
    float exponent = kDefaultScreenCornerExponent;

    bool operator==(const ResolvedCornerGeometry&) const = default;
  };

  inline float smoothstep(float edge0, float edge1, float x) noexcept {
    const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0F, 1.0F);
    return t * t * (3.0F - 2.0F * t);
  }

  inline constexpr float kMaxFallbackCornerExtent = 10000.0F;

  inline ResolvedCornerGeometry resolveCornerGeometry(
      bool alignWithCompositor, std::int32_t configuredSize, CompositorKind compositor,
      const CompositorCornerStyle& style, std::uint32_t outputWidth, std::uint32_t outputHeight
  ) noexcept {
    const auto clampedConfigured = static_cast<std::uint32_t>(std::clamp(configuredSize, 1, 100));
    if (!alignWithCompositor) {
      return ResolvedCornerGeometry{
          .size = clampedConfigured,
          .extent = static_cast<float>(clampedConfigured),
          .exponent = kDefaultScreenCornerExponent,
      };
    }

    const float halfMin = static_cast<float>(std::min(outputWidth, outputHeight)) * 0.5F;

    if (compositor == CompositorKind::Umbriel) {
      const float radius = style.radius.value_or(static_cast<float>(clampedConfigured));
      if (radius <= 0.0F) {
        return ResolvedCornerGeometry{.size = 0, .extent = 0.0F, .exponent = kCircleScreenCornerExponent};
      }
      if (style.umbrielShape == UmbrielCornerShape::Circular || halfMin <= 0.0F) {
        const float extent = halfMin > 0.0F ? std::min(radius, halfMin) : std::min(radius, kMaxFallbackCornerExtent);
        return ResolvedCornerGeometry{
            .size = static_cast<std::uint32_t>(std::max(1L, static_cast<long>(std::ceil(extent)))),
            .extent = extent,
            .exponent = kCircleScreenCornerExponent,
        };
      }
      // Exact mirror of Umbriel's umbriel_corner_circle_weight / umbriel_corner_exponent /
      // umbriel_smooth_corner_extent (umbrielfx/render/fx_renderer/shaders/corner_shape.glsl).
      const float circle = smoothstep(0.5F, 1.0F, (radius + 0.5F) / halfMin);
      const float p =
          kDefaultScreenCornerExponent + (kCircleScreenCornerExponent - kDefaultScreenCornerExponent) * circle;
      const float factor =
          circle <= 0.0F ? kUmbrielSmoothCornerExtent : kCircleDiagonalOffset / (1.0F - std::pow(2.0F, -1.0F / p));
      const float extent = std::min(radius * factor, halfMin);
      return ResolvedCornerGeometry{
          .size = static_cast<std::uint32_t>(std::max(1L, static_cast<long>(std::ceil(extent)))),
          .extent = extent,
          .exponent = p,
      };
    }

    if (compositor == CompositorKind::Hyprland) {
      const float radius = style.radius.value_or(static_cast<float>(clampedConfigured));
      if (radius <= 0.0F) {
        return ResolvedCornerGeometry{.size = 0, .extent = 0.0F, .exponent = kCircleScreenCornerExponent};
      }
      const float exponent = std::clamp(style.exponent.value_or(kCircleScreenCornerExponent), 1.0F, 10.0F);
      const float extent = halfMin > 0.0F ? std::min(radius, halfMin) : std::min(radius, kMaxFallbackCornerExtent);
      return ResolvedCornerGeometry{
          .size = static_cast<std::uint32_t>(std::max(1L, static_cast<long>(std::ceil(extent)))),
          .extent = extent,
          .exponent = exponent,
      };
    }

    // Niri, MangoWC, Labwc, KDE, Sway, Dwl: circular L2 corners, no global radius IPC.
    return ResolvedCornerGeometry{
        .size = clampedConfigured,
        .extent = static_cast<float>(clampedConfigured),
        .exponent = kCircleScreenCornerExponent,
    };
  }

} // namespace compositors
