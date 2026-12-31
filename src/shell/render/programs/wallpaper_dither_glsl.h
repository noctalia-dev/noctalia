#pragma once

#include <string_view>

namespace wallpaper_shader {

  // Quantization dither for the wallpaper pass. The surface stores 8 bits per channel, so smooth gradients (dark skies,
  // vignettes) otherwise land on a few dozen distinct codes and show as bands. Adding up to half a code of noise before
  // the store trades those bands for grain at the level of the quantization step.
  //
  // The noise is interleaved gradient noise (Jimenez, 2014) of the pixel position: static, so a still wallpaper stays
  // still and needs no redraws, and the same for every channel, so it adds no color fringes.
  inline constexpr std::string_view kDitherDeclarations = R"(
uniform float u_ditherAmplitude;

float wallpaperDitherNoise() {
    return fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
}
)";

  // The transition fragments write gl_FragColor from several places in their own main(). They are compiled with
  // `main` renamed, and this wrapper runs the original and dithers whatever it wrote.
  inline constexpr std::string_view kRenameMain = "\n#define main wallpaperTransitionMain\n";

  inline constexpr std::string_view kDitherMain = R"(
#undef main
void main() {
    wallpaperTransitionMain();
    gl_FragColor.rgb += (wallpaperDitherNoise() - 0.5) * u_ditherAmplitude * gl_FragColor.a;
}
)";

} // namespace wallpaper_shader
