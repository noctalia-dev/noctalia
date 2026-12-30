#include "shell/profile/animated_avatar.h"

#include "core/log.h"
#include "render/codecs/codecs.h"
#include "render/core/image_resize.h"
#include "render/core/renderer.h"
#include "render/core/texture_manager.h"
#include "ui/controls/image.h"
#include "util/file_utils.h"

#include <algorithm>
#include <cstdint>
#include <utility>

namespace {

  constexpr Logger kLog("profile");
  constexpr int kMaxAvatarGifFrames = 256;
  constexpr std::size_t kMaxAvatarGifBytes = 32ULL * 1024 * 1024;

  bool hasGifMagic(const std::vector<std::uint8_t>& bytes) {
    return bytes.size() >= 6
        && bytes[0] == 'G'
        && bytes[1] == 'I'
        && bytes[2] == 'F'
        && bytes[3] == '8'
        && (bytes[4] == '7' || bytes[4] == '9')
        && bytes[5] == 'a';
  }

  // Center-square crop then downscale, mirroring loadImageFile's avatar options.
  std::vector<std::uint8_t> cropAndResize(
      const std::vector<std::uint8_t>& rgba, int width, int height, int targetSize, int& outWidth, int& outHeight
  ) {
    const int side = std::min(width, height);
    const int offsetX = (width - side) / 2;
    const int offsetY = (height - side) / 2;
    std::vector<std::uint8_t> cropped(static_cast<std::size_t>(side) * static_cast<std::size_t>(side) * 4U);
    for (int row = 0; row < side; ++row) {
      const auto srcRow = static_cast<std::size_t>(offsetY + row) * static_cast<std::size_t>(width) * 4U
          + static_cast<std::size_t>(offsetX) * 4U;
      const auto dstRow = static_cast<std::size_t>(row) * static_cast<std::size_t>(side) * 4U;
      std::copy_n(rgba.data() + srcRow, static_cast<std::size_t>(side) * 4U, cropped.data() + dstRow);
    }

    outWidth = side;
    outHeight = side;
    if (targetSize > 0) {
      const ImageExtent fitted = fitImageWithin(side, side, targetSize, targetSize);
      if (fitted.width != side || fitted.height != side) {
        auto resized = resizeToRgba(cropped.data(), side, side, ResizeSourceLayout::Rgba, fitted.width, fitted.height);
        if (!resized.empty()) {
          outWidth = fitted.width;
          outHeight = fitted.height;
          return resized;
        }
      }
    }
    return cropped;
  }

} // namespace

namespace shell {

  AnimatedAvatar::~AnimatedAvatar() { release(); }

  bool AnimatedAvatar::tryLoad(
      Renderer& renderer, Image& image, const std::string& path, int targetSize, RedrawCallback redraw
  ) {
    if (path.empty()) {
      release();
      return false;
    }

    if (m_attempted && path == m_path && targetSize == m_targetSize && &image == m_image) {
      m_renderer = &renderer;
      m_redraw = std::move(redraw);
      if (!m_frames.empty() && !m_timer.active()) {
        scheduleNextFrame();
      }
      return !m_frames.empty();
    }

    m_timer.stop();
    unloadFrames();
    m_path = path;
    m_targetSize = targetSize;
    m_image = &image;
    m_renderer = &renderer;
    m_redraw = std::move(redraw);
    m_currentFrame = 0;
    m_attempted = true;

    std::vector<std::uint8_t> bytes = FileUtils::readBinaryFile(path);
    if (!hasGifMagic(bytes)) {
      return false; // ordinary avatar formats keep the setSourceFile fallback, silently
    }

    auto decoded = codecs::decodeAnimatedGif(bytes.data(), bytes.size(), kMaxAvatarGifFrames, kMaxAvatarGifBytes);
    if (!decoded) {
      kLog.warn("avatar: failed to decode GIF \"{}\": {}", path, decoded.error());
      return false;
    }
    if (decoded->frames.size() <= 1 || decoded->width <= 0 || decoded->height <= 0) {
      return false; // single-frame GIF — the cheap setSourceFile path handles it
    }
    // Truncated GIFs still play their decoded prefix; those frames are fully composited.
    if (decoded->truncated) {
      kLog.warn("avatar: GIF \"{}\" truncated at {} frames (resource cap)", path, decoded->frames.size());
    }

    m_frames.reserve(decoded->frames.size());
    for (const auto& frame : decoded->frames) {
      int frameWidth = 0;
      int frameHeight = 0;
      const std::vector<std::uint8_t> pixels =
          cropAndResize(frame.rgba, decoded->width, decoded->height, targetSize, frameWidth, frameHeight);
      if (pixels.empty() || frameWidth <= 0 || frameHeight <= 0) {
        unloadFrames();
        return false;
      }
      TextureHandle handle =
          renderer.textureManager().loadFromRgba(pixels.data(), frameWidth, frameHeight, /*mipmap=*/false);
      if (handle.id == 0) {
        kLog.warn("avatar: GPU upload failed for GIF \"{}\"", path);
        unloadFrames();
        return false;
      }
      const auto duration =
          std::chrono::milliseconds(frame.durationMs == 0 ? 100 : static_cast<std::int64_t>(frame.durationMs));
      m_frames.push_back(Frame{handle, duration});
    }

    m_image->setExternalTexture(renderer, m_frames[0].handle);
    scheduleNextFrame();
    return true;
  }

  void AnimatedAvatar::release() {
    m_timer.stop();
    unloadFrames();
    m_path.clear();
    m_targetSize = 0;
    m_attempted = false;
    m_image = nullptr;
    m_renderer = nullptr;
    m_redraw = nullptr;
    m_currentFrame = 0;
  }

  void AnimatedAvatar::scheduleNextFrame() {
    if (m_frames.size() <= 1) {
      return;
    }
    auto delay = m_frames[m_currentFrame].duration;
    if (delay <= std::chrono::milliseconds(0)) {
      delay = std::chrono::milliseconds(100);
    }
    m_timer.start(delay, [this] { onFrameTimer(); });
  }

  void AnimatedAvatar::onFrameTimer() {
    if (m_frames.size() <= 1 || m_image == nullptr || m_renderer == nullptr) {
      return;
    }
    m_currentFrame = (m_currentFrame + 1) % m_frames.size();
    m_image->setExternalTexture(*m_renderer, m_frames[m_currentFrame].handle);
    if (m_redraw) {
      m_redraw();
    }
    scheduleNextFrame();
  }

  void AnimatedAvatar::unloadFrames() {
    if (m_renderer != nullptr) {
      for (auto& frame : m_frames) {
        m_renderer->textureManager().unload(frame.handle);
      }
    }
    m_frames.clear();
  }

} // namespace shell
