#include "shell/lockscreen/lockscreen_auth_policy.h"

namespace lockscreen {

  void AuthPolicy::beginLock() {
    ++m_generation;
    m_accepted = false;
  }

  void AuthPolicy::setActivity(SessionActivity activity) {
    if (activity != m_activity && (activity == SessionActivity::Inactive || activity == SessionActivity::Unknown)) {
      ++m_generation;
    }
    m_activity = activity;
  }

  std::optional<std::uint64_t> AuthPolicy::beginPasswordCheck() {
    if (!sessionActive() || m_accepted) {
      return std::nullopt;
    }
    return ++m_generation;
  }

  bool AuthPolicy::isCurrent(std::uint64_t generation) const noexcept {
    return sessionActive() && !m_accepted && generation == m_generation;
  }

  bool AuthPolicy::acceptPasswordSuccess(std::uint64_t generation) {
    if (!isCurrent(generation)) {
      return false;
    }
    m_accepted = true;
    ++m_generation;
    return true;
  }

  bool AuthPolicy::acceptFingerprintMatch() {
    // A match can only come from a reader we were allowed to claim.
    if (!readerAllowed() || m_accepted) {
      return false;
    }
    m_accepted = true;
    ++m_generation; // a password check still running no longer counts
    return true;
  }

  bool showFingerprintMessage(const FingerprintMessageContext& context) {
    if (context.passwordTyped || context.authenticating) {
      return false;
    }
    if (context.fingerprintErrorHeld && !context.isError && context.state == FingerprintState::Ready) {
      return false;
    }
    if (!context.lockErrorShown) {
      return true;
    }
    if (context.isError) {
      return true;
    }
    switch (context.state) {
    case FingerprintState::FingerPresent:
    case FingerprintState::Retry:
    case FingerprintState::NoMatch:
      return true;
    case FingerprintState::Unavailable:
    case FingerprintState::Ready:
    case FingerprintState::Exhausted:
    case FingerprintState::Disconnected:
      return false;
    }
    return false;
  }

} // namespace lockscreen
