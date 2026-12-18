#include "shell/wayland/background_effect_surface.h"

#include "ext-background-effect-v1-client-protocol.h"
#include "shell/wayland/background_effect_globals.h"
#include "wayland/surface.h"
#include "wayland/wayland_connection.h"

#include <algorithm>
#include <wayland-client-protocol.h>

BackgroundEffectSurface::BackgroundEffectSurface(WaylandConnection& connection, const Surface& surface)
    : m_connection(connection), m_backgroundEffects(connection.extension<BackgroundEffectGlobals>()),
      m_surface(surface) {}

BackgroundEffectSurface::~BackgroundEffectSurface() {
  if (m_effect != nullptr) {
    ext_background_effect_surface_v1_destroy(m_effect);
    m_effect = nullptr;
  }
}

bool BackgroundEffectSurface::prepare() {
  wl_surface* wlSurface = m_surface.wlSurface();
  if (wlSurface == nullptr) {
    m_surface.traceEvent("blur-effect-skip-no-surface");
    return false;
  }
  if (!m_backgroundEffects.hasBlur()) {
    m_surface.traceEvent("blur-effect-skip-no-protocol");
    return false;
  }
  if (m_effect != nullptr) {
    return true;
  }

  auto* manager = m_backgroundEffects.manager();
  if (manager == nullptr) {
    m_surface.traceEvent("blur-effect-skip-no-manager");
    return false;
  }
  m_effect = ext_background_effect_manager_v1_get_background_effect(manager, wlSurface);
  if (m_effect == nullptr) {
    m_surface.traceEvent("blur-effect-skip-create-failed");
    return false;
  }
  m_surface.traceEvent("blur-effect-create");
  return true;
}

bool BackgroundEffectSurface::regionIntersectsBounds(
    const std::vector<InputRect>& rects, std::uint32_t width, std::uint32_t height
) {
  if (width == 0 || height == 0) {
    return false;
  }
  return std::ranges::any_of(rects, [&](const auto& r) {
    const std::int64_t right = static_cast<std::int64_t>(r.x) + r.width;
    const std::int64_t bottom = static_cast<std::int64_t>(r.y) + r.height;
    return r.width > 0
        && r.height > 0
        && right > 0
        && bottom > 0
        && static_cast<std::int64_t>(r.x) < width
        && static_cast<std::int64_t>(r.y) < height;
  });
}

void BackgroundEffectSurface::setBlurRegion(const std::vector<InputRect>& rects) {
  if (!prepare()) {
    return;
  }

  // Hyprland renders a fully off-surface non-empty blur region as full-surface blur, so send null instead.
  const bool hasVisibleRegion = regionIntersectsBounds(rects, m_surface.width(), m_surface.height());
  wl_region* region = nullptr;
  if (hasVisibleRegion) {
    region = wl_compositor_create_region(m_connection.compositor());
    if (region == nullptr) {
      m_surface.traceEvent("blur-set-skip-region-failed");
      return;
    }
    for (const auto& r : rects) {
      wl_region_add(region, r.x, r.y, r.width, r.height);
    }
  }
  const char* traceLabel = "blur-set";
  if (!hasVisibleRegion) {
    traceLabel = rects.empty() ? "blur-set-empty" : "blur-set-offsurface";
  }
  m_surface.traceRegionEvent(traceLabel, rects);
  ext_background_effect_surface_v1_set_blur_region(m_effect, region);
  if (region != nullptr) {
    wl_region_destroy(region);
  }
}

void BackgroundEffectSurface::release() {
  if (m_effect == nullptr) {
    m_surface.traceEvent("blur-clear-no-effect");
    return;
  }
  m_surface.traceEvent("blur-clear-destroy");
  ext_background_effect_surface_v1_destroy(m_effect);
  m_effect = nullptr;
}
