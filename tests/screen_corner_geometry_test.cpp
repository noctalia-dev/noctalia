#include "compositors/compositor_corner_style.h"
#include "test_check.h"

#include <cmath>

namespace {

  using namespace compositors;

  bool near(float a, float b, float eps = 1e-3F) { return std::fabs(a - b) <= eps; }

  void testManualModePreservesLegacyBehavior() {
    const auto g = resolveCornerGeometry(
        false, 32, CompositorKind::Umbriel,
        CompositorCornerStyle{.radius = 10.0F, .umbrielShape = UmbrielCornerShape::Smooth}, 1920, 1080
    );
    TEST_CHECK(g.size == 32);
    TEST_CHECK(near(g.exponent, 4.0F));
  }

  void testUmbrielSmoothNormalRadius() {
    const auto g = resolveCornerGeometry(
        true, 32, CompositorKind::Umbriel,
        CompositorCornerStyle{.radius = 10.0F, .umbrielShape = UmbrielCornerShape::Smooth}, 1920, 1080
    );
    // 10 * 1.8409 = 18.409 -> ceil = 19 surface, exact extent = 18.409, exponent = 4.0 (circle weight = 0 on 1080p)
    TEST_CHECK(g.size == 19);
    TEST_CHECK(near(g.extent, 18.409F));
    TEST_CHECK(near(g.exponent, 4.0F));
  }

  void testUmbrielSmoothHybridBlend() {
    // Small output 200x200 => halfMin = 100. radius = 75 => (75.5)/100 = 0.755 in (0.5, 1.0).
    const auto g = resolveCornerGeometry(
        true, 32, CompositorKind::Umbriel,
        CompositorCornerStyle{.radius = 75.0F, .umbrielShape = UmbrielCornerShape::Smooth}, 200, 200
    );
    TEST_CHECK(g.exponent > 2.0F && g.exponent < 4.0F);
    TEST_CHECK(g.size <= 100);
    // At radius = 100 (= halfMin), circle weight = 1.0 => pure circle p = 2.0, extent = 100.
    const auto pill = resolveCornerGeometry(
        true, 32, CompositorKind::Umbriel,
        CompositorCornerStyle{.radius = 100.0F, .umbrielShape = UmbrielCornerShape::Smooth}, 200, 200
    );
    TEST_CHECK(pill.size == 100);
    TEST_CHECK(near(pill.exponent, 2.0F));
  }

  void testUmbrielCircularAndZeroRadius() {
    const auto circ = resolveCornerGeometry(
        true, 32, CompositorKind::Umbriel,
        CompositorCornerStyle{.radius = 14.0F, .umbrielShape = UmbrielCornerShape::Circular}, 1920, 1080
    );
    TEST_CHECK(circ.size == 14);
    TEST_CHECK(near(circ.exponent, 2.0F));

    const auto zero = resolveCornerGeometry(
        true, 32, CompositorKind::Umbriel,
        CompositorCornerStyle{.radius = 0.0F, .umbrielShape = UmbrielCornerShape::Smooth}, 1920, 1080
    );
    TEST_CHECK(zero.size == 0);
  }

  void testHyprlandRoundingAndPower() {
    const auto g = resolveCornerGeometry(
        true, 32, CompositorKind::Hyprland, CompositorCornerStyle{.radius = 12.0F, .exponent = 3.5F}, 1920, 1080
    );
    TEST_CHECK(g.size == 12);
    TEST_CHECK(near(g.exponent, 3.5F));

    const auto zero = resolveCornerGeometry(
        true, 32, CompositorKind::Hyprland, CompositorCornerStyle{.radius = 0.0F, .exponent = 2.0F}, 1920, 1080
    );
    TEST_CHECK(zero.size == 0);
  }

  void testOtherCompositorsUseCircularFallback() {
    const auto niri = resolveCornerGeometry(true, 16, CompositorKind::Niri, CompositorCornerStyle{}, 1920, 1080);
    TEST_CHECK(niri.size == 16);
    TEST_CHECK(near(niri.exponent, 2.0F));
  }

  void testZeroOutputBoundsHugeRadiusClamped() {
    const auto hypr = resolveCornerGeometry(
        true, 32, CompositorKind::Hyprland, CompositorCornerStyle{.radius = 1e20F, .exponent = 2.0F}, 0, 0
    );
    TEST_CHECK(hypr.size == static_cast<std::uint32_t>(kMaxFallbackCornerExtent));
  }

} // namespace

int main() {
  testManualModePreservesLegacyBehavior();
  testUmbrielSmoothNormalRadius();
  testUmbrielSmoothHybridBlend();
  testUmbrielCircularAndZeroRadius();
  testHyprlandRoundingAndPower();
  testOtherCompositorsUseCircularFallback();
  testZeroOutputBoundsHugeRadiusClamped();
  return 0;
}
