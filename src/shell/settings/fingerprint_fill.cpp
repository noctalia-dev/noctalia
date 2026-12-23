#include "shell/settings/fingerprint_fill.h"

#include "render/backend/render_backend.h"
#include "render/core/mat3.h"
#include "render/core/render_styles.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <string>
#include <string_view>

namespace settings {

  namespace {

    // The five ridges of the Tabler "fingerprint" icon (MIT), the glyph the polkit panel and the
    // lock screen show: its paths verbatim (icons/outline/fingerprint.svg), on its 24-unit grid,
    // reordered core first. Each one keeps the icon's direction.
    constexpr std::array<std::string_view, 5> kRidgePaths = {
        "M12 11v2a14 14 0 0 0 2.5 8",                       // the core line
        "M8 11a4 4 0 0 1 8 0v1a10 10 0 0 0 2 6",            // the inner arch
        "M8 15a18 18 0 0 0 1.8 6",                          // lower left
        "M18.9 7a8 8 0 0 1 1.1 5v1a6 6 0 0 0 .8 3",         // right edge
        "M4.9 19a22 22 0 0 1 -.9 -7v-1a8 8 0 0 1 12 -6.95", // the outer arc
    };

    constexpr float kStrokeWidth = 2.0F; // grid units, the icon's stroke-width
    // Sampling: arcs about every half grid unit, cubics in a fixed number of points. Enough that
    // the capsules drawn between the points read as a smooth stroke at enrollment size.
    constexpr float kArcStep = 0.5F;
    constexpr int kSamplesPerCurve = 10;
    constexpr float kPi = 3.14159265358979323846F;

    void addPoint(FingerprintFill::Ridge& ridge, float x, float y) {
      const float step = ridge.xs.empty() ? 0.0F : std::hypot(x - ridge.xs.back(), y - ridge.ys.back());
      ridge.xs.push_back(x);
      ridge.ys.push_back(y);
      ridge.lengths.push_back(ridge.lengths.empty() ? 0.0F : ridge.lengths.back() + step);
    }

    // An elliptical arc from (x1, y1) to (x2, y2), by its endpoint parameterisation (SVG 1.1,
    // appendix F.6.5), sampled past its start point.
    void addArc(
        FingerprintFill::Ridge& ridge, float x1, float y1, float rx, float ry, float rotationDeg, bool largeArc,
        bool sweep, float x2, float y2
    ) {
      rx = std::fabs(rx);
      ry = std::fabs(ry);
      if (rx == 0.0F || ry == 0.0F) {
        addPoint(ridge, x2, y2);
        return;
      }
      const float phi = rotationDeg * kPi / 180.0F;
      const float cosPhi = std::cos(phi);
      const float sinPhi = std::sin(phi);
      const float dx = (x1 - x2) * 0.5F;
      const float dy = (y1 - y2) * 0.5F;
      const float x1p = cosPhi * dx + sinPhi * dy;
      const float y1p = -sinPhi * dx + cosPhi * dy;
      // Radii too small to reach the end point are scaled up, as the spec says.
      const float lambda = (x1p * x1p) / (rx * rx) + (y1p * y1p) / (ry * ry);
      if (lambda > 1.0F) {
        rx *= std::sqrt(lambda);
        ry *= std::sqrt(lambda);
      }
      const float num = rx * rx * ry * ry - rx * rx * y1p * y1p - ry * ry * x1p * x1p;
      const float den = rx * rx * y1p * y1p + ry * ry * x1p * x1p;
      float coef = den > 0.0F ? std::sqrt(std::max(0.0F, num / den)) : 0.0F;
      if (largeArc == sweep) {
        coef = -coef;
      }
      const float cxp = coef * rx * y1p / ry;
      const float cyp = -coef * ry * x1p / rx;
      const float cx = cosPhi * cxp - sinPhi * cyp + (x1 + x2) * 0.5F;
      const float cy = sinPhi * cxp + cosPhi * cyp + (y1 + y2) * 0.5F;

      const auto angle = [](float ux, float uy, float vx, float vy) {
        return std::atan2(ux * vy - uy * vx, ux * vx + uy * vy);
      };
      const float ux = (x1p - cxp) / rx;
      const float uy = (y1p - cyp) / ry;
      const float vx = (-x1p - cxp) / rx;
      const float vy = (-y1p - cyp) / ry;
      const float theta = angle(1.0F, 0.0F, ux, uy);
      float delta = angle(ux, uy, vx, vy);
      if (!sweep && delta > 0.0F) {
        delta -= 2.0F * kPi;
      } else if (sweep && delta < 0.0F) {
        delta += 2.0F * kPi;
      }

      const int samples = std::max(1, static_cast<int>(std::ceil(std::fabs(delta) * std::max(rx, ry) / kArcStep)));
      for (int s = 1; s < samples; ++s) {
        const float t = theta + delta * static_cast<float>(s) / static_cast<float>(samples);
        const float ex = rx * std::cos(t);
        const float ey = ry * std::sin(t);
        addPoint(ridge, cx + ex * cosPhi - ey * sinPhi, cy + ex * sinPhi + ey * cosPhi);
      }
      addPoint(ridge, x2, y2); // exact, whatever the rounding above
    }

