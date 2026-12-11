#pragma once

#include <string_view>

namespace render::glsl {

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
