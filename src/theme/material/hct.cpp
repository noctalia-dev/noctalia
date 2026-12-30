#include "theme/material/hct.h"

#include "theme/material/color_utils.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

namespace noctalia::theme::material {

  namespace {

    using Vec3 = std::array<double, 3>;
    using Mat3 = std::array<Vec3, 3>;

    constexpr double kPi = std::numbers::pi;

    Mat3 mul(const Mat3& a, const Mat3& b) {
      Mat3 out{};
      for (std::size_t i = 0; i < 3; ++i) {
        for (std::size_t j = 0; j < 3; ++j) {
          out[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j];
        }
      }
      return out;
    }

    Vec3 mul(const Mat3& m, const Vec3& v) {
      return {
          m[0][0] * v[0] + m[0][1] * v[1] + m[0][2] * v[2],
          m[1][0] * v[0] + m[1][1] * v[1] + m[1][2] * v[2],
          m[2][0] * v[0] + m[2][1] * v[1] + m[2][2] * v[2],
      };
    }

    Mat3 inverse(const Mat3& m) {
      const double c00 = m[1][1] * m[2][2] - m[1][2] * m[2][1];
      const double c01 = m[1][2] * m[2][0] - m[1][0] * m[2][2];
      const double c02 = m[1][0] * m[2][1] - m[1][1] * m[2][0];
      const double det = m[0][0] * c00 + m[0][1] * c01 + m[0][2] * c02;
      const double s = 1.0 / det;
      return {{
          {c00 * s, (m[0][2] * m[2][1] - m[0][1] * m[2][2]) * s, (m[0][1] * m[1][2] - m[0][2] * m[1][1]) * s},
          {c01 * s, (m[0][0] * m[2][2] - m[0][2] * m[2][0]) * s, (m[0][2] * m[1][0] - m[0][0] * m[1][2]) * s},
          {c02 * s, (m[0][1] * m[2][0] - m[0][0] * m[2][1]) * s, (m[0][0] * m[1][1] - m[0][1] * m[1][0]) * s},
      }};
    }

    constexpr Mat3 kM16 = {{
        {0.401288, 0.650173, -0.051461},
        {-0.250268, 1.204414, 0.045854},
        {-0.002079, 0.048952, 0.953127},
    }};

    struct ViewingConditions {
      double n = 0.0;
      double aw = 0.0;
      double nbb = 0.0;
      double ncb = 0.0;
      double c = 0.0;
      double nc = 0.0;
      double z = 0.0;
      double fl = 0.0;
      double flRoot = 0.0;
      double alphaDenom = 0.0; // (1.64 - 0.29^n)^0.73
      Vec3 d{};
      Mat3 rgbToCone{}; // M16 · (linear RGB → XYZ)
      Mat3 coneToRgb{}; // exact inverse of rgbToCone
    };

    // CAM16 post-adaptation nonlinearity (variant without the +0.1 offset).
    double adapt(double rd, double fl) {
      const double q = std::pow(fl * std::abs(rd) / 100.0, 0.42);
      return std::copysign(400.0 * q / (q + 27.13), rd);
    }

    double unadapt(double x, double fl) {
      const double ax = std::abs(x);
      const double base = std::max(0.0, 27.13 * ax / (400.0 - ax));
      return std::copysign(100.0 / fl * std::pow(base, 1.0 / 0.42), x);
    }

