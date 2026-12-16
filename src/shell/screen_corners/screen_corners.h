#pragma once

#include "compositors/compositor_corner_style.h"
#include "shell/wayland/layer_surface.h"

#include <cstdint>
#include <memory>
#include <vector>

class CompositorPlatform;
class ConfigService;
class RenderContext;
class WaylandConnection;

class ScreenCorners {
public:
  ScreenCorners() = default;
  ~ScreenCorners() = default;

  ScreenCorners(const ScreenCorners&) = delete;
  ScreenCorners& operator=(const ScreenCorners&) = delete;

  void initialize(CompositorPlatform& compositorPlatform, ConfigService* config, RenderContext* renderContext);
  void onOutputChange();
  void onConfigReload();
  void onCompositorCornerStyleChanged();
  void requestRedraw();

private:
  struct Corner {
    std::unique_ptr<LayerSurface> surface;
    std::unique_ptr<Node> sceneRoot;
    std::uint32_t builtWidth = 0;
    std::uint32_t builtHeight = 0;
    float builtExponent = compositors::kDefaultScreenCornerExponent;
    float builtExtent = 0.0F;
    float builtEdgeBiasPx = 0.0F;
  };

  struct OutputInstance {
    wl_output* output = nullptr;
    Corner corners[4];
  };

  void ensureSurfaces();
  void destroySurfaces();
  void buildCornerScene(
      Corner& corner, std::uint32_t width, std::uint32_t height, int cornerIndex, float exponent, float extent,
      float edgeBiasPx
  );
  void syncCornerStyleTracking(bool enabled, bool alignWithCompositor);

  WaylandConnection* m_wayland = nullptr;
  ConfigService* m_config = nullptr;
  RenderContext* m_renderContext = nullptr;
  CompositorPlatform* m_compositorPlatform = nullptr;
  bool m_lastEnabled = false;
  std::int32_t m_lastSize = 0;
  bool m_lastAlignWithCompositor = false;
  std::size_t m_lastEligibleOutputCount = 0;
  std::vector<std::unique_ptr<OutputInstance>> m_instances;
};
