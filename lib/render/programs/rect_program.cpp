#include "render/programs/rect_program.h"

#include "render/core/render_math.h"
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
uniform vec4 u_color;
uniform vec4 u_border_color;
uniform int u_fill_mode;
uniform vec2 u_gradient_direction;
uniform vec4 u_gradient_stops;
uniform vec4 u_gradient_color0;
uniform vec4 u_gradient_color1;
uniform vec4 u_gradient_color2;
uniform vec4 u_gradient_color3;
uniform vec4 u_corner_shapes; // tl, tr, br, bl: 0 = convex, 1 = concave
uniform vec4 u_logical_inset; // left, top, right, bottom
uniform vec4 u_radii;  // tl, tr, br, bl
uniform float u_corner_smoothing;
uniform int u_preserve_circular_caps;
uniform int u_shadow_exclusion_preserve_circular_caps;
uniform float u_softness;
uniform int u_no_aa;
uniform int u_invert_fill;
uniform float u_border_width;
uniform int u_axis_aligned;
uniform int u_outer_shadow;
uniform vec2 u_shadow_cutout_offset;
uniform int u_shadow_exclusion;
uniform vec2 u_shadow_exclusion_offset;
uniform vec2 u_shadow_exclusion_size;
uniform vec4 u_shadow_exclusion_corner_shapes;
uniform vec4 u_shadow_exclusion_logical_inset;
uniform vec4 u_shadow_exclusion_radii;
varying vec2 v_pixel;

// Exact Euclidean signed distance and canonical gradient (d, dd/duf, dd/dva) for
// a single concave flare occupying uf in [-rad, 0], va in [0, rad] outside the
// quarter circle centered at (-rad, rad), joined seamlessly to body {uf>=0, va>=0}.
vec3 sd_flare(float uf, float va, float rad) {
    if (va < 0.0) {
        float dx = min(uf + rad, 0.0);
        float l = length(vec2(dx, va));
        return l > 1e-5 ? vec3(l, dx / l, va / l) : vec3(-va, 0.0, -1.0);
    }
    if (uf < -rad) {
        vec2 da = vec2(uf + rad, va);
        float la = length(da);
        vec2 db = vec2(uf, min(va - rad, 0.0));
        float lb = length(db);
        if (la < lb) {
            return vec3(la, da / max(la, 1e-5));
        }
        if (va < rad) {
            return vec3(lb, db / max(lb, 1e-5));
        }
        return vec3(-uf, -1.0, 0.0);
    }
    if (va <= rad) {
        vec2 dc = vec2(uf + rad, va - rad);
        float lc = length(dc);
        float d_arc = rad - lc;
        float d_top = -va;
        if (d_top > d_arc) {
            return vec3(d_top, 0.0, -1.0);
        }
        return lc > 1e-5 ? vec3(d_arc, -dc / lc) : vec3(d_arc, -1.0, 0.0);
    }
    return -uf > -va ? vec3(-uf, -1.0, 0.0) : vec3(-va, 0.0, -1.0);
}

// 4-quadrant SDF + unit outward screen-space normal (distance, nx, ny)
// Circular corners keep the exact Euclidean distance; smoothed corners use the normalized p-norm.
// for any combination of convex and concave corners with optional visual inset clipping.
vec3 convex_corner_sdf(vec2 q, float radius, float smoothing);
float corner_smoothing_for_radius(float radius, float max_radius, float smoothing, int preserve_circular_caps);

