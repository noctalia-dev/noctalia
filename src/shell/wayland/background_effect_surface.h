#pragma once

#include <cstdint>
#include <vector>

class BackgroundEffectGlobals;
class Surface;
class WaylandConnection;
struct InputRect;
struct ext_background_effect_surface_v1;

// Compositor blur (ext-background-effect-v1) behind one shell-owned surface. LayerSurface owns one for itself; any
// other surface role, such as an xdg popup, keeps one beside its surface. Destroy it before that surface.
class BackgroundEffectSurface final {
public:
  BackgroundEffectSurface(WaylandConnection& connection, const Surface& surface);
  ~BackgroundEffectSurface();

  BackgroundEffectSurface(const BackgroundEffectSurface&) = delete;
  BackgroundEffectSurface& operator=(const BackgroundEffectSurface&) = delete;

  // Creates the effect object ahead of the first region. False when the compositor has no blur or the surface has no
  // wl_surface yet.
  bool prepare();
  // Asks the compositor to blur what lies behind rects (surface-local) from the surface's next commit, when it
  // supports blur. Empty rects mean no blur while the shell keeps owning it, so compositor blur rules stay out.
  void setBlurRegion(const std::vector<InputRect>& rects);
  // Gives blur back to the compositor: its blur rules apply to the surface again. Only for compositor blur turned off.
  void release();
  // True when any rect covers at least one pixel of a `width` x `height` surface.
  // Rects are surface-local, so they may legitimately sit partly or fully outside.
  static bool regionIntersectsBounds(const std::vector<InputRect>& rects, std::uint32_t width, std::uint32_t height);

private:
  WaylandConnection& m_connection;
  BackgroundEffectGlobals& m_backgroundEffects;
  const Surface& m_surface;
  ext_background_effect_surface_v1* m_effect = nullptr;
};
