#pragma once

namespace color_temperature {

  // Per-channel multipliers for a gamma ramp, normalized so the strongest channel is 1.
  struct Rgb {
    double r = 1.0;
    double g = 1.0;
    double b = 1.0;
  };

  // Expected observed whitepoint for a color temperature, adapted from wlsunset.
  // Cold light follows the daylight locus, warm light the planckian locus, with a smooth blend
  // between 2500K and 4000K. 6500K (D65, what displays assume) is exactly neutral.
  Rgb whitepoint(int kelvin);

} // namespace color_temperature
