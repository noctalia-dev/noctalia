#pragma once

#include "shell/bar/widget.h"
#include "ui/palette.h"

#include <cstdint>

class AudioVisualizer;
class PipeWireSpectrum;

class AudioVisualizerWidget : public Widget {
public:
  struct Options {
    int width = 56;
    int bands = 16;
    bool mirrored = true;
    bool reversed = false;
    bool centered = true;
    bool flip = false;
    bool wave = false;
    bool showWhenIdle = false;
    ColorSpec color1 = colorSpecFromRole(ColorRole::Primary);
    ColorSpec color2 = colorSpecFromRole(ColorRole::Primary);
  };

  AudioVisualizerWidget(PipeWireSpectrum* spectrum, Options options);
  ~AudioVisualizerWidget() override;

  void create() override;
  void onFrameTick(float deltaMs) override;
  bool needsFrameTick() const override;

private:
  void doLayout(Renderer& renderer, float containerWidth, float containerHeight) override;
  void doUpdate(Renderer& renderer) override;
  void syncSpectrum();
  bool shouldBeVisible() const;
  bool applyVisibility();
  void cancelVisibilityAnimation();
  void setVisibilityCollapsed(bool collapsed);
  void startOpacityAnimation(float targetOpacity, bool collapseOnComplete);

  PipeWireSpectrum* m_spectrum = nullptr;
  float m_width = 56.0F;
  int m_bands = 16;
  bool m_mirrored = false;
  bool m_reversed = false;
  bool m_centered = true;
  bool m_flip = false;
  bool m_wave = false;
  bool m_showWhenIdle = false;
  ColorSpec m_color1 = colorSpecFromRole(ColorRole::Primary);
  ColorSpec m_color2 = colorSpecFromRole(ColorRole::Primary);
  std::uint64_t m_listenerId = 0;
  AudioVisualizer* m_visualizer = nullptr;
  bool m_pendingSpectrumUpdate = false;
  bool m_visible = true;
  bool m_visibilityInitialized = false;
  bool m_fadingOut = false;
  std::uint32_t m_visibilityAnimId = 0;
};
