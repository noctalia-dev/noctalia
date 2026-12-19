#include "theme/material/dynamic_scheme.h"

#include "theme/material/color_utils.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <numbers>
#include <optional>
#include <vector>

namespace noctalia::theme::material {

  namespace {

    // ─── Contrast helpers ───────────────────────────────────────────────
    // Thresholds compare std::abs(static_cast<int>(x)), truncated on purpose: palettes depend on it.

    int truncAbs(double x) { return std::abs(static_cast<int>(x)); }

    double ratioOfTones(double a, double b) {
      const double ya = yFromLstar(std::clamp(a, 0.0, 100.0));
      const double yb = yFromLstar(std::clamp(b, 0.0, 100.0));
      return (std::max(ya, yb) + 5.0) / (std::min(ya, yb) + 5.0);
    }

    double lighter(double tone, double ratio) {
      if (tone < 0.0 || tone > 100.0) {
        return -1.0;
      }
      const double darkY = yFromLstar(tone);
      const double lightY = ratio * (darkY + 5.0) - 5.0;
      const double real = (std::max(lightY, darkY) + 5.0) / (std::min(lightY, darkY) + 5.0);
      if (real < ratio && truncAbs(real - ratio) > 0.04) {
        return -1.0;
      }
      const double v = lstarFromY(lightY) + 0.4;
      return (v < 0.0 || v > 100.0) ? -1.0 : v;
    }

    double darker(double tone, double ratio) {
      if (tone < 0.0 || tone > 100.0) {
        return -1.0;
      }
      const double lightY = yFromLstar(tone);
      const double darkY = (lightY + 5.0) / ratio - 5.0;
      const double real = (std::max(lightY, darkY) + 5.0) / (std::min(lightY, darkY) + 5.0);
      if (real < ratio && truncAbs(real - ratio) > 0.04) {
        return -1.0;
      }
      const double v = lstarFromY(darkY) - 0.4;
      return (v < 0.0 || v > 100.0) ? -1.0 : v;
    }

    double lighterUnsafe(double tone, double ratio) {
      const double v = lighter(tone, ratio);
      return v < 0.0 ? 100.0 : v;
    }

    double darkerUnsafe(double tone, double ratio) {
      const double v = darker(tone, ratio);
      return v < 0.0 ? 0.0 : v;
    }

    double foregroundTone(double bg, double ratio) {
      const double l = lighterUnsafe(bg, ratio);
      const double d = darkerUnsafe(bg, ratio);
      const double rL = ratioOfTones(l, bg);
      const double rD = ratioOfTones(d, bg);
      if (std::round(bg) < 60.0) {
        const bool negligible = truncAbs(rL - rD) < 0.1 && rL < ratio && rD < ratio;
        return (rL >= ratio || rL >= rD || negligible) ? l : d;
      }
      return (rD >= ratio || rD >= rL) ? d : l;
    }

    // ─── Hue helpers ────────────────────────────────────────────────────

    bool isDisliked(const Hct& hct) {
      const double hue = std::round(hct.hue());
      return hue >= 90.0 && hue <= 111.0 && std::round(hct.chroma()) > 16.0 && std::round(hct.tone()) < 65.0;
    }

    Hct fixIfDisliked(const Hct& hct) { return isDisliked(hct) ? Hct(hct.hue(), hct.chroma(), 70.0) : hct; }

    double findDesiredChromaByTone(double hue, double chroma, double tone, bool byDecreasingTone) {
      double answer = tone;
      Hct closest(hue, chroma, tone);
      if (closest.chroma() < chroma) {
        double peak = closest.chroma();
        while (closest.chroma() < chroma) {
          answer += byDecreasingTone ? -1.0 : 1.0;
          const Hct p(hue, chroma, answer);
          if (peak > p.chroma() || truncAbs(p.chroma() - chroma) < 0.4) {
            break;
          }
          if (truncAbs(p.chroma() - chroma) < truncAbs(closest.chroma() - chroma)) {
            closest = p;
          }
          peak = std::max(peak, p.chroma());
        }
      }
      return answer;
    }