vec3 shape_sdf(vec2 point, vec2 size, vec4 radii, vec4 corner_shapes, vec4 logical_inset, int preserve_circular_caps) {
    vec4 safe_inset = max(logical_inset, vec4(0.0));
    vec2 body_min = min(safe_inset.xy, size);
    vec2 body_max = max(body_min, size - safe_inset.zw);
    vec2 body_size = max(body_max - body_min, vec2(0.0));
    float max_radius = max(min(body_size.x, body_size.y) * 0.5, 0.0);
    vec4 r = clamp(radii, vec4(0.0), vec4(max_radius));

    vec2 body_center = 0.5 * (body_min + body_max);
    vec2 half_body = 0.5 * body_size;
    bool left_half = point.x < body_center.x;
    bool top_half = point.y < body_center.y;
    float sx = left_half ? -1.0 : 1.0;
    float sy = top_half ? -1.0 : 1.0;
    float radius = left_half ? (top_half ? r.x : r.w) : (top_half ? r.y : r.z);
    float shape_flag = left_half
        ? (top_half ? corner_shapes.x : corner_shapes.w)
        : (top_half ? corner_shapes.y : corner_shapes.z);
    bool concave = shape_flag > 0.5;
    float ix = left_half ? body_min.x : (size.x - body_max.x);
    float iy = top_half ? body_min.y : (size.y - body_max.y);

    float u = half_body.x - abs(point.x - body_center.x);
    float v = half_body.y - abs(point.y - body_center.y);
    vec3 duv;
    if (!concave || radius <= 0.0 || (ix <= 0.0 && iy <= 0.0)) {
        float rc = concave ? 0.0 : radius;
        vec2 q = vec2(rc - u, rc - v);
        if (q.x > 0.0 && q.y > 0.0) {
            // Fixed circles/pills remain circular; style-owned radii retain smoothing at the cap.
            float smoothing = concave ? 0.0 : corner_smoothing_for_radius(rc, max_radius, u_corner_smoothing, preserve_circular_caps);
            vec3 corner = convex_corner_sdf(q, rc, smoothing);
            duv = vec3(corner.x, -corner.yz);
        } else if (q.x > q.y) {
            duv = vec3(q.x - rc, -1.0, 0.0);
        } else {
            duv = vec3(q.y - rc, 0.0, -1.0);
        }
    } else if (ix > 0.0 && iy <= 0.0) {
        duv = sd_flare(u, v, radius);
    } else if (iy > 0.0 && ix <= 0.0) {
        vec3 fv = sd_flare(v, u, radius);
        duv = vec3(fv.x, fv.z, fv.y);
    } else {
        vec3 fa = sd_flare(u, v, radius);
        vec3 fb_raw = sd_flare(v, u, radius);
        vec3 fb = vec3(fb_raw.x, fb_raw.z, fb_raw.y);
        duv = fa.x < fb.x ? fa : fb;
    }

    vec3 sh = vec3(duv.x, -sx * duv.y, -sy * duv.z);
    vec2 sv = vec2(point.x < 0.5 * size.x ? -1.0 : 1.0, point.y < 0.5 * size.y ? -1.0 : 1.0);
    vec2 vc = abs(point - 0.5 * size) - 0.5 * size;
    vec3 vclip;
    if (vc.x > 0.0 && vc.y > 0.0) {
        float l = length(vc);
        vclip = vec3(l, sv * (vc / l));
    } else if (vc.x > vc.y) {
        vclip = vec3(vc.x, sv.x, 0.0);
    } else {
        vclip = vec3(vc.y, 0.0, sv.y);
    }
    return vclip.x > sh.x ? vclip : sh;
}
)";

  constexpr std::string_view kFragmentShaderSuffix = R"(
float coverage_for(vec3 sdf) {
    if (u_no_aa == 1) {
        return 1.0 - step(0.0, sdf.x);
    }
    if (u_axis_aligned == 1) {
        return square_coverage(sdf.x, sdf.yz);
    }
    return clamp(0.5 - sdf.x, 0.0, 1.0);
}

float gradient_segment_t(float position, float start, float end) {
    return clamp((position - start) / max(end - start, 0.0001), 0.0, 1.0);
}

vec4 gradient_fill(float position) {
    vec4 stops = clamp(u_gradient_stops, vec4(0.0), vec4(1.0));
    stops.y = max(stops.y, stops.x);
    stops.z = max(stops.z, stops.y);
    stops.w = max(stops.w, stops.z);

    vec4 c0 = u_gradient_color0;
    vec4 c1 = u_gradient_color1;
    vec4 c2 = u_gradient_color2;
    vec4 c3 = u_gradient_color3;

    if (position <= stops.y) {
        return mix(c0, c1, gradient_segment_t(position, stops.x, stops.y));
    }
    if (position <= stops.z) {
        return mix(c1, c2, gradient_segment_t(position, stops.y, stops.z));
    }
    return mix(c2, c3, gradient_segment_t(position, stops.z, stops.w));
}

