#pragma once

#include <string_view>

namespace render::glsl {

  inline constexpr std::string_view kConvexCornerDistanceSource = R"(
// q is the positive corner-quadrant displacement from the arc center. The circular
// branch intentionally retains the exact original Euclidean SDF. Increasing smoothing
// replaces the circle with a tangent-continuous superellipse of exponent 2..4.
// The p-norm's gradient normalizes its distance near the contour for device-pixel AA.
float corner_smoothing_for_radius(float radius, float max_radius, float smoothing, int preserve_circular_caps) {
    if (preserve_circular_caps == 0 || max_radius <= 0.0) {
        return smoothing;
    }
    return smoothing * (1.0 - smoothstep(0.9, 1.0, radius / max_radius));
}

vec3 convex_corner_sdf(vec2 q, float radius, float smoothing) {
    if (smoothing <= 0.0 || radius <= 0.0) {
        float l = length(q);
        return vec3(l - radius, q / l);
    }
    float p = 2.0 + 2.0 * smoothing;
    float largest = max(q.x, q.y);
    vec2 scaled = q / largest;
    float l = largest * pow(pow(scaled.x, p) + pow(scaled.y, p), 1.0 / p);
    vec2 gradient = pow(q / l, vec2(p - 1.0));
    float gradient_length = length(gradient);
    return vec3((l - radius) / gradient_length, gradient / gradient_length);
}
)";

  inline constexpr std::string_view kSquareCoverageSource = R"(
// Exact area of the unit pixel square [-0.5, 0.5]^2 inside the half-plane
// {p : dot(p, normal) + d <= 0} for unit outward normal.
float square_coverage(float d, vec2 normal) {
    vec2 an = abs(normal);
    float a = min(an.x, an.y);
    float b = max(an.x, an.y);
    if (b < 1e-5) {
        return 1.0 - step(0.0, d);
    }
    float half_sum = 0.5 * (a + b);
    if (d <= -half_sum) {
        return 1.0;
    }
    if (d >= half_sum) {
        return 0.0;
    }
    if (a < 1e-5) {
        return clamp(0.5 - d / b, 0.0, 1.0);
    }
    float half_diff = 0.5 * (b - a);
    float t = -d;
    if (t < -half_diff) {
        float u = t + half_sum;
        return 0.5 * (u * u) / (a * b);
    }
    if (t <= half_diff) {
        return 0.5 + t / b;
    }
    float u = half_sum - t;
    return 1.0 - 0.5 * (u * u) / (a * b);
}
)";

  inline constexpr std::string_view kSrgbTransferSource = R"(
vec3 srgb_to_linear(vec3 c) {
    vec3 clamped = clamp(c, vec3(0.0), vec3(1.0));
    vec3 lo = clamped / 12.92;
    vec3 hi = pow(max((clamped + 0.055) / 1.055, vec3(1e-6)), vec3(2.4));
    return mix(lo, hi, step(vec3(0.04045), clamped));
}

vec3 linear_to_srgb(vec3 c) {
    vec3 clamped = clamp(c, vec3(0.0), vec3(1.0));
    vec3 lo = clamped * 12.92;
    vec3 hi = 1.055 * pow(max(clamped, vec3(1e-6)), vec3(1.0 / 2.4)) - 0.055;
    return mix(lo, hi, step(vec3(0.0031308), clamped));
}
)";

} // namespace render::glsl
