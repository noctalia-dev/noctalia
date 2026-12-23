#include "render/programs/spinner_program.h"

#include "render/core/render_styles.h"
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
uniform vec2 u_surface_size;
uniform vec2 u_quad_size;
uniform vec2 u_rect_origin;
uniform vec2 u_rect_size;
uniform mat3 u_transform;
varying vec2 v_pixel;

vec2 to_ndc(vec2 pixel_pos) {
    vec2 normalized = pixel_pos / u_surface_size;
    return vec2(normalized.x * 2.0 - 1.0, 1.0 - normalized.y * 2.0);
}

void main() {
    vec2 local = a_position * u_quad_size;
    vec3 pixel = u_transform * vec3(local, 1.0);
    v_pixel = local - u_rect_origin;
    gl_Position = vec4(to_ndc(pixel.xy), 0.0, 1.0);
}
)";

  constexpr std::string_view kFragmentShaderPrefix = R"(
precision highp float;

uniform vec2 u_rect_size;
uniform vec2 u_pixel_scale;
uniform mat3 u_transform;
uniform vec4 u_color;
uniform float u_thickness;
varying vec2 v_pixel;

const float PI = 3.14159265359;
const float TWO_PI = 2.0 * PI;
)";

  constexpr std::string_view kFragmentShaderSuffix = R"(
vec2 screen_normal(vec2 n) {
    vec2 sn = u_transform[0].xy * n.x + u_transform[1].xy * n.y;
    float l = length(sn);
    return l > 1e-4 ? sn / l : n;
}

void main() {
    float dev_scale = 0.5 * (u_pixel_scale.x + u_pixel_scale.y);
    vec2 rect_size = u_rect_size * dev_scale;
    vec2 center = rect_size * 0.5;
    float strokeWidth = max(u_thickness * dev_scale, 1.0);
    float radius = max(min(rect_size.x, rect_size.y) * 0.5 - strokeWidth * 0.5, strokeWidth * 0.5);
    vec2 p = v_pixel * dev_scale - center;
    float dist = length(p);
    vec2 radial_n = screen_normal(dist > 1e-4 ? p / dist : vec2(1.0, 0.0));

    float outerCov = square_coverage(dist - (radius + strokeWidth * 0.5), radial_n);
    float innerCov = square_coverage(dist - max(radius - strokeWidth * 0.5, 0.0), radial_n);
    float ringMask = max(outerCov - innerCov, 0.0);

    // A faint track anchors the motion while the comet trail brightens toward its head.
    float theta = atan(p.y, p.x);
    float travel = mod(-theta + TWO_PI, TWO_PI);
    float trailLength = PI * 1.48;
    float angularAa = 0.5 / max(radius, 1.0);
    float trailMask = 1.0 - smoothstep(trailLength - angularAa, trailLength + angularAa, travel);
    float trailProgress = clamp(1.0 - travel / trailLength, 0.0, 1.0);
    float trailOpacity = mix(0.08, 0.88, pow(trailProgress, 0.72));
    float coverage = ringMask * (0.12 + 0.88 * trailMask * trailOpacity);

    // The circular cap and restrained halo make the leading edge read as a moving point
    // instead of the square-cut end of a rotating ring.
    vec2 head = vec2(radius, 0.0);
    vec2 headVec = p - head;
    float headDistance = length(headVec);
    vec2 head_n = screen_normal(headDistance > 1e-4 ? headVec / headDistance : vec2(1.0, 0.0));
    float headMask = square_coverage(headDistance - strokeWidth * 0.5, head_n);
    float halo = (1.0 - smoothstep(strokeWidth * 0.45, strokeWidth * 2.1 + 1.0, headDistance)) * 0.24;
    coverage = 1.0 - (1.0 - coverage) * (1.0 - headMask);
    coverage = 1.0 - (1.0 - coverage) * (1.0 - halo);

    float alpha = clamp(coverage, 0.0, 1.0) * u_color.a;
    if (alpha <= 0.0) {
        discard;
    }

    vec3 litColor = mix(u_color.rgb, vec3(1.0), headMask * 0.14);
    gl_FragColor = vec4(litColor * alpha, alpha);
}
)";

} // namespace

