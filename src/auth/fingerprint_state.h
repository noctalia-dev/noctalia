#pragma once

#include <cstdint>

// What the reader is doing, for a cue next to the password field.
enum class FingerprintState : std::uint8_t {
  Unavailable,   // no reader, or one that cannot be claimed or started
  Ready,         // waiting for a finger
  FingerPresent, // a finger is on the sensor
  Retry,         // the scan was unusable (too short, off-centre); still listening
  NoMatch,       // the last scan did not match; another one is armed
  Exhausted,     // attempts used up; the reader is released until verification is armed again
  Disconnected,  // the reader went away (or hit its thermal cutoff)
};
