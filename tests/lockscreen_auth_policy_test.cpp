#include "shell/lockscreen/lockscreen_auth_policy.h"
#include "tests/test_check.h"

using lockscreen::AuthPolicy;
using lockscreen::FingerprintMessageContext;
using lockscreen::showFingerprintMessage;

namespace {

  // Counts unlocks the way LockScreen does: each accepted result calls unlock() once.
  struct Controller {
    AuthPolicy policy;
    int unlocks = 0;

    void passwordResult(std::uint64_t generation, bool success) {
      if (success && policy.acceptPasswordSuccess(generation)) {
        ++unlocks;
      }
    }
    void fingerprintMatch() {
      if (policy.acceptFingerprintMatch()) {
        ++unlocks;
      }
    }
  };

  void matchDuringPasswordCheckUnlocksOnce() {
    Controller c;
    c.policy.beginLock();
    const auto check = c.policy.beginPasswordCheck();
    TEST_CHECK(check.has_value());
    c.fingerprintMatch();
    c.passwordResult(*check, true); // PAM answers late: already unlocked by the finger
    TEST_CHECK(c.unlocks == 1);
    TEST_CHECK(!c.policy.beginPasswordCheck().has_value());
  }

  void passwordThenLateMatchUnlocksOnce() {
    Controller c;
    c.policy.beginLock();
    const auto check = c.policy.beginPasswordCheck();
    c.passwordResult(*check, true);
    c.fingerprintMatch();
    TEST_CHECK(c.unlocks == 1);
  }

  void earlierCheckDoesNotCount() {
    Controller c;
    c.policy.beginLock();
    const auto first = c.policy.beginPasswordCheck();
    const auto second = c.policy.beginPasswordCheck();
    TEST_CHECK(!c.policy.isCurrent(*first));
    c.passwordResult(*first, true);
    TEST_CHECK(c.unlocks == 0);
    c.passwordResult(*second, true);
    TEST_CHECK(c.unlocks == 1);

    // A new lock discards a check left over from the previous one.
    Controller d;
    d.policy.beginLock();
    const auto stale = d.policy.beginPasswordCheck();
    d.policy.beginLock();
    d.passwordResult(*stale, true);
    TEST_CHECK(d.unlocks == 0);
  }

  // Switch user, or another VT: nothing arriving while the session is inactive may unlock it, and a
  // check started before the switch does not count after coming back either.
  void inactiveSessionUnlocksNothing() {
    Controller c;
    c.policy.beginLock();
    TEST_CHECK(c.policy.readerAllowed());
    const auto check = c.policy.beginPasswordCheck();
    c.policy.setSessionActive(false);
    c.fingerprintMatch();
    c.passwordResult(*check, true);
    TEST_CHECK(!c.policy.isCurrent(*check));
    TEST_CHECK(!c.policy.beginPasswordCheck().has_value());
    TEST_CHECK(!c.policy.readerAllowed());
    TEST_CHECK(c.unlocks == 0);

    c.policy.setSessionActive(true);
    c.passwordResult(*check, true);
    TEST_CHECK(c.unlocks == 0);
    c.fingerprintMatch();
    TEST_CHECK(c.unlocks == 1);
  }

  // logind silent: a fresh password may still unlock, but the reader stays with whoever holds the seat,
  // and a check started before the silence does not count.
  void unknownActivityKeepsThePasswordOnly() {
    Controller c;
    c.policy.beginLock();
    const auto before = c.policy.beginPasswordCheck();
    c.policy.setActivity(lockscreen::SessionActivity::Unknown);
    TEST_CHECK(!c.policy.isCurrent(*before));
    TEST_CHECK(!c.policy.readerAllowed());
    c.fingerprintMatch();
    TEST_CHECK(c.unlocks == 0);
    const auto fresh = c.policy.beginPasswordCheck();
    TEST_CHECK(fresh.has_value());
    c.passwordResult(*fresh, true);
    TEST_CHECK(c.unlocks == 1);

    // Without logind at all there is nothing to wait for.
    AuthPolicy untracked;
    untracked.beginLock();
    TEST_CHECK(untracked.activity() == lockscreen::SessionActivity::Untracked);
    TEST_CHECK(untracked.readerAllowed());
  }

  void fingerprintMessages() {
    // Typing or checking a password: the reader stays quiet.
    TEST_CHECK(!showFingerprintMessage({.passwordTyped = true, .state = FingerprintState::NoMatch}));
    TEST_CHECK(!showFingerprintMessage({.authenticating = true, .isError = true, .state = FingerprintState::NoMatch}));
    // Nothing else on the status line: any message shows.
    TEST_CHECK(showFingerprintMessage({.state = FingerprintState::Ready}));
    // A rejected password stays until something happens at the reader.
    const FingerprintMessageContext ready{.lockErrorShown = true, .state = FingerprintState::Ready};
    TEST_CHECK(!showFingerprintMessage(ready));
    TEST_CHECK(showFingerprintMessage({.lockErrorShown = true, .state = FingerprintState::FingerPresent}));
    TEST_CHECK(showFingerprintMessage({.lockErrorShown = true, .state = FingerprintState::Retry}));
    TEST_CHECK(showFingerprintMessage({.lockErrorShown = true, .isError = true, .state = FingerprintState::NoMatch}));
    // "Did not match" stays readable while the reader re-arms; a finger down or a new error does not wait.
    TEST_CHECK(!showFingerprintMessage({.fingerprintErrorHeld = true, .state = FingerprintState::Ready}));
    TEST_CHECK(showFingerprintMessage({.fingerprintErrorHeld = true, .state = FingerprintState::FingerPresent}));
    TEST_CHECK(
        showFingerprintMessage({.fingerprintErrorHeld = true, .isError = true, .state = FingerprintState::NoMatch})
    );
  }

} // namespace

int main() {
  matchDuringPasswordCheckUnlocksOnce();
  passwordThenLateMatchUnlocksOnce();
  earlierCheckDoesNotCount();
  inactiveSessionUnlocksNothing();
  unknownActivityKeepsThePasswordOnly();
  fingerprintMessages();
  return 0;
}
