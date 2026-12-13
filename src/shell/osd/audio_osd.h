#pragma once

#include "core/timer_manager.h"
#include "shell/osd/osd_overlay.h"

#include <chrono>
#include <cstdint>
#include <functional>

class PipeWireService;

class AudioOsd {
public:
  static constexpr auto kVolumeSoundDebounce = std::chrono::milliseconds(120);

  void bindOverlay(OsdOverlay& overlay);
  void setSoundPlayer(class SoundPlayer* soundPlayer);
  void setVolumeFeedbackCallbackForTest(std::function<void()> callback);

  void showOutput(std::uint32_t sinkId, float volume, bool muted, bool playFeedback = true);
  void showOutputName(std::string name, bool muted);

  void showInput(std::uint32_t sourceId, float volume, bool muted);
  void showInputName(std::string name, bool muted);

  // Paint only: no sound, no suppression, no snapshot writes. Displaying a value on request must not
  // look like a committed audio change to onAudioStateChanged().
  void showOutputValue(float volume, bool muted);
  void showInputValue(float volume, bool muted);

  void onAudioStateChanged(const PipeWireService& service);

private:
  void suppressFor(std::chrono::milliseconds duration);
  void scheduleVolumeFeedback();

  OsdOverlay* m_overlay = nullptr;
  OsdKind m_currentKind = OsdKind::Volume; // what the visible OSD is showing, for live mute correction
  std::uint32_t m_lastSinkId = 0;
  float m_lastSinkVolume = -1.0F;
  int m_lastSinkPercent = -1;
  bool m_lastSinkMuted = false;
  std::uint32_t m_lastSourceId = 0;
  float m_lastSourceVolume = -1.0F;
  int m_lastSourcePercent = -1;
  bool m_lastSourceMuted = false;
  bool m_hasConnected = false;
  std::chrono::steady_clock::time_point m_suppressUntil;
  std::chrono::steady_clock::time_point m_suppressAutoInputOsdUntil;
  Timer m_volumeSoundDebounceTimer;
  std::function<void()> m_volumeFeedbackCallbackForTest;
  class SoundPlayer* m_soundPlayer = nullptr;
};
