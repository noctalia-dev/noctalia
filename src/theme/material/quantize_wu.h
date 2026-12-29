#pragma once

#include <cstdint>
#include <vector>

namespace noctalia::theme::material {

  // Wu's (1991) variance-minimizing color quantizer.
  [[nodiscard]] std::vector<std::uint32_t>
  quantizeWu(const std::vector<std::uint32_t>& pixels, std::uint16_t maxColors);

} // namespace noctalia::theme::material
