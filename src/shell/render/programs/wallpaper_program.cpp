#include "shell/render/programs/wallpaper_program.h"

#include "render/backend/render_backend.h"
#include "shell/render/programs/wallpaper_dither_glsl.h"
#include "shell/render/programs/wallpaper_sampling_glsl.h"

#include <stdexcept>
#include <string>

namespace {

  constexpr char kVertexShader[] = R"(
precision highp float;
attribute vec2 a_position;
uniform vec2 u_surface_size;
uniform vec2 u_quad_size;
uniform mat3 u_transform;
varying vec2 v_texcoord;

vec2 to_ndc(vec2 pixel_pos) {
    vec2 normalized = pixel_pos / u_surface_size;
    return vec2(normalized.x * 2.0 - 1.0, 1.0 - normalized.y * 2.0);
}

void main() {
    v_texcoord = a_position;
    vec3 pixel = u_transform * vec3(a_position * u_quad_size, 1.0);
    gl_Position = vec4(to_ndc(pixel.xy), 0.0, 1.0);
}
)";

  constexpr char kCommonPrefix[] = R"(
precision highp float;

uniform sampler2D u_source1;
uniform sampler2D u_source2;
uniform float u_sourceKind1;
uniform float u_sourceKind2;
uniform vec4 u_sourceColor1;
uniform vec4 u_sourceColor2;
uniform float u_progress;
uniform float u_imageWidth1;
uniform float u_imageHeight1;
uniform float u_imageWidth2;
uniform float u_imageHeight2;
uniform vec4 u_fillColor;

varying vec2 v_texcoord;
)";

  constexpr char kCommonSuffix[] = R"(
vec4 sampleWithFillMode(sampler2D tex, vec2 uv, float imgWidth, float imgHeight) {
    vec2 transformedUV = calculateWallpaperUV(uv, imgWidth, imgHeight);

    if (u_fillMode > 3.5 && u_fillMode < 4.5) {
        // Repeat binds the textures with GL_REPEAT; fract() here would break mip selection at tile edges.
        return texture2D(tex, transformedUV);
    }

    if (wallpaperUVOutside(transformedUV)) {
        return u_fillColor;
    }

    return texture2D(tex, transformedUV);
}

vec4 sampleSource(sampler2D tex, vec2 uv, float imgWidth, float imgHeight, float sourceKind, vec4 sourceColor) {
    if (sourceKind > 0.5) {
        return sourceColor;
    }
    return sampleWithFillMode(tex, uv, imgWidth, imgHeight);
}
)";

  constexpr char kFadeFragment[] = R"(
void main() {
    vec2 uv = v_texcoord;
    vec4 color1 = sampleSource(u_source1, uv, u_imageWidth1, u_imageHeight1, u_sourceKind1, u_sourceColor1);
    vec4 color2 = sampleSource(u_source2, uv, u_imageWidth2, u_imageHeight2, u_sourceKind2, u_sourceColor2);
    gl_FragColor = mix(color1, color2, u_progress);
}
)";

  constexpr char kWipeFragment[] = R"(
uniform float u_direction;
uniform float u_smoothness;

void main() {
    vec2 uv = v_texcoord;
    vec4 color1 = sampleSource(u_source1, uv, u_imageWidth1, u_imageHeight1, u_sourceKind1, u_sourceColor1);
    vec4 color2 = sampleSource(u_source2, uv, u_imageWidth2, u_imageHeight2, u_sourceKind2, u_sourceColor2);

    float mappedSmoothness = mix(0.001, 0.5, u_smoothness * u_smoothness);
    float extendedProgress = u_progress * (1.0 + 2.0 * mappedSmoothness) - mappedSmoothness;
    float edge = 0.0;
    float factor = 0.0;

    if (u_direction < 0.5) {
        edge = 1.0 - extendedProgress;
        factor = smoothstep(edge - mappedSmoothness, edge + mappedSmoothness, uv.x);
        gl_FragColor = mix(color1, color2, factor);
    }
    else if (u_direction < 1.5) {
        edge = extendedProgress;
        factor = smoothstep(edge - mappedSmoothness, edge + mappedSmoothness, uv.x);
        gl_FragColor = mix(color2, color1, factor);
    }
    else if (u_direction < 2.5) {
        edge = 1.0 - extendedProgress;
        factor = smoothstep(edge - mappedSmoothness, edge + mappedSmoothness, uv.y);
        gl_FragColor = mix(color1, color2, factor);
    }
    else {
        edge = extendedProgress;
        factor = smoothstep(edge - mappedSmoothness, edge + mappedSmoothness, uv.y);
        gl_FragColor = mix(color2, color1, factor);
    }
}
)";

  constexpr char kDiscFragment[] = R"(
