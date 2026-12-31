#include "render/programs/image_program.h"

#include "render/core/render_math.h"
#include "render/core/texture_handle.h"
#include "render/programs/sdf_coverage_glsl.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

  constexpr char kVertexShaderSource[] = R"(
precision highp float;

attribute vec2 a_position;
attribute vec2 a_texcoord;
uniform vec2 u_surface_size;
uniform vec2 u_size;
uniform vec2 u_tex_size;
uniform int u_fit_mode;
uniform mat3 u_transform;
varying vec2 v_texcoord;
varying vec2 v_local;

vec2 to_ndc(vec2 pixel_pos) {
    vec2 normalized = pixel_pos / u_surface_size;
    return vec2(normalized.x * 2.0 - 1.0, 1.0 - normalized.y * 2.0);
}

void main() {
    vec2 local = a_position * u_size;
    vec3 pixel = u_transform * vec3(local, 1.0);

    vec2 scale = vec2(1.0);
    if (u_fit_mode != 0 && u_tex_size.x > 0.0 && u_tex_size.y > 0.0 && u_size.x > 0.0 && u_size.y > 0.0) {
        float rect_aspect = u_size.x / u_size.y;
        float tex_aspect = u_tex_size.x / u_tex_size.y;
        if (u_fit_mode == 1) { // Cover
            if (tex_aspect > rect_aspect) {
                scale.x = rect_aspect / tex_aspect;
            } else {
                scale.y = tex_aspect / rect_aspect;
            }
        } else { // Contain
            if (tex_aspect > rect_aspect) {
                scale.y = tex_aspect / rect_aspect;
            } else {
                scale.x = rect_aspect / tex_aspect;
            }
        }
    }
    vec2 offset = (vec2(1.0) - scale) * 0.5;
    v_texcoord = offset + a_texcoord * scale;
    v_local = local;
    gl_Position = vec4(to_ndc(pixel.xy), 0.0, 1.0);
}
)";

  constexpr std::string_view kFragmentShaderPrefix = R"(
precision highp float;

uniform sampler2D u_texture;
uniform vec4 u_tint;
uniform int u_monochrome;
uniform int u_alpha_mask;
uniform float u_opacity;
uniform float u_saturation;
uniform vec2 u_size;
uniform vec2 u_pixel_scale;
uniform float u_radius;
uniform float u_corner_smoothing;
uniform int u_preserve_circular_caps;
uniform vec4 u_border_color;
uniform float u_border_width;
uniform int u_axis_aligned;
uniform int u_scrim_enabled;
uniform vec2 u_scrim_direction;
uniform vec4 u_scrim_stops;
uniform vec4 u_scrim_color0;
uniform vec4 u_scrim_color1;
uniform vec4 u_scrim_color2;
uniform vec4 u_scrim_color3;
varying vec2 v_texcoord;
varying vec2 v_local;

vec3 convex_corner_sdf(vec2 q, float radius, float smoothing);
float corner_smoothing_for_radius(float radius, float max_radius, float smoothing, int preserve_circular_caps);

vec3 rounded_rect_sdf(vec2 centered, vec2 half_size, float radius) {
    vec2 s = vec2(centered.x < 0.0 ? -1.0 : 1.0, centered.y < 0.0 ? -1.0 : 1.0);
    vec2 q = abs(centered) - (half_size - vec2(radius));
    if (q.x > 0.0 && q.y > 0.0) {
        float smoothing = corner_smoothing_for_radius(radius, min(half_size.x, half_size.y), u_corner_smoothing, u_preserve_circular_caps);
        vec3 corner = convex_corner_sdf(q, radius, smoothing);
        return vec3(corner.x, s * corner.yz);
    }
    if (q.x > q.y) {
        return vec3(q.x - radius, s.x, 0.0);
    }
    return vec3(q.y - radius, 0.0, s.y);
}
)";

  constexpr std::string_view kFragmentShaderSuffix = R"(
float coverage_for(vec3 sdf) {
    if (u_axis_aligned == 1) {
        return square_coverage(sdf.x, sdf.yz);
    }
    return clamp(0.5 - sdf.x, 0.0, 1.0);
}