void main() {
    float dev_scale = min(u_pixel_scale.x, u_pixel_scale.y);
    vec2 local_point = v_pixel * u_pixel_scale;
    vec2 rect_size = u_rect_size * u_pixel_scale;
    vec4 rect_inset = vec4(
        u_logical_inset.x * u_pixel_scale.x,
        u_logical_inset.y * u_pixel_scale.y,
        u_logical_inset.z * u_pixel_scale.x,
        u_logical_inset.w * u_pixel_scale.y
    );
    vec4 rect_radii = u_radii * dev_scale;
    float border_width = u_border_width * dev_scale;
    float softness = u_softness * dev_scale;
    vec2 uv = clamp(v_pixel / max(u_rect_size, vec2(1e-5)), vec2(0.0), vec2(1.0));

    bool any_concave = u_corner_shapes.x > 0.5 || u_corner_shapes.y > 0.5 || u_corner_shapes.z > 0.5 || u_corner_shapes.w > 0.5;
    bool shadow = u_outer_shadow == 1;
    bool exclusion = shadow && u_shadow_exclusion == 1 && u_shadow_exclusion_size.x > 0.0 && u_shadow_exclusion_size.y > 0.0;
    bool border = !shadow && border_width > 0.0 && u_border_color.a > 0.0;
    int shape_count = exclusion ? 3 : (shadow || (border && !any_concave)) ? 2 : 1;

    // shape_sdf is large, and the compiler inlines every call site. One call in
    // a loop whose trip count comes from uniforms cannot be unrolled, so the compiled
    // shader holds a single copy. Shape 0 is the rect, shape 1 the shadow cutout or
    // the border's inner edge, shape 2 the shadow exclusion.
    vec3 outer_sdf = vec3(0.0);
    vec3 second_sdf = vec3(0.0);
    vec3 exclusion_sdf = vec3(0.0);
    float eff_border_width = border_width;
    for (int i = 0; i < shape_count; ++i) {
        vec2 point = local_point;
        vec2 size = rect_size;
        vec4 radii = rect_radii;
        vec4 corner_shapes = u_corner_shapes;
        vec4 inset = rect_inset;
        if (i == 1) {
            if (shadow) {
                point = local_point + u_shadow_cutout_offset * u_pixel_scale;
            } else {
                point = local_point - vec2(eff_border_width);
                size = max(rect_size - vec2(eff_border_width * 2.0), vec2(0.0));
                radii = max(rect_radii - vec4(eff_border_width), vec4(0.0));
                inset = max(rect_inset - vec4(eff_border_width), vec4(0.0));
            }
        } else if (i == 2) {
            point = local_point + u_shadow_exclusion_offset * u_pixel_scale;
            size = u_shadow_exclusion_size * u_pixel_scale;
            radii = u_shadow_exclusion_radii * dev_scale;
            corner_shapes = u_shadow_exclusion_corner_shapes;
            inset = vec4(
                u_shadow_exclusion_logical_inset.x * u_pixel_scale.x,
                u_shadow_exclusion_logical_inset.y * u_pixel_scale.y,
                u_shadow_exclusion_logical_inset.z * u_pixel_scale.x,
                u_shadow_exclusion_logical_inset.w * u_pixel_scale.y
            );
        }
        int preserve_circular_caps = i == 2 ? u_shadow_exclusion_preserve_circular_caps : u_preserve_circular_caps;
        vec3 sdf = shape_sdf(point, size, radii, corner_shapes, inset, preserve_circular_caps);
        if (i == 0) {
            outer_sdf = sdf;
            // Snap axis-aligned border segments to whole device pixels while keeping curved
            // segments at least their unrounded device width so 45-degree arcs do not thin.
            if (border && u_axis_aligned == 1) {
                float snapped_w = max(1.0, floor(border_width + 0.5));
                float curve_t = smoothstep(0.0, 0.18, min(abs(outer_sdf.y), abs(outer_sdf.z)));
                eff_border_width = mix(snapped_w, max(snapped_w, border_width), curve_t);
            }
        } else if (i == 1) {
            second_sdf = sdf;
        } else {
            exclusion_sdf = sdf;
        }
    }

    float outer_coverage = coverage_for(outer_sdf);
    if (u_invert_fill == 1) outer_coverage = 1.0 - outer_coverage;

    if (shadow) {
        float aa = max(softness, 0.85);
        float shadow_outer_coverage = 1.0 - smoothstep(-aa, aa, outer_sdf.x);
        float cutout_mask = coverage_for(second_sdf);
        float shadow_coverage = shadow_outer_coverage * (1.0 - cutout_mask);
        if (exclusion) {
            float exclusion_mask = coverage_for(exclusion_sdf);
            shadow_coverage *= 1.0 - exclusion_mask;
        }
        float out_alpha = u_color.a * shadow_coverage;
        if (out_alpha <= 0.0) {
            discard;
        }
        gl_FragColor = vec4(u_color.rgb * out_alpha, out_alpha);
        return;
    }

    float gradient_pos = clamp(dot(uv, u_gradient_direction), 0.0, 1.0);
    vec4 fill_base;
    if (u_fill_mode == 0) {
        fill_base = vec4(0.0);
    } else if (u_fill_mode == 1) {
        fill_base = u_color;
    } else {
        fill_base = gradient_fill(gradient_pos);
    }

    if (!border) {
        float out_alpha = fill_base.a * outer_coverage;
        if (out_alpha <= 0.0) {
            discard;
        }
        gl_FragColor = vec4(fill_base.rgb * out_alpha, out_alpha);
        return;
    }

    vec3 inner_sdf = any_concave ? vec3(outer_sdf.x + eff_border_width, outer_sdf.yz) : second_sdf;
    bool inner_collapsed = rect_size.x <= eff_border_width * 2.0 || rect_size.y <= eff_border_width * 2.0;
    float inner_coverage = inner_collapsed ? 0.0 : coverage_for(inner_sdf);
    float fill_cov = min(inner_coverage, outer_coverage);
    float ring_cov = max(outer_coverage - fill_cov, 0.0);

    if (fill_base.a <= 0.0) {
        float out_alpha = u_border_color.a * ring_cov;
        if (out_alpha <= 0.0) {
            discard;
        }
        gl_FragColor = vec4(u_border_color.rgb * out_alpha, out_alpha);
        return;
    }

    // Blend fill and border in linear light where they share an inner transition pixel.
    float w_b = u_border_color.a * ring_cov;
    float w_f = fill_base.a * fill_cov;
    float out_alpha = w_b + w_f;
    if (out_alpha <= 0.0) {
        discard;
    }
    vec3 out_srgb;
    if (w_b <= 0.0) {
        out_srgb = fill_base.rgb;
    } else if (w_f <= 0.0) {
        out_srgb = u_border_color.rgb;
    } else {
        float t = w_f / out_alpha;
        out_srgb = linear_to_srgb(mix(srgb_to_linear(u_border_color.rgb), srgb_to_linear(fill_base.rgb), t));
    }
    gl_FragColor = vec4(out_srgb * out_alpha, out_alpha);
}
)";

} // namespace