uniform float u_smoothness;
uniform float u_centerX;
uniform float u_centerY;
uniform float u_aspectRatio;

void main() {
    vec2 uv = v_texcoord;
    vec4 color1 = sampleSource(u_source1, uv, u_imageWidth1, u_imageHeight1, u_sourceKind1, u_sourceColor1);
    vec4 color2 = sampleSource(u_source2, uv, u_imageWidth2, u_imageHeight2, u_sourceKind2, u_sourceColor2);

    float mappedSmoothness = mix(0.001, 0.5, u_smoothness * u_smoothness);

    vec2 center = vec2(u_centerX, u_centerY);
    vec2 aspectUV = vec2(uv.x * u_aspectRatio, uv.y);
    vec2 aspectCenter = vec2(center.x * u_aspectRatio, center.y);
    float dist = distance(aspectUV, aspectCenter);

    // Calculate max distance to corners
    float maxDist = 0.0;
    maxDist = max(maxDist, distance(aspectCenter, vec2(0.0, 0.0)));
    maxDist = max(maxDist, distance(aspectCenter, vec2(u_aspectRatio, 0.0)));
    maxDist = max(maxDist, distance(aspectCenter, vec2(0.0, 1.0)));
    maxDist = max(maxDist, distance(aspectCenter, vec2(u_aspectRatio, 1.0)));

    float radius = u_progress * (maxDist + 2.0 * mappedSmoothness) - mappedSmoothness;
    float factor = smoothstep(radius - mappedSmoothness, radius + mappedSmoothness, dist);
    gl_FragColor = mix(color2, color1, factor);
}
)";

  constexpr char kStripesFragment[] = R"(
uniform float u_smoothness;
uniform float u_aspectRatio;
uniform float u_stripeCount;
uniform float u_angle;

void main() {
    vec2 uv = v_texcoord;
    vec4 color1 = sampleSource(u_source1, uv, u_imageWidth1, u_imageHeight1, u_sourceKind1, u_sourceColor1);
    vec4 color2 = sampleSource(u_source2, uv, u_imageWidth2, u_imageHeight2, u_sourceKind2, u_sourceColor2);

    float mappedSmoothness = mix(0.001, 0.3, u_smoothness * u_smoothness);

    float rad = radians(u_angle);
    float cosA = cos(rad);
    float sinA = sin(rad);
    vec2 aspectUV = vec2(uv.x * u_aspectRatio, uv.y);

    float stripeCoord = aspectUV.x * cosA + aspectUV.y * sinA;
    float perpCoord = -aspectUV.x * sinA + aspectUV.y * cosA;

    float totalStripes = u_stripeCount;
    float maxStripeCoord = u_aspectRatio * abs(cosA) + abs(sinA);
    float stripeWidth = maxStripeCoord / totalStripes;

    float stripePos = stripeCoord / stripeWidth;
    float stripeIndex = floor(stripePos);
    float isOdd = mod(stripeIndex, 2.0);

    float maxPerp = u_aspectRatio * abs(sinA) + abs(cosA);
    float normalizedPerp = perpCoord / maxPerp;

    float delay = abs(normalizedPerp) * 0.3;
    float localProgress = clamp((u_progress - delay) / (1.0 - delay), 0.0, 1.0);

    float edge;
    float localFrac = fract(stripePos);
    float factor;
    if (isOdd > 0.5) {
        edge = mix(1.0 + mappedSmoothness, -mappedSmoothness, localProgress);
        factor = smoothstep(edge - mappedSmoothness, edge + mappedSmoothness, localFrac);
        gl_FragColor = mix(color1, color2, factor);
    } else {
        edge = mix(-mappedSmoothness, 1.0 + mappedSmoothness, localProgress);
        factor = smoothstep(edge - mappedSmoothness, edge + mappedSmoothness, localFrac);
        gl_FragColor = mix(color2, color1, factor);
    }
}
)";

  constexpr char kZoomFragment[] = R"(