float scrim_segment_t(float position, float start, float end) {
    return clamp((position - start) / max(end - start, 0.0001), 0.0, 1.0);
}

vec4 scrim_fill(float position) {
    vec4 stops = clamp(u_scrim_stops, vec4(0.0), vec4(1.0));
    stops.y = max(stops.y, stops.x);
    stops.z = max(stops.z, stops.y);
    stops.w = max(stops.w, stops.z);

    if (position <= stops.y) {
        return mix(u_scrim_color0, u_scrim_color1, scrim_segment_t(position, stops.x, stops.y));
    }
    if (position <= stops.z) {
        return mix(u_scrim_color1, u_scrim_color2, scrim_segment_t(position, stops.y, stops.z));
    }
    return mix(u_scrim_color2, u_scrim_color3, scrim_segment_t(position, stops.z, stops.w));
}

void main() {
    float dev_scale = min(u_pixel_scale.x, u_pixel_scale.y);
    vec2 size_px = u_size * u_pixel_scale;
    vec2 local_px = v_local * u_pixel_scale;
    float radius = min(u_radius * dev_scale, min(size_px.x, size_px.y) * 0.5);
    vec2 centered = local_px - size_px * 0.5;
    vec3 outer_sdf = rounded_rect_sdf(centered, size_px * 0.5, radius);
    float outer_coverage = coverage_for(outer_sdf);
    if (outer_coverage <= 0.0) {
        discard;
    }

    vec2 sample_uv = clamp(v_texcoord, vec2(0.0), vec2(1.0));
    vec4 texel = texture2D(u_texture, sample_uv);
    if (v_texcoord.x < 0.0 || v_texcoord.x > 1.0 || v_texcoord.y < 0.0 || v_texcoord.y > 1.0) {
        texel = vec4(0.0);
    }
    vec4 fill;
    if (u_monochrome != 0) {
        float coverage = u_alpha_mask != 0 ? texel.a : dot(texel.rgb, vec3(0.299, 0.587, 0.114)) * texel.a;
        fill = vec4(u_tint.rgb, coverage * u_tint.a);
    } else {
        if (u_saturation != 1.0) {
            float luminance = dot(texel.rgb, vec3(0.2126, 0.7152, 0.0722));
            texel.rgb = mix(vec3(luminance), texel.rgb, u_saturation);
        }
        fill = texel * u_tint;
    }
    if (u_scrim_enabled == 1) {
        vec2 scrim_uv = clamp(v_local / max(u_size, vec2(1.0)), vec2(0.0), vec2(1.0));
        vec4 scrim = scrim_fill(clamp(dot(scrim_uv, u_scrim_direction), 0.0, 1.0));
        fill.rgb = mix(fill.rgb, scrim.rgb, clamp(scrim.a, 0.0, 1.0));
    }
    fill *= vec4(1.0, 1.0, 1.0, u_opacity);

    float border_width = u_border_width * dev_scale;
    if (border_width <= 0.0 || u_border_color.a <= 0.0) {
        float a = fill.a * outer_coverage;
        gl_FragColor = vec4(fill.rgb * a, a);
        return;
    }

    float eff_border_width = border_width;
    if (u_axis_aligned == 1) {
        float snapped_w = max(1.0, floor(border_width + 0.5));
        float curve_t = smoothstep(0.0, 0.18, min(abs(outer_sdf.y), abs(outer_sdf.z)));
        eff_border_width = mix(snapped_w, max(snapped_w, border_width), curve_t);
    }

    vec2 raw_inner_half = size_px * 0.5 - vec2(eff_border_width);
    float inner_coverage = 0.0;
    if (raw_inner_half.x > 0.0 && raw_inner_half.y > 0.0) {
        float inner_radius = max(radius - eff_border_width, 0.0);
        vec3 inner_sdf = rounded_rect_sdf(centered, raw_inner_half, inner_radius);
        inner_coverage = coverage_for(inner_sdf);
    }
    float fill_cov = min(inner_coverage, outer_coverage);
    float ring_cov = max(outer_coverage - fill_cov, 0.0);

    float w_b = u_border_color.a * u_opacity * ring_cov;
    float w_f = fill.a * fill_cov;
    float out_a = w_b + w_f;
    if (out_a <= 0.0) {
        discard;
    }
    vec3 out_srgb;
    if (w_b <= 0.0) {
        out_srgb = fill.rgb;
    } else if (w_f <= 0.0) {
        out_srgb = u_border_color.rgb;
    } else {
        float t = w_f / out_a;
        out_srgb = linear_to_srgb(mix(srgb_to_linear(u_border_color.rgb), srgb_to_linear(fill.rgb), t));
    }
    gl_FragColor = vec4(out_srgb * out_a, out_a);
}
)";

} // namespace

