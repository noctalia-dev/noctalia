#include "shell/backdrop/backdrop_surface.h"

#include "render/backend/render_backend.h"
#include "render/render_target.h"
#include "wayland/wayland_connection.h"

#include <stdexcept>
#include <wayland-client-protocol.h>

bool BackdropSurface::createWlSurface() {
  m_surface = wl_compositor_create_surface(m_connection.compositor());
  if (m_surface == nullptr) {
    return false;
  }

  initializeSurfaceScaleProtocol();

  if (m_shared == nullptr) {
    throw std::runtime_error("BackdropSurface requires a GlSharedContext");
  }
  m_wallpaperRenderer.bind(*m_shared, m_surface);
  if (auto* target = m_wallpaperRenderer.renderTarget(); target != nullptr) {
    target->setBeforePresent([this](std::uint32_t bufferWidth, std::uint32_t bufferHeight) {
      applyViewportSource(bufferWidth, bufferHeight);
    });
    target->setPresentFailed([this] { clearViewportSource(); });
  }
  return true;
}

void BackdropSurface::onConfigure(std::uint32_t width, std::uint32_t height) {
  const auto bw = bufferWidthFor(width);
  const auto bh = bufferHeightFor(height);

  m_bufW = bw;
  m_bufH = bh;

  m_wallpaperRenderer.resize(bw, bh, width, height);
  m_contentDirty = true;

  Surface::onConfigure(width, height);
}

void BackdropSurface::onScaleChanged() {
  if (width() == 0 || height() == 0) {
    return;
  }
  onConfigure(width(), height());
}

void BackdropSurface::render() {
  auto* backend = m_wallpaperRenderer.backend();
  if (m_surface == nullptr || backend == nullptr || !m_contentDirty || m_bufW == 0 || m_bufH == 0) {
    return;
  }

  m_wallpaperRenderer.makeCurrent();
  static constexpr int kBlurRounds = 3;
  const auto options = BackdropPostProcessOptions{
      .blurRadius = m_blurIntensity * 40.0F,
      .blurRounds = kBlurRounds,
      .tintColor = rgba(m_tintR, m_tintG, m_tintB, 1.0F),
      .tintIntensity = m_tintIntensity,
  };

  // The swapchain keeps the result, so no full-resolution framebuffer outlives the rebuild.
  const auto target = m_wallpaperRenderer.createFramebuffer(m_bufW, m_bufH);
  if (target == nullptr || !target->valid()) {
    return;
  }
  m_wallpaperRenderer.renderBackdropContent(*target, options);
  m_contentDirty = false;

  requestFrame();
  m_wallpaperRenderer.presentTexture(target->colorTexture());
}

void BackdropSurface::setBlurIntensity(float v) noexcept {
  if (m_blurIntensity == v) {
    return;
  }
  m_blurIntensity = v;
  m_contentDirty = true;
}

void BackdropSurface::setTintIntensity(float v) noexcept {
  if (m_tintIntensity == v) {
    return;
  }
  m_tintIntensity = v;
  m_contentDirty = true;
}

void BackdropSurface::setTintColor(float r, float g, float b) noexcept {
  if (m_tintR == r && m_tintG == g && m_tintB == b) {
    return;
  }
  m_tintR = r;
  m_tintG = g;
  m_tintB = b;
  m_contentDirty = true;
}

void BackdropSurface::setWallpaperState(TextureId tex, float imgW, float imgH, WallpaperFillMode fillMode) {
  m_wallpaperRenderer.setTransitionState(
      tex, {}, imgW, imgH, 0.0F, 0.0F, 0.0F, WallpaperTransition::Fade, fillMode, TransitionParams{}
  );
  m_contentDirty = true;
}

void BackdropSurface::onGpuResourcesInvalidated() {
  m_wallpaperRenderer.invalidateGpuResources();
  m_contentDirty = true;
  requestRedraw();
}

void BackdropSurface::prepareForGraphicsReset() noexcept { m_wallpaperRenderer.prepareForGraphicsReset(); }

void BackdropSurface::restoreAfterGraphicsReset() {
  if (m_shared == nullptr) {
    throw std::runtime_error("BackdropSurface requires a GlSharedContext");
  }
  m_wallpaperRenderer.restoreAfterGraphicsReset(*m_shared);
  m_contentDirty = true;
}

void BackdropSurface::finishGraphicsResetRecovery() noexcept { m_wallpaperRenderer.finishGraphicsResetRecovery(); }