    // Warm-cool temperature (Ou et al. 2004) on CIE Lab.
    double rawTemperature(const Hct& hct) {
      const Lab lab = labFromArgb(hct.argb());
      const double hue = sanitizeDegrees(std::atan2(lab.b, lab.a) * 180.0 / std::numbers::pi);
      const double c = std::hypot(lab.a, lab.b);
      return -0.5 + 0.02 * std::pow(c, 1.07) * std::cos(sanitizeDegrees(hue - 50.0) * std::numbers::pi / 180.0);
    }

    // The analogous color one sixth of the way around the temperature wheel.
    Hct contentTertiarySeed(const Hct& input) {
      std::vector<Hct> hcts;
      hcts.reserve(361);
      for (int i = 0; i <= 360; ++i) {
        hcts.emplace_back(static_cast<double>(i), input.chroma(), input.tone());
      }
      std::map<double, double> byHue;
      for (const Hct& h : hcts) {
        byHue[h.hue()] = rawTemperature(h);
      }
      byHue[input.hue()] = rawTemperature(input);

      std::array<double, 361> temp{};
      const double inputTemp = byHue.at(input.hue());
      double coldest = inputTemp;
      double warmest = inputTemp;
      for (std::size_t i = 0; i < temp.size(); ++i) {
        temp[i] = byHue.at(hcts[i].hue());
        coldest = std::min(coldest, temp[i]);
        warmest = std::max(warmest, temp[i]);
      }
      const double range = warmest - coldest;
      const auto relative = [&](int i) {
        return range == 0.0 ? 0.5 : (temp[static_cast<std::size_t>(i)] - coldest) / range;
      };

      const int s = static_cast<int>(std::round(input.hue()));
      double last = relative(s);
      double total = 0.0;
      for (int i = 0; i < 360; ++i) {
        const double r = relative(sanitizeDegreesInt(s + i));
        total += std::abs(r - last);
        last = r;
      }
      const double step = total / 6.0;

      last = relative(s);
      double acc = 0.0;
      for (int k = 1; k <= 360; ++k) {
        const int idx = sanitizeDegreesInt(s + k);
        const double r = relative(idx);
        acc += std::abs(r - last);
        last = r;
        if (acc >= step) {
          return hcts[static_cast<std::size_t>(idx)];
        }
      }
      return hcts[static_cast<std::size_t>(sanitizeDegreesInt(s + 360))];
    }

    // ─── Role table ─────────────────────────────────────────────────────

    enum class Role : std::uint8_t {
      Background,
      OnBackground,
      Surface,
      SurfaceDim,
      SurfaceBright,
      SurfaceContainerLowest,
      SurfaceContainerLow,
      SurfaceContainer,
      SurfaceContainerHigh,
      SurfaceContainerHighest,
      OnSurface,
      SurfaceVariant,
      OnSurfaceVariant,
      InverseSurface,
      InverseOnSurface,
      Outline,
      OutlineVariant,
      Shadow,
      Scrim,
      SurfaceTint,
      Primary,
      OnPrimary,
      PrimaryContainer,
      OnPrimaryContainer,
      InversePrimary,
      Secondary,
      OnSecondary,
      SecondaryContainer,
      OnSecondaryContainer,
      Tertiary,
      OnTertiary,
      TertiaryContainer,
      OnTertiaryContainer,
      Error,
      OnError,
      ErrorContainer,
      OnErrorContainer,
      PrimaryFixed,
      PrimaryFixedDim,
      OnPrimaryFixed,
      OnPrimaryFixedVariant,
      SecondaryFixed,
      SecondaryFixedDim,
      OnSecondaryFixed,
      OnSecondaryFixedVariant,
      TertiaryFixed,
      TertiaryFixedDim,
      OnTertiaryFixed,
      OnTertiaryFixedVariant,
      HighestSurface, // SurfaceBright when dark, SurfaceDim when light
      None,
    };

    constexpr std::size_t kRoleCount = static_cast<std::size_t>(Role::HighestSurface);

