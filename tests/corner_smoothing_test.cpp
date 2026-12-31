#include "render/core/render_styles.h"
#include "tests/test_check.h"

#include <limits>

int main() {
  const RoundedRectStyle inherited;
  TEST_CHECK(inherited.cornerSmoothing == kInheritCornerSmoothing);
  TEST_CHECK(resolveCornerSmoothing(inherited.cornerSmoothing, 0.0F) == 0.0F);
  TEST_CHECK(resolveCornerSmoothing(inherited.cornerSmoothing, 0.65F) == 0.65F);
  TEST_CHECK(resolveCornerSmoothing(0.0F, 1.0F) == 0.0F);
  TEST_CHECK(resolveCornerSmoothing(1.0F, 0.0F) == 1.0F);
  TEST_CHECK(clampCornerSmoothing(-2.0F) == 0.0F);
  TEST_CHECK(clampCornerSmoothing(2.0F) == 1.0F);
  TEST_CHECK(clampCornerSmoothing(std::numeric_limits<float>::quiet_NaN()) == 0.0F);
  TEST_CHECK(clampCornerSmoothing(std::numeric_limits<float>::infinity()) == 0.0F);

  TEST_NEAR(convexCornerExtent(10.0F, 6.0F, 20.0F, 0.0F), 8.0F, 1e-5F);
  const float smoothExtent = convexCornerExtent(10.0F, 6.0F, 20.0F, 1.0F);
  TEST_CHECK(smoothExtent > 8.0F);
  TEST_NEAR(std::pow(smoothExtent / 10.0F, 4.0F) + std::pow(0.6F, 4.0F), 1.0F, 1e-5F);
  TEST_CHECK(convexCornerExtent(10.0F, 6.0F, 10.0F, 1.0F) == 8.0F);
  TEST_CHECK(convexCornerExtent(10.0F, 6.0F, 10.0F, 1.0F, false) == smoothExtent);
  TEST_NEAR(cornerSmoothingForRadius(9.5F, 10.0F, 1.0F, true), 0.5F, 1e-5F);
  TEST_NEAR(cornerSmoothingForRadius(9.999F, 10.0F, 1.0F, true), 0.0F, 1e-4F);
  TEST_CHECK(cornerSmoothingForRadius(10.0F, 10.0F, 1.0F, false) == 1.0F);
  TEST_CHECK(cornerSmoothingForRadius(9.999F, 10.0F, 1.0F, false) == 1.0F);
  TEST_CHECK(convexCornerExtent(10.0F, 10.0F, 20.0F, 1.0F) == 0.0F);
  TEST_CHECK(convexCornerExtent(0.0F, 0.0F, 20.0F, 1.0F) == 0.0F);

  RoundedRectStyle explicitCircle = inherited;
  explicitCircle.cornerSmoothing = 0.0F;
  TEST_CHECK(!(explicitCircle == inherited));
  RoundedRectStyle smooth = explicitCircle;
  smooth.cornerSmoothing = 1.0F;
  TEST_CHECK(!(smooth == explicitCircle));
  TEST_CHECK(smooth.radius == explicitCircle.radius);
  TEST_CHECK(smooth.corners == explicitCircle.corners);
  auto styleOwned = smooth;
  styleOwned.preserveCircularCaps = false;
  TEST_CHECK(!(styleOwned == smooth));
  TEST_CHECK(styleOwned.radius == smooth.radius);
}