    const ViewingConditions& vc() {
      static const ViewingConditions v = [] {
        ViewingConditions out;
        const Vec3 white = {95.047, 100.0, 108.883};
        const double la = (200.0 / kPi) * yFromLstar(50.0) / 100.0;
        out.n = yFromLstar(50.0) / white[1];
        const double f = 1.0;
        out.c = 0.69;
        out.nc = 1.0;
        const double d = std::clamp(f * (1.0 - (1.0 / 3.6) * std::exp((-la - 42.0) / 92.0)), 0.0, 1.0);
        const double k = 1.0 / (5.0 * la + 1.0);
        const double k4 = k * k * k * k;
        out.fl = k4 * la + 0.1 * (1.0 - k4) * (1.0 - k4) * std::cbrt(5.0 * la);
        out.flRoot = std::pow(out.fl, 0.25);
        out.z = 1.48 + std::sqrt(out.n);
        out.nbb = 0.725 * std::pow(out.n, -0.2);
        out.ncb = out.nbb;
        out.alphaDenom = std::pow(1.64 - std::pow(0.29, out.n), 0.73);
        Mat3 rgbToXyz{};
        for (std::size_t i = 0; i < 3; ++i) {
          Vec3 e{};
          e[i] = 1.0;
          xyzFromLinrgb(e[0], e[1], e[2], rgbToXyz[0][i], rgbToXyz[1][i], rgbToXyz[2][i]);
        }
        out.rgbToCone = mul(kM16, rgbToXyz);
        out.coneToRgb = inverse(out.rgbToCone);
        const Vec3 rgbW = mul(kM16, white);
        Vec3 aW{};
        for (std::size_t i = 0; i < 3; ++i) {
          out.d[i] = d * 100.0 / rgbW[i] + 1.0 - d;
          aW[i] = adapt(out.d[i] * rgbW[i], out.fl);
        }
        out.aw = ((40.0 * aW[0] + 20.0 * aW[1] + aW[2]) / 20.0) * out.nbb;
        return out;
      }();
      return v;
    }

    // Post-adaptation cone responses for a linear RGB color.
    Vec3 adapted(double r, double g, double b) {
      const ViewingConditions& v = vc();
      Vec3 c = mul(v.rgbToCone, Vec3{r, g, b});
      for (std::size_t i = 0; i < 3; ++i) {
        c[i] = adapt(c[i] * v.d[i], v.fl);
      }
      return c;
    }

    double hueRadians(const Vec3& ra) {
      const double a = (11.0 * ra[0] - 12.0 * ra[1] + ra[2]) / 11.0;
      const double b = (ra[0] + ra[1] - 2.0 * ra[2]) / 9.0;
      const double h = std::atan2(b, a);
      return h < 0.0 ? h + 2.0 * kPi : h;
    }

    // Hue-only terms of the inverse model, shared by every J tried for one hue.
    struct HueTerms {
      double cosH = 0.0;
      double sinH = 0.0;
      double p1 = 0.0;

      explicit HueTerms(double hueDeg) {
        const ViewingConditions& v = vc();
        const double hRad = hueDeg * kPi / 180.0;
        cosH = std::cos(hRad);
        sinH = std::sin(hRad);
        p1 = 50000.0 / 13.0 * (0.25 * (std::cos(hRad + 2.0) + 3.8)) * v.nc * v.ncb;
      }
    };

    // (J, C, hue) to linear RGB.
    Vec3 linrgbFromJch(double j, double chroma, const HueTerms& h) {
      const ViewingConditions& v = vc();
      const double alpha = (chroma == 0.0 || j == 0.0) ? 0.0 : chroma / std::sqrt(j / 100.0);
      const double t = std::pow(alpha / v.alphaDenom, 1.0 / 0.9);
      const double p2 = v.aw * std::pow(j / 100.0, 1.0 / (v.c * v.z)) / v.nbb;
      const double p1 = h.p1;
      const double cosH = h.cosH;
      const double sinH = h.sinH;
      const double gamma = 23.0 * (p2 + 0.305) * t / (23.0 * p1 + 11.0 * t * cosH + 108.0 * t * sinH);
      const double a = gamma * cosH;
      const double b = gamma * sinH;
      const Vec3 ra = {
          (460.0 * p2 + 451.0 * a + 288.0 * b) / 1403.0,
          (460.0 * p2 - 891.0 * a - 261.0 * b) / 1403.0,
          (460.0 * p2 - 220.0 * a - 6300.0 * b) / 1403.0,
      };
      Vec3 c{};
      for (std::size_t i = 0; i < 3; ++i) {
        c[i] = unadapt(ra[i], v.fl) / v.d[i];
      }
      return mul(v.coneToRgb, c);
    }

    struct Ab {
      double a = 0.0;
      double b = 0.0;
    };