    enum class Pal : std::uint8_t { P, S, T, N, NV, E };
    enum class Polarity : std::uint8_t { Nearer, Lighter };

    struct Tones {
      double dark = -1.0;
      double light = -1.0;
    };

    struct RoleSpec {
      const char* name;
      Pal palette;
      Tones initial;
      Tones mono = {};
      bool isBackground = false;
      Role background = Role::None;
      Role secondBackground = Role::None;
      double contrast = 0.0;
      Role pairA = Role::None; // pair delta is always 10
      Role pairB = Role::None;
      Polarity polarity = Polarity::Nearer;
    };

    constexpr Role HS = Role::HighestSurface;

    constexpr RoleSpec bgRole(const char* name, Pal p, Tones t) {
      return {.name = name, .palette = p, .initial = t, .isBackground = true};
    }

    constexpr RoleSpec
    fgRole(const char* name, Pal p, Tones t, Tones mono, Role bg, double contrast, Role bg2 = Role::None) {
      return {
          .name = name,
          .palette = p,
          .initial = t,
          .mono = mono,
          .background = bg,
          .secondBackground = bg2,
          .contrast = contrast
      };
    }

    constexpr RoleSpec
    pairRole(const char* name, Pal p, Tones t, Tones mono, double contrast, Role a, Role b, Polarity polarity) {
      return {
          .name = name,
          .palette = p,
          .initial = t,
          .mono = mono,
          .isBackground = true,
          .background = HS,
          .contrast = contrast,
          .pairA = a,
          .pairB = b,
          .polarity = polarity
      };
    }

    constexpr Tones kNo = {};
    constexpr Polarity N = Polarity::Nearer;
    constexpr Polarity L = Polarity::Lighter;

