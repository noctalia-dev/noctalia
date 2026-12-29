#include "notification/notification_image.h"

#include "render/core/image_resize.h"

#include <cstddef>
#include <cstring>
#include <utility>

bool validNotificationImage(const NotificationImageData& img) {
  if (img.width <= 0 || img.height <= 0 || img.data.empty()) {
    return false;
  }
  if (img.bitsPerSample != 8 || (img.channels != 3 && img.channels != 4)) {
    return false;
  }
  const std::size_t minStride = static_cast<std::size_t>(img.width) * static_cast<std::size_t>(img.channels);
  const std::size_t rs = (img.rowStride > 0) ? static_cast<std::size_t>(img.rowStride) : minStride;
  return rs >= minStride && img.data.size() >= (static_cast<std::size_t>(img.height) - 1U) * rs + minStride;
}

bool packContiguousRgba(const NotificationImageData& img, std::vector<std::uint8_t>& outRgba, int& outW, int& outH) {
  if (!validNotificationImage(img)) {
    return false;
  }
  outW = img.width;
  outH = img.height;
  const int c = img.channels;
  const std::size_t minStride = static_cast<std::size_t>(outW) * static_cast<std::size_t>(c);
  const std::size_t rs = (img.rowStride > 0) ? static_cast<std::size_t>(img.rowStride) : minStride;
  outRgba.resize(static_cast<std::size_t>(outW) * static_cast<std::size_t>(outH) * 4);
  for (int y = 0; y < outH; ++y) {
    const std::uint8_t* row = img.data.data() + static_cast<std::size_t>(y) * rs;
    std::uint8_t* dst = outRgba.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(outW) * 4;
    if (c == 4) {
      std::memcpy(dst, row, static_cast<std::size_t>(outW) * 4);
    } else {
      for (int x = 0; x < outW; ++x) {
        dst[x * 4 + 0] = row[x * 3 + 0];
        dst[x * 4 + 1] = row[x * 3 + 1];
        dst[x * 4 + 2] = row[x * 3 + 2];
        dst[x * 4 + 3] = 255;
      }
    }
  }
  return true;
}

void downscaleRgbaIfNeeded(std::vector<std::uint8_t>& rgba, int& w, int& h, int maxSide) {
  const ImageExtent fitted = fitImageWithin(w, h, maxSide, maxSide);
  if (fitted.width == w && fitted.height == h) {
    return;
  }
  auto resized = resizeToRgba(rgba.data(), w, h, ResizeSourceLayout::Rgba, fitted.width, fitted.height);
  if (resized.empty()) {
    return;
  }
  rgba = std::move(resized);
  w = fitted.width;
  h = fitted.height;
}

bool shrinkNotificationImage(NotificationImageData& image, int maxSide) {
  if (!validNotificationImage(image)) {
    return false;
  }
  if (image.width <= maxSide && image.height <= maxSide) {
    return true;
  }
  std::vector<std::uint8_t> rgba;
  int width = 0;
  int height = 0;
  if (!packContiguousRgba(image, rgba, width, height)) {
    return false;
  }
  downscaleRgbaIfNeeded(rgba, width, height, maxSide);
  image = NotificationImageData{
      .width = width,
      .height = height,
      .rowStride = width * 4,
      .hasAlpha = true,
      .bitsPerSample = 8,
      .channels = 4,
      .data = std::move(rgba),
  };
  return true;
}