    Ab opponent(const Vec3& ra) {
      return {(11.0 * ra[0] - 12.0 * ra[1] + ra[2]) / 11.0, (ra[0] + ra[1] - 2.0 * ra[2]) / 9.0};
    }

    double cross(const Ab& u, const Ab& v) { return u.a * v.b - u.b * v.a; }

    // Whether t comes strictly before m when turning counterclockwise from l, i.e.
    // (angle(t) - angle(l)) mod 2π < (angle(m) - angle(l)) mod 2π, without atan2.
    bool turnsBefore(const Ab& l, const Ab& t, const Ab& m) {
      const auto half = [&](const Ab& v) {
        const double c = cross(l, v);
        return (c > 0.0 || (c == 0.0 && l.a * v.a + l.b * v.b > 0.0)) ? 0 : 1;
      };
      const int ht = half(t);
      const int hm = half(m);
      return ht != hm ? ht < hm : cross(t, m) > 0.0;
    }

    // Wraps a difference of two angles in [0, 2π) into [0, 2π).
    double cyclic(double a) { return a < 0.0 ? a + 2.0 * kPi : a; }

    // Maximum-chroma color at the given hue (radians) on the plane of luminance y.
    std::uint32_t gamutMap(double hueRad, double y) {
      constexpr Vec3 kLum = {0.2126, 0.7152, 0.0722};
      std::array<Vec3, 12> verts{};
      std::array<double, 12> hues{};
      std::size_t count = 0;
      for (std::size_t axis = 0; axis < 3; ++axis) {
        const std::size_t o1 = (axis + 1) % 3;
        const std::size_t o2 = (axis + 2) % 3;
        for (int e = 0; e < 4; ++e) {
          Vec3 p{};
          p[o1] = (e & 1) != 0 ? 100.0 : 0.0;
          p[o2] = (e & 2) != 0 ? 100.0 : 0.0;
          p[axis] = (y - kLum[o1] * p[o1] - kLum[o2] * p[o2]) / kLum[axis];
          if (p[axis] < 0.0 || p[axis] > 100.0) {
            continue;
          }
          verts[count] = p;
          hues[count] = hueRadians(adapted(p[0], p[1], p[2]));
          ++count;
        }
      }
      std::array<std::size_t, 12> order{};
      for (std::size_t i = 0; i < count; ++i) {
        order[i] = i;
      }
      std::sort(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(count), [&](std::size_t a, std::size_t b) {
        return hues[a] < hues[b];
      });

      Vec3 left = verts[order[0]];
      Vec3 right = left;
      for (std::size_t i = 0; i < count; ++i) {
        const std::size_t a = order[i];
        const std::size_t b = order[(i + 1) % count];
        if (cyclic(hueRad - hues[a]) <= cyclic(hues[b] - hues[a])) {
          left = verts[a];
          right = verts[b];
          break;
        }
      }

      // Bisect along the edge over the 8-bit rounding boundaries (k + 0.5) of each
      // varying channel in turn; only those points can change the rounded result.
      const Ab target = {std::cos(hueRad), std::sin(hueRad)};
      Ab leftAb = opponent(adapted(left[0], left[1], left[2]));
      for (std::size_t axis = 0; axis < 3; ++axis) {
        if (left[axis] == right[axis]) {
          continue;
        }
        const int lc = delinearized(left[axis]);
        const int rc = delinearized(right[axis]);
        int li = left[axis] < right[axis] ? lc - 1 : lc;
        int ri = left[axis] < right[axis] ? rc : rc - 1;
        while (std::abs(ri - li) > 1) {
          const int mi = static_cast<int>(std::floor((li + ri) / 2.0));
          const double t = (roundingBoundary(mi) - left[axis]) / (right[axis] - left[axis]);
          Vec3 mid{};
          for (std::size_t i = 0; i < 3; ++i) {
            mid[i] = left[i] + (right[i] - left[i]) * t;
          }
          const Ab midAb = opponent(adapted(mid[0], mid[1], mid[2]));
          if (turnsBefore(leftAb, target, midAb)) {
            right = mid;
            ri = mi;
          } else {
            left = mid;
            leftAb = midAb;
            li = mi;
          }
        }
      }
      return argbFromLinrgb((left[0] + right[0]) / 2.0, (left[1] + right[1]) / 2.0, (left[2] + right[2]) / 2.0);
    }

  } // namespace