    constexpr std::array<RoleSpec, kRoleCount> kRoles = {{
        bgRole("background", Pal::N, {6, 98}),
        fgRole("on_background", Pal::N, {90, 10}, kNo, Role::Background, 3.0),
        bgRole("surface", Pal::N, {6, 98}),
        bgRole("surface_dim", Pal::N, {6, 87}),
        bgRole("surface_bright", Pal::N, {24, 98}),
        bgRole("surface_container_lowest", Pal::N, {4, 100}),
        bgRole("surface_container_low", Pal::N, {10, 96}),
        bgRole("surface_container", Pal::N, {12, 94}),
        bgRole("surface_container_high", Pal::N, {17, 92}),
        bgRole("surface_container_highest", Pal::N, {22, 90}),
        fgRole("on_surface", Pal::N, {90, 10}, kNo, HS, 7.0),
        bgRole("surface_variant", Pal::NV, {30, 90}),
        fgRole("on_surface_variant", Pal::NV, {80, 30}, kNo, HS, 4.5),
        {.name = "inverse_surface", .palette = Pal::N, .initial = {90, 20}},
        fgRole("inverse_on_surface", Pal::N, {20, 95}, kNo, Role::InverseSurface, 7.0),
        fgRole("outline", Pal::NV, {60, 50}, kNo, HS, 3.0),
        fgRole("outline_variant", Pal::NV, {30, 80}, kNo, HS, 1.0),
        {.name = "shadow", .palette = Pal::N, .initial = {0, 0}},
        {.name = "scrim", .palette = Pal::N, .initial = {0, 0}},
        bgRole("surface_tint", Pal::P, {80, 40}),
        pairRole("primary", Pal::P, {80, 40}, {100, 0}, 4.5, Role::PrimaryContainer, Role::Primary, N),
        fgRole("on_primary", Pal::P, {20, 100}, {10, 90}, Role::Primary, 7.0),
        pairRole("primary_container", Pal::P, {30, 90}, {85, 25}, 1.0, Role::PrimaryContainer, Role::Primary, N),
        fgRole("on_primary_container", Pal::P, {90, 30}, {0, 100}, Role::PrimaryContainer, 4.5),
        fgRole("inverse_primary", Pal::P, {40, 80}, kNo, Role::InverseSurface, 4.5),
        pairRole("secondary", Pal::S, {80, 40}, kNo, 4.5, Role::SecondaryContainer, Role::Secondary, N),
        fgRole("on_secondary", Pal::S, {20, 100}, {10, 100}, Role::Secondary, 7.0),
        pairRole("secondary_container", Pal::S, {30, 90}, {30, 85}, 1.0, Role::SecondaryContainer, Role::Secondary, N),
        fgRole("on_secondary_container", Pal::S, {90, 30}, {90, 10}, Role::SecondaryContainer, 4.5),
        pairRole("tertiary", Pal::T, {80, 40}, {90, 25}, 4.5, Role::TertiaryContainer, Role::Tertiary, N),
        fgRole("on_tertiary", Pal::T, {20, 100}, {10, 90}, Role::Tertiary, 7.0),
        pairRole("tertiary_container", Pal::T, {30, 90}, {60, 49}, 1.0, Role::TertiaryContainer, Role::Tertiary, N),
        fgRole("on_tertiary_container", Pal::T, {90, 30}, {0, 100}, Role::TertiaryContainer, 4.5),
        pairRole("error", Pal::E, {80, 40}, kNo, 4.5, Role::ErrorContainer, Role::Error, N),
        fgRole("on_error", Pal::E, {20, 100}, kNo, Role::Error, 7.0),
        pairRole("error_container", Pal::E, {30, 90}, kNo, 1.0, Role::ErrorContainer, Role::Error, N),
        fgRole("on_error_container", Pal::E, {90, 30}, {90, 10}, Role::ErrorContainer, 4.5),
        pairRole("primary_fixed", Pal::P, {90, 90}, {40, 40}, 1.0, Role::PrimaryFixed, Role::PrimaryFixedDim, L),
        pairRole("primary_fixed_dim", Pal::P, {80, 80}, {30, 30}, 1.0, Role::PrimaryFixed, Role::PrimaryFixedDim, L),
        fgRole("on_primary_fixed", Pal::P, {10, 10}, {100, 100}, Role::PrimaryFixedDim, 7.0, Role::PrimaryFixed),
        fgRole("on_primary_fixed_variant", Pal::P, {30, 30}, {90, 90}, Role::PrimaryFixedDim, 4.5, Role::PrimaryFixed),
        pairRole("secondary_fixed", Pal::S, {90, 90}, {80, 80}, 1.0, Role::SecondaryFixed, Role::SecondaryFixedDim, L),
        pairRole(
            "secondary_fixed_dim", Pal::S, {80, 80}, {70, 70}, 1.0, Role::SecondaryFixed, Role::SecondaryFixedDim, L
        ),
        fgRole("on_secondary_fixed", Pal::S, {10, 10}, kNo, Role::SecondaryFixedDim, 7.0, Role::SecondaryFixed),
        fgRole(
            "on_secondary_fixed_variant", Pal::S, {30, 30}, {25, 25}, Role::SecondaryFixedDim, 4.5, Role::SecondaryFixed
        ),
        pairRole("tertiary_fixed", Pal::T, {90, 90}, {40, 40}, 1.0, Role::TertiaryFixed, Role::TertiaryFixedDim, L),
        pairRole("tertiary_fixed_dim", Pal::T, {80, 80}, {30, 30}, 1.0, Role::TertiaryFixed, Role::TertiaryFixedDim, L),
        fgRole("on_tertiary_fixed", Pal::T, {10, 10}, {100, 100}, Role::TertiaryFixedDim, 7.0, Role::TertiaryFixed),
        fgRole(
            "on_tertiary_fixed_variant", Pal::T, {30, 30}, {90, 90}, Role::TertiaryFixedDim, 4.5, Role::TertiaryFixed
        ),
    }};

    constexpr std::size_t idx(Role r) { return static_cast<std::size_t>(r); }

    class Resolver {
    public:
      explicit Resolver(const DynamicScheme& scheme) : m_s(scheme) {}

      std::uint32_t argb(Role r) { return palette(kRoles[idx(r)].palette).tone(resolved(r)); }

