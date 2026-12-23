#include "secret_prompt/askpass_text.h"
#include "tests/test_check.h"

#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace {

  using secret_prompt::AskpassAsk;
  using secret_prompt::AskpassKind;
  using secret_prompt::AskpassText;
  using secret_prompt::classifyAskpass;
  using Lines = std::vector<std::string>;

  constexpr const char* kUnlockKey = "auth.secret-prompt.unlock-ssh-key";
  constexpr const char* kUnlockSecurityKey = "auth.secret-prompt.unlock-security-key";
  constexpr const char* kVerifyHostKey = "auth.secret-prompt.verify-host-key";
  constexpr const char* kSshTitle = "auth.secret-prompt.ssh-title";

  // A prompt in its own words: all of its lines go under the heading, the first without its colon.
  Lines under(const std::string& first, Lines rest = {}) {
    if (first.empty()) {
      return rest;
    }
    rest.insert(rest.begin(), first);
    return rest;
  }

  bool
  is(const AskpassText& text, AskpassKind kind, const std::string& key, const std::string& heading,
     const Lines& details, bool retry = false) {
    return text.kind == kind
        && text.headingKey == key
        && text.heading == heading
        && text.details == details
        && text.retry == retry;
  }

  AskpassText secret(const char* prompt) { return classifyAskpass(AskpassAsk::Secret, prompt); }
  AskpassText text(const char* prompt) { return classifyAskpass(AskpassAsk::Text, prompt); }

  void testKeyPassphrasesNameTheKey() {
    const std::vector<std::pair<const char*, const char*>> cases{
        {"Enter passphrase for key '/k/id': ", "/k/id"},
        {"Enter passphrase for key '/k/it's': ", "/k/it's"},
        {"Enter passphrase for \"/k/a b\": ", "/k/a b"},
        {"Enter passphrase for /k/id: ", "/k/id"},
        {"Enter passphrase for /k/a:b: ", "/k/a:b"},
        {"Enter passphrase for /k/id (will confirm each use): ", "/k/id"},
        {"Enter passphrase for PKCS#11: ", "PKCS#11"},
    };
    for (const auto& [prompt, path] : cases) {
      TEST_CHECK(is(secret(prompt), AskpassKind::Passphrase, kUnlockKey, "Unlock SSH Key", {path}));
    }
    TEST_CHECK(secret("Enter passphrase: ").details.empty());
  }

  void testPassphraseRetry() {
    TEST_CHECK(
        is(secret("Bad passphrase, try again for /k/id: "), AskpassKind::Passphrase, kUnlockKey, "Unlock SSH Key",
           {"/k/id"}, true)
    );
  }

  void testPins() {
    TEST_CHECK(
        is(secret("Enter PIN for ED25519-SK key /k/sk: "), AskpassKind::Pin, kUnlockSecurityKey, "Unlock Security Key",
           {"ED25519-SK key /k/sk"})
    );
    TEST_CHECK(secret("Enter PIN for 'My token': ").details == Lines{"My token"});
    const auto agent = secret("Enter PIN and confirm user presence for ED25519-SK key SHA256:abc: ");
    TEST_CHECK(is(agent, AskpassKind::Pin, kUnlockSecurityKey, "Unlock Security Key", {"ED25519-SK key SHA256:abc"}));
    TEST_CHECK(agent.touchAfter);
    TEST_CHECK(!secret("Enter PIN for ED25519-SK key /k/sk: ").touchAfter);
    for (const auto& [prompt, subject] : std::vector<std::pair<const char*, const char*>>{
             {"Enter PIN for authenticator: ", "authenticator"},
             {"Enter PIN for CA key: ", "CA key"},
             {"Enter PIN for ED25519-SK key: ", "ED25519-SK key"},
         }) {
      TEST_CHECK(is(secret(prompt), AskpassKind::Pin, kUnlockSecurityKey, "Unlock Security Key", {subject}));
    }
  }

  void testServerPassword() {
    TEST_CHECK(
        is(secret("me@example.com's password: "), AskpassKind::Password, "auth.secret-prompt.ssh-login",
           "Log In over SSH", {"me@example.com"})
    );
  }

  void testOwnWords() {
    const std::vector<std::tuple<const char*, const char*, Lines>> cases{
        {"(me@host) Verification code: ", "(me@host) Verification code", {}},
        {"(me@host) Enter passphrase for key '/k/id': ", "(me@host) Enter passphrase for key '/k/id'", {}},
        {"Line one\nPassword: ", "Line one", {"Password:"}},
        {"Again and again: ", "Again and again", {}},
        {"Password for '': ", "Password for ''", {}},
        {"", "", {}},
    };
    for (const auto& [prompt, heading, details] : cases) {
      TEST_CHECK(is(secret(prompt), AskpassKind::Unknown, kSshTitle, "SSH Authentication", under(heading, details)));
    }
  }

  void testNewPassphrases() {
    for (const auto& [prompt, heading] : std::vector<std::pair<const char*, const char*>>{
             {"Enter passphrase (empty for no passphrase): ", "Enter passphrase (empty for no passphrase)"},
             {"Enter new passphrase (empty for no passphrase): ", "Enter new passphrase (empty for no passphrase)"},
             {"Enter passphrase for \"/k/id\" (empty for no passphrase): ",
              "Enter passphrase for \"/k/id\" (empty for no passphrase)"},
             {"Enter same passphrase again: ", "Enter same passphrase again"},
             {"Enter old passphrase: ", "Enter old passphrase"},
         }) {
      TEST_CHECK(is(
          secret(prompt), AskpassKind::Passphrase, "auth.secret-prompt.key-passphrase", "Key Passphrase", under(heading)
      ));
    }
  }

  void testOtherPasswords() {
    for (const auto& [prompt, heading] : std::vector<std::pair<const char*, const char*>>{
             {"Enter me@example.com's old password: ", "Enter me@example.com's old password"},
             {"Enter me@example.com's new password: ", "Enter me@example.com's new password"},
             {"Retype me@example.com's new password: ", "Retype me@example.com's new password"},
             {"Enter lock password: ", "Enter lock password"},
             {"Again: ", "Again"},
             {"Enter password:", "Enter password"},
             {"Password for 'https://me@github.com': ", "Password for 'https://me@github.com'"},
             {"Password: ", "Password"},
             {"(me@host) Password: ", "(me@host) Password"},
             {"(me@host) password: ", "(me@host) password"},
         }) {
      TEST_CHECK(
          is(secret(prompt), AskpassKind::Password, "auth.secret-prompt.password-required", "Password Required",
             under(heading))
      );
    }
  }

  constexpr const char* kHostKey = "The authenticity of host 'h (192.0.2.1)' can't be established.\n"
                                   "ED25519 key fingerprint is: SHA256:abc.\n"
                                   "Are you sure you want to continue connecting (yes/no/[fingerprint])? ";

  void testHostKeyQuestions() {
    const auto host = text(kHostKey);
    TEST_CHECK(host.kind == AskpassKind::Question);
    TEST_CHECK(host.headingKey == kVerifyHostKey);
    TEST_CHECK(
        host.details
        == Lines{
            "The authenticity of host 'h (192.0.2.1)' can't be established.", "ED25519 key fingerprint is: SHA256:abc."
        }
    );
    TEST_CHECK(host.fingerprint);
    TEST_CHECK(!host.retry);
    TEST_CHECK(!text("Warning: x\nAre you sure you want to continue connecting (yes/no)? ").fingerprint);

    const auto again = text("Please type 'yes', 'no' or the fingerprint: ");
    TEST_CHECK(again.headingKey == kVerifyHostKey && again.details.empty() && again.retry && again.fingerprint);
    const auto yesNo = text("Please type 'yes' or 'no': ");
    TEST_CHECK(yesNo.headingKey == kVerifyHostKey && yesNo.retry && !yesNo.fingerprint);

    const auto update = text("The server has updated its host keys.\nAccept updated hostkeys? (yes/no): ");
    TEST_CHECK(update.headingKey == "auth.secret-prompt.accept-host-keys");
    TEST_CHECK(update.details == Lines{"The server has updated its host keys."});

    TEST_CHECK(
        is(text("(me@host) Trust me\nAre you sure you want to continue connecting (yes/no)? "), AskpassKind::Question,
           kSshTitle, "SSH Authentication",
           {"(me@host) Trust me", "Are you sure you want to continue connecting (yes/no)?"})
    );
  }

  void testGitUsername() {
    constexpr const char* kUsername = "auth.secret-prompt.username-required";
    TEST_CHECK(
        is(text("Username for 'https://github.com': "), AskpassKind::Username, kUsername, "Username Required",
           {"Username for 'https://github.com'"})
    );
    TEST_CHECK(is(text("Username: "), AskpassKind::Username, kUsername, "Username Required", {"Username"}));
    // Only the client turns it visible: as a secret it stays unknown.
    TEST_CHECK(secret("Username for 'https://github.com': ").kind == AskpassKind::Unknown);
    for (const char* prompt :
         {"Username for '': ", "x\nUsername for 'https://github.com': ", "Password for 'https://me@github.com': "}) {
      TEST_CHECK(text(prompt).kind != AskpassKind::Username);
    }
    TEST_CHECK(secret_prompt::isGitUsernamePrompt("Username for 'https://github.com': "));
    TEST_CHECK(secret_prompt::isGitUsernamePrompt("Username:"));
    TEST_CHECK(!secret_prompt::isGitUsernamePrompt("Username for '': "));
    TEST_CHECK(!secret_prompt::isGitUsernamePrompt("username: "));
    TEST_CHECK(!secret_prompt::isGitUsernamePrompt("Enter your user name: "));
  }

  void testConfirmations() {
    TEST_CHECK(
        is(classifyAskpass(AskpassAsk::Confirm, "Allow use of key /k/id?\nKey fingerprint SHA256:abc."),
           AskpassKind::Confirm, "auth.secret-prompt.allow-key", "Allow Use of SSH Key?",
           {"/k/id", "Key fingerprint SHA256:abc."})
    );
    TEST_CHECK(
        is(classifyAskpass(AskpassAsk::Confirm, "Something else?\nmore"), AskpassKind::Confirm,
           "auth.secret-prompt.confirm-title", "Confirmation Required", {"Something else?", "more"})
    );
  }

  void testNotifications() {
    TEST_CHECK(
        is(classifyAskpass(AskpassAsk::Notify, "Confirm user presence for key ED25519-SK SHA256:abc"),
           AskpassKind::Touch, "auth.secret-prompt.use-security-key", "Use Security Key", {"ED25519-SK SHA256:abc"})
    );
    TEST_CHECK(secret("Confirm user presence for key k").kind != AskpassKind::Touch);
    TEST_CHECK(
        is(classifyAskpass(AskpassAsk::Notify, "Hello\nworld"), AskpassKind::Notify, "auth.secret-prompt.ssh-notice",
           "SSH Notice", {"Hello", "world"})
    );
  }

} // namespace

int main() {
  testKeyPassphrasesNameTheKey();
  testPassphraseRetry();
  testPins();
  testServerPassword();
  testOwnWords();
  testNewPassphrases();
  testOtherPasswords();
  testHostKeyQuestions();
  testGitUsername();
  testConfirmations();
  testNotifications();
  return 0;
}
