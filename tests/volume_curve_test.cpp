#include "pipewire/volume_curve.h"
#include "tests/test_check.h"

#include <array>
#include <cmath>

int main() {
  constexpr std::array<float, 9> kVolumes = {0.0F, 0.001F, 0.01F, 0.05F, 0.10F, 0.15F, 0.5F, 1.0F, 1.5F};
  for (const float volume : kVolumes) {
    for (const VolumeCurve curve : {VolumeCurve::Cubic, VolumeCurve::Logarithmic}) {
      const float amplitude = volumeToAmplitude(volume, curve);
      TEST_NEAR(amplitudeToVolume(amplitude, curve), volume, 1.0e-6F);
    }
  }

  TEST_NEAR(volumeToAmplitude(0.5F, VolumeCurve::Cubic), 0.125F, 1.0e-6F);
  TEST_NEAR(volumeToAmplitude(1.5F, VolumeCurve::Cubic), 3.375F, 1.0e-6F);
  TEST_NEAR(amplitudeToVolume(3.375F, VolumeCurve::Cubic), 1.5F, 1.0e-6F);
  TEST_NEAR(20.0F * std::log10(volumeToAmplitude(0.01F, VolumeCurve::Logarithmic)), -39.6F, 0.05F);
  TEST_NEAR(20.0F * std::log10(volumeToAmplitude(0.05F, VolumeCurve::Logarithmic)), -38.0F, 0.05F);
  TEST_NEAR(volumeToAmplitude(1.0F, VolumeCurve::Logarithmic), 1.0F, 1.0e-6F);
  TEST_NEAR(volumeToAmplitude(1.5F, VolumeCurve::Logarithmic), 1.5F, 1.0e-6F);
  TEST_NEAR(amplitudeToVolume(0.003F, VolumeCurve::Logarithmic), 0.001F, 1.0e-6F);

  TEST_CHECK(volumeToAmplitude(0.0F, VolumeCurve::Logarithmic) == 0.0F);
  TEST_CHECK(amplitudeToVolume(0.0F, VolumeCurve::Logarithmic) == 0.0F);
  TEST_CHECK(volumeToAmplitude(-0.5F, VolumeCurve::Logarithmic) == 0.0F);
  TEST_CHECK(amplitudeToVolume(-0.5F, VolumeCurve::Cubic) == 0.0F);
  return 0;
}
