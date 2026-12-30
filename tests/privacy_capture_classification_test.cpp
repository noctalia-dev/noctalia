#include "pipewire/privacy_capture_classification.h"
#include "tests/test_check.h"

using noctalia::pipewire::isPrivacyAudioCaptureConsumer;
using noctalia::pipewire::PrivacyAudioConsumerProperties;

int main() {
  PrivacyAudioConsumerProperties recorder{.mediaClass = "Stream/Input/Audio"};
  TEST_CHECK(!isPrivacyAudioCaptureConsumer(recorder));
  recorder.running = true;
  TEST_CHECK(isPrivacyAudioCaptureConsumer(recorder));
  recorder.running = false;
  TEST_CHECK(!isPrivacyAudioCaptureConsumer(recorder));

  TEST_CHECK(!isPrivacyAudioCaptureConsumer({
      .mediaClass = "Stream/Input/Audio",
      .linkGroup = "filter-chain-27310-30",
      .running = true,
  }));
  TEST_CHECK(!isPrivacyAudioCaptureConsumer({
      .mediaClass = "Stream/Input/Audio",
      .nodePassive = true,
      .running = true,
  }));
  TEST_CHECK(!isPrivacyAudioCaptureConsumer({
      .mediaClass = "Stream/Input/Audio",
      .streamCaptureSink = true,
      .running = true,
  }));
  TEST_CHECK(!isPrivacyAudioCaptureConsumer({.mediaClass = "Stream/Output/Audio", .running = true}));

  return 0;
}