void main() {
    vec2 uv = v_texcoord;

    float zoom = 0.15;

    // Old image zooms in (grows toward viewer) while fading out
    float scale1 = 1.0 + zoom * u_progress;
    vec2 uv1 = (uv - 0.5) / scale1 + 0.5;

    // New image arrives slightly zoomed in, returns to normal scale while fading in
    float scale2 = 1.0 + zoom * (1.0 - u_progress);
    vec2 uv2 = (uv - 0.5) / scale2 + 0.5;

    vec4 color1 = sampleSource(u_source1, uv1, u_imageWidth1, u_imageHeight1, u_sourceKind1, u_sourceColor1);
    vec4 color2 = sampleSource(u_source2, uv2, u_imageWidth2, u_imageHeight2, u_sourceKind2, u_sourceColor2);

    gl_FragColor = mix(color1, color2, u_progress);
}
)";

  constexpr char kHoneycombFragment[] = R"(
uniform float u_cellSize;
uniform float u_centerX;
uniform float u_centerY;
uniform float u_aspectRatio;
uniform float u_smoothness;

vec2 hexRound(float q, float r) {
    float x = q;
    float z = r;
    float y = -x - z;

    float rx = floor(x + 0.5);
    float ry = floor(y + 0.5);
    float rz = floor(z + 0.5);

    float dx = abs(rx - x);
    float dy = abs(ry - y);
    float dz = abs(rz - z);

    if (dx > dy && dx > dz) {
        rx = -ry - rz;
    } else if (dy > dz) {
        ry = -rx - rz;
    } else {
        rz = -rx - ry;
    }

    return vec2(rx, rz);
}

void main() {
    vec2 uv = v_texcoord;
    vec4 color1 = sampleSource(u_source1, uv, u_imageWidth1, u_imageHeight1, u_sourceKind1, u_sourceColor1);
    vec4 color2 = sampleSource(u_source2, uv, u_imageWidth2, u_imageHeight2, u_sourceKind2, u_sourceColor2);

    float mappedSmoothness = mix(0.001, 0.5, u_smoothness * u_smoothness);

    float size = u_cellSize;
    vec2 aspectUV = vec2(uv.x * u_aspectRatio, uv.y);

    float q = (aspectUV.x * (2.0 / 3.0)) / size;
    float r = ((-aspectUV.x / 3.0) + (sqrt(3.0) / 3.0) * aspectUV.y) / size;

    vec2 hexCoord = hexRound(q, r);

    // Convert back to screen space for cell center
    float cellCenterX = (hexCoord.x * 1.5) * size;
    float cellCenterY = (hexCoord.x * sqrt(3.0) / 2.0 + hexCoord.y * sqrt(3.0)) * size;
    vec2 cellCenter = vec2(cellCenterX, cellCenterY);

    vec2 waveOrigin = vec2(u_centerX * u_aspectRatio, u_centerY);
    float dist = distance(cellCenter, waveOrigin);

    float maxDist = 0.0;
    maxDist = max(maxDist, distance(waveOrigin, vec2(0.0, 0.0)));
    maxDist = max(maxDist, distance(waveOrigin, vec2(u_aspectRatio, 0.0)));
    maxDist = max(maxDist, distance(waveOrigin, vec2(0.0, 1.0)));
    maxDist = max(maxDist, distance(waveOrigin, vec2(u_aspectRatio, 1.0)));

    float radius = u_progress * (maxDist + 2.0 * mappedSmoothness) - mappedSmoothness;
    float factor = smoothstep(radius - mappedSmoothness, radius + mappedSmoothness, dist);
    gl_FragColor = mix(color2, color1, factor);
}
)";

  constexpr char kVortexFragment[] = R"(
uniform float u_centerX;
uniform float u_centerY;
uniform float u_aspectRatio;
uniform float u_smoothness;

