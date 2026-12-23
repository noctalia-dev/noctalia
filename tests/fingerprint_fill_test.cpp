#include "shell/settings/fingerprint_fill.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <print>
#include <string_view>
#include <vector>

using settings::FingerprintFill;

namespace {

  bool expect(bool condition, std::string_view message) {
    if (!condition) {
      std::println(stderr, "fingerprint_fill_test: {}", message);
    }
    return condition;
  }

} // namespace

int main() {
  bool ok = true;
  const auto& ridges = FingerprintFill::ridges();
  ok &= expect(ridges.size() == 5, "five ridges");

  // Lengths of the Tabler icon's strokes, core first (arcs measured as their sampled chords).
  constexpr float kExpected[] = {10.51F, 19.99F, 6.30F, 9.35F, 24.86F};
  // Where each stroke starts and ends in the icon's path data.
  constexpr float kEnds[][4] = {
      {12.0F, 11.0F, 14.5F, 21.0F}, {8.0F, 11.0F, 18.0F, 18.0F}, {8.0F, 15.0F, 9.8F, 21.0F},
      {18.9F, 7.0F, 20.8F, 16.0F},  {4.9F, 19.0F, 16.0F, 4.05F},
  };
  float sum = 0.0F;
  for (std::size_t i = 0; i < ridges.size() && i < 5; ++i) {
    const auto& ridge = ridges[i];
    ok &= expect(ridge.xs.size() == ridge.ys.size() && ridge.xs.size() == ridge.lengths.size(), "parallel arrays");
    ok &= expect(ridge.xs.size() > 2, "ridge has points");
    const float length = ridge.lengths.back();
    if (std::fabs(length - kExpected[i]) > 0.25F) {
      std::println(stderr, "fingerprint_fill_test: ridge {} length {} (expected {})", i, length, kExpected[i]);
      ok = false;
    }
    const auto near = [](float a, float b) { return std::fabs(a - b) < 1e-3F; };
    if (!near(ridge.xs.front(), kEnds[i][0])
        || !near(ridge.ys.front(), kEnds[i][1])
        || !near(ridge.xs.back(), kEnds[i][2])
        || !near(ridge.ys.back(), kEnds[i][3])) {
      std::println(
          stderr, "fingerprint_fill_test: ridge {} runs ({}, {}) → ({}, {})", i, ridge.xs.front(), ridge.ys.front(),
          ridge.xs.back(), ridge.ys.back()
      );
      ok = false;
    }
    for (std::size_t p = 0; p < ridge.xs.size(); ++p) {
      ok &= expect(
          ridge.xs[p] >= 0.0F && ridge.xs[p] <= 24.0F && ridge.ys[p] >= 0.0F && ridge.ys[p] <= 24.0F,
          "points on the 24-unit grid"
      );
      if (p > 0) {
        ok &= expect(ridge.lengths[p] >= ridge.lengths[p - 1], "cumulative length grows");
      }
    }
    sum += length;
  }
  ok &= expect(std::fabs(FingerprintFill::totalLength() - sum) < 1e-3F, "total is the sum of the ridges");

  // The arcs bulge where the icon's do: the inner arch peaks at (12, 7), the outer arc at (12, 3)
  // and reaches x = 4 on the left.
  const auto minOf = [](const std::vector<float>& values) {
    float m = values.front();
    for (const float v : values) {
      m = std::min(m, v);
    }
    return m;
  };
  if (ridges.size() == 5) {
    ok &= expect(std::fabs(minOf(ridges[1].ys) - 7.0F) < 0.05F, "inner arch peaks at y = 7");
    ok &= expect(std::fabs(minOf(ridges[4].ys) - 3.0F) < 0.05F, "outer arc peaks at y = 3");
    ok &= expect(std::fabs(minOf(ridges[4].xs) - 4.0F) < 0.05F, "outer arc reaches x = 4");
  }

  FingerprintFill fill;
  fill.setProgress(1.5F);
  ok &= expect(fill.progress() == 1.0F, "progress clamps high");
  fill.setProgress(-1.0F);
  ok &= expect(fill.progress() == 0.0F, "progress clamps low");

  return ok ? 0 : 1;
}
