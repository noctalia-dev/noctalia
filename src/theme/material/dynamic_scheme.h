#pragma once

#include "theme/material/hct.h"

#include <cstdint>
#include <string>
#include <unordered_map>

namespace noctalia::theme::material {

  enum class Variant : std::uint8_t { TonalSpot, Content, FruitSalad, Rainbow, Monochrome };

  struct DynamicScheme {
    Hct source;
    Variant variant;
    bool isDark;
    TonalPalette primary;
    TonalPalette secondary;
    TonalPalette tertiary;
    TonalPalette neutral;
    TonalPalette neutralVariant;
    TonalPalette error;
  };

  [[nodiscard]] TonalPalette primaryPalette(const Hct& source, Variant variant);
  [[nodiscard]] DynamicScheme makeDynamicScheme(const Hct& source, Variant variant, bool isDark);
  // The 49 Material 3 color roles at standard contrast, keyed by snake_case token name.
  [[nodiscard]] std::unordered_map<std::string, std::uint32_t> materialTokens(const DynamicScheme& scheme);

} // namespace noctalia::theme::material