void main() {
    vec2 uv = v_texcoord;
    vec4 color1 = sampleSource(u_source1, uv, u_imageWidth1, u_imageHeight1, u_sourceKind1, u_sourceColor1);
    vec4 color2 = sampleSource(u_source2, uv, u_imageWidth2, u_imageHeight2, u_sourceKind2, u_sourceColor2);

    float mappedSmoothness = mix(0.001, 0.5, u_smoothness * u_smoothness);
    float feather = max(0.015, mappedSmoothness * 1.5);
    vec2 center = vec2(u_centerX * u_aspectRatio, u_centerY);
    vec2 aspectUV = vec2(uv.x * u_aspectRatio, uv.y);
    vec2 delta = aspectUV - center;
    float dist = length(delta);
    float angle = atan(delta.y, delta.x) + (1.0 - u_progress) * 3.14159265;
    float normAngle = (angle + 3.14159265) / 6.2831853;
    float arms = 3.0;
    float spiral = dist + fract(normAngle * arms) * 0.25;

    float maxDist = length(max(center, vec2(u_aspectRatio, 1.0) - center));
    float edge = u_progress * (maxDist + 0.25 + 2.0 * feather) - feather;
    float factor = smoothstep(edge - feather, edge + feather, spiral);
    gl_FragColor = mix(color2, color1, factor);
}
)";

  constexpr char kPixelFragment[] = R"(
uniform float u_cellSize;
uniform float u_centerX;
uniform float u_centerY;
uniform float u_aspectRatio;
uniform float u_smoothness;

void main() {
    vec2 uv = v_texcoord;
    vec4 color1 = sampleSource(u_source1, uv, u_imageWidth1, u_imageHeight1, u_sourceKind1, u_sourceColor1);
    vec4 color2 = sampleSource(u_source2, uv, u_imageWidth2, u_imageHeight2, u_sourceKind2, u_sourceColor2);

    float mappedSmoothness = mix(0.001, 0.5, u_smoothness * u_smoothness);
    float feather = max(0.02, mappedSmoothness * 1.5);
    vec2 center = vec2(u_centerX * u_aspectRatio, u_centerY);
    vec2 aspectUV = vec2(uv.x * u_aspectRatio, uv.y);

    float size = max(u_cellSize * 0.75, 0.02);
    vec2 cell = floor(aspectUV / size);
    float noise = fract(sin(dot(cell, vec2(12.9898, 78.233))) * 43758.5453);

    float maxDist = length(max(center, vec2(u_aspectRatio, 1.0) - center));
    float distNorm = distance(aspectUV, center) / max(maxDist, 0.001);
    float threshold = mix(distNorm, noise, 0.35);

    float edge = u_progress * (1.0 + 2.0 * feather) - feather;
    float factor = smoothstep(edge - feather, edge + feather, threshold);
    gl_FragColor = mix(color2, color1, factor);
}
)";

  constexpr char kDiamondFragment[] = R"(
uniform float u_cellSize;
uniform float u_centerX;
uniform float u_centerY;
uniform float u_aspectRatio;
uniform float u_smoothness;

void main() {
    vec2 uv = v_texcoord;
    vec4 color1 = sampleSource(u_source1, uv, u_imageWidth1, u_imageHeight1, u_sourceKind1, u_sourceColor1);
    vec4 color2 = sampleSource(u_source2, uv, u_imageWidth2, u_imageHeight2, u_sourceKind2, u_sourceColor2);

    float mappedSmoothness = mix(0.001, 0.5, u_smoothness * u_smoothness);
    float feather = max(0.05, mappedSmoothness * 2.5);
    vec2 center = vec2(u_centerX * u_aspectRatio, u_centerY);
    vec2 aspectUV = vec2(uv.x * u_aspectRatio, uv.y);

    float size = max(u_cellSize * 1.15, 0.0345);
    vec2 cellIndex = floor(aspectUV / size);
    vec2 cellCenter = (cellIndex + 0.5) * size;
    vec2 inCell = abs(aspectUV - cellCenter) / (size * 0.5);
    float diamondMetric = inCell.x + inCell.y;

    float maxDist = length(max(center, vec2(u_aspectRatio, 1.0) - center));
    float delay = (distance(cellCenter, center) / max(maxDist, 0.001)) * 0.4;
    float localProgress = clamp((u_progress - delay) / max(1.0 - delay, 0.0001), 0.0, 1.0);
    float radius = localProgress * (2.0 + 2.0 * feather) - feather;
    float factor = smoothstep(radius - feather, radius + feather, diamondMetric);
    gl_FragColor = mix(color2, color1, factor);
}
)";

  constexpr char kGoldenFragment[] = R"(
