#pragma once

#include <chrono>
#include <optional>
#include <string_view>

struct LocationConfig;

namespace day_night_schedule {

  struct GeoCoordinates {
    std::optional<double> latitude;
    std::optional<double> longitude;
  };

  struct Evaluation {
    bool night = false;
    std::chrono::milliseconds untilBoundary = std::chrono::hours(1);
    // Time elapsed since the most recent day/night boundary. Used to position a clock-anchored
    // fade ramp so the temperature depends on wall-clock time, not on when the app started.
    std::chrono::milliseconds sinceBoundary = std::chrono::hours(1);
  };

  // Solar elevations bounding the dawn and dusk fades, as in wlsunset: the fade runs while the sun
  // climbs from civil twilight to just above the horizon (and back at dusk), so its length follows
  // latitude and season instead of being fixed.
  inline constexpr double kTwilightElevation = -6.0;
  inline constexpr double kDaylightElevation = 3.0;

  struct SolarRamp {
    // False when the sun misses either elevation on the current day (polar day or night, white
    // nights); callers then fall back to a fixed fade around the sunrise/sunset boundary.
    bool available = false;
    // 0 = night, 1 = day. Set only while inside the dawn or dusk ramp.
    std::optional<double> daylight;
    // Length of the ramp in progress, zero outside one.
    std::chrono::milliseconds duration{0};
  };

  SolarRamp solarRamp(
      double latitude, double longitude, std::chrono::system_clock::time_point now = std::chrono::system_clock::now()
  );

  // resolvedLatitude/resolvedLongitude are the coordinates published by LocationService
  // (IP geolocation or geocoded address). When absent, manual latitude/longitude from the
  // config are used. Fixed sunrise/sunset times are used only when
  // LocationConfig::customSchedule is explicitly true. They are not an automatic
  // fallback when coordinates are unavailable.
  std::optional<std::string> normalizedClock(std::string_view value);
  GeoCoordinates resolveCoordinates(
      const LocationConfig& config, std::optional<double> resolvedLatitude, std::optional<double> resolvedLongitude
  );
  // Both sunset and sunrise parse as HH:MM. Custom scheduling needs this; without it the times
  // cannot drive a schedule and the request is a misconfiguration to surface, not to absorb.
  // `now` defaults to the wall clock -> tests inject a fixed point to drive the schedule.
  bool hasUsableCustomTimes(const LocationConfig& config);
  bool isManualMode(const LocationConfig& config);
  Evaluation evaluate(
      const LocationConfig& config, std::optional<double> resolvedLatitude, std::optional<double> resolvedLongitude,
      std::chrono::system_clock::time_point now = std::chrono::system_clock::now()
  );

} // namespace day_night_schedule
