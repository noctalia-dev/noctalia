#pragma once

#include "core/timer_manager.h"
#include "render/core/texture_handle.h"

#include <chrono>
#include <cstddef>
#include <functional>
#include <string>
#include <vector>

class Image;
class Renderer;

// Plays a multi-frame GIF avatar on an Image via external textures. Non-GIF and
// single-frame sources fall back to the caller's normal setSourceFile path.
// tryLoad() is idempotent per (path, targetSize, image): repeat calls with the
// same key are no-ops whether the attempt succeeded or fell back, so hosts may
// invoke it on every sync/update.
namespace shell {

  class AnimatedAvatar {
  public:
    using RedrawCallback = std::function<void()>;

    AnimatedAvatar() = default;
    ~AnimatedAvatar();

    AnimatedAvatar(const AnimatedAvatar&) = delete;
    AnimatedAvatar& operator=(const AnimatedAvatar&) = delete;
    AnimatedAvatar(AnimatedAvatar&&) = delete;
    AnimatedAvatar& operator=(AnimatedAvatar&&) = delete;

    // Returns true when `image` now shows the animated frames managed here.
    bool tryLoad(Renderer& renderer, Image& image, const std::string& path, int targetSize, RedrawCallback redraw);
    // Stops playback, unloads frames, and forgets the attempted key. Hosts call
    // this when the bound Image goes away (e.g. panel onClose, before the scene
    // is destroyed); the destructor does the same.
    void release();
    void rebindRenderer(Renderer& renderer) { m_renderer = &renderer; }

  private:
    struct Frame {
      TextureHandle handle{};
      std::chrono::milliseconds duration{0};
    };

    void scheduleNextFrame();
    void onFrameTimer();
    void unloadFrames();

    std::vector<Frame> m_frames;
    std::size_t m_currentFrame = 0;
    Timer m_timer;
    Renderer* m_renderer = nullptr;
    Image* m_image = nullptr;
    RedrawCallback m_redraw;

    std::string m_path;
    int m_targetSize = 0;
    bool m_attempted = false;
  };

} // namespace shell
