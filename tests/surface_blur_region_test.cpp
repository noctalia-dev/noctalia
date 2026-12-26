#include "shell/wayland/layer_surface.h"
#include "tests/test_check.h"

#include <algorithm>

int main() {
  TEST_CHECK(!LayerSurface::regionIntersectsBounds({InputRect{8, -39, 3056, 35}}, 3072, 49));

  TEST_CHECK(LayerSurface::regionIntersectsBounds({InputRect{8, -34, 3056, 35}}, 3072, 49));

  // An odd bar thickness can cap concave corners at a half-logical-pixel radius.
  const CornerShapes corners{.tl = CornerShape::Concave, .tr = CornerShape::Concave};
  const RectInsets insets{.left = 10.5F, .right = 10.5F};
  const auto region = Surface::tessellateShape(11, 0, 178, 21, corners, insets, Radii{10.5F, 10.5F, 0.0F, 0.0F});
  TEST_CHECK(std::ranges::any_of(region, [](const InputRect& rect) {
    return rect.x == 9 && rect.x + rect.width == 191 && rect.y <= 4 && rect.y + rect.height > 4;
  }));

  // At 1.25x, the outer column on each side of row 4 would include
  // a pixel center outside the concave contour.
  const auto scaled =
      Surface::tessellateShape(11, 0, 178, 21, corners, insets, Radii{10.5F, 10.5F, 0.0F, 0.0F}, 1, 1.25F);
  TEST_CHECK(std::ranges::any_of(scaled, [](const InputRect& rect) {
    return rect.x == 10 && rect.x + rect.width == 190 && rect.y <= 4 && rect.y + rect.height > 4;
  }));

  return 0;
}
