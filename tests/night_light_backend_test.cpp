#include "system/night_light_backend.h"
#include "tests/test_check.h"

int main() {
  using night_light::Backend;
  TEST_CHECK(night_light::backend(0, false) == Backend::None);
  TEST_CHECK(night_light::backend(0, true) == Backend::Gamma);
  TEST_CHECK(night_light::backend(1, false) == Backend::None);
  TEST_CHECK(night_light::backend(1, true) == Backend::Gamma);
  TEST_CHECK(night_light::backend(2, true) == Backend::Ctm);
  TEST_CHECK(night_light::backend(2, false) == Backend::Ctm);
  TEST_CHECK(night_light::backend(3, true) == Backend::Ctm);

  TEST_CHECK(!night_light::ctmForKelvin(6500));
  TEST_CHECK(night_light::ctmForKelvin(6499).has_value());
  TEST_CHECK(night_light::ctmForKelvin(6501).has_value());

  const auto night = night_light::ctmForKelvin(4000);
  TEST_CHECK(night.has_value());
  TEST_CHECK(night->red == wl_fixed_from_int(1));
  TEST_NEAR(wl_fixed_to_double(night->green), 0.807, 0.003);
  TEST_NEAR(wl_fixed_to_double(night->blue), 0.651, 0.003);
  const auto warmer = night_light::ctmForKelvin(2500);
  TEST_CHECK(warmer.has_value());
  TEST_CHECK(warmer->green < night->green);
  TEST_CHECK(warmer->blue < night->blue);
}
