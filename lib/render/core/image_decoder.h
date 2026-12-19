#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <vector>

struct DecodedRasterImage {
  std::vector<std::uint8_t> pixels; // RGBA8, straight alpha
  // RGBA16 (native endian), straight alpha. Only the high-precision entry points fill it, and only for sources that
  // carry more than 8 bits per channel; `pixels` is then empty.
  std::vector<std::uint16_t> pixels16;
  int width = 0;
  int height = 0;
};

struct LoadedImageFile {
  std::vector<std::uint8_t> rgba;
  // RGBA16 counterpart of DecodedRasterImage::pixels16; `rgba` is then empty.
  std::vector<std::uint16_t> rgba16;
  int width = 0;
  int height = 0;
  // Decoded dimensions before any crop/resize (SVG: rasterized size).
  int sourceWidth = 0;
  int sourceHeight = 0;
};

// Turns encoded images into RGBA pixels. The library ships no codecs in its core: the application
// installs a decoder at startup, either the opt-in codec pack (render/codecs/codecs.h) or its own.
// Both methods are called from worker threads and must be thread safe.
class ImageDecoder {
public:
  virtual ~ImageDecoder() = default;

  // Decodes an encoded image held in memory, applying the container's orientation. maxPixels > 0
  // rejects images whose declared width * height exceeds it before the pixel buffer is allocated.
  [[nodiscard]] virtual std::expected<DecodedRasterImage, std::string>
  decode(const std::uint8_t* data, std::size_t size, std::size_t maxPixels) = 0;

  // Loads an image file or `data:` URI. targetSize > 0 bounds the longer edge; centerSquareCrop crops
  // the result to a centered square.
  [[nodiscard]] virtual std::expected<LoadedImageFile, std::string>
  loadFile(const std::string& path, int targetSize, bool centerSquareCrop) = 0;

  // Like decode()/loadFile() at full size, but keeps more than 8 bits per channel where the source has them and the
  // decoder supports it (16-bit PNG, JPEG XL with a deeper sample format). Other sources come back as RGBA8, so
  // callers handle both. The defaults never return 16-bit data.
  [[nodiscard]] virtual std::expected<LoadedImageFile, std::string> loadFileHighPrecision(const std::string& path) {
    return loadFile(path, 0, false);
  }
};

// Install before any image is loaded; not synchronized with concurrent decodes.
void setImageDecoder(std::unique_ptr<ImageDecoder> decoder);

// Dispatch to the installed decoder. Without one they fail with "no image decoder installed".
std::expected<DecodedRasterImage, std::string>
decodeRasterImage(const std::uint8_t* data, std::size_t size, std::size_t maxPixels = 0);
std::expected<LoadedImageFile, std::string>
loadImageFile(const std::string& path, int targetSize = 0, bool centerSquareCrop = false);

// Full-size load that keeps more than 8 bits per channel where the source has them (see
// ImageDecoder::loadFileHighPrecision). Check `rgba16` first, then fall back to `rgba`.
std::expected<LoadedImageFile, std::string> loadImageFileHighPrecision(const std::string& path);
