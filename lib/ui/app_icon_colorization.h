#pragma once

#include "render/core/color.h"
#include "ui/palette.h"

#include <cstdint>

struct AppIconColorizationStyle {
  Color tint = rgba(1.0F, 1.0F, 1.0F, 1.0F);
  bool monochrome = false;
};

// App-icon bake: desaturate and tint bitmap icons on the CPU. The pixel work is
// image_effects::colorizeAppIcon(); this resolves its palette-dependent inputs on the main thread.

// Theme-dependent tint used when no explicit icon color is configured.
ColorSpec defaultAppIconColorizationTint() noexcept;
AppIconColorizationStyle resolveAppIconColorization(const ColorSpec& tint) noexcept;
