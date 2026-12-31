#include "auth/pam_authenticator.h"
#include "tests/test_check.h"

#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

// Drives PamAuthenticator against scripted stand-ins for noctalia-pam-helper (wire format in
// auth/pam_helper_protocol.h).

namespace {

  const PamAuthenticator::Messages kMessages{
      .startFailed = "start failed",
      .userUnavailable = "user unavailable",
      .authenticationFailed = "authentication failed",
  };

  std::filesystem::path gDir;

  void useHelper(const std::string& body) {
    const auto path = gDir / "helper.sh";
    {
      std::ofstream out(path, std::ios::trunc);
      out << "#!/bin/sh\n" << body << "\n";
    }
    TEST_CHECK(::chmod(path.c_str(), 0700) == 0);
    TEST_CHECK(::setenv("NOCTALIA_PAM_HELPER_PATH", path.c_str(), 1) == 0);
  }

  // printf escapes for frames: version, status, i32 rc.
  constexpr const char* kSuccessFrame = R"(printf '\001\000\000\000\000\000')";
  constexpr const char* kFailedFrame = R"(printf '\001\001\007\000\000\000')"; // rc 7: PAM_AUTH_ERR

  sigset_t currentMask() {
    sigset_t mask;
    TEST_CHECK(::pthread_sigmask(SIG_BLOCK, nullptr, &mask) == 0);
    return mask;
  }

  // The password frame is 5 header bytes plus the password.
  std::string consumePassword(std::size_t passwordBytes) {
    return "head -c " + std::to_string(5 + passwordBytes) + " > /dev/null";
  }

  void successIsReported() {
    useHelper(consumePassword(2) + "\n" + kSuccessFrame + "\nexit 0");
    const auto result = PamAuthenticator{}.authenticateCurrentUser("pw", kMessages);
    TEST_CHECK(result.success);
  }

  void failureIsReported() {
    useHelper(consumePassword(2) + "\n" + kFailedFrame + "\nexit 1");
    const auto result = PamAuthenticator{}.authenticateCurrentUser("pw", kMessages);
    TEST_CHECK(!result.success);
    TEST_CHECK(!result.message.empty());
  }

  void missingReplyFails() {
    useHelper("exit 1");
    const auto result = PamAuthenticator{}.authenticateCurrentUser("pw", kMessages);
    TEST_CHECK(!result.success);
    TEST_CHECK(result.message == kMessages.startFailed);
  }

  // A helper that dies mid-write must not deliver SIGPIPE or leave the signal state changed.
  void closedHelperDoesNotRaiseSigpipe() {
    // Larger than a pipe buffer, so the write is still in flight when the helper exits.
    const std::string password(64 * 1024, 'x');
    useHelper("exec 0<&-\nexit 1");

    TEST_CHECK(::signal(SIGPIPE, SIG_DFL) != SIG_ERR);
    const sigset_t before = currentMask();
    const auto result = PamAuthenticator{}.authenticateCurrentUser(password, kMessages);
    TEST_CHECK(!result.success);

    const sigset_t after = currentMask();
    TEST_CHECK(::sigismember(&before, SIGPIPE) == ::sigismember(&after, SIGPIPE));
    sigset_t pending;
    TEST_CHECK(::sigpending(&pending) == 0);
    TEST_CHECK(::sigismember(&pending, SIGPIPE) == 0);
  }

  // The answer is written long after the password, possibly to a helper that has since died.
  void closedHelperDoesNotRaiseSigpipeOnConfirmation() {
    useHelper(consumePassword(2) + R"(
printf '\001\004\000\000\000\000'
exit 1)");

    TEST_CHECK(::signal(SIGPIPE, SIG_DFL) != SIG_ERR);
    const sigset_t before = currentMask();
    const PamAuthenticator::Hooks hooks{.onConfirm = [] {
      // By now the helper has exited.
      ::usleep(300 * 1000);
      return true;
    }};
    const auto result = PamAuthenticator{}.authenticateCurrentUser("pw", kMessages, hooks);
    TEST_CHECK(!result.success);

    const sigset_t after = currentMask();
    TEST_CHECK(::sigismember(&before, SIGPIPE) == ::sigismember(&after, SIGPIPE));
    sigset_t pending;
    TEST_CHECK(::sigpending(&pending) == 0);
    TEST_CHECK(::sigismember(&pending, SIGPIPE) == 0);
  }

  // An info frame, then a confirmation request; the helper succeeds only if the answer is 1.
  std::string gazeHelper() {
    return consumePassword(2)
        + R"(
printf '\001\005\000\000\000\000\003\000\000\000abc'
printf '\001\004\000\000\000\000'
answer=$(head -c 1 | od -An -tu1 | tr -d ' ')
if [ "$answer" = "1" ]; then
  )"
        + kSuccessFrame
        + R"(
  exit 0
fi
)"
        + kFailedFrame
        + "\nexit 1";
  }

  void messagesAndConfirmationReachTheShell() {
    useHelper(gazeHelper());
    std::vector<std::string> messages;
    int confirmations = 0;
    const PamAuthenticator::Hooks hooks{
        .onMessage = [&](const std::string& token, bool isError) { messages.push_back(token + (isError ? "!" : "")); },
        .onConfirm =
            [&] {
              ++confirmations;
              return true;
            },
    };
    const auto result = PamAuthenticator{}.authenticateCurrentUser("pw", kMessages, hooks);
    TEST_CHECK(result.success);
    TEST_CHECK(!result.declined);
    TEST_CHECK(confirmations == 1);
    TEST_CHECK(messages == std::vector<std::string>{"abc"});
  }

  void decliningConfirmationFails() {
    useHelper(gazeHelper());
    const PamAuthenticator::Hooks hooks{.onConfirm = [] { return false; }};
    const auto result = PamAuthenticator{}.authenticateCurrentUser("pw", kMessages, hooks);
    TEST_CHECK(!result.success);
    TEST_CHECK(result.declined);
  }

  void confirmationWithoutHookIsDeclined() {
    useHelper(gazeHelper());
    const auto result = PamAuthenticator{}.authenticateCurrentUser("pw", kMessages);
    TEST_CHECK(!result.success);
    TEST_CHECK(result.declined);
  }

} // namespace

int main() {
  std::string pattern = (std::filesystem::temp_directory_path() / "noctalia-pam-test-XXXXXX").string();
  TEST_CHECK(::mkdtemp(pattern.data()) != nullptr);
  gDir = pattern;

  successIsReported();
  failureIsReported();
  missingReplyFails();
  closedHelperDoesNotRaiseSigpipe();
  messagesAndConfirmationReachTheShell();
  decliningConfirmationFails();
  closedHelperDoesNotRaiseSigpipeOnConfirmation();
  confirmationWithoutHookIsDeclined();

  std::filesystem::remove_all(gDir);
}
