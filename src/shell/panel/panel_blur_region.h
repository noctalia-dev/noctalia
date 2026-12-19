#pragma once

#include "wayland/surface.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace shell::panel_surface {

  // A wl_region can only include or exclude a whole logical cell. Estimate
  // its covered fraction from pixel-center samples on the snapped buffer grid.
  inline std::vector<InputRect> roundedBlurRegion(InputRect body, float radius, float scale) {
    const auto edge = [scale](int v) { return static_cast<int>(std::lround(static_cast<float>(v) * scale)); };
    const int left = edge(body.x);
    const int right = edge(body.x + body.width);
    const int top = edge(body.y);
    const int bottom = edge(body.y + body.height);
    const float r = std::clamp(radius * scale, 0.0F, 0.5F * static_cast<float>(std::min(right - left, bottom - top)));
    const auto include = [&](int x, int y) {
      // Region rectangles are mapped outward by compositors. Include those
      // edge pixels in the alpha test so merging logical cells cannot add an
      // unfiltered physical row or column back around the rounded contour.
      const int firstX = static_cast<int>(std::floor(static_cast<float>(x) * scale));
      const int endX = static_cast<int>(std::ceil(static_cast<float>(x + 1) * scale));
      const int firstY = static_cast<int>(std::floor(static_cast<float>(y) * scale));
      const int endY = static_cast<int>(std::ceil(static_cast<float>(y + 1) * scale));
      for (int py = firstY; py < endY; ++py) {
        const float dy = static_cast<float>(std::min(py - top, bottom - 1 - py)) + 0.5F;
        for (int px = firstX; px < endX; ++px) {
          const float dx = static_cast<float>(std::min(px - left, right - 1 - px)) + 0.5F;
          const float distance = dx < r && dy < r ? std::hypot(r - dx, r - dy) - r : -std::min(dx, dy);
          const float coverage = std::clamp(0.5F - distance, 0.0F, 1.0F);
          // The protocol region is binary. Don't select a logical cell if any
          // of its output pixels is outside the shader's 50% contour. A cell
          // that merely touches the antialiasing fringe would receive a full
          // compositor blur on that fringe pixel.
          if (coverage < 0.5F) {
            return false;
          }
        }
      }
      return true;
    };

    std::vector<InputRect> strips;
    const int firstRow = std::max(body.y, static_cast<int>(std::ceil(static_cast<float>(top) / scale)));
    const int endRow = std::min(body.y + body.height, static_cast<int>(std::floor(static_cast<float>(bottom) / scale)));
    const int firstColumn = std::max(body.x, static_cast<int>(std::ceil(static_cast<float>(left) / scale)));
    const int endColumn = std::min(body.x + body.width, static_cast<int>(std::floor(static_cast<float>(right) / scale)));
    for (int y = firstRow; y < endRow; ++y) {
      int start = firstColumn;
      int end = endColumn;
      const int firstY = static_cast<int>(std::floor(static_cast<float>(y) * scale));
      const int endY = static_cast<int>(std::ceil(static_cast<float>(y + 1) * scale));
      if (static_cast<float>(std::min(firstY - top, bottom - endY)) < r + 1.0F) {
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