void RectProgram::ensureInitialized() {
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
  m_surfaceSizeLocation = glGetUniformLocation(m_program.id(), "u_surface_size");
  m_quadSizeLocation = glGetUniformLocation(m_program.id(), "u_quad_size");
  m_rectOriginLocation = glGetUniformLocation(m_program.id(), "u_rect_origin");
  m_rectSizeLocation = glGetUniformLocation(m_program.id(), "u_rect_size");
  m_pixelScaleLocation = glGetUniformLocation(m_program.id(), "u_pixel_scale");
  m_colorLocation = glGetUniformLocation(m_program.id(), "u_color");
  m_borderColorLocation = glGetUniformLocation(m_program.id(), "u_border_color");
  m_fillModeLocation = glGetUniformLocation(m_program.id(), "u_fill_mode");
  m_gradientDirectionLocation = glGetUniformLocation(m_program.id(), "u_gradient_direction");
  m_gradientStopsLocation = glGetUniformLocation(m_program.id(), "u_gradient_stops");
  m_gradientColor0Location = glGetUniformLocation(m_program.id(), "u_gradient_color0");
  m_gradientColor1Location = glGetUniformLocation(m_program.id(), "u_gradient_color1");
  m_gradientColor2Location = glGetUniformLocation(m_program.id(), "u_gradient_color2");
  m_gradientColor3Location = glGetUniformLocation(m_program.id(), "u_gradient_color3");
  m_cornerShapesLocation = glGetUniformLocation(m_program.id(), "u_corner_shapes");
  m_logicalInsetLocation = glGetUniformLocation(m_program.id(), "u_logical_inset");
  m_radiiLocation = glGetUniformLocation(m_program.id(), "u_radii");
  m_cornerSmoothingLocation = glGetUniformLocation(m_program.id(), "u_corner_smoothing");
  m_preserveCircularCapsLocation = glGetUniformLocation(m_program.id(), "u_preserve_circular_caps");
  m_shadowExclusionPreserveCircularCapsLocation =
      glGetUniformLocation(m_program.id(), "u_shadow_exclusion_preserve_circular_caps");
  m_softnessLocation = glGetUniformLocation(m_program.id(), "u_softness");
  m_noAaLocation = glGetUniformLocation(m_program.id(), "u_no_aa");
  m_invertFillLocation = glGetUniformLocation(m_program.id(), "u_invert_fill");
  m_borderWidthLocation = glGetUniformLocation(m_program.id(), "u_border_width");
  m_axisAlignedLocation = glGetUniformLocation(m_program.id(), "u_axis_aligned");
  m_outerShadowLocation = glGetUniformLocation(m_program.id(), "u_outer_shadow");
  m_shadowCutoutOffsetLocation = glGetUniformLocation(m_program.id(), "u_shadow_cutout_offset");
  m_shadowExclusionLocation = glGetUniformLocation(m_program.id(), "u_shadow_exclusion");
  m_shadowExclusionOffsetLocation = glGetUniformLocation(m_program.id(), "u_shadow_exclusion_offset");
  m_shadowExclusionSizeLocation = glGetUniformLocation(m_program.id(), "u_shadow_exclusion_size");
  m_shadowExclusionCornerShapesLocation = glGetUniformLocation(m_program.id(), "u_shadow_exclusion_corner_shapes");
  m_shadowExclusionLogicalInsetLocation = glGetUniformLocation(m_program.id(), "u_shadow_exclusion_logical_inset");
  m_shadowExclusionRadiiLocation = glGetUniformLocation(m_program.id(), "u_shadow_exclusion_radii");
  m_transformLocation = glGetUniformLocation(m_program.id(), "u_transform");

  if (m_positionLocation < 0
      || m_surfaceSizeLocation < 0
      || m_quadSizeLocation < 0
      || m_rectOriginLocation < 0
      || m_rectSizeLocation < 0
      || m_pixelScaleLocation < 0
      || m_colorLocation < 0
      || m_borderColorLocation < 0
      || m_fillModeLocation < 0
      || m_gradientDirectionLocation < 0
      || m_radiiLocation < 0
      || m_cornerSmoothingLocation < 0
      || m_preserveCircularCapsLocation < 0
      || m_shadowExclusionPreserveCircularCapsLocation < 0
      || m_softnessLocation < 0
      || m_gradientStopsLocation < 0
      || m_gradientColor0Location < 0
      || m_gradientColor1Location < 0
      || m_gradientColor2Location < 0
      || m_gradientColor3Location < 0
      || m_invertFillLocation < 0
      || m_noAaLocation < 0
      || m_cornerShapesLocation < 0
      || m_logicalInsetLocation < 0
      || m_borderWidthLocation < 0
      || m_axisAlignedLocation < 0
      || m_outerShadowLocation < 0
      || m_shadowCutoutOffsetLocation < 0
      || m_shadowExclusionLocation < 0
      || m_shadowExclusionOffsetLocation < 0
      || m_shadowExclusionSizeLocation < 0
      || m_shadowExclusionCornerShapesLocation < 0
      || m_shadowExclusionLogicalInsetLocation < 0
      || m_shadowExclusionRadiiLocation < 0
      || m_transformLocation < 0) {
    throw std::runtime_error("failed to query rounded-rect shader locations");
  }
}

