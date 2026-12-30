#pragma once

#include "render/core/color.h"
#include "render/core/mat3.h"
#include "render/core/render_styles.h"
#include "render/core/shader_program.h"

#include <GLES2/gl2.h>
#include <cstdint>

class TextureId;

class ImageProgram {
public:
  ImageProgram() = default;
  ~ImageProgram() = default;

  ImageProgram(const ImageProgram&) = delete;
  ImageProgram& operator=(const ImageProgram&) = delete;

  void ensureInitialized();
  void destroy();
  void abandon() noexcept;

  void draw(
      TextureId texture, float surfaceWidth, float surfaceHeight, std::uint32_t viewportWidth,
      std::uint32_t viewportHeight, float width, float height, const Color& tint, bool monochromeTint,
      bool alphaMaskTint, float opacity, float radius = 0.0F, const Color& borderColor = {0.0F, 0.0F, 0.0F, 0.0F},
      float borderWidth = 0.0F, int fitMode = 0, float textureWidth = 0.0F, float textureHeight = 0.0F,
      const Mat3& transform = Mat3::identity(), const ImageScrim& scrim = {}, float saturation = 1.0F,
      float cornerSmoothing = 0.0F, bool preserveCircularCaps = true
  ) const;

private:
  ShaderProgram m_program;
  GLint m_positionLocation = -1;
  GLint m_texCoordLocation = -1;
  GLint m_surfaceSizeLocation = -1;
  GLint m_rectLocation = -1;
  GLint m_pixelScaleLocation = -1;
  GLint m_tintLocation = -1;
  GLint m_opacityLocation = -1;
  GLint m_saturationLocation = -1;
  GLint m_radiusLocation = -1;
  GLint m_cornerSmoothingLocation = -1;
  GLint m_preserveCircularCapsLocation = -1;
  GLint m_borderColorLocation = -1;
  GLint m_borderWidthLocation = -1;
  GLint m_axisAlignedLocation = -1;
  GLint m_texSizeLocation = -1;
  GLint m_fitModeLocation = -1;
  GLint m_samplerLocation = -1;
  GLint m_transformLocation = -1;
  GLint m_monochromeLocation = -1;
  GLint m_alphaMaskLocation = -1;
  GLint m_scrimEnabledLocation = -1;
  GLint m_scrimDirectionLocation = -1;
  GLint m_scrimStopsLocation = -1;
  GLint m_scrimColor0Location = -1;
  GLint m_scrimColor1Location = -1;
  GLint m_scrimColor2Location = -1;
  GLint m_scrimColor3Location = -1;
};