void ImageProgram::ensureInitialized() {
  if (m_program.isValid()) {
    return;
  }

  std::string fragmentSource;
  fragmentSource.reserve(
      kFragmentShaderPrefix.size()
      + render::glsl::kConvexCornerDistanceSource.size()
      + render::glsl::kSquareCoverageSource.size()
      + render::glsl::kSrgbTransferSource.size()
      + kFragmentShaderSuffix.size()
  );
  fragmentSource.append(kFragmentShaderPrefix);
  fragmentSource.append(render::glsl::kConvexCornerDistanceSource);
  fragmentSource.append(render::glsl::kSquareCoverageSource);
  fragmentSource.append(render::glsl::kSrgbTransferSource);
  fragmentSource.append(kFragmentShaderSuffix);
  m_program.create(kVertexShaderSource, fragmentSource.c_str());
  m_positionLocation = glGetAttribLocation(m_program.id(), "a_position");
  m_texCoordLocation = glGetAttribLocation(m_program.id(), "a_texcoord");
  m_surfaceSizeLocation = glGetUniformLocation(m_program.id(), "u_surface_size");
  m_rectLocation = glGetUniformLocation(m_program.id(), "u_size");
  m_pixelScaleLocation = glGetUniformLocation(m_program.id(), "u_pixel_scale");
  m_tintLocation = glGetUniformLocation(m_program.id(), "u_tint");
  m_monochromeLocation = glGetUniformLocation(m_program.id(), "u_monochrome");
  m_alphaMaskLocation = glGetUniformLocation(m_program.id(), "u_alpha_mask");
  m_opacityLocation = glGetUniformLocation(m_program.id(), "u_opacity");
  m_saturationLocation = glGetUniformLocation(m_program.id(), "u_saturation");
  m_radiusLocation = glGetUniformLocation(m_program.id(), "u_radius");
  m_cornerSmoothingLocation = glGetUniformLocation(m_program.id(), "u_corner_smoothing");
  m_preserveCircularCapsLocation = glGetUniformLocation(m_program.id(), "u_preserve_circular_caps");
  m_borderColorLocation = glGetUniformLocation(m_program.id(), "u_border_color");
  m_borderWidthLocation = glGetUniformLocation(m_program.id(), "u_border_width");
  m_axisAlignedLocation = glGetUniformLocation(m_program.id(), "u_axis_aligned");
  m_texSizeLocation = glGetUniformLocation(m_program.id(), "u_tex_size");
  m_fitModeLocation = glGetUniformLocation(m_program.id(), "u_fit_mode");
  m_samplerLocation = glGetUniformLocation(m_program.id(), "u_texture");
  m_transformLocation = glGetUniformLocation(m_program.id(), "u_transform");
  m_scrimEnabledLocation = glGetUniformLocation(m_program.id(), "u_scrim_enabled");
  m_scrimDirectionLocation = glGetUniformLocation(m_program.id(), "u_scrim_direction");
  m_scrimStopsLocation = glGetUniformLocation(m_program.id(), "u_scrim_stops");
  m_scrimColor0Location = glGetUniformLocation(m_program.id(), "u_scrim_color0");
  m_scrimColor1Location = glGetUniformLocation(m_program.id(), "u_scrim_color1");
  m_scrimColor2Location = glGetUniformLocation(m_program.id(), "u_scrim_color2");
  m_scrimColor3Location = glGetUniformLocation(m_program.id(), "u_scrim_color3");

  if (m_positionLocation < 0
      || m_texCoordLocation < 0
      || m_surfaceSizeLocation < 0
      || m_rectLocation < 0
      || m_pixelScaleLocation < 0
      || m_tintLocation < 0
      || m_monochromeLocation < 0
      || m_alphaMaskLocation < 0
      || m_opacityLocation < 0
      || m_saturationLocation < 0
      || m_radiusLocation < 0
      || m_cornerSmoothingLocation < 0
      || m_preserveCircularCapsLocation < 0
      || m_borderColorLocation < 0
      || m_borderWidthLocation < 0
      || m_axisAlignedLocation < 0
      || m_texSizeLocation < 0
      || m_fitModeLocation < 0
      || m_samplerLocation < 0
      || m_transformLocation < 0
      || m_scrimEnabledLocation < 0
      || m_scrimDirectionLocation < 0
      || m_scrimStopsLocation < 0
      || m_scrimColor0Location < 0
      || m_scrimColor1Location < 0
      || m_scrimColor2Location < 0
      || m_scrimColor3Location < 0) {
    throw std::runtime_error("failed to query image shader locations");
  }
}

