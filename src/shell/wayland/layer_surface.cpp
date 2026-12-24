#include "shell/wayland/layer_surface.h"

#include "core/log.h"
#include "ext-background-effect-v1-client-protocol.h"
#include "shell/wayland/background_effect_globals.h"
#include "shell/wayland/layer_shell.h"
#include "util/sys_utils.h"
#include "wayland/wayland_connection.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <utility>
#include <wayland-client-protocol.h>

namespace {

  constexpr Logger kLog("wayland");

  const zwlr_layer_surface_v1_listener kLayerSurfaceListener = {
      .configure = &LayerSurface::handleConfigure,
      .closed = &LayerSurface::handleClosed,
  };

  bool blurTraceEnabled() {
    static const bool enabled = SysUtils::isEnvFlagOn("NOCTALIA_BLUR_TRACE");
    return enabled;
  }

  void traceLayerCommit(const LayerSurface& surface, const LayerSurfaceConfig& config, std::string_view reason) {
    if (!blurTraceEnabled()) {
      return;
    }

    kLog.debug(
        "blur-trace layer-commit reason={} name={} wl={} requested={}x{} default={}x{} anchor={} margins={},{},{},{} "
        "exclusive={} layer={} keyboard={} prewarm_blur={}",
        reason, surface.debugName(), static_cast<const void*>(surface.wlSurface()), config.width, config.height,
        config.defaultWidth, config.defaultHeight, config.anchor, config.marginTop, config.marginRight,
        config.marginBottom, config.marginLeft, config.exclusiveZone, static_cast<std::uint32_t>(config.layer),
        static_cast<std::uint32_t>(config.keyboard), config.prewarmBlur
    );
  }

} // namespace

LayerShellLayer layerShellLayerFromConfig(std::string_view layer) {
  if (layer == "overlay") {
    return LayerShellLayer::Overlay;
  }
  if (layer == "top") {
    return LayerShellLayer::Top;
  }
  kLog.warn("invalid layer-shell layer '{}'; expected top or overlay", layer);
  return LayerShellLayer::Top;
}

LayerSurface::LayerSurface(WaylandConnection& connection, LayerSurfaceConfig config)
    : Surface(connection), m_layerShell(connection.extension<LayerShell>()),
      m_backgroundEffects(connection.extension<BackgroundEffectGlobals>()), m_config(std::move(config)) {
  setDebugName("layer:" + m_config.nameSpace);
}

LayerSurface::~LayerSurface() {
  m_layerShell.unregisterSurface(m_surface);
  m_connection.unregisterSurface(m_surface);
  if (m_layerSurface != nullptr) {
    zwlr_layer_surface_v1_destroy(m_layerSurface);
    m_layerSurface = nullptr;
  }
  if (m_backgroundEffect != nullptr) {
    ext_background_effect_surface_v1_destroy(m_backgroundEffect);
    m_backgroundEffect = nullptr;
  }
}

bool LayerSurface::initialize() {
  wl_output* output = nullptr;
  if (!m_connection.outputs().empty()) {
    output = m_connection.outputs().front().output;
  }
  return initialize(output);
}

bool LayerSurface::initialize(wl_output* output) {
  const WaylandOutput* wlOutput = m_connection.findOutputByWl(output);
  if (wlOutput == nullptr || !wlOutput->hasUsableGeometry()) {
    kLog.warn("layer surface skipped: no usable output");
    return false;
  }
  if (m_connection.compositor() == nullptr || m_connection.shm() == nullptr || m_layerShell.manager() == nullptr) {
    kLog.warn("layer surface skipped: missing compositor/shm/layer-shell globals");
    return false;
  }

  setConfiguredScaleNumerator(
      wlOutput->configuredScaleNumerator > 0 ? static_cast<std::uint32_t>(wlOutput->configuredScaleNumerator) : 1U
  );
  setBufferScale(wlOutput->scale);

  if (!createWlSurface()) {
    return false;
  }

  m_connection.registerSurfaceOutput(m_surface, output);

  m_layerSurface = zwlr_layer_shell_v1_get_layer_surface(
      m_layerShell.manager(), m_surface, output, static_cast<std::uint32_t>(m_config.layer), m_config.nameSpace.c_str()
  );
  if (m_layerSurface == nullptr) {
    throw std::runtime_error("failed to create layer surface");
  }

  if (zwlr_layer_surface_v1_add_listener(m_layerSurface, &kLayerSurfaceListener, this) != 0) {
    throw std::runtime_error("failed to add layer surface listener");
  }

  m_layerShell.registerSurface(*this);

  zwlr_layer_surface_v1_set_anchor(m_layerSurface, m_config.anchor);
  zwlr_layer_surface_v1_set_size(m_layerSurface, m_config.width, m_config.height);
  zwlr_layer_surface_v1_set_exclusive_zone(m_layerSurface, m_config.exclusiveZone);
  zwlr_layer_surface_v1_set_margin(
      m_layerSurface, m_config.marginTop, m_config.marginRight, m_config.marginBottom, m_config.marginLeft
  );
  zwlr_layer_surface_v1_set_keyboard_interactivity(m_layerSurface, static_cast<std::uint32_t>(m_config.keyboard));
  applyInputRegion();

  if (m_config.prewarmBlur) {
    prepareBlurEffect();
  }
  traceLayerCommit(*this, m_config, "initialize");
  wl_surface_commit(m_surface);

  setRunning(true);
  return true;
}

