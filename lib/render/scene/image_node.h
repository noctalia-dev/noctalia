#pragma once

#include "render/core/color.h"
#include "render/core/render_styles.h"
#include "render/core/texture_handle.h"
#include "render/scene/node.h"

#include <algorithm>
#include <cstdint>

enum class ImageFitMode : std::uint8_t {
  Stretch,
  Cover,
  Contain,
};

class ImageNode : public Node {
public:
  ImageNode() : Node(NodeType::Image) {}

  TextureId textureId() const noexcept { return m_textureId; }
  const Color& tint() const noexcept { return m_tint; }
  float radius() const noexcept { return m_radius; }
  float cornerSmoothing() const noexcept { return m_cornerSmoothing; }
  bool preserveCircularCaps() const noexcept { return m_preserveCircularCaps; }
  float saturation() const noexcept { return m_saturation; }
  const Color& borderColor() const noexcept { return m_borderColor; }
  float borderWidth() const noexcept { return m_borderWidth; }
  ImageFitMode fitMode() const noexcept { return m_fitMode; }
  const ImageScrim& scrim() const noexcept { return m_scrim; }
  bool monochromeTint() const noexcept { return m_monochromeTint; }
  bool alphaMaskTint() const noexcept { return m_alphaMaskTint; }
  int textureWidth() const noexcept { return m_textureWidth; }
  int textureHeight() const noexcept { return m_textureHeight; }

  void setTextureId(TextureId id) {
    if (m_textureId == id) {
      return;
    }
    m_textureId = id;
    markPaintDirty();
  }

  void setTint(const Color& tint) {
    if (m_tint == tint) {
      return;
    }
    m_tint = tint;
    markPaintDirty();
  }

  void setSaturation(float saturation) {
    saturation = std::clamp(saturation, 0.0F, 1.0F);
    if (m_saturation == saturation) {
      return;
    }
    m_saturation = saturation;
    markPaintDirty();
  }

  void setMonochromeTint(bool enabled) {
    if (m_monochromeTint == enabled) {
      return;
    }
    m_monochromeTint = enabled;
    markPaintDirty();
  }

  void setAlphaMaskTint(bool enabled) {
    if (m_alphaMaskTint == enabled) {
      return;
    }
    m_alphaMaskTint = enabled;
    markPaintDirty();
  }

  void setRadius(float radius) {
    if (m_radius == radius) {
      return;
    }
    m_radius = radius;
    markPaintDirty();
  }

  void setCornerSmoothing(float smoothing) {
    const float value = smoothing == kInheritCornerSmoothing ? smoothing : clampCornerSmoothing(smoothing);
    if (m_cornerSmoothing == value) {
      return;
    }
    m_cornerSmoothing = value;
    markPaintDirty();
  }

  void setPreserveCircularCaps(bool preserve) {
    if (m_preserveCircularCaps == preserve) {
      return;
    }
    m_preserveCircularCaps = preserve;
    markPaintDirty();
  }

  void setScrim(const ImageScrim& scrim) {
    if (m_scrim == scrim) {
      return;
    }
    m_scrim = scrim;
    markPaintDirty();
  }

  void setBorder(const Color& color, float width) {
    if (m_borderColor == color && m_borderWidth == width) {
      return;
    }
    m_borderColor = color;
    m_borderWidth = width;
    markPaintDirty();
  }

  void setFitMode(ImageFitMode mode) {
    if (m_fitMode == mode) {
      return;
    }
    m_fitMode = mode;
    markPaintDirty();
  }

  void setTextureSize(int width, int height) {
    if (m_textureWidth == width && m_textureHeight == height) {
      return;
    }
    m_textureWidth = width;
    m_textureHeight = height;
    markLayoutDirty();
  }

private:
  TextureId m_textureId;
  Color m_tint = {1.0F, 1.0F, 1.0F, 1.0F};
  float m_saturation = 1.0F;
  bool m_monochromeTint = false;
  bool m_alphaMaskTint = false;
  float m_radius = 0.0F;
  float m_cornerSmoothing = kInheritCornerSmoothing;
  bool m_preserveCircularCaps = true;
  Color m_borderColor = {0.0F, 0.0F, 0.0F, 0.0F};
  float m_borderWidth = 0.0F;
  ImageFitMode m_fitMode = ImageFitMode::Stretch;
  ImageScrim m_scrim{};
  int m_textureWidth = 0;
  int m_textureHeight = 0;
};