void RectProgram::destroy() {
  m_program.destroy();
  m_positionLocation = -1;
  m_surfaceSizeLocation = -1;
  m_quadSizeLocation = -1;
  m_rectOriginLocation = -1;
  m_rectSizeLocation = -1;
  m_pixelScaleLocation = -1;
  m_colorLocation = -1;
  m_borderColorLocation = -1;
  m_fillModeLocation = -1;
  m_gradientDirectionLocation = -1;
  m_gradientStopsLocation = -1;
  m_gradientColor0Location = -1;
  m_gradientColor1Location = -1;
  m_gradientColor2Location = -1;
  m_gradientColor3Location = -1;
  m_cornerShapesLocation = -1;
  m_logicalInsetLocation = -1;
  m_radiiLocation = -1;
  m_cornerSmoothingLocation = -1;
  m_preserveCircularCapsLocation = -1;
  m_shadowExclusionPreserveCircularCapsLocation = -1;
  m_softnessLocation = -1;
  m_noAaLocation = -1;
  m_invertFillLocation = -1;
  m_borderWidthLocation = -1;
  m_axisAlignedLocation = -1;
  m_outerShadowLocation = -1;
  m_shadowCutoutOffsetLocation = -1;
  m_shadowExclusionLocation = -1;
  m_shadowExclusionOffsetLocation = -1;
  m_shadowExclusionSizeLocation = -1;
  m_shadowExclusionCornerShapesLocation = -1;
  m_shadowExclusionLogicalInsetLocation = -1;
  m_shadowExclusionRadiiLocation = -1;
  m_transformLocation = -1;
}

