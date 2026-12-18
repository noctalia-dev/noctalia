#pragma once

#include <cstdint>

namespace noctalia::theme::material {

  // sRGB component (0..255) to linear RGB on a 0..100 scale.
  [[nodiscard]] double linearized(int component);
  // Linear RGB (0..100) to an sRGB component, rounded and clamped to 0..255.
  [[nodiscard]] int delinearized(double linear);
  // Linear value (0..100) at which the rounded sRGB component steps from k to k + 1, k in 0..254.
  [[nodiscard]] double roundingBoundary(int k);

  [[nodiscard]] std::uint32_t argbFromRgb(int r, int g, int b);
  [[nodiscard]] std::uint32_t argbFromLinrgb(double r, double g, double b);

  [[nodiscard]] double yFromLstar(double lstar);
  [[nodiscard]] double lstarFromY(double y);
  [[nodiscard]] double lstarFromArgb(std::uint32_t argb);
  [[nodiscard]] std::uint32_t argbFromLstar(double lstar);

  // Linear RGB (0..100) to CIE XYZ (D65, Y on 0..100).
  void xyzFromLinrgb(double r, double g, double b, double& x, double& y, double& z);
  // CIE XYZ to linear RGB (IEC 61966-2-1 inverse matrix).
  void linrgbFromXyz(double x, double y, double z, double& r, double& g, double& b);

  struct Lab {
    double l = 0.0;
    double a = 0.0;
    double b = 0.0;

    // Squared Euclidean distance.
    [[nodiscard]] double deltaE(const Lab& o) const;
  };

  [[nodiscard]] Lab labFromArgb(std::uint32_t argb);
  [[nodiscard]] std::uint32_t argbFromLab(const Lab& lab);

  [[nodiscard]] double sanitizeDegrees(double degrees);
  [[nodiscard]] int sanitizeDegreesInt(int degrees);
  [[nodiscard]] double diffDegrees(double a, double b);
  [[nodiscard]] double rotationDirection(double from, double to);

} // namespace noctalia::theme::material
