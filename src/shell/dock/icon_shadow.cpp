#include "shell/dock/icon_shadow.h"

#include "ui/surface_shadow.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace shell::dock {

  LoadedImageFile makeIconShadow(const LoadedImageFile& source, int iconSize, int density, const AppIconShape& shape) {
    if (iconSize <= 0
        || density <= 0
        || source.width <= 0
        || source.height <= 0
        || source.rgba.size()
            != static_cast<std::size_t>(source.width) * static_cast<std::size_t>(source.height) * 4U) {
      return {};
    }
    const int size = iconSize * density;
    const int pad = surface_shadow::kMaskPadding * density;
    const int width = size + pad * 2;
    const float sigma = surface_shadow::kMaskSigma * static_cast<float>(density);
    const auto sourceWidth = static_cast<float>(source.width);
    const auto sourceHeight = static_cast<float>(source.height);
    const float inset = shape.padding * static_cast<float>(density);
    const float content = static_cast<float>(size) - 2.0F * inset;
    const float radius = std::min(shape.radius * static_cast<float>(density), content * 0.5F);
    const float scale = content / std::max(sourceWidth, sourceHeight);
    const float left = inset + (content - sourceWidth * scale) * 0.5F;
    const float top = inset + (content - sourceHeight * scale) * 0.5F;
    // Antialiased coverage of the rounded content square at a pixel center.
    const auto cornerCoverage = [half = static_cast<float>(size) * 0.5F, edge = content * 0.5F - radius,
                                 radius](float px, float py) {
      const float qx = std::abs(px - half) - edge;
      const float qy = std::abs(py - half) - edge;
      const float outside = std::hypot(std::max(qx, 0.0F), std::max(qy, 0.0F));
      const float distance = outside + std::min(std::max(qx, qy), 0.0F) - radius;
      return std::clamp(0.5F - distance, 0.0F, 1.0F);
    };
    // Every index below is non-negative: coordinates are clamped or offset by the padding.
    const auto index = [](int x, int y, int rowWidth) {
      return static_cast<std::size_t>(y) * static_cast<std::size_t>(rowWidth) + static_cast<std::size_t>(x);
    };
    const auto tap = [pad](int offset) { return static_cast<std::size_t>(offset + pad); };
    const auto count = static_cast<std::size_t>(width) * static_cast<std::size_t>(width);
    std::vector<float> alpha(count), horizontal(count);
    const auto sample = [&](int x, int y) {
      x = std::clamp(x, 0, source.width - 1);
      y = std::clamp(y, 0, source.height - 1);
      return source.rgba[index(x, y, source.width) * 4U + 3U] / 255.0F;
    };
    for (int y = 0; y < size; ++y) {
      for (int x = 0; x < size; ++x) {
        const float u = (static_cast<float>(x) + 0.5F - left) / scale;
        const float v = (static_cast<float>(y) + 0.5F - top) / scale;
        if (u < 0 || u > sourceWidth || v < 0 || v > sourceHeight) {
          continue;
        }
        const int ix = static_cast<int>(std::floor(u - 0.5F));
        const int iy = static_cast<int>(std::floor(v - 0.5F));
        const float fx = u - 0.5F - static_cast<float>(ix);
        const float fy = v - 0.5F - static_cast<float>(iy);
        float value = std::lerp(
            std::lerp(sample(ix, iy), sample(ix + 1, iy), fx),
            std::lerp(sample(ix, iy + 1), sample(ix + 1, iy + 1), fx), fy
        );
        if (radius > 0.0F) {
          value *= cornerCoverage(static_cast<float>(x) + 0.5F, static_cast<float>(y) + 0.5F);
        }
        alpha[index(x + pad, y + pad, width)] = value;
      }
    }
    std::vector<float> kernel(tap(pad) + 1);
    float sum = 0;
    for (int i = -pad; i <= pad; ++i) {
      kernel[tap(i)] = std::exp(-static_cast<float>(i * i) / (2.0F * sigma * sigma));
      sum += kernel[tap(i)];
    }
    for (auto& weight : kernel) {
      weight /= sum;
    }
    for (int y = 0; y < width; ++y) {
      for (int x = 0; x < width; ++x) {
        for (int dx = std::max(-pad, -x); dx <= std::min(pad, width - 1 - x); ++dx) {
          horizontal[index(x, y, width)] += alpha[index(x + dx, y, width)] * kernel[tap(dx)];
        }
      }
    }
    LoadedImageFile result{.rgba = std::vector<std::uint8_t>(count * 4U, 255), .width = width, .height = width};
    for (int y = 0; y < width; ++y) {
      for (int x = 0; x < width; ++x) {
        float value = 0;
        for (int dy = std::max(-pad, -y); dy <= std::min(pad, width - 1 - y); ++dy) {
          value += horizontal[index(x, y + dy, width)] * kernel[tap(dy)];
        }
        result.rgba[index(x, y, width) * 4U + 3U] =
            static_cast<std::uint8_t>(std::round(std::clamp(value, 0.0F, 1.0F) * 255));
      }
    }
    return result;
  }

} // namespace shell::dock