void SpinnerProgram::ensureInitialized() {
  if (m_program.isValid()) {
    return;
  }

  std::string fragmentSource;
  fragmentSource.reserve(
      kFragmentShaderPrefix.size() + render::glsl::kSquareCoverageSource.size() + kFragmentShaderSuffix.size()
  );
  fragmentSource.append(kFragmentShaderPrefix);
  fragmentSource.append(render::glsl::kSquareCoverageSource);
  fragmentSource.append(kFragmentShaderSuffix);
  m_program.create(kVertexShaderSource, fragmentSource.c_str());
  m_positionLocation = glGetAttribLocation(m_program.id(), "a_position");
  m_surfaceSizeLocation = glGetUniformLocation(m_program.id(), "u_surface_size");
  m_quadSizeLocation = glGetUniformLocation(m_program.id(), "u_quad_size");
  m_rectOriginLocation = glGetUniformLocation(m_program.id(), "u_rect_origin");
  m_rectSizeLocation = glGetUniformLocation(m_program.id(), "u_rect_size");
  m_pixelScaleLocation = glGetUniformLocation(m_program.id(), "u_pixel_scale");
  m_colorLocation = glGetUniformLocation(m_program.id(), "u_color");
  m_thicknessLocation = glGetUniformLocation(m_program.id(), "u_thickness");
  m_transformLocation = glGetUniformLocation(m_program.id(), "u_transform");

  if (m_positionLocation < 0
      || m_surfaceSizeLocation < 0
      || m_quadSizeLocation < 0
      || m_rectOriginLocation < 0
      || m_rectSizeLocation < 0
      || m_pixelScaleLocation < 0
      || m_colorLocation < 0
      || m_thicknessLocation < 0
      || m_transformLocation < 0) {
    throw std::runtime_error("failed to query spinner shader locations");
  }
}

void SpinnerProgram::destroy() {
  m_program.destroy();
  m_positionLocation = -1;
  m_surfaceSizeLocation = -1;
  m_quadSizeLocation = -1;
  m_rectOriginLocation = -1;
  m_rectSizeLocation = -1;
  m_pixelScaleLocation = -1;
  m_colorLocation = -1;
  m_thicknessLocation = -1;
  m_transformLocation = -1;
}

void SpinnerProgram::abandon() noexcept { m_program.abandon(); }

void SpinnerProgram::draw(
    float surfaceWidth, float surfaceHeight, std::uint32_t viewportWidth, std::uint32_t viewportHeight, float width,
    float height, const SpinnerStyle& style, const Mat3& transform
) const {
  if (!m_program.isValid() || width <= 0.0F || height <= 0.0F) {
    return;
  }

  const std::array<GLfloat, 12> vertices = {
      0.0F, 0.0F, 1.0F, 0.0F, 0.0F, 1.0F, 0.0F, 1.0F, 1.0F, 0.0F, 1.0F, 1.0F,
  };

  const float sx = surfaceWidth > 0.0F && viewportWidth > 0U ? static_cast<float>(viewportWidth) / surfaceWidth : 1.0F;
  const float sy =
      surfaceHeight > 0.0F && viewportHeight > 0U ? static_cast<float>(viewportHeight) / surfaceHeight : 1.0F;
  const float px = std::max(1e-4F, std::hypot(sx * transform.m[0], sy * transform.m[1]));
  const float py = std::max(1e-4F, std::hypot(sx * transform.m[3], sy * transform.m[4]));
  const float minDevScale = std::min(px, py);
  const float aaSlack = minDevScale < 1.0F ? std::min(2.0F / minDevScale, 32.0F) : 2.0F;

  const float padding = style.thickness * 2.5F + aaSlack;
  const float quadWidth = width + padding * 2.0F;
  const float quadHeight = height + padding * 2.0F;
  const Mat3 quadTransform = transform * Mat3::translation(-padding, -padding);

  glUseProgram(m_program.id());
  glUniform2f(m_surfaceSizeLocation, surfaceWidth, surfaceHeight);
  glUniform2f(m_quadSizeLocation, quadWidth, quadHeight);
  glUniform2f(m_rectOriginLocation, padding, padding);
  glUniform2f(m_rectSizeLocation, width, height);
  glUniform2f(m_pixelScaleLocation, px, py);
  glUniform4f(m_colorLocation, style.color.r, style.color.g, style.color.b, style.color.a);
  glUniform1f(m_thicknessLocation, style.thickness);
  glUniformMatrix3fv(m_transformLocation, 1, GL_FALSE, quadTransform.m.data());
  const auto posAttr = static_cast<GLuint>(m_positionLocation);
  glVertexAttribPointer(posAttr, 2, GL_FLOAT, GL_FALSE, 0, vertices.data());
  glEnableVertexAttribArray(posAttr);
  glDrawArrays(GL_TRIANGLES, 0, 6);
  glDisableVertexAttribArray(posAttr);
}