    private:
      [[nodiscard]] const TonalPalette& palette(Pal p) const {
        switch (p) {
        case Pal::P:
          return m_s.primary;
        case Pal::S:
          return m_s.secondary;
        case Pal::T:
          return m_s.tertiary;
        case Pal::N:
          return m_s.neutral;
        case Pal::NV:
          return m_s.neutralVariant;
        case Pal::E:
          break;
        }
        return m_s.error;
      }

      double initial(Role r) {
        auto& slot = m_initial[idx(r)];
        if (!slot) {
          slot = computeInitial(r);
        }
        return *slot;
      }

      double computeInitial(Role r) {
        const RoleSpec& spec = kRoles[idx(r)];
        const bool dark = m_s.isDark;
        if (m_s.variant == Variant::Monochrome && spec.mono.dark >= 0.0) {
          return dark ? spec.mono.dark : spec.mono.light;
        }
        if (m_s.variant == Variant::Content) {
          switch (r) {
          case Role::PrimaryContainer:
            return m_s.source.tone();
          case Role::OnPrimaryContainer:
            return foregroundTone(initial(Role::PrimaryContainer), 4.5);
          case Role::SecondaryContainer:
            return findDesiredChromaByTone(m_s.secondary.hue, m_s.secondary.chroma, dark ? 30.0 : 90.0, !dark);
          case Role::OnSecondaryContainer:
            return foregroundTone(initial(Role::SecondaryContainer), 4.5);
          case Role::TertiaryContainer:
            return fixIfDisliked(Hct(m_s.tertiary.tone(m_s.source.tone()))).tone();
          case Role::OnTertiaryContainer:
            return foregroundTone(initial(Role::TertiaryContainer), 4.5);
          default:
            break;
          }
        }
        return dark ? spec.initial.dark : spec.initial.light;
      }

      double resolved(Role r) {
        if (r == Role::HighestSurface) {
          return resolved(m_s.isDark ? Role::SurfaceBright : Role::SurfaceDim);
        }
        auto& slot = m_resolved[idx(r)];
        if (!slot) {
          slot = computeResolved(r);
        }
        return *slot;
      }

      double computeResolved(Role r) {
        const RoleSpec& spec = kRoles[idx(r)];
        if (spec.pairA != Role::None) {
          return resolvePair(r, spec);
        }
        double answer = initial(r);
        if (spec.background == Role::None) {
          return answer;
        }
        const double bg = resolved(spec.background);
        if (ratioOfTones(bg, answer) < spec.contrast) {
          answer = foregroundTone(bg, spec.contrast);
        }
        if (spec.isBackground && answer >= 50.0 && answer < 60.0) {
          answer = ratioOfTones(49.0, bg) >= spec.contrast ? 49.0 : 60.0;
        }
        if (spec.secondBackground != Role::None) {
          const double bg2 = resolved(spec.secondBackground);
          const double upper = std::max(bg, bg2);
          const double lower = std::min(bg, bg2);
          if (ratioOfTones(upper, answer) >= spec.contrast && ratioOfTones(lower, answer) >= spec.contrast) {
            return answer;
          }
          const double lo = lighter(upper, spec.contrast);
          const double dk = darker(lower, spec.contrast);
          if (std::round(bg) < 60.0 || std::round(bg2) < 60.0) {
            return lo < 0.0 ? 100.0 : lo;
          }
          if ((lo != -1.0) != (dk != -1.0)) {
            return lo != -1.0 ? lo : dk;
          }
          return dk < 0.0 ? 0.0 : dk;
        }
        return answer;
      }