    // A path in the subset of SVG path data the icon uses: M, L, H, V, C and A, absolute or
    // relative, with implicit repeats. Anything else ends the ridge where it stands.
    FingerprintFill::Ridge parseRidge(std::string_view path) {
      FingerprintFill::Ridge ridge;
      const std::string buffer(path);
      const char* p = buffer.c_str();

      const auto skipSeparators = [&p] {
        while (*p == ' ' || *p == ',' || *p == '\t' || *p == '\n') {
          ++p;
        }
      };
      const auto number = [&p, &skipSeparators](float& out) {
        skipSeparators();
        char* end = nullptr;
        out = std::strtof(p, &end);
        if (end == p) {
          return false;
        }
        p = end;
        return true;
      };
      // Arc flags are single digits and may run into the next number ("0 01 5").
      const auto flag = [&p, &skipSeparators](bool& out) {
        skipSeparators();
        if (*p != '0' && *p != '1') {
          return false;
        }
        out = *p == '1';
        ++p;
        return true;
      };

      float x = 0.0F;
      float y = 0.0F;
      char command = '\0';
      while (true) {
        skipSeparators();
        if (*p == '\0') {
          break;
        }
        if (std::isalpha(static_cast<unsigned char>(*p)) != 0) {
          command = *p++;
        } else if (command == '\0') {
          break;
        }
        const bool relative = std::islower(static_cast<unsigned char>(command)) != 0;
        const float baseX = relative ? x : 0.0F;
        const float baseY = relative ? y : 0.0F;
        switch (std::toupper(static_cast<unsigned char>(command))) {
        case 'M':
        case 'L': {
          float nx = 0.0F;
          float ny = 0.0F;
          if (!number(nx) || !number(ny)) {
            return ridge;
          }
          x = baseX + nx;
          y = baseY + ny;
          // Only the first moveto starts the ridge; numbers after one are linetos.
          addPoint(ridge, x, y);
          if (command == 'M' || command == 'm') {
            command = relative ? 'l' : 'L';
          }
          break;
        }
        case 'H': {
          float nx = 0.0F;
          if (!number(nx)) {
            return ridge;
          }
          x = baseX + nx;
          addPoint(ridge, x, y);
          break;
        }
        case 'V': {
          float ny = 0.0F;
          if (!number(ny)) {
            return ridge;
          }
          y = baseY + ny;
          addPoint(ridge, x, y);
          break;
        }
        case 'C': {
          std::array<float, 6> v{};
          for (auto& value : v) {
            if (!number(value)) {
              return ridge;
            }
          }
          const float x1 = baseX + v[0];
          const float y1 = baseY + v[1];
          const float x2 = baseX + v[2];
          const float y2 = baseY + v[3];
          const float x3 = baseX + v[4];
          const float y3 = baseY + v[5];
          for (int s = 1; s <= kSamplesPerCurve; ++s) {
            const float t = static_cast<float>(s) / static_cast<float>(kSamplesPerCurve);
            const float u = 1.0F - t;
            addPoint(
                ridge, u * u * u * x + 3.0F * u * u * t * x1 + 3.0F * u * t * t * x2 + t * t * t * x3,
                u * u * u * y + 3.0F * u * u * t * y1 + 3.0F * u * t * t * y2 + t * t * t * y3
            );
          }
          x = x3;
          y = y3;
          break;
        }
        case 'A': {
          float rx = 0.0F;
          float ry = 0.0F;
          float rotation = 0.0F;
          bool largeArc = false;
          bool sweep = false;
          float nx = 0.0F;
          float ny = 0.0F;
          if (!number(rx)
              || !number(ry)
              || !number(rotation)
              || !flag(largeArc)
              || !flag(sweep)
              || !number(nx)
              || !number(ny)) {
            return ridge;
          }
          addArc(ridge, x, y, rx, ry, rotation, largeArc, sweep, baseX + nx, baseY + ny);
          x = baseX + nx;
          y = baseY + ny;
          break;
        }
        default:
          return ridge;
        }
      }
      return ridge;
    }

  } // namespace