uniform float u_angle;
uniform float u_centerX;
uniform float u_centerY;
uniform float u_aspectRatio;
uniform float u_smoothness;

void main() {
    vec2 uv = v_texcoord;
    vec4 color1 = sampleSource(u_source1, uv, u_imageWidth1, u_imageHeight1, u_sourceKind1, u_sourceColor1);
    vec4 color2 = sampleSource(u_source2, uv, u_imageWidth2, u_imageHeight2, u_sourceKind2, u_sourceColor2);

    float mappedSmoothness = mix(0.001, 0.5, u_smoothness * u_smoothness);
    float feather = max(0.02, mappedSmoothness * 1.6);
    vec2 center = vec2(u_centerX * u_aspectRatio, u_centerY);
    vec2 aspectUV = vec2(uv.x * u_aspectRatio, uv.y);
    vec2 delta = aspectUV - center;
    float dist = length(delta);
    float angle = atan(delta.y, delta.x);

    float maxDist = length(max(center, vec2(u_aspectRatio, 1.0) - center));

    // Golden ratio logarithmic spiral (growth rate b = ln(1.6180339887) / (pi / 2) ≈ 0.306349)
    float b = 0.306349;
    float phase = radians(u_angle) + u_progress * 6.2831853;
    float deltaTheta = mod(angle - phase, 6.2831853);
    float goldenDist = (dist / max(maxDist, 0.001)) * exp(-b * deltaTheta);

    float edge = u_progress * (1.0 + 2.0 * feather) - feather;
    float factor = smoothstep(edge - feather, edge + feather, goldenDist);
    gl_FragColor = mix(color2, color1, factor);
}
)";

  constexpr char kMeltFragment[] = R"(
uniform float u_angle;
uniform float u_smoothness;

void main() {
    vec2 uv = v_texcoord;
    vec4 color1 = sampleSource(u_source1, uv, u_imageWidth1, u_imageHeight1, u_sourceKind1, u_sourceColor1);
    vec4 color2 = sampleSource(u_source2, uv, u_imageWidth2, u_imageHeight2, u_sourceKind2, u_sourceColor2);

    float mappedSmoothness = mix(0.001, 0.5, u_smoothness * u_smoothness);
    float feather = max(0.02, mappedSmoothness * 1.5);

    // Multi-harmonic organic liquid melt wave
    float wave = sin(uv.x * 14.0 + radians(u_angle)) * 0.05
               + sin(uv.x * 32.0 - radians(u_angle) * 1.5) * 0.025
               + cos(uv.x * 7.0 + 1.2) * 0.04;

    float drip = uv.y + wave;
    float waveAmplitude = 0.115;
    float sweepSpan = 1.0 + 2.0 * waveAmplitude;
    float edge = u_progress * (sweepSpan + 2.0 * feather) - waveAmplitude - feather;
    float factor = smoothstep(edge - feather, edge + feather, drip);
    gl_FragColor = mix(color2, color1, factor);
}
)";

  constexpr char kCrtFragment[] = R"(
uniform float u_aspectRatio;
uniform float u_smoothness;

// Old-TV power-off: the current wallpaper squashes into a glowing horizontal line over
// the new wallpaper, the line pinches into a dot, and the dot fades out. Returns
// premultiplied color.
vec4 crtColor(vec2 uv, float progress, float edge) {
    float squash = smoothstep(0.0, 0.55, progress);
    float pinch = smoothstep(0.5, 0.85, progress);
    float whiten = smoothstep(0.2, 0.55, progress);
    float dotFade = 1.0 - smoothstep(0.85, 1.0, progress);
    float thickness = 0.004;

    float scaleY = mix(1.0, thickness, squash);
    float scaleX = max(mix(1.0, 0.0, pinch), thickness / max(u_aspectRatio, 0.0001));

    // Box in aspect-corrected space: square corners while squashing, rounding in only
    // during the pinch so the final dot is circular.
    vec2 p = vec2((uv.x - 0.5) * u_aspectRatio, uv.y - 0.5);
    vec2 halfSize = vec2(scaleX * u_aspectRatio, scaleY) * 0.5;
    float corner = min(halfSize.x, halfSize.y) * pinch;
    vec2 q = abs(p) - halfSize + corner;
    float dist = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - corner;
    float mask = 1.0 - smoothstep(-edge, edge, dist);

    vec2 sampleUV = clamp((uv - 0.5) / vec2(scaleX, scaleY) + 0.5, 0.0, 1.0);
    vec4 texel = sampleSource(u_source1, sampleUV, u_imageWidth1, u_imageHeight1, u_sourceKind1, u_sourceColor1);
    vec3 color = mix(texel.rgb, vec3(1.0), whiten);
    float content = mask * dotFade;
    float glow = exp(-max(dist, 0.0) * 90.0) * whiten * dotFade * 0.6;

    float alpha = clamp(content + glow, 0.0, 1.0);
    vec3 rgb = min(color * content + vec3(glow), vec3(alpha));
    return vec4(rgb, alpha);
}

