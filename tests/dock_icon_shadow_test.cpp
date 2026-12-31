#include "shell/dock/icon_shadow.h"
#include "tests/test_check.h"
#include "ui/surface_shadow.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>

namespace {
  float alpha(const LoadedImageFile& image, int x, int y) {
    return image.rgba[(static_cast<std::size_t>(y) * image.width + x) * 4U + 3U] / 255.0F;
  }
} // namespace

int main() {
  using shell::dock::makeIconShadow;
  for (float alpha : {-1.0F, 0.0F, 0.55F, 1.0F, 2.0F}) {
    const auto style = surface_shadow::maskStyle({.direction = ShadowDirection::UpLeft, .alpha = alpha});
    TEST_CHECK(style.tint == rgba(0, 0, 0, std::clamp(alpha, 0.0F, 1.0F)));
    TEST_CHECK(style.offset.x == -2);
    TEST_CHECK(style.offset.y == -2);
  }
  LoadedImageFile source{.rgba = std::vector<std::uint8_t>(21 * 21 * 4, 0), .width = 21, .height = 21};
  source.rgba[(10 * 21 + 10) * 4 + 3] = 255;
  const auto original = source.rgba;
  const auto mask = makeIconShadow(source, 21, 1);
  TEST_CHECK(source.rgba == original);
  TEST_CHECK(mask.width == 33);
  TEST_CHECK(mask.height == 33);
  TEST_CHECK(alpha(mask, 16, 16) > alpha(mask, 18, 16));
  float mass = 0;
  float variance = 0;
  for (int y = 0; y < mask.height; ++y) {
    for (int x = 0; x < mask.width; ++x) {
      TEST_CHECK(alpha(mask, x, y) == alpha(mask, 32 - x, y));
      TEST_CHECK(alpha(mask, x, y) == alpha(mask, x, 32 - y));
      mass += alpha(mask, x, y);
      variance += (x - 16) * (x - 16) * alpha(mask, x, y);
    }
  }
  TEST_CHECK(std::abs(mass - 1) < 0.1F);
  TEST_CHECK(std::abs(variance / mass - 4) < 0.8F);

  // A non-square opaque source must stay centered and preserve its aspect ratio.
  source = {.rgba = std::vector<std::uint8_t>(24 * 8 * 4, 255), .width = 24, .height = 8};
  for (int density : {1, 2, 3}) {
    const auto wide = makeIconShadow(source, 24, density);
    const int center = wide.width / 2;
    TEST_CHECK(alpha(wide, center, center) > 0.9F);
    TEST_CHECK(alpha(wide, center + 8 * density, center) > 0.9F);
    TEST_CHECK(alpha(wide, center, center + 8 * density) < 0.1F);
    TEST_CHECK(alpha(wide, 0, 0) == 0);
    float total = 0;
    for (int y = 0; y < wide.height; ++y) {
      for (int x = 0; x < wide.width; ++x) {
        TEST_CHECK(alpha(wide, x, y) == alpha(wide, wide.width - 1 - x, y));
        TEST_CHECK(alpha(wide, x, y) == alpha(wide, x, wide.height - 1 - y));
        total += alpha(wide, x, y);
      }
    }
    TEST_CHECK(std::abs(total / (density * density) - 24 * 8) < 2);
  }
  // A shaped opaque square is inset by the padding and loses its corners to the radius.
  source = {.rgba = std::vector<std::uint8_t>(16 * 16 * 4, 255), .width = 16, .height = 16};
  const auto square = makeIconShadow(source, 48, 1);
  const auto shaped = makeIconShadow(source, 48, 1, {.padding = 4, .radius = 8});
  const int pad = surface_shadow::kMaskPadding;
  float squareTotal = 0;
  float shapedTotal = 0;
  for (int y = 0; y < shaped.height; ++y) {
    for (int x = 0; x < shaped.width; ++x) {
      TEST_CHECK(alpha(shaped, x, y) <= alpha(square, x, y) + 1.0F / 255.0F);
      squareTotal += alpha(square, x, y);
      shapedTotal += alpha(shaped, x, y);
    }
  }
  constexpr float kCornerArea = 8.0F * 8.0F * (4.0F - std::numbers::pi_v<float>);
  TEST_CHECK(std::abs(squareTotal - 48 * 48) < 2);
  TEST_CHECK(std::abs(shapedTotal - (40 * 40 - kCornerArea)) < 2);
  TEST_CHECK(alpha(shaped, pad + 24, pad + 24) > 0.99F);
  TEST_CHECK(alpha(shaped, pad + 5, pad + 5) < alpha(square, pad + 5, pad + 5) * 0.5F);
  TEST_CHECK(alpha(shaped, pad + 5, pad + 24) > alpha(shaped, pad + 5, pad + 5));
  TEST_CHECK(makeIconShadow(source, 48, 1, {}).rgba == square.rgba);

  std::ranges::fill(source.rgba, 0);
  const auto empty = makeIconShadow(source, 24, 1);
  for (std::size_t i = 3; i < empty.rgba.size(); i += 4) {
    TEST_CHECK(empty.rgba[i] == 0);
  }
  TEST_CHECK(makeIconShadow({}, 24, 1).rgba.empty());
}
