#pragma once

#include <cstdint>

// What became of asking to switch user, as far as the shell can tell before anyone is asked.
enum class SwitchUserRequest : std::uint8_t {
  Taken,          // under way, or queued until every output shows the lock
  InProgress,     // another switch is still pending: this one is not queued behind it
  Authenticating, // a password is being checked on the lock screen
  Unavailable,    // nowhere to switch to, or this session does not have the seat
  NotLocked,      // the session could not be locked, so nobody is asked
};
