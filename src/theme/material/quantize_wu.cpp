#include "theme/material/quantize_wu.h"

#include "theme/material/color_utils.h"

#include <array>

namespace noctalia::theme::material {

  namespace {

    constexpr int kSide = 33;
    constexpr std::size_t kCells = static_cast<std::size_t>(kSide) * kSide * kSide;

    constexpr std::size_t cell(int r, int g, int b) { return static_cast<std::size_t>((r * kSide + g) * kSide + b); }

    struct Box {
      int r0 = 0, r1 = 0, g0 = 0, g1 = 0, b0 = 0, b1 = 0;
      [[nodiscard]] int volume() const { return (r1 - r0) * (g1 - g0) * (b1 - b0); }
    };

    struct Moments {
      std::int64_t w = 0, r = 0, g = 0, b = 0;
    };

    enum class Axis : std::uint8_t { Red, Green, Blue };

    class Wu {
    public:
      explicit Wu(const std::vector<std::uint32_t>& pixels)
          : m_w(kCells, 0), m_r(kCells, 0), m_g(kCells, 0), m_b(kCells, 0), m_sq(kCells, 0.0) {
        for (const std::uint32_t p : pixels) {
          const int r = static_cast<int>((p >> 16) & 0xff);
          const int g = static_cast<int>((p >> 8) & 0xff);
          const int b = static_cast<int>(p & 0xff);
          const std::size_t i = cell((r >> 3) + 1, (g >> 3) + 1, (b >> 3) + 1);
          m_w[i] += 1;
          m_r[i] += r;
          m_g[i] += g;
          m_b[i] += b;
          m_sq[i] += static_cast<double>(r * r + g * g + b * b);
        }
        accumulate(m_w);
        accumulate(m_r);
        accumulate(m_g);
        accumulate(m_b);
        accumulate(m_sq);
      }

      template <typename T> [[nodiscard]] T vol(const Box& x, const std::vector<T>& m) const {
        return m[cell(x.r1, x.g1, x.b1)]
            - m[cell(x.r1, x.g1, x.b0)]
            - m[cell(x.r1, x.g0, x.b1)]
            + m[cell(x.r1, x.g0, x.b0)]
            - m[cell(x.r0, x.g1, x.b1)]
            + m[cell(x.r0, x.g1, x.b0)]
            + m[cell(x.r0, x.g0, x.b1)]
            - m[cell(x.r0, x.g0, x.b0)];
      }

      [[nodiscard]] Moments moments(const Box& x) const { return {vol(x, m_w), vol(x, m_r), vol(x, m_g), vol(x, m_b)}; }

      [[nodiscard]] double variance(const Box& x) const {
        const Moments m = moments(x);
        if (m.w == 0) {
          return 0.0;
        }
        const auto dr = static_cast<double>(m.r);
        const auto dg = static_cast<double>(m.g);
        const auto db = static_cast<double>(m.b);
        return vol(x, m_sq) - (dr * dr + dg * dg + db * db) / static_cast<double>(m.w);
      }

      bool cut(Box& one, Box& two) const {
        const Moments whole = moments(one);
        int cutR = -1;
        int cutG = -1;
        int cutB = -1;
        const double maxR = maximize(one, Axis::Red, whole, cutR);
        const double maxG = maximize(one, Axis::Green, whole, cutG);
        const double maxB = maximize(one, Axis::Blue, whole, cutB);

        Axis axis = Axis::Blue;
        if (maxR >= maxG && maxR >= maxB) {
          if (cutR < 0) {
            return false;
          }
          axis = Axis::Red;
        } else if (maxG >= maxR && maxG >= maxB) {
          axis = Axis::Green;
        }

        two.r1 = one.r1;
        two.g1 = one.g1;
        two.b1 = one.b1;
        switch (axis) {
        case Axis::Red:
          one.r1 = cutR;
          two.r0 = cutR;
          two.g0 = one.g0;
          two.b0 = one.b0;
          break;
        case Axis::Green:
          one.g1 = cutG;
          two.r0 = one.r0;
          two.g0 = cutG;
          two.b0 = one.b0;
          break;
        case Axis::Blue:
          one.b1 = cutB;
          two.r0 = one.r0;
          two.g0 = one.g0;
          two.b0 = cutB;
          break;
        }
        return true;
      }

