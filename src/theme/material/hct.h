#pragma once

#include <cstdint>

namespace noctalia::theme::material {

  // CAM16 appearance of an sRGB color under the fixed HCT viewing conditions.
  struct Cam {
    double hue = 0.0;
    double chroma = 0.0;
    double jstar = 0.0;
    double astar = 0.0;
    double bstar = 0.0;
  };

  [[nodiscard]] Cam camFromArgb(std::uint32_t argb);

  // The sRGB color with the given CAM16 hue, L* tone, and chroma as close to the
  // requested one as the sRGB gamut allows.
  [[nodiscard]] std::uint32_t solveToArgb(double hue, double chroma, double tone);

  class Hct {
  public:
    explicit Hct(std::uint32_t argb);
    Hct(double hue, double chroma, double tone);

    [[nodiscard]] double hue() const { return m_hue; }
    [[nodiscard]] double chroma() const { return m_chroma; }
    [[nodiscard]] double tone() const { return m_tone; }
    [[nodiscard]] std::uint32_t argb() const { return m_argb; }

    void setTone(double tone);

  private:
    double m_hue = 0.0;
    double m_chroma = 0.0;
    double m_tone = 0.0;
    std::uint32_t m_argb = 0;
  };

  struct TonalPalette {
    double hue = 0.0;
    double chroma = 0.0;

    static TonalPalette fromArgb(std::uint32_t argb);
    [[nodiscard]] std::uint32_t tone(double t) const;
  };

} // namespace noctalia::theme::material
