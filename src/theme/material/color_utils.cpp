#include "theme/material/color_utils.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace noctalia::theme::material {

  namespace {

    constexpr double kWhiteX = 95.047;
    constexpr double kWhiteY = 100.0;
    constexpr double kWhiteZ = 108.883;
    constexpr double kEpsilon = 216.0 / 24389.0;
    constexpr double kKappa = 24389.0 / 27.0;

    using Matrix = std::array<std::array<double, 3>, 3>;

    // Rows X, Y, Z. Y is the sRGB luminance row; X and Z come from the primaries'
    // chromaticities, scaled so each row sums to the D65 white point.
    const Matrix& rgbToXyz() {
      static const Matrix m = [] {
        constexpr std::array<double, 3> xs = {0.64, 0.30, 0.15};
        constexpr std::array<double, 3> ys = {0.33, 0.60, 0.06};
        constexpr std::array<double, 3> lum = {0.2126, 0.7152, 0.0722};
        Matrix out{};
        double sumX = 0.0;
        double sumZ = 0.0;
        for (std::size_t i = 0; i < 3; ++i) {
          out[0][i] = xs[i] / ys[i] * lum[i];
          out[1][i] = lum[i];
          out[2][i] = (1.0 - xs[i] - ys[i]) / ys[i] * lum[i];
          sumX += out[0][i];
          sumZ += out[2][i];
        }
        // Published to 8 decimals; keep that precision so results match the reference values.
        for (std::size_t i = 0; i < 3; ++i) {
          out[0][i] = std::round(out[0][i] * (kWhiteX / 100.0) / sumX * 1e8) / 1e8;
          out[2][i] = std::round(out[2][i] * (kWhiteZ / 100.0) / sumZ * 1e8) / 1e8;
        }
        return out;
      }();
      return m;
    }

    double labF(double t) { return t > kEpsilon ? std::cbrt(t) : (kKappa * t + 16.0) / 116.0; }

    double labFInv(double f) {
      const double f3 = f * f * f;
      return f3 > kEpsilon ? f3 : (116.0 * f - 16.0) / kKappa;
    }

  } // namespace

  double linearized(int component) {
    static const std::array<double, 256> table = [] {
      std::array<double, 256> t{};
      for (std::size_t i = 0; i < t.size(); ++i) {
        const double n = static_cast<double>(i) / 255.0;
        t[i] = (n <= 0.04045 ? n / 12.92 : std::pow((n + 0.055) / 1.055, 2.4)) * 100.0;
      }
      return t;
    }();
    return table[static_cast<std::size_t>(std::clamp(component, 0, 255))];
  }

  double roundingBoundary(int k) {
    // boundary[k] is the linear value whose sRGB component is exactly k + 0.5.
    static const std::array<double, 255> boundary = [] {
      std::array<double, 255> b{};
      for (std::size_t i = 0; i < b.size(); ++i) {
        const double n = (static_cast<double>(i) + 0.5) / 255.0;
        b[i] = (n <= 0.04045 ? n / 12.92 : std::pow((n + 0.055) / 1.055, 2.4)) * 100.0;
      }
      return b;
    }();
    return boundary[static_cast<std::size_t>(k)];
  }

  int delinearized(double linear) {
    // round(255 · sRGB(linear)) clamped to [0, 255]: the number of rounding boundaries at or below it.
    int lo = 0;
    int hi = 255;
    while (lo < hi) {
      const int mid = (lo + hi) / 2;
      if (roundingBoundary(mid) <= linear) {
        lo = mid + 1;
      } else {
        hi = mid;
      }
    }
    return lo;
  }

  std::uint32_t argbFromRgb(int r, int g, int b) {
    return 0xff000000U
        | (static_cast<std::uint32_t>(r & 0xff) << 16)
        | (static_cast<std::uint32_t>(g & 0xff) << 8)
        | static_cast<std::uint32_t>(b & 0xff);
  }

  std::uint32_t argbFromLinrgb(double r, double g, double b) {
    return argbFromRgb(delinearized(r), delinearized(g), delinearized(b));
  }

  double yFromLstar(double lstar) {
    if (lstar > 8.0) {
      const double f = (lstar + 16.0) / 116.0;
      return f * f * f * 100.0;
    }
    return lstar / kKappa * 100.0;
  }

  double lstarFromY(double y) {
    const double t = y / 100.0;
    return t <= kEpsilon ? kKappa * t : 116.0 * std::cbrt(t) - 16.0;
  }

  double lstarFromArgb(std::uint32_t argb) {
    const double y = 0.2126 * linearized(static_cast<int>((argb >> 16) & 0xff))
        + 0.7152 * linearized(static_cast<int>((argb >> 8) & 0xff))
        + 0.0722 * linearized(static_cast<int>(argb & 0xff));
    return lstarFromY(y);
  }

  std::uint32_t argbFromLstar(double lstar) {
    const int c = delinearized(yFromLstar(lstar));
    return argbFromRgb(c, c, c);
  }

  void xyzFromLinrgb(double r, double g, double b, double& x, double& y, double& z) {
    const Matrix& m = rgbToXyz();
    x = m[0][0] * r + m[0][1] * g + m[0][2] * b;
    y = m[1][0] * r + m[1][1] * g + m[1][2] * b;
    z = m[2][0] * r + m[2][1] * g + m[2][2] * b;
  }

  void linrgbFromXyz(double x, double y, double z, double& r, double& g, double& b) {
    r = 3.2406 * x - 1.5372 * y - 0.4986 * z;
    g = -0.9689 * x + 1.8758 * y + 0.0415 * z;
    b = 0.0557 * x - 0.2040 * y + 1.0570 * z;
  }

  double Lab::deltaE(const Lab& o) const {
    const double dl = l - o.l;
    const double da = a - o.a;
    const double db = b - o.b;
    return dl * dl + da * da + db * db;
  }

  Lab labFromArgb(std::uint32_t argb) {
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;
    xyzFromLinrgb(
        linearized(static_cast<int>((argb >> 16) & 0xff)), linearized(static_cast<int>((argb >> 8) & 0xff)),
        linearized(static_cast<int>(argb & 0xff)), x, y, z
    );
    const double fx = labF(x / kWhiteX);
    const double fy = labF(y / kWhiteY);
    const double fz = labF(z / kWhiteZ);
    return {116.0 * fy - 16.0, 500.0 * (fx - fy), 200.0 * (fy - fz)};
  }

  std::uint32_t argbFromLab(const Lab& lab) {
    const double fy = (lab.l + 16.0) / 116.0;
    const double fx = lab.a / 500.0 + fy;
    const double fz = fy - lab.b / 200.0;
    const double yr = lab.l > 8.0 ? fy * fy * fy : lab.l / kKappa;
    double r = 0.0;
    double g = 0.0;
    double b = 0.0;
    linrgbFromXyz(labFInv(fx) * kWhiteX, yr * kWhiteY, labFInv(fz) * kWhiteZ, r, g, b);
    return argbFromLinrgb(r, g, b);
  }

  double sanitizeDegrees(double degrees) {
    degrees = std::fmod(degrees, 360.0);
    return degrees < 0.0 ? degrees + 360.0 : degrees;
  }

  int sanitizeDegreesInt(int degrees) {
    degrees %= 360;
    return degrees < 0 ? degrees + 360 : degrees;
  }

  double diffDegrees(double a, double b) { return 180.0 - std::abs(std::abs(a - b) - 180.0); }

  double rotationDirection(double from, double to) { return sanitizeDegrees(to - from) <= 180.0 ? 1.0 : -1.0; }

} // namespace noctalia::theme::material