  Cam camFromArgb(std::uint32_t argb) {
    const ViewingConditions& v = vc();
    const Vec3 ra = adapted(
        linearized(static_cast<int>((argb >> 16) & 0xff)), linearized(static_cast<int>((argb >> 8) & 0xff)),
        linearized(static_cast<int>(argb & 0xff))
    );
    const double a = (11.0 * ra[0] - 12.0 * ra[1] + ra[2]) / 11.0;
    const double b = (ra[0] + ra[1] - 2.0 * ra[2]) / 9.0;
    const double u = (20.0 * ra[0] + 20.0 * ra[1] + 21.0 * ra[2]) / 20.0;
    const double achromatic = ((40.0 * ra[0] + 20.0 * ra[1] + ra[2]) / 20.0) * v.nbb;
    const double hue = sanitizeDegrees(std::atan2(b, a) * 180.0 / kPi);
    const double hRad = hue * kPi / 180.0;
    const double j = 100.0 * std::pow(achromatic / v.aw, v.c * v.z);
    const double et = 0.25 * (std::cos(hRad + 2.0) + 3.8);
    const double t = (50000.0 / 13.0 * v.nc * v.ncb * et * std::hypot(a, b)) / (u + 0.305);
    const double alpha = std::pow(t, 0.9) * v.alphaDenom;
    const double chroma = alpha * std::sqrt(j / 100.0);
    const double m = chroma * v.flRoot;
    const double mstar = std::log(1.0 + 0.0228 * m) / 0.0228;
    return {
        .hue = hue,
        .chroma = chroma,
        .jstar = 1.7 * j / (1.0 + 0.007 * j),
        .astar = mstar * std::cos(hRad),
        .bstar = mstar * std::sin(hRad),
    };
  }

  std::uint32_t solveToArgb(double hue, double chroma, double tone) {
    if (chroma < 0.0001 || tone < 0.0001 || tone > 99.9999) {
      return argbFromLstar(tone);
    }
    const double h = sanitizeDegrees(hue);
    const double y = yFromLstar(tone);
    const HueTerms terms(h);
    double j = 11.0 * std::sqrt(y);
    for (int round = 1; round <= 5; ++round) {
      const Vec3 rgb = linrgbFromJch(j, chroma, terms);
      if (rgb[0] < 0.0 || rgb[1] < 0.0 || rgb[2] < 0.0) {
        break;
      }
      const double yj = 0.2126 * rgb[0] + 0.7152 * rgb[1] + 0.0722 * rgb[2];
      if (yj <= 0.0) {
        break;
      }
      if (std::abs(yj - y) < 0.002 || round == 5) {
        if (rgb[0] > 100.01 || rgb[1] > 100.01 || rgb[2] > 100.01) {
          break;
        }
        return argbFromLinrgb(rgb[0], rgb[1], rgb[2]);
      }
      j -= (yj - y) * j / (2.0 * yj);
    }
    return gamutMap(h * kPi / 180.0, y);
  }

  Hct::Hct(std::uint32_t argb) : m_tone(lstarFromArgb(argb)), m_argb(argb) {
    const Cam cam = camFromArgb(argb);
    m_hue = cam.hue;
    m_chroma = cam.chroma;
  }

  Hct::Hct(double hue, double chroma, double tone) : Hct(solveToArgb(hue, chroma, tone)) {}

  void Hct::setTone(double tone) { *this = Hct(solveToArgb(m_hue, m_chroma, tone)); }

  TonalPalette TonalPalette::fromArgb(std::uint32_t argb) {
    const Cam cam = camFromArgb(argb);
    return {cam.hue, cam.chroma};
  }

  std::uint32_t TonalPalette::tone(double t) const { return solveToArgb(hue, chroma, t); }

} // namespace noctalia::theme::material