void RectProgram::abandon() noexcept { m_program.abandon(); }

void RectProgram::draw(
    float surfaceWidth, float surfaceHeight, std::uint32_t viewportWidth, std::uint32_t viewportHeight, float width,
    float height, const RoundedRectStyle& style, const Mat3& transform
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

  Mat3 drawTransform = transform;
  float drawWidth = width;
  float drawHeight = height;
  RectInsets drawInset = style.logicalInset;
  const float drawBorderWidth = std::max(0.0F, style.borderWidth);
  float drawCutoutOffsetX = style.shadowCutoutOffsetX;
  float drawCutoutOffsetY = style.shadowCutoutOffsetY;
  float drawExclOffsetX = style.shadowExclusionOffsetX;
  float drawExclOffsetY = style.shadowExclusionOffsetY;
  float drawExclWidth = style.shadowExclusionWidth;
  float drawExclHeight = style.shadowExclusionHeight;
  RectInsets drawExclInset = style.shadowExclusionLogicalInset;

  const bool snapUnitAligned = !style.noAa && isUnitAxisAligned(transform);
  if (snapUnitAligned) {
    const float origTx = transform.m[6];
    const float origTy = transform.m[7];
    const float signX = transform.m[0] < 0.0F ? -1.0F : 1.0F;
    const float signY = transform.m[4] < 0.0F ? -1.0F : 1.0F;
    const float snappedDevX = std::round(origTx * sx);
    const float snappedDevY = std::round(origTy * sy);
    drawTransform.m[6] = snappedDevX / sx;
    drawTransform.m[7] = snappedDevY / sy;
    const auto snapInset = [](float v, float s) {
      if (v <= 0.0F) {
        return 0.0F;
      }
      return std::round(v * s) / s;
    };
    drawInset.left = snapInset(drawInset.left, sx);
    drawInset.right = snapInset(drawInset.right, sx);
    drawInset.top = snapInset(drawInset.top, sy);
    drawInset.bottom = snapInset(drawInset.bottom, sy);
    if (style.outerShadow) {
      const float cutoutOriginX = origTx - signX * style.shadowCutoutOffsetX;
      const float cutoutOriginY = origTy - signY * style.shadowCutoutOffsetY;
      const float cutoutDevX = std::round(cutoutOriginX * sx);
      const float cutoutDevY = std::round(cutoutOriginY * sy);
      drawCutoutOffsetX = signX * (snappedDevX - cutoutDevX) / sx;
      drawCutoutOffsetY = signY * (snappedDevY - cutoutDevY) / sy;
      drawWidth = snapSpanToBufferPixels(cutoutOriginX, width, signX, sx);
      drawHeight = snapSpanToBufferPixels(cutoutOriginY, height, signY, sy);
      if (style.shadowExclusion && drawExclWidth > 0.0F && drawExclHeight > 0.0F) {
        const float exclOriginX = origTx - signX * style.shadowExclusionOffsetX;
        const float exclOriginY = origTy - signY * style.shadowExclusionOffsetY;
        const float exclDevX = std::round(exclOriginX * sx);
        const float exclDevY = std::round(exclOriginY * sy);
        drawExclOffsetX = signX * (snappedDevX - exclDevX) / sx;
        drawExclOffsetY = signY * (snappedDevY - exclDevY) / sy;
        drawExclWidth = snapSpanToBufferPixels(exclOriginX, drawExclWidth, signX, sx);
        drawExclHeight = snapSpanToBufferPixels(exclOriginY, drawExclHeight, signY, sy);
        drawExclInset.left = snapInset(drawExclInset.left, sx);
        drawExclInset.right = snapInset(drawExclInset.right, sx);
        drawExclInset.top = snapInset(drawExclInset.top, sy);
        drawExclInset.bottom = snapInset(drawExclInset.bottom, sy);
      }
    } else {
      drawWidth = snapSpanToBufferPixels(origTx, width, signX, sx);
      drawHeight = snapSpanToBufferPixels(origTy, height, signY, sy);
    }
  }

  const float maxBorderWidth = snapUnitAligned && drawBorderWidth > 0.0F
      ? std::max(drawBorderWidth, std::max(1.0F, std::round(drawBorderWidth * minDevScale)) / minDevScale)
      : drawBorderWidth;
  const float padding = std::max(maxBorderWidth + style.softness + aaSlack, aaSlack);
  const float quadWidth = drawWidth + padding * 2.0F;
  const float quadHeight = drawHeight + padding * 2.0F;
  const float rectOrigin = padding;
  const Mat3 quadTransform = drawTransform * Mat3::translation(-padding, -padding);

  glUseProgram(m_program.id());
  glUniform2f(m_surfaceSizeLocation, surfaceWidth, surfaceHeight);
  glUniform2f(m_quadSizeLocation, quadWidth, quadHeight);
  glUniform2f(m_rectOriginLocation, rectOrigin, rectOrigin);
  glUniform2f(m_rectSizeLocation, drawWidth, drawHeight);
  glUniform2f(m_pixelScaleLocation, px, py);
  glUniform4f(m_colorLocation, style.fill.r, style.fill.g, style.fill.b, style.fill.a);
  glUniform4f(m_borderColorLocation, style.border.r, style.border.g, style.border.b, style.border.a);
  int fillMode = 0;
  if (style.fillMode == FillMode::Solid) {
    fillMode = 1;
  } else if (style.fillMode == FillMode::LinearGradient) {
    fillMode = 2;
  }
  glUniform1i(m_fillModeLocation, fillMode);
  glUniform2f(
      m_gradientDirectionLocation, style.gradientDirection == GradientDirection::Horizontal ? 1.0F : 0.0F,
      style.gradientDirection == GradientDirection::Vertical ? 1.0F : 0.0F
  );
  const auto& stop0 = style.gradientStops[0];
  const auto& stop1 = style.gradientStops[1];
  const auto& stop2 = style.gradientStops[2];
  const auto& stop3 = style.gradientStops[3];
  glUniform4f(m_gradientStopsLocation, stop0.position, stop1.position, stop2.position, stop3.position);
  glUniform4f(m_gradientColor0Location, stop0.color.r, stop0.color.g, stop0.color.b, stop0.color.a);
  glUniform4f(m_gradientColor1Location, stop1.color.r, stop1.color.g, stop1.color.b, stop1.color.a);
  glUniform4f(m_gradientColor2Location, stop2.color.r, stop2.color.g, stop2.color.b, stop2.color.a);
  glUniform4f(m_gradientColor3Location, stop3.color.r, stop3.color.g, stop3.color.b, stop3.color.a);
  const auto cornerShapeValue = [](CornerShape shape) { return shape == CornerShape::Concave ? 1.0F : 0.0F; };
  glUniform4f(
      m_cornerShapesLocation, cornerShapeValue(style.corners.tl), cornerShapeValue(style.corners.tr),
      cornerShapeValue(style.corners.br), cornerShapeValue(style.corners.bl)
  );
  glUniform4f(m_logicalInsetLocation, drawInset.left, drawInset.top, drawInset.right, drawInset.bottom);
  glUniform4f(m_radiiLocation, style.radius.tl, style.radius.tr, style.radius.br, style.radius.bl);
  glUniform1f(m_cornerSmoothingLocation, clampCornerSmoothing(style.cornerSmoothing));
  glUniform1i(m_preserveCircularCapsLocation, style.preserveCircularCaps ? 1 : 0);
  glUniform1i(m_shadowExclusionPreserveCircularCapsLocation, style.shadowExclusionPreserveCircularCaps ? 1 : 0);
  glUniform1f(m_softnessLocation, style.softness);
  glUniform1i(m_noAaLocation, style.noAa ? 1 : 0);
  glUniform1i(m_invertFillLocation, style.invertFill ? 1 : 0);
  glUniform1f(m_borderWidthLocation, drawBorderWidth);
  glUniform1i(m_axisAlignedLocation, snapUnitAligned ? 1 : 0);
  glUniform1i(m_outerShadowLocation, style.outerShadow ? 1 : 0);
  glUniform2f(m_shadowCutoutOffsetLocation, drawCutoutOffsetX, drawCutoutOffsetY);
  glUniform1i(m_shadowExclusionLocation, style.shadowExclusion ? 1 : 0);
  glUniform2f(m_shadowExclusionOffsetLocation, drawExclOffsetX, drawExclOffsetY);
  glUniform2f(m_shadowExclusionSizeLocation, drawExclWidth, drawExclHeight);
  glUniform4f(
      m_shadowExclusionCornerShapesLocation, cornerShapeValue(style.shadowExclusionCorners.tl),
      cornerShapeValue(style.shadowExclusionCorners.tr), cornerShapeValue(style.shadowExclusionCorners.br),
      cornerShapeValue(style.shadowExclusionCorners.bl)
  );
  glUniform4f(
      m_shadowExclusionLogicalInsetLocation, drawExclInset.left, drawExclInset.top, drawExclInset.right,
      drawExclInset.bottom
  );
  glUniform4f(
      m_shadowExclusionRadiiLocation, style.shadowExclusionRadius.tl, style.shadowExclusionRadius.tr,
      style.shadowExclusionRadius.br, style.shadowExclusionRadius.bl
  );
  glUniformMatrix3fv(m_transformLocation, 1, GL_FALSE, quadTransform.m.data());
  const auto posAttr = static_cast<GLuint>(m_positionLocation);
  glVertexAttribPointer(posAttr, 2, GL_FLOAT, GL_FALSE, 0, vertices.data());
  glEnableVertexAttribArray(posAttr);
  glDrawArrays(GL_TRIANGLES, 0, 6);
  glDisableVertexAttribArray(posAttr);
}
