#pragma once

#include "wayland/surface.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace shell::panel_surface {

  struct BlurMaterial {
    float fillAlpha;
    float borderAlpha;
    float borderWidth;
  };

  // A wl_region can only include or exclude a whole logical cell. Estimate
  // RectProgram's one-pixel AA ramp on the snapped buffer grid for each choice.
  inline std::vector<InputRect> roundedBlurRegion(InputRect body, float radius, float scale, BlurMaterial material) {
    const auto edge = [scale](int v) { return static_cast<int>(std::lround(static_cast<float>(v) * scale)); };
    const int left = edge(body.x);
    const int right = edge(body.x + body.width);
    const int top = edge(body.y);
    const int bottom = edge(body.y + body.height);
    const float r = std::clamp(radius * scale, 0.0F, 0.5F * static_cast<float>(std::min(right - left, bottom - top)));
    const float stroke = material.borderAlpha > 0.0F ? material.borderWidth * scale : 0.0F;
    const auto include = [&](int x, int y) {
      float missing = 0.0F;
      float excess = 0.0F;
      const int endX = edge(x + 1);
      const int endY = edge(y + 1);
      for (int py = edge(y); py < endY; ++py) {
        const float dy = static_cast<float>(std::min(py - top, bottom - 1 - py)) + 0.5F;
        for (int px = edge(x); px < endX; ++px) {
          const float dx = static_cast<float>(std::min(px - left, right - 1 - px)) + 0.5F;
          const float distance = dx < r && dy < r ? std::hypot(r - dx, r - dy) - r : -std::min(dx, dy);
          const float coverage = std::clamp(0.5F - distance, 0.0F, 1.0F);
          const float inner = std::clamp(0.5F - distance - stroke, 0.0F, 1.0F);
          const float alpha =
              stroke > 0.0F ? std::lerp(material.borderAlpha, material.fillAlpha, inner) : material.fillAlpha;
          // The ideal blurred contribution is coverage * (1 - alpha).
          // With blur enabled, the uncovered fraction also receives blur.
          missing += coverage * (1.0F - alpha);
          excess += 1.0F - coverage;
        }
      }
      return missing >= excess;
    };

    std::vector<InputRect> strips;
    for (int y = body.y; y < body.y + body.height; ++y) {
      int start = body.x;
      int end = body.x + body.width;
      if (static_cast<float>(std::min(edge(y) - top, bottom - edge(y + 1))) < r) {
        while (start < end && !include(start, y)) {
          ++start;
        }
        while (end > start && !include(end - 1, y)) {
          --end;
        }
      }
      if (start == end) {
        continue;
      }
      if (!strips.empty()
          && strips.back().x == start
          && strips.back().width == end - start
          && strips.back().y + strips.back().height == y) {
        ++strips.back().height;
      } else {
        strips.push_back({start, y, end - start, 1});
      }
    }
    return strips;
  }
} // namespace shell::panel_surface