void main() {
    vec2 uv = v_texcoord;
    vec4 color2 = sampleSource(u_source2, uv, u_imageWidth2, u_imageHeight2, u_sourceKind2, u_sourceColor2);

    float edge = mix(0.0015, 0.02, u_smoothness * u_smoothness);
    vec4 crt = crtColor(uv, u_progress, edge);
    gl_FragColor = vec4(crt.rgb + color2.rgb * (1.0 - crt.a), 1.0);
}
)";

} // namespace

void WallpaperProgram::ensureInitialized() {
  if (m_programs[0].program.isValid()) {
    return;
  }

  initProgram(static_cast<std::size_t>(WallpaperTransition::Fade), kFadeFragment);
  initProgram(static_cast<std::size_t>(WallpaperTransition::Wipe), kWipeFragment);
  initProgram(static_cast<std::size_t>(WallpaperTransition::Disc), kDiscFragment);
  initProgram(static_cast<std::size_t>(WallpaperTransition::Stripes), kStripesFragment);
  initProgram(static_cast<std::size_t>(WallpaperTransition::Zoom), kZoomFragment);
  initProgram(static_cast<std::size_t>(WallpaperTransition::Honeycomb), kHoneycombFragment);
  initProgram(static_cast<std::size_t>(WallpaperTransition::Vortex), kVortexFragment);
  initProgram(static_cast<std::size_t>(WallpaperTransition::Pixel), kPixelFragment);
  initProgram(static_cast<std::size_t>(WallpaperTransition::Diamond), kDiamondFragment);
  initProgram(static_cast<std::size_t>(WallpaperTransition::Golden), kGoldenFragment);
  initProgram(static_cast<std::size_t>(WallpaperTransition::Melt), kMeltFragment);
  initProgram(static_cast<std::size_t>(WallpaperTransition::Crt), kCrtFragment);
}

void WallpaperProgram::destroy() {
  for (auto& pd : m_programs) {
    pd.program.destroy();
  }
}

void WallpaperProgram::abandon() noexcept {
  for (auto& pd : m_programs) {
    pd.program.abandon();
  }
}

