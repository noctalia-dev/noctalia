#pragma once

#include "render/core/texture_handle.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

enum class PixmapFormat {
  RGBA, // Red, Green, Blue, Alpha
  BGRA, // Blue, Green, Red, Alpha
  ARGB, // Alpha, Red, Green, Blue
  RGB,  // Red, Green, Blue (No Alpha)
  BGR   // Blue, Green, Red (No Alpha)
};

enum class TextureDataFormat {
  Alpha,
  LuminanceAlpha,
  Rgba,
};

enum class TextureFilter {
  Nearest,
  Linear,
};

class TextureManager {
public:
  virtual ~TextureManager() = default;

  TextureManager(const TextureManager&) = delete;
  TextureManager& operator=(const TextureManager&) = delete;

  static void setGlobalMipmapsEnabled(bool enabled) { s_mipmapsEnabled = enabled; }
  static bool globalMipmapsEnabled() { return s_mipmapsEnabled; }

  [[nodiscard]] virtual TextureHandle
  loadFromRgba(const std::uint8_t* data, int width, int height, bool mipmap = false) = 0;
  // RGBA16 (straight alpha, native endian) upload for images that carry more than 8 bits per channel. The default
  // rounds to RGBA8; a backend with 16-bit textures overrides it and reports that through storesRgba16().
  [[nodiscard]] virtual TextureHandle
  loadFromRgba16(const std::uint16_t* data, int width, int height, bool mipmap = false) {
    if (data == nullptr || width <= 0 || height <= 0) {
      return {};
    }
    std::vector<std::uint8_t> rgba8(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4U);
    for (std::size_t i = 0; i < rgba8.size(); ++i) {
      rgba8[i] = static_cast<std::uint8_t>((static_cast<std::uint32_t>(data[i]) * 255U + 32767U) / 65535U);
    }
    return loadFromRgba(rgba8.data(), width, height, mipmap);
  }
  // True when loadFromRgba16() keeps 16 bits per channel on the GPU.
  [[nodiscard]] virtual bool storesRgba16() const { return false; }
  [[nodiscard]] virtual TextureHandle loadFromRaw(
      const std::uint8_t* data, std::size_t size, int width, int height, int stride, PixmapFormat format,
      bool mipmap = false
  ) = 0;
  [[nodiscard]] virtual TextureHandle loadFromPixels(
      const std::uint8_t* data, int width, int height, TextureDataFormat format,
      TextureFilter filter = TextureFilter::Linear, bool mipmap = false
  ) = 0;
  [[nodiscard]] virtual TextureHandle
  createEmpty(int width, int height, TextureDataFormat format, TextureFilter filter = TextureFilter::Linear) = 0;
  virtual bool replace(
      TextureHandle& handle, const std::uint8_t* data, int width, int height, TextureDataFormat format,
      TextureFilter filter = TextureFilter::Linear, bool mipmap = false
  ) = 0;
  virtual bool updateSubImage(
      TextureHandle& handle, const std::uint8_t* data, int x, int y, int width, int height, TextureDataFormat format
  ) = 0;
  virtual void unload(TextureHandle& handle) = 0;
  virtual void cleanup() = 0;
  // Forget GL names without deleting them. Used after a robust-context reset,
  // when every object in the old share group is already invalid.
  virtual void abandonGpuResources() noexcept = 0;

  virtual void probeExtensions() = 0;

protected:
  TextureManager() = default;

private:
  static inline bool s_mipmapsEnabled = true;
};
