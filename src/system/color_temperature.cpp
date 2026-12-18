// The whitepoint math here and the solar event calculation in day_night_schedule.cpp are adapted from
// wlsunset (https://git.sr.ht/~kennylevinsen/wlsunset), used under its license:
//
// Copyright 2020 Kenny Levinsen
//
// Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
// documentation files (the "Software"), to deal in the Software without restriction, including without
// limitation the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the
// Software, and to permit persons to whom the Software is furnished to do so, subject to the following
// conditions:
//
// The above copyright notice and this permission notice shall be included in all copies or substantial portions
// of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED
// TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
// THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF
// CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
// DEALINGS IN THE SOFTWARE.

#include "system/color_temperature.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace color_temperature {

  namespace {

    struct Chromaticity {
      double x = 0.0;
      double y = 0.0;
    };

    // Illuminant D (daylight locus): how bright, cold light looks after passing through the
    // atmosphere; D65 sits on it. Only well-defined from 4000K, stretched down to 2500K for the blend.
    // https://en.wikipedia.org/wiki/Standard_illuminant#Illuminant_series_D
    Chromaticity illuminantD(double temp) {
      double x = 0.0;
      if (temp <= 7000.0) {
        x = 0.244063 + 0.09911e3 / temp + 2.9678e6 / std::pow(temp, 2) - 4.6070e9 / std::pow(temp, 3);
      } else {
        x = 0.237040 + 0.24748e3 / temp + 1.9018e6 / std::pow(temp, 2) - 2.0064e9 / std::pow(temp, 3);
      }
      return {.x = x, .y = -3.0 * std::pow(x, 2) + 2.870 * x - 0.275};
    }

    // Planckian (black body) locus: how dim, warm light looks from close by, like an incandescent
    // bulb. Valid from 1667K to 25000K.
    // Cubic fit from Kang et al., "Design of Advanced Color Temperature Control System for HDTV
    // Applications", J. Korean Phys. Soc. 41 (2002).
    // https://en.wikipedia.org/wiki/Planckian_locus#Approximation
    Chromaticity planckianLocus(double temp) {
      if (temp <= 4000.0) {
        const double x =
            -0.2661239e9 / std::pow(temp, 3) - 0.2343589e6 / std::pow(temp, 2) + 0.8776956e3 / temp + 0.179910;
        const double y = temp <= 2222.0
            ? -1.1064814 * std::pow(x, 3) - 1.34811020 * std::pow(x, 2) + 2.18555832 * x - 0.20219683
            : -0.9549476 * std::pow(x, 3) - 1.37418593 * std::pow(x, 2) + 2.09137015 * x - 0.16748867;
        return {.x = x, .y = y};
      }
      const double x =
          -3.0258469e9 / std::pow(temp, 3) + 2.1070379e6 / std::pow(temp, 2) + 0.2226347e3 / temp + 0.240390;
      return {.x = x, .y = 3.0817580 * std::pow(x, 3) - 5.87338670 * std::pow(x, 2) + 3.75112997 * x - 0.37001483};
    }

    // Linear XYZ to sRGB primaries, then the gamma 2.2 transfer function.
    // http://www.brucelindbloom.com/index.html?Eqn_RGB_XYZ_Matrix.html
    Rgb xyzToRgb(double x, double y, double z) {
      const auto encode = [](double linear) { return std::pow(std::clamp(linear, 0.0, 1.0), 1.0 / 2.2); };
      return {
          .r = encode(3.2404542 * x - 1.5371385 * y - 0.4985314 * z),
          .g = encode(-0.9692660 * x + 1.8760108 * y + 0.0415560 * z),
          .b = encode(0.0556434 * x - 0.2040259 * y + 1.0572252 * z),
      };
    }

  } // namespace

  Rgb whitepoint(int kelvin) {
    if (kelvin == 6500) {
      return {};
    }

    // Not the physically accurate whitepoint but the one we expect to observe: dim, warm sources
    // follow the planckian locus and bright, cold ones the daylight locus. There is no correct way
    // to move between the curves, so blend them with a cosine across 2500K..4000K.
    const double temp = std::clamp(kelvin, 1667, 25000);
    Chromaticity wp;
    if (temp >= 4000.0) {
      wp = illuminantD(temp);
    } else if (temp >= 2500.0) {
      const Chromaticity daylight = illuminantD(temp);
      const Chromaticity planckian = planckianLocus(temp);
      const double factor = (4000.0 - temp) / 1500.0;
      const double weight = (std::cos(std::numbers::pi * factor) + 1.0) / 2.0;
      wp = {
          .x = daylight.x * weight + planckian.x * (1.0 - weight),
          .y = daylight.y * weight + planckian.y * (1.0 - weight),
      };
    } else {
      wp = planckianLocus(temp);
    }

    Rgb rgb = xyzToRgb(wp.x, wp.y, 1.0 - wp.x - wp.y);
    const double maxChannel = std::max({rgb.r, rgb.g, rgb.b});
    rgb.r /= maxChannel;
    rgb.g /= maxChannel;
    rgb.b /= maxChannel;
    return rgb;
  }

} // namespace color_temperature