    private:
      template <typename T> static void accumulate(std::vector<T>& m) {
        for (int r = 1; r < kSide; ++r) {
          for (int g = 1; g < kSide; ++g) {
            for (int b = 1; b < kSide; ++b) {
              m[cell(r, g, b)] += m[cell(r - 1, g, b)]
                  + m[cell(r, g - 1, b)]
                  + m[cell(r, g, b - 1)]
                  - m[cell(r - 1, g - 1, b)]
                  - m[cell(r - 1, g, b - 1)]
                  - m[cell(r, g - 1, b - 1)]
                  + m[cell(r - 1, g - 1, b - 1)];
            }
          }
        }
      }

      static double score(const Moments& m) {
        const auto dr = static_cast<double>(m.r);
        const auto dg = static_cast<double>(m.g);
        const auto db = static_cast<double>(m.b);
        return (dr * dr + dg * dg + db * db) / static_cast<double>(m.w);
      }

      double maximize(const Box& box, Axis axis, const Moments& whole, int& cutAt) const {
        const int lo = axis == Axis::Red ? box.r0 : axis == Axis::Green ? box.g0 : box.b0;
        const int hi = axis == Axis::Red ? box.r1 : axis == Axis::Green ? box.g1 : box.b1;
        double best = 0.0;
        cutAt = -1;
        for (int i = lo + 1; i < hi; ++i) {
          Box lower = box;
          (axis == Axis::Red ? lower.r1 : axis == Axis::Green ? lower.g1 : lower.b1) = i;
          const Moments half = moments(lower);
          if (half.w == 0) {
            continue;
          }
          const Moments rest{whole.w - half.w, whole.r - half.r, whole.g - half.g, whole.b - half.b};
          if (rest.w == 0) {
            continue;
          }
          const double s = score(half) + score(rest);
          if (s > best) {
            best = s;
            cutAt = i;
          }
        }
        return best;
      }

      std::vector<std::int64_t> m_w, m_r, m_g, m_b;
      std::vector<double> m_sq;
    };

  } // namespace

  std::vector<std::uint32_t> quantizeWu(const std::vector<std::uint32_t>& pixels, std::uint16_t maxColors) {
    if (maxColors == 0 || maxColors > 256 || pixels.empty()) {
      return {};
    }
    const Wu wu(pixels);
    std::array<Box, 256> boxes{};
    std::array<double, 256> variances{};
    boxes[0] = {0, kSide - 1, 0, kSide - 1, 0, kSide - 1};

    int colorCount = maxColors;
    std::size_t next = 0;
    for (int i = 1; i < maxColors; ++i) {
      const auto slot = static_cast<std::size_t>(i);
      if (wu.cut(boxes[next], boxes[slot])) {
        variances[next] = boxes[next].volume() > 1 ? wu.variance(boxes[next]) : 0.0;
        variances[slot] = boxes[slot].volume() > 1 ? wu.variance(boxes[slot]) : 0.0;
      } else {
        variances[next] = 0.0;
        --i;
      }
      next = 0;
      double best = variances[0];
      for (std::size_t j = 1; j <= static_cast<std::size_t>(i); ++j) {
        if (variances[j] > best) {
          best = variances[j];
          next = j;
        }
      }
      if (best <= 0.0) {
        colorCount = i + 1;
        break;
      }
    }

    std::vector<std::uint32_t> out;
    out.reserve(static_cast<std::size_t>(colorCount));
    for (std::size_t i = 0; i < static_cast<std::size_t>(colorCount); ++i) {
      const Moments m = wu.moments(boxes[i]);
      if (m.w > 0) {
        out.push_back(
            argbFromRgb(static_cast<int>(m.r / m.w), static_cast<int>(m.g / m.w), static_cast<int>(m.b / m.w))
        );
      }
    }
    return out;
  }

} // namespace noctalia::theme::material