void LayerSurface::handleConfigure(
    void* data, zwlr_layer_surface_v1* layerSurface, std::uint32_t serial, std::uint32_t width, std::uint32_t height
) {
  auto* self = static_cast<LayerSurface*>(data);
  zwlr_layer_surface_v1_ack_configure(layerSurface, serial);

  self->onConfigure(
      (width == 0) ? self->m_config.defaultWidth : width, (height == 0) ? self->m_config.defaultHeight : height
  );
}

void LayerSurface::handleClosed(void* data, zwlr_layer_surface_v1* /*layerSurface*/) {
  auto* self = static_cast<LayerSurface*>(data);
  self->setRunning(false);
  if (self->m_closedCallback) {
    self->m_closedCallback();
  }
}

bool LayerSurface::prepareBlurEffect() {
  if (m_surface == nullptr) {
    traceEvent("blur-effect-skip-no-surface");
    return false;
  }
  if (!m_backgroundEffects.hasBlur()) {
    traceEvent("blur-effect-skip-no-protocol");
    return false;
  }
  if (m_backgroundEffect != nullptr) {
    return true;
  }

  auto* manager = m_backgroundEffects.manager();
  if (manager == nullptr) {
    traceEvent("blur-effect-skip-no-manager");
    return false;
  }
  m_backgroundEffect = ext_background_effect_manager_v1_get_background_effect(manager, m_surface);
  if (m_backgroundEffect == nullptr) {
    traceEvent("blur-effect-skip-create-failed");
    return false;
  }
  traceEvent("blur-effect-create");
  return true;
}

