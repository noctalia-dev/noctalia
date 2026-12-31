#pragma once

#include "render/core/image_decoder.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <vector>

// The opt-in codec pack (noctalia_ui_codecs_dep): Wuffs (PNG, JPEG, GIF, BMP, ...), ICO, WebP, JPEG XL,
// SVG through librsvg, and HEIF/AVIF through a runtime-loaded libheif.
namespace codecs {

  // Makes this pack the process image decoder (setImageDecoder()).
  void installImageDecoder();

  // maxPixels > 0 rejects images whose declared width * height exceeds it before allocating pixels.
  std::expected<DecodedRasterImage, std::string>
  decodeRasterImage(const std::uint8_t* data, std::size_t size, std::size_t maxPixels = 0);

  std::expected<LoadedImageFile, std::string>
  loadImageFile(const std::string& path, int targetSize = 0, bool centerSquareCrop = false);

  // Same as decodeRasterImage(), but a 16-bit PNG or a JPEG XL image with more than 8 bits per sample comes back in
  // `pixels16` (RGBA16, straight alpha) instead of `pixels`. Everything else stays RGBA8.
  std::expected<DecodedRasterImage, std::string>
  decodeRasterImageHighPrecision(const std::uint8_t* data, std::size_t size, std::size_t maxPixels = 0);

  // Full-size loadImageFile() that keeps high-precision sources in `rgba16`.
  std::expected<LoadedImageFile, std::string> loadImageFileHighPrecision(const std::string& path);

  struct DecodedRasterFrame {
    std::vector<std::uint8_t> rgba; // canvas-size, RGBA8 non-premul
    std::uint32_t durationMs = 0;
  };

  struct DecodedRasterAnimation {
    int width = 0;
    int height = 0;
    std::vector<DecodedRasterFrame> frames;
    bool truncated = false; // hit cap; later frames omitted
  };

  // Decode an animated GIF into RGBA frames with composited disposal/blend.
  // `maxFrames` and `maxRgbaBytes` cap the resident decoded size; on overrun the
  // returned `truncated` flag is set and the partial frames are returned (caller
  // may fall back to first-frame-only display).
  std::expected<DecodedRasterAnimation, std::string>
  decodeAnimatedGif(const std::uint8_t* data, std::size_t size, int maxFrames, std::size_t maxRgbaBytes);

} // namespace codecs