void WallpaperProgram::initProgram(std::size_t index, const char* fragSource) {
  const std::string fullFrag = std::string(kCommonPrefix)
      + std::string(wallpaper_shader::kSamplingSource)
      + std::string(wallpaper_shader::kDitherDeclarations)
      + kCommonSuffix
      + std::string(wallpaper_shader::kRenameMain)
      + fragSource
      + std::string(wallpaper_shader::kDitherMain);

  auto& pd = m_programs[index];
  pd.program.create(kVertexShader, fullFrag.c_str());

  auto id = pd.program.id();
  pd.positionLoc = glGetAttribLocation(id, "a_position");
  pd.surfaceSizeLoc = glGetUniformLocation(id, "u_surface_size");
  pd.quadSizeLoc = glGetUniformLocation(id, "u_quad_size");
  pd.transformLoc = glGetUniformLocation(id, "u_transform");
  pd.source1Loc = glGetUniformLocation(id, "u_source1");
  pd.source2Loc = glGetUniformLocation(id, "u_source2");
  pd.sourceKind1Loc = glGetUniformLocation(id, "u_sourceKind1");
  pd.sourceKind2Loc = glGetUniformLocation(id, "u_sourceKind2");
  pd.sourceColor1Loc = glGetUniformLocation(id, "u_sourceColor1");
  pd.sourceColor2Loc = glGetUniformLocation(id, "u_sourceColor2");
  pd.progressLoc = glGetUniformLocation(id, "u_progress");
  pd.fillModeLoc = glGetUniformLocation(id, "u_fillMode");
  pd.imageWidth1Loc = glGetUniformLocation(id, "u_imageWidth1");
  pd.imageHeight1Loc = glGetUniformLocation(id, "u_imageHeight1");
  pd.imageWidth2Loc = glGetUniformLocation(id, "u_imageWidth2");
  pd.imageHeight2Loc = glGetUniformLocation(id, "u_imageHeight2");
  pd.screenWidthLoc = glGetUniformLocation(id, "u_screenWidth");
  pd.screenHeightLoc = glGetUniformLocation(id, "u_screenHeight");
  pd.fillColorLoc = glGetUniformLocation(id, "u_fillColor");
  pd.spanOffsetLoc = glGetUniformLocation(id, "u_spanOffset");
  pd.spanMonitorSizeLoc = glGetUniformLocation(id, "u_spanMonitorSize");
  pd.spanTotalSizeLoc = glGetUniformLocation(id, "u_spanTotalSize");
  pd.ditherAmplitudeLoc = glGetUniformLocation(id, "u_ditherAmplitude");

  // Per-transition (may be -1 if not used by this shader)
  pd.directionLoc = glGetUniformLocation(id, "u_direction");
  pd.smoothnessLoc = glGetUniformLocation(id, "u_smoothness");
  pd.centerXLoc = glGetUniformLocation(id, "u_centerX");
  pd.centerYLoc = glGetUniformLocation(id, "u_centerY");
  pd.aspectRatioLoc = glGetUniformLocation(id, "u_aspectRatio");
  pd.stripeCountLoc = glGetUniformLocation(id, "u_stripeCount");
  pd.angleLoc = glGetUniformLocation(id, "u_angle");
  pd.maxBlockSizeLoc = glGetUniformLocation(id, "u_maxBlockSize");
  pd.cellSizeLoc = glGetUniformLocation(id, "u_cellSize");

  if (pd.positionLoc < 0
      || pd.surfaceSizeLoc < 0
      || pd.quadSizeLoc < 0
      || pd.transformLoc < 0
      || pd.source1Loc < 0
      || pd.progressLoc < 0) {
    throw std::runtime_error("failed to query wallpaper shader locations");
  }
}