bool LayerSurface::regionIntersectsBounds(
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

void LayerSurface::setBlurRegion(const std::vector<InputRect>& rects) {
  if (!prepareBlurEffect()) {
    return;
  }

  // Hyprland renders a fully off-surface non-empty blur region as full-surface blur, so send null instead.
  const bool hasVisibleRegion = regionIntersectsBounds(rects, width(), height());
  wl_region* region = nullptr;
  if (hasVisibleRegion) {
    region = wl_compositor_create_region(m_connection.compositor());
    if (region == nullptr) {
      traceEvent("blur-set-skip-region-failed");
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
  traceRegionEvent(traceLabel, rects);
  ext_background_effect_surface_v1_set_blur_region(m_backgroundEffect, region);
  if (region != nullptr) {
    wl_region_destroy(region);
  }
}

void LayerSurface::releaseBlurEffect() {
  if (m_backgroundEffect == nullptr) {
    traceEvent("blur-clear-no-effect");
    return;
  }
  traceEvent("blur-clear-destroy");
  ext_background_effect_surface_v1_destroy(m_backgroundEffect);
  m_backgroundEffect = nullptr;
}

void LayerSurface::requestSize(std::uint32_t width, std::uint32_t height) {
  if (m_layerSurface == nullptr || m_surface == nullptr) {
    return;
  }

  std::uint32_t resolvedWidth = width;
  std::uint32_t resolvedHeight = height;
  if (resolvedWidth == 0) {
    const bool stretchWidth =
        (m_config.anchor & LayerShellAnchor::Left) != 0 && (m_config.anchor & LayerShellAnchor::Right) != 0;
    if (stretchWidth) {
      resolvedWidth = 0;
    } else if (m_config.width != 0) {
      resolvedWidth = m_config.width;
    } else if (Surface::width() != 0) {
      resolvedWidth = Surface::width();
    } else {
      resolvedWidth = std::max(m_config.defaultWidth, 1U);
    }
  }
  if (resolvedHeight == 0) {
    const bool stretchHeight =
        (m_config.anchor & LayerShellAnchor::Top) != 0 && (m_config.anchor & LayerShellAnchor::Bottom) != 0;
    if (stretchHeight) {
      resolvedHeight = 0;
    } else if (m_config.height != 0) {
      resolvedHeight = m_config.height;
    } else if (Surface::height() != 0) {
      resolvedHeight = Surface::height();
    } else {
      resolvedHeight = std::max(m_config.defaultHeight, 1U);
    }
  }

  if (resolvedWidth == m_config.width && resolvedHeight == m_config.height) {
    return;
  }

  m_config.width = resolvedWidth;
  m_config.height = resolvedHeight;
  if (resolvedWidth != 0) {
    m_config.defaultWidth = resolvedWidth;
  }
  if (resolvedHeight != 0) {
    m_config.defaultHeight = resolvedHeight;
  }
  zwlr_layer_surface_v1_set_size(m_layerSurface, resolvedWidth, resolvedHeight);
  traceLayerCommit(*this, m_config, "request-size");
  wl_surface_commit(m_surface);
}

void LayerSurface::setAnchorAndSize(std::uint32_t anchor, std::uint32_t width, std::uint32_t height) {
  if (m_config.anchor == anchor && m_config.width == width && m_config.height == height) {
    return;
  }
  m_config.anchor = anchor;
  m_config.width = width;
  m_config.height = height;
  if (width != 0) {
    m_config.defaultWidth = width;
  }
  if (height != 0) {
    m_config.defaultHeight = height;
  }
  if (m_layerSurface == nullptr || m_surface == nullptr) {
    return;
  }
  zwlr_layer_surface_v1_set_anchor(m_layerSurface, anchor);
  zwlr_layer_surface_v1_set_size(m_layerSurface, width, height);
  traceLayerCommit(*this, m_config, "set-anchor-size");
  wl_surface_commit(m_surface);
}

void LayerSurface::setLayer(LayerShellLayer layer) {
  if (m_config.layer == layer) {
    return;
  }
  m_config.layer = layer;
  if (m_layerSurface == nullptr || m_surface == nullptr) {
    return;
  }
  zwlr_layer_surface_v1_set_layer(m_layerSurface, static_cast<std::uint32_t>(layer));
  traceLayerCommit(*this, m_config, "set-layer");
  wl_surface_commit(m_surface);
}

void LayerSurface::setMargins(std::int32_t top, std::int32_t right, std::int32_t bottom, std::int32_t left) {
  if (m_config.marginTop == top
      && m_config.marginRight == right
      && m_config.marginBottom == bottom
      && m_config.marginLeft == left) {
    return;
  }
  m_config.marginTop = top;
  m_config.marginRight = right;
  m_config.marginBottom = bottom;
  m_config.marginLeft = left;
  if (m_layerSurface == nullptr || m_surface == nullptr) {
    return;
  }
  zwlr_layer_surface_v1_set_margin(m_layerSurface, top, right, bottom, left);
  traceLayerCommit(*this, m_config, "set-margins");
  wl_surface_commit(m_surface);
}

void LayerSurface::setExclusiveZone(std::int32_t exclusiveZone) {
  if (m_config.exclusiveZone == exclusiveZone) {
    return;
  }
  m_config.exclusiveZone = exclusiveZone;
  if (m_layerSurface == nullptr || m_surface == nullptr) {
    return;
  }
  zwlr_layer_surface_v1_set_exclusive_zone(m_layerSurface, exclusiveZone);
  traceLayerCommit(*this, m_config, "set-exclusive-zone");
  wl_surface_commit(m_surface);
}

void LayerSurface::setClosedCallback(std::function<void()> callback) { m_closedCallback = std::move(callback); }

void LayerSurface::setKeyboardInteractivity(LayerShellKeyboard mode) {
  if (m_config.keyboard == mode) {
    return;
  }
  m_config.keyboard = mode;
  if (m_layerSurface == nullptr || m_surface == nullptr) {
    return;
  }
  zwlr_layer_surface_v1_set_keyboard_interactivity(m_layerSurface, static_cast<std::uint32_t>(mode));
  traceLayerCommit(*this, m_config, "set-keyboard");
  wl_surface_commit(m_surface);
}

void LayerSurface::setClickThrough(bool clickThrough) {
  if (m_clickThrough == clickThrough) {
    return;
  }
  m_clickThrough = clickThrough;
  applyInputRegion();
  if (m_surface != nullptr) {
    traceLayerCommit(*this, m_config, "set-click-through");
    wl_surface_commit(m_surface);
  }
}

void LayerSurface::applyInputRegion() {
  if (m_surface == nullptr) {
    return;
  }

  if (m_clickThrough) {
    setInputRegion({});
    return;
  }

  wl_surface_set_input_region(m_surface, nullptr);
}
