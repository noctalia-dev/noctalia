#include "system/color_temperature.h"
#include "system/day_night_schedule.h"
#include "tests/test_check.h"

#include <chrono>
#include <cmath>

namespace {

  using namespace std::chrono;

  constexpr double kViennaLatitude = 48.21;
  constexpr double kViennaLongitude = 16.37;

  sys_time<minutes> utc(year_month_day date, int hour, int minute) {
    return sys_days{date} + hours(hour) + minutes(minute);
  }

  void testNeutralAtD65() {
    const auto wp = color_temperature::whitepoint(6500);
    TEST_CHECK(wp.r == 1.0 && wp.g == 1.0 && wp.b == 1.0);
  }

  void testWarmTemperaturesDropBlueFirst() {
    const auto wp = color_temperature::whitepoint(2000);
    TEST_NEAR(wp.r, 1.0, 1e-9);
    TEST_CHECK(wp.b < wp.g);
    TEST_CHECK(wp.g < 1.0);
  }

  // The locus blend between 2500K and 4000K must not step: walking down in 10K steps, blue only
  // falls and never by much at once. Below ~1950K blue clips to zero, so stop at 2000K.
  void testWhitepointIsSmoothAndMonotonic() {
    double previousBlue = color_temperature::whitepoint(6500).b;
    for (int kelvin = 6490; kelvin >= 2000; kelvin -= 10) {
      const double blue = color_temperature::whitepoint(kelvin).b;
      TEST_CHECK(blue <= previousBlue + 1e-9);
      TEST_CHECK(previousBlue - blue < 0.01);
      previousBlue = blue;
    }
  }

  void testMiddayIsOutsideTheRamp() {
    const auto ramp = day_night_schedule::solarRamp(kViennaLatitude, kViennaLongitude, utc(2026y / 12 / 16, 11, 0));
    TEST_CHECK(ramp.available);
    TEST_CHECK(!ramp.daylight.has_value());
  }

  // Vienna mid-December: sunset is around 15:00 UTC and civil dusk around 15:40 UTC.
  void testDuskFadesTowardsNight() {
    double previous = 1.0;
    for (int minute = 0; minute < 60; minute += 5) {
      const auto ramp = day_night_schedule::solarRamp(
          kViennaLatitude, kViennaLongitude, utc(2026y / 12 / 16, 14, 50) + minutes(minute)
      );
      if (!ramp.daylight.has_value()) {
        continue;
      }
      TEST_CHECK(*ramp.daylight <= previous);
      TEST_CHECK(ramp.duration > minutes(30) && ramp.duration < minutes(90));
      previous = *ramp.daylight;
    }
    TEST_CHECK(previous < 0.5);
    const auto night = day_night_schedule::solarRamp(kViennaLatitude, kViennaLongitude, utc(2026y / 12 / 16, 22, 0));
    TEST_CHECK(night.available && !night.daylight.has_value());
  }

  void testDawnFadesTowardsDay() {
    const auto early = day_night_schedule::solarRamp(kViennaLatitude, kViennaLongitude, utc(2026y / 12 / 16, 6, 15));
    const auto late = day_night_schedule::solarRamp(kViennaLatitude, kViennaLongitude, utc(2026y / 12 / 16, 6, 50));
    TEST_CHECK(early.daylight.has_value() && late.daylight.has_value());
    TEST_CHECK(*early.daylight < *late.daylight);
  }

  void testPolarNightHasNoRamp() {
    const auto ramp = day_night_schedule::solarRamp(78.2, 15.6, utc(2026y / 12 / 16, 11, 0));
    TEST_CHECK(!ramp.available);
  }

} // namespace

int main() {
  testNeutralAtD65();
  testWarmTemperaturesDropBlueFirst();
  testWhitepointIsSmoothAndMonotonic();
  testMiddayIsOutsideTheRamp();
  testDuskFadesTowardsNight();
  testDawnFadesTowardsDay();
  testPolarNightHasNoRamp();
  return 0;
}