void WallpaperProgram::draw(const WallpaperDrawParams& p) const {
  auto idx = static_cast<std::size_t>(p.transition);
  if (idx >= kTransitionCount || !m_programs[idx].program.isValid() || p.quadWidth <= 0.0F || p.quadHeight <= 0.0F) {
    return;
  }
  if (p.from.kind == WallpaperSourceKind::Image && p.from.texture == 0) {
    return;
  }

  const auto& pd = m_programs[idx];
  const TransitionParams& tp = p.params;

  static constexpr float kQuad[] = {
      0.0F, 0.0F, 1.0F, 0.0F, 0.0F, 1.0F, 0.0F, 1.0F, 1.0F, 0.0F, 1.0F, 1.0F,
  };

  glUseProgram(pd.program.id());
  glUniform2f(pd.surfaceSizeLoc, p.surfaceWidth, p.surfaceHeight);
  glUniform2f(pd.quadSizeLoc, p.quadWidth, p.quadHeight);
  glUniformMatrix3fv(pd.transformLoc, 1, GL_FALSE, p.transform.m.data());

  // Textures. Repeat wraps in the sampler so tile edges keep continuous UV derivatives (mip level) and filter across
  // the seam. Textures are shared, so other fill modes keep the clamp set at upload.
  const bool repeat = p.fillMode > 3.5F && p.fillMode < 4.5F;
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(p.from.texture.value()));
  if (repeat) {
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
  }
  glUniform1i(pd.source1Loc, 0);

  glActiveTexture(GL_TEXTURE1);
  glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(p.to.texture.value()));
  if (repeat) {
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
  }
  if (pd.source2Loc >= 0) {
    glUniform1i(pd.source2Loc, 1);
  }

  // Common uniforms
  if (pd.sourceKind1Loc >= 0) {
    glUniform1f(pd.sourceKind1Loc, p.from.kind == WallpaperSourceKind::Color ? 1.0F : 0.0F);
  }
  if (pd.sourceKind2Loc >= 0) {
    glUniform1f(pd.sourceKind2Loc, p.to.kind == WallpaperSourceKind::Color ? 1.0F : 0.0F);
  }
  if (pd.sourceColor1Loc >= 0) {
    glUniform4f(pd.sourceColor1Loc, p.from.color.r, p.from.color.g, p.from.color.b, p.from.color.a);
  }
  if (pd.sourceColor2Loc >= 0) {
    glUniform4f(pd.sourceColor2Loc, p.to.color.r, p.to.color.g, p.to.color.b, p.to.color.a);
  }
  glUniform1f(pd.progressLoc, p.progress);
  if (pd.fillModeLoc >= 0) {
    glUniform1f(pd.fillModeLoc, p.fillMode);
  }
  if (pd.imageWidth1Loc >= 0) {
    glUniform1f(pd.imageWidth1Loc, p.from.imageWidth);
  }
  if (pd.imageHeight1Loc >= 0) {
    glUniform1f(pd.imageHeight1Loc, p.from.imageHeight);
  }
  if (pd.imageWidth2Loc >= 0) {
    glUniform1f(pd.imageWidth2Loc, p.to.imageWidth);
  }
  if (pd.imageHeight2Loc >= 0) {
    glUniform1f(pd.imageHeight2Loc, p.to.imageHeight);
  }
  if (pd.screenWidthLoc >= 0) {
    glUniform1f(pd.screenWidthLoc, p.quadWidth);
  }
  if (pd.screenHeightLoc >= 0) {
    glUniform1f(pd.screenHeightLoc, p.quadHeight);
  }
  if (pd.fillColorLoc >= 0) {
    glUniform4f(pd.fillColorLoc, p.fillColor.r, p.fillColor.g, p.fillColor.b, p.fillColor.a);
  }
  if (pd.spanOffsetLoc >= 0) {
    glUniform2f(pd.spanOffsetLoc, p.span.offsetX, p.span.offsetY);
  }
  if (pd.spanMonitorSizeLoc >= 0) {
    glUniform2f(pd.spanMonitorSizeLoc, p.span.monitorWidth, p.span.monitorHeight);
  }
  if (pd.spanTotalSizeLoc >= 0) {
    glUniform2f(pd.spanTotalSizeLoc, p.span.totalWidth, p.span.totalHeight);
  }

  if (pd.ditherAmplitudeLoc >= 0) {
    glUniform1f(pd.ditherAmplitudeLoc, p.ditherAmplitude);
  }

  // Per-transition uniforms
  if (pd.directionLoc >= 0) {
    glUniform1f(pd.directionLoc, tp.direction);
  }
  if (pd.smoothnessLoc >= 0) {
    glUniform1f(pd.smoothnessLoc, tp.smoothness);
  }
  if (pd.centerXLoc >= 0) {
    glUniform1f(pd.centerXLoc, tp.centerX);
  }
  if (pd.centerYLoc >= 0) {
    glUniform1f(pd.centerYLoc, tp.centerY);
  }
  if (pd.aspectRatioLoc >= 0) {
    glUniform1f(pd.aspectRatioLoc, tp.aspectRatio);
  }
  if (pd.stripeCountLoc >= 0) {
    glUniform1f(pd.stripeCountLoc, tp.stripeCount);
  }
  if (pd.angleLoc >= 0) {
    glUniform1f(pd.angleLoc, tp.angle);
  }
  if (pd.maxBlockSizeLoc >= 0) {
    glUniform1f(pd.maxBlockSizeLoc, tp.maxBlockSize);
  }
  if (pd.cellSizeLoc >= 0) {
    glUniform1f(pd.cellSizeLoc, tp.cellSize);
  }

  // Draw fullscreen quad
  auto posAttr = static_cast<GLuint>(pd.positionLoc);
  glVertexAttribPointer(posAttr, 2, GL_FLOAT, GL_FALSE, 0, kQuad);
  glEnableVertexAttribArray(posAttr);
  glDrawArrays(GL_TRIANGLES, 0, 6);
  if (repeat) {
    glActiveTexture(GL_TEXTURE1);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glActiveTexture(GL_TEXTURE0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  }
  glDisableVertexAttribArray(posAttr);

  glActiveTexture(GL_TEXTURE0);
}

void drawWallpaper(RenderBackend& backend, const WallpaperDrawParams& params) {
  auto& program = backend.extension<WallpaperProgram>();
  program.ensureInitialized();
  program.draw(params);
}
