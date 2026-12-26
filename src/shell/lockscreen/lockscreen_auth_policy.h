#pragma once

#include "auth/fingerprint_state.h"

#include <cstdint>
#include <optional>

namespace lockscreen {

  // Decides which authentication results may unlock, kept free of Wayland, PAM and D-Bus so its races
  // are testable: a fingerprint match against a password check in flight, a result arriving after
  // another session took the seat, and when the reader may be claimed. How many fingerprints one lock
  // allows is the authenticator's (FingerprintAuthenticator::beginLock).
  // What logind says about this session's hold on the seat.
  enum class SessionActivity : std::uint8_t {
    Untracked, // no logind at all: nothing to wait for (a session logind cannot identify is Unknown)
    Active,    // this session has the seat
    Inactive,  // another session (a greeter, another user) has it
    Unknown,   // logind did not answer, or is restarting: a password may be typed, the reader waits
  };

  class AuthPolicy {
  public:
    // A new lock: nothing accepted yet, earlier checks discarded.
    void beginLock();
    // While another session has the seat nothing here may unlock. Losing certainty (Inactive or
    // Unknown) discards checks in flight.
    void setActivity(SessionActivity activity);
    void setSessionActive(bool active) { setActivity(active ? SessionActivity::Active : SessionActivity::Inactive); }
    [[nodiscard]] SessionActivity activity() const noexcept { return m_activity; }
    // Input here may count: anything but a session known to be in the background.
    [[nodiscard]] bool sessionActive() const noexcept { return m_activity != SessionActivity::Inactive; }
    // The reader is shared with whoever holds the seat: only claim it when that is surely us.
    [[nodiscard]] bool readerAllowed() const noexcept {
      return m_activity == SessionActivity::Active || m_activity == SessionActivity::Untracked;
    }

    // A password check may start: the generation to hand back with its result, or nullopt.
    [[nodiscard]] std::optional<std::uint64_t> beginPasswordCheck();
    // Whether the result of the check `generation` still counts (to unlock or to report a failure).
    [[nodiscard]] bool isCurrent(std::uint64_t generation) const noexcept;
    // A successful password check: true exactly once per lock, and only while it is current.
    [[nodiscard]] bool acceptPasswordSuccess(std::uint64_t generation);
    // A fingerprint match: wins over a password check in flight; true at most once per lock.
    [[nodiscard]] bool acceptFingerprintMatch();
    // Drops any check in flight: its result will not count.
    void invalidate() noexcept { ++m_generation; }

    [[nodiscard]] bool unlockAccepted() const noexcept { return m_accepted; }

  private:
    std::uint64_t m_generation = 0;
    SessionActivity m_activity = SessionActivity::Untracked;
    bool m_accepted = false;
  };

  struct FingerprintMessageContext {
    bool passwordTyped = false;        // the field holds part of a password
    bool authenticating = false;       // a password check is running
    bool lockErrorShown = false;       // the status line shows the lock screen's own error, not the reader's
    bool fingerprintErrorHeld = false; // a reader error shown a moment ago is still being read
    bool isError = false;
    FingerprintState state = FingerprintState::Unavailable; // the state the message belongs to
  };

  // Whether a reader message replaces the status line. It never covers a password being typed or
  // checked. A passive "ready" never hides the lock screen's own error (a rejected password); anything
  // just done at the reader (a finger down, an unusable scan, no match) replaces that stale error. Nor
  // does it hide a reader error shown a moment ago.
  [[nodiscard]] bool showFingerprintMessage(const FingerprintMessageContext& context);

} // namespace lockscreen
