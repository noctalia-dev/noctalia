#include "core/timer_manager.h"
#include "pipewire/pipewire_context.h"
#include "pipewire/pipewire_service.h"
#include "pipewire/sound_player.h"
#include "shell/osd/audio_osd.h"
#include "tests/test_check.h"

#include <chrono>
#include <cstring>
#include <thread>

namespace {

  void testVolumeChangeRoleAvoidsDucking() {
    TEST_CHECK(SoundPlayer::mediaRoleForEvent(SoundPlayer::kEventVolumeChange) == nullptr);

    const char* const notifRole = SoundPlayer::mediaRoleForEvent(SoundPlayer::kEventNotification);
    TEST_CHECK(notifRole != nullptr && std::strcmp(notifRole, "Notification") == 0);

    const char* const plugRole = SoundPlayer::mediaRoleForEvent(SoundPlayer::kEventPowerPlug);
    TEST_CHECK(plugRole != nullptr && std::strcmp(plugRole, "Notification") == 0);

    const char* const captureRole = SoundPlayer::mediaRoleForEvent(SoundPlayer::kEventScreenCapture);
    TEST_CHECK(captureRole != nullptr && std::strcmp(captureRole, "Notification") == 0);
  }

  void testSoundStreamExcludedFromProgramOutputs() {
    PipeWireService::NodeData soundNode;
    soundNode.mediaClass = "Stream/Output/Audio";
    soundNode.streamClassificationReady = true;
    soundNode.name = noctalia::pipewire::kSoundStreamName;
    soundNode.applicationName = "Noctalia";
    TEST_CHECK(!PipeWireService::isProgramOutputNode(soundNode));

    PipeWireService::NodeData musicNode;
    musicNode.mediaClass = "Stream/Output/Audio";
    musicNode.streamClassificationReady = true;
    musicNode.name = "Spotify";
    musicNode.applicationName = "Spotify";
    TEST_CHECK(PipeWireService::isProgramOutputNode(musicNode));
  }

  void testAudioOsdDebouncesVolumeFeedback() {
    AudioOsd osd;
    int playCount = 0;
    osd.setVolumeFeedbackCallbackForTest([&playCount] { ++playCount; });

    // Rapid volume steps coalesce into a single feedback sound after the debounce window.
    osd.showOutput(1, 0.50F, false, true);
    osd.showOutput(1, 0.55F, false, true);
    osd.showOutput(1, 0.60F, false, true);
    TimerManager::instance().tick();
    TEST_CHECK(playCount == 0);

    std::this_thread::sleep_for(AudioOsd::kVolumeSoundDebounce + std::chrono::milliseconds(30));
    TimerManager::instance().tick();
    TEST_CHECK(playCount == 1);

    // Muting cancels any pending debounced feedback sound.
    osd.showOutput(1, 0.65F, false, true);
    osd.showOutput(1, 0.65F, true, true);
    std::this_thread::sleep_for(AudioOsd::kVolumeSoundDebounce + std::chrono::milliseconds(30));
    TimerManager::instance().tick();
    TEST_CHECK(playCount == 1);

    // playFeedback=false does not schedule feedback.
    osd.showOutput(1, 0.70F, false, false);
    std::this_thread::sleep_for(AudioOsd::kVolumeSoundDebounce + std::chrono::milliseconds(30));
    TimerManager::instance().tick();
    TEST_CHECK(playCount == 1);
  }

} // namespace

int main() {
  testVolumeChangeRoleAvoidsDucking();
  testSoundStreamExcludedFromProgramOutputs();
  testAudioOsdDebouncesVolumeFeedback();
  return 0;
}