      double resolvePair(Role r, const RoleSpec& spec) {
        const bool dark = m_s.isDark;
        const double bg = resolved(spec.background);
        const bool aNearer = spec.polarity == Polarity::Nearer || !dark;
        const Role nearer = aNearer ? spec.pairA : spec.pairB;
        const Role farther = aNearer ? spec.pairB : spec.pairA;
        const double dir = dark ? 1.0 : -1.0;
        constexpr double kDelta = 10.0;

        const auto start = [&](Role role) {
          const double contrast = kRoles[idx(role)].contrast;
          const double t = initial(role);
          return ratioOfTones(bg, t) < contrast ? foregroundTone(bg, contrast) : t;
        };
        double n = start(nearer);
        double f = start(farther);

        if ((f - n) * dir < kDelta) {
          f = std::clamp(n + kDelta * dir, 0.0, 100.0);
          if ((f - n) * dir < kDelta) {
            n = std::clamp(f - kDelta * dir, 0.0, 100.0);
          }
        }

        if (n >= 50.0 && n < 60.0) {
          if (dir > 0) {
            n = 60.0;
            f = std::max(f, n + kDelta);
          } else {
            n = 49.0;
            f = std::min(f, n - kDelta);
          }
        } else if (f >= 50.0 && f < 60.0) {
          if (spec.polarity == Polarity::Lighter) {
            if (dir > 0) {
              n = 60.0;
              f = std::max(f, n + kDelta);
            } else {
              n = 49.0;
              f = std::min(f, n - kDelta);
            }
          } else {
            f = dir > 0 ? 60.0 : 49.0;
          }
        }
        return r == nearer ? n : f;
      }

      const DynamicScheme& m_s;
      std::array<std::optional<double>, kRoleCount> m_initial{};
      std::array<std::optional<double>, kRoleCount> m_resolved{};
    };

  } // namespace

  TonalPalette primaryPalette(const Hct& source, Variant variant) {
    const double h = source.hue();
    switch (variant) {
    case Variant::TonalSpot:
      return {h, 36.0};
    case Variant::Content:
      return {h, source.chroma()};
    case Variant::FruitSalad:
      return {sanitizeDegrees(h - 50.0), 48.0};
    case Variant::Rainbow:
      return {h, 48.0};
    case Variant::Monochrome:
      break;
    }
    return {h, 0.0};
  }

  DynamicScheme makeDynamicScheme(const Hct& source, Variant variant, bool isDark) {
    const double h = source.hue();
    const double c = source.chroma();
    DynamicScheme s{
        .source = source,
        .variant = variant,
        .isDark = isDark,
        .primary = primaryPalette(source, variant),
        .secondary = {h, 0.0},
        .tertiary = {h, 0.0},
        .neutral = {h, 0.0},
        .neutralVariant = {h, 0.0},
        .error = {25.0, 84.0},
    };
    switch (variant) {
    case Variant::TonalSpot:
      s.secondary.chroma = 16.0;
      s.tertiary = {sanitizeDegrees(h + 60.0), 24.0};
      s.neutral.chroma = 6.0;
      s.neutralVariant.chroma = 8.0;
      break;
    case Variant::Content: {
      s.secondary.chroma = std::max(c - 32.0, c * 0.5);
      const Hct t = fixIfDisliked(contentTertiarySeed(source));
      s.tertiary = {t.hue(), t.chroma()};
      s.neutral.chroma = c / 8.0;
      s.neutralVariant.chroma = c / 8.0 + 4.0;
      break;
    }
    case Variant::FruitSalad:
      s.secondary = {sanitizeDegrees(h - 50.0), 36.0};
      s.tertiary.chroma = 36.0;
      s.neutral.chroma = 10.0;
      s.neutralVariant.chroma = 16.0;
      break;
    case Variant::Rainbow:
      s.secondary.chroma = 16.0;
      s.tertiary = {sanitizeDegrees(h + 60.0), 24.0};
      break;
    case Variant::Monochrome:
      break;
    }
    return s;
  }

  std::unordered_map<std::string, std::uint32_t> materialTokens(const DynamicScheme& scheme) {
    Resolver resolver(scheme);
    std::unordered_map<std::string, std::uint32_t> out;
    out.reserve(kRoleCount);
    for (std::size_t i = 0; i < kRoleCount; ++i) {
      out.emplace(kRoles[i].name, resolver.argb(static_cast<Role>(i)));
    }
    return out;
  }

} // namespace noctalia::theme::material
