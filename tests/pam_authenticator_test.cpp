#include "auth/pam_authenticator.h"
#include "auth/pam_helper_protocol.h"
#include "tests/test_check.h"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <security/pam_appl.h>
#include <string>
#include <string_view>
#include <unistd.h>

// The test binary doubles as a fake noctalia-pam-helper: the authenticator runs
// it through NOCTALIA_PAM_HELPER_PATH, and the scenario named in
// kScenarioEnv picks the reply. No real PAM stack is touched.

namespace {

  constexpr const char* kScenarioEnv = "NOCTALIA_TEST_FAKE_PAM_HELPER";
  constexpr std::string_view kLockedMessage = "The account is locked due to 3 failed logins.";

  const PamAuthenticator::Messages kMessages{
      .startFailed = "start failed",
      .userUnavailable = "user unavailable",
      .authenticationFailed = "authentication failed",
  };

  bool readRequest() {
    std::uint8_t version = 0;
    std::uint32_t len = 0;
    if (!pam_helper::readAll(STDIN_FILENO, &version, sizeof(version))
        || !pam_helper::readAll(STDIN_FILENO, &len, sizeof(len))) {
      return false;
    }
    std::string password(len, '\0');
    return len == 0 || pam_helper::readAll(STDIN_FILENO, password.data(), len);
  }

  int runFakeHelper(std::string_view scenario) {
    if (!readRequest()) {
      return pam_helper::kExitProtocolError;
    }
    if (scenario == "locked") {
      return pam_helper::writeReply(STDOUT_FILENO, pam_helper::Status::Failed, PAM_AUTH_ERR, kLockedMessage)
          ? pam_helper::kExitFailure
          : pam_helper::kExitProtocolError;
    }
    if (scenario == "silent") {
      return pam_helper::writeReply(STDOUT_FILENO, pam_helper::Status::Failed, PAM_AUTH_ERR, {})
          ? pam_helper::kExitFailure
          : pam_helper::kExitProtocolError;
    }
    if (scenario == "multiline") {
      return pam_helper::writeReply(STDOUT_FILENO, pam_helper::Status::Failed, PAM_AUTH_ERR, "Account\nlocked.\t")
          ? pam_helper::kExitFailure
          : pam_helper::kExitProtocolError;
    }
    if (scenario == "invalid-utf8") {
      return pam_helper::writeReply(STDOUT_FILENO, pam_helper::Status::Failed, PAM_AUTH_ERR, "locked \xff")
          ? pam_helper::kExitFailure
          : pam_helper::kExitProtocolError;
    }
    if (scenario == "long") {
      // 1023 ASCII bytes, then a 2-byte character that crosses the limit.
      std::string message(pam_helper::kMaxMessageBytes - 1, 'a');
      message += "\xc3\xa9tail";
      return pam_helper::writeReply(STDOUT_FILENO, pam_helper::Status::Failed, PAM_AUTH_ERR, message)
          ? pam_helper::kExitFailure
          : pam_helper::kExitProtocolError;
    }
    if (scenario == "oversized") {
      const pam_helper::Status status = pam_helper::Status::Failed;
      const std::int32_t rc = PAM_AUTH_ERR;
      const auto len = static_cast<std::uint32_t>(pam_helper::kMaxMessageBytes + 1);
      const std::string message(len, 'a');
      (void)(pam_helper::writeAll(STDOUT_FILENO, &pam_helper::kProtocolVersion, sizeof(pam_helper::kProtocolVersion))
             && pam_helper::writeAll(STDOUT_FILENO, &status, sizeof(status))
             && pam_helper::writeAll(STDOUT_FILENO, &rc, sizeof(rc))
             && pam_helper::writeAll(STDOUT_FILENO, &len, sizeof(len))
             && pam_helper::writeAll(STDOUT_FILENO, message.data(), message.size()));
      return pam_helper::kExitFailure;
    }
    return pam_helper::kExitProtocolError;
  }

  PamAuthenticator::Result authenticateWith(const char* scenario) {
    TEST_CHECK(::setenv(kScenarioEnv, scenario, 1) == 0);
    return PamAuthenticator{}.authenticateCurrentUser("password", kMessages);
  }

  void showsPamMessageForFailure() {
    const auto result = authenticateWith("locked");
    TEST_CHECK(!result.success);
    TEST_CHECK(result.message == kLockedMessage);
  }

  void fallsBackToPamErrorWithoutMessage() {
    const auto result = authenticateWith("silent");
    TEST_CHECK(!result.success);
    TEST_CHECK(result.message == "Authentication failure");
  }

  void flattensControlCharacters() {
    const auto result = authenticateWith("multiline");
    TEST_CHECK(!result.success);
    TEST_CHECK(result.message == "Account locked.");
  }

  void ignoresInvalidUtf8Message() {
    const auto result = authenticateWith("invalid-utf8");
    TEST_CHECK(!result.success);
    TEST_CHECK(result.message == "Authentication failure");
  }

  void cutsLongMessageAtCharacterBoundary() {
    const auto result = authenticateWith("long");
    TEST_CHECK(!result.success);
    TEST_CHECK(result.message == std::string(pam_helper::kMaxMessageBytes - 1, 'a'));
  }

  void rejectsOversizedMessage() {
    const auto result = authenticateWith("oversized");
    TEST_CHECK(!result.success);
    TEST_CHECK(result.message == kMessages.startFailed);
  }

} // namespace

int main() {
  if (const char* scenario = std::getenv(kScenarioEnv); scenario != nullptr) {
    return runFakeHelper(scenario);
  }

  std::array<char, 4096> self{};
  const ssize_t n = ::readlink("/proc/self/exe", self.data(), self.size() - 1);
  TEST_CHECK(n > 0);
  TEST_CHECK(::setenv("NOCTALIA_PAM_HELPER_PATH", self.data(), 1) == 0);

  showsPamMessageForFailure();
  fallsBackToPamErrorWithoutMessage();
  flattensControlCharacters();
  ignoresInvalidUtf8Message();
  cutsLongMessageAtCharacterBoundary();
  rejectsOversizedMessage();
  return EXIT_SUCCESS;
}