  const std::vector<FingerprintFill::Ridge>& FingerprintFill::ridges() {
    static const std::vector<Ridge> parsed = [] {
      std::vector<Ridge> out;
      out.reserve(kRidgePaths.size());
      for (const auto path : kRidgePaths) {
        out.push_back(parseRidge(path));
      }
      return out;
    }();
    return parsed;
  }

  float FingerprintFill::totalLength() {
    static const float total = [] {
      float sum = 0.0F;
      for (const auto& ridge : ridges()) {
        sum += ridge.lengths.empty() ? 0.0F : ridge.lengths.back();
      }
      return sum;
    }();
    return total;
  }

  FingerprintFill::FingerprintFill() { setHitTestVisible(false); }

  void FingerprintFill::setProgress(float progress) {
    progress = std::clamp(progress, 0.0F, 1.0F);
    if (progress == m_progress) {
      return;
    }
    m_progress = progress;
    markPaintDirty();
  }

  void FingerprintFill::setLit(ColorSpec color) {
    m_lit = color;
    markPaintDirty();
  }

  void FingerprintFill::setTrack(ColorSpec color) {
    m_track = color;
    markPaintDirty();
  }

  void FingerprintFill::draw(RenderBackend& backend, const CustomDrawContext& context) const {
    const float side = std::min(context.width, context.height);
    if (side <= 0.0F) {
      return;
    }
    const float unit = side / 24.0F;
    const float stroke = kStrokeWidth * unit;
    const float originX = (context.width - side) * 0.5F;
    const float originY = (context.height - side) * 0.5F;

    // Each piece of a ridge is a capsule: a rounded rect one stroke tall whose round ends overlap
    // the next piece's, so the pieces join without seams. Both colors are opaque, so the overlaps
    // don't show.
    const auto capsule = [&](float ax, float ay, float bx, float by, const Color& color) {
      const float x0 = originX + ax * unit;
      const float y0 = originY + ay * unit;
      const float dx = (bx - ax) * unit;
      const float dy = (by - ay) * unit;
      const float length = std::hypot(dx, dy);
      RoundedRectStyle style{.fill = color};
      style.radius = Radii(stroke * 0.5F);
      backend.drawRect(
          context.surfaceWidth, context.surfaceHeight, length + stroke, stroke, style,
          context.transform
              * Mat3::translation(x0, y0)
              * Mat3::rotation(std::atan2(dy, dx))
              * Mat3::translation(-stroke * 0.5F, -stroke * 0.5F)
      );
    };

    Color track = resolveColorSpec(m_track);
    Color lit = resolveColorSpec(m_lit);
    track.a *= context.opacity;
    lit.a *= context.opacity;

    float before = 0.0F; // ridge length ahead of the current ridge, core first
    const float litTotal = m_progress * totalLength();
    for (const auto& ridge : ridges()) {
      const std::size_t n = ridge.xs.size();
      for (std::size_t i = 1; i < n; ++i) {
        capsule(ridge.xs[i - 1], ridge.ys[i - 1], ridge.xs[i], ridge.ys[i], track);
      }
      const float litHere = litTotal - before;
      for (std::size_t i = 1; i < n && litHere > 0.0F; ++i) {
        const float start = ridge.lengths[i - 1];
        if (start >= litHere) {
          break;
        }
        const float end = ridge.lengths[i];
        float bx = ridge.xs[i];
        float by = ridge.ys[i];
        if (end > litHere && end > start) {
          const float t = (litHere - start) / (end - start);
          bx = ridge.xs[i - 1] + (bx - ridge.xs[i - 1]) * t;
          by = ridge.ys[i - 1] + (by - ridge.ys[i - 1]) * t;
        }
        capsule(ridge.xs[i - 1], ridge.ys[i - 1], bx, by, lit);
      }
      before += n > 0 ? ridge.lengths.back() : 0.0F;
    }
  }

} // namespace settings