void ImageProgram::destroy() {
  m_program.destroy();
  m_positionLocation = -1;
  m_texCoordLocation = -1;
  m_surfaceSizeLocation = -1;
  m_rectLocation = -1;
  m_pixelScaleLocation = -1;
  m_tintLocation = -1;
  m_monochromeLocation = -1;
  m_alphaMaskLocation = -1;
  m_opacityLocation = -1;
  m_saturationLocation = -1;
  m_radiusLocation = -1;
  m_cornerSmoothingLocation = -1;
  m_preserveCircularCapsLocation = -1;
  m_borderColorLocation = -1;
  m_borderWidthLocation = -1;
  m_axisAlignedLocation = -1;
  m_texSizeLocation = -1;
  m_fitModeLocation = -1;
  m_samplerLocation = -1;
  m_transformLocation = -1;
  m_scrimEnabledLocation = -1;
  m_scrimDirectionLocation = -1;
  m_scrimStopsLocation = -1;
  m_scrimColor0Location = -1;
  m_scrimColor1Location = -1;
  m_scrimColor2Location = -1;
  m_scrimColor3Location = -1;
}

void ImageProgram::abandon() noexcept { m_program.abandon(); }

void ImageProgram::draw(
    TextureId texture, float surfaceWidth, float surfaceHeight, std::uint32_t viewportWidth,
    std::uint32_t viewportHeight, float width, float height, const Color& tint, bool monochromeTint, bool alphaMaskTint,
    float opacity, float radius, const Color& borderColor, float borderWidth, int fitMode, float textureWidth,
    float textureHeight, const Mat3& transform, const ImageScrim& scrim, float saturation, float cornerSmoothing,
    bool preserveCircularCaps
) const {
  if (!m_program.isValid() || texture == 0 || width <= 0.0F || height <= 0.0F) {
    return;
  }

  const float sx = surfaceWidth > 0.0F && viewportWidth > 0U ? static_cast<float>(viewportWidth) / surfaceWidth : 1.0F;
  const float sy =
      surfaceHeight > 0.0F && viewportHeight > 0U ? static_cast<float>(viewportHeight) / surfaceHeight : 1.0F;
  const float px = std::max(1e-4F, std::hypot(sx * transform.m[0], sy * transform.m[1]));
  const float py = std::max(1e-4F, std::hypot(sx * transform.m[3], sy * transform.m[4]));

  Mat3 drawTransform = transform;
  float drawWidth = width;
  float drawHeight = height;
  const float drawBorderWidth = std::max(0.0F, borderWidth);
  const bool snapUnitAligned = isUnitAxisAligned(transform);
  if (snapUnitAligned) {
    const float origTx = transform.m[6];
    const float origTy = transform.m[7];
    const float signX = transform.m[0] < 0.0F ? -1.0F : 1.0F;
    const float signY = transform.m[4] < 0.0F ? -1.0F : 1.0F;
    drawTransform.m[6] = std::round(origTx * sx) / sx;
    drawTransform.m[7] = std::round(origTy * sy) / sy;
    drawWidth = snapSpanToBufferPixels(origTx, width, signX, sx);
    drawHeight = snapSpanToBufferPixels(origTy, height, signY, sy);
  }

  const std::array<GLfloat, 12> positions = {
      0.0F, 0.0F, 1.0F, 0.0F, 0.0F, 1.0F, 0.0F, 1.0F, 1.0F, 0.0F, 1.0F, 1.0F,
  };

  const std::array<GLfloat, 12> texcoords = {
      0.0F, 0.0F, 1.0F, 0.0F, 0.0F, 1.0F, 0.0F, 1.0F, 1.0F, 0.0F, 1.0F, 1.0F,
  };

  glUseProgram(m_program.id());
  glUniform2f(m_surfaceSizeLocation, surfaceWidth, surfaceHeight);
  glUniform2f(m_rectLocation, drawWidth, drawHeight);
  glUniform2f(m_pixelScaleLocation, px, py);
  glUniform4f(m_tintLocation, tint.r, tint.g, tint.b, tint.a);
  glUniform1i(m_monochromeLocation, monochromeTint ? 1 : 0);
  glUniform1i(m_alphaMaskLocation, alphaMaskTint ? 1 : 0);
  glUniform1f(m_opacityLocation, opacity);
  glUniform1f(m_saturationLocation, saturation);
  glUniform1f(m_radiusLocation, std::max(0.0F, radius));
  glUniform1f(m_cornerSmoothingLocation, clampCornerSmoothing(cornerSmoothing));
  glUniform1i(m_preserveCircularCapsLocation, preserveCircularCaps ? 1 : 0);
  glUniform4f(m_borderColorLocation, borderColor.r, borderColor.g, borderColor.b, borderColor.a);
  glUniform1f(m_borderWidthLocation, drawBorderWidth);
  glUniform1i(m_axisAlignedLocation, snapUnitAligned ? 1 : 0);
  glUniform2f(m_texSizeLocation, textureWidth, textureHeight);
  glUniform1i(m_fitModeLocation, fitMode);
  glUniformMatrix3fv(m_transformLocation, 1, GL_FALSE, drawTransform.m.data());
  glUniform1i(m_scrimEnabledLocation, scrim.enabled ? 1 : 0);
  glUniform2f(
      m_scrimDirectionLocation, scrim.direction == GradientDirection::Horizontal ? 1.0F : 0.0F,
      scrim.direction == GradientDirection::Vertical ? 1.0F : 0.0F
  );
  const auto& scrim0 = scrim.stops[0];
  const auto& scrim1 = scrim.stops[1];
  const auto& scrim2 = scrim.stops[2];
  const auto& scrim3 = scrim.stops[3];
  glUniform4f(m_scrimStopsLocation, scrim0.position, scrim1.position, scrim2.position, scrim3.position);
  glUniform4f(m_scrimColor0Location, scrim0.color.r, scrim0.color.g, scrim0.color.b, scrim0.color.a);
  glUniform4f(m_scrimColor1Location, scrim1.color.r, scrim1.color.g, scrim1.color.b, scrim1.color.a);
  glUniform4f(m_scrimColor2Location, scrim2.color.r, scrim2.color.g, scrim2.color.b, scrim2.color.a);
  glUniform4f(m_scrimColor3Location, scrim3.color.r, scrim3.color.g, scrim3.color.b, scrim3.color.a);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(texture.value()));
  glUniform1i(m_samplerLocation, 0);
  const auto posAttr = static_cast<GLuint>(m_positionLocation);
  const auto texAttr = static_cast<GLuint>(m_texCoordLocation);
  glVertexAttribPointer(posAttr, 2, GL_FLOAT, GL_FALSE, 0, positions.data());
  glVertexAttribPointer(texAttr, 2, GL_FLOAT, GL_FALSE, 0, texcoords.data());
  glEnableVertexAttribArray(posAttr);
  glEnableVertexAttribArray(texAttr);
  glDrawArrays(GL_TRIANGLES, 0, 6);
  glDisableVertexAttribArray(posAttr);
  glDisableVertexAttribArray(texAttr);
}
