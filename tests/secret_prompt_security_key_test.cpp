#include "secret_prompt/security_key_prompt.h"
#include "tests/test_check.h"

namespace {

  using secret_prompt::parseSecurityKeyPrompt;
  using secret_prompt::SecurityKeyPromptKind;

  void testPrompts() {
    const auto pin = parseSecurityKeyPrompt("Enter PIN for ED25519-SK key SHA256:abc/+x:");
    TEST_CHECK(pin && pin->kind == SecurityKeyPromptKind::Pin);
    TEST_CHECK(pin->type == "ED25519-SK" && pin->fingerprint == "SHA256:abc/+x" && pin->rest.empty());

    const auto agent = parseSecurityKeyPrompt("Enter PIN and confirm user presence for ECDSA-SK key SHA256:abc: ");
    TEST_CHECK(agent && agent->kind == SecurityKeyPromptKind::PinTouch);
    TEST_CHECK(agent->type == "ECDSA-SK" && agent->fingerprint == "SHA256:abc");

    // The agent's notice says where the signature goes on the next lines; they are kept.
    const auto touch = parseSecurityKeyPrompt("Confirm user presence for key ED25519-SK SHA256:x\nfor github.com");
    TEST_CHECK(touch && touch->kind == SecurityKeyPromptKind::Touch);
    TEST_CHECK(touch->fingerprint == "SHA256:x" && touch->rest == "for github.com");
  }

  void testOthers() {
    for (const char* text : {
             "",
             "Enter passphrase for key '/home/u/.ssh/id_ed25519':",
             "Enter PIN for authenticator:",
             "Enter PIN for ED25519-SK key :",
             "Enter PIN for  key SHA256:abc:",
             "Confirm user presence for key ED25519-SK",
             "Allow use of key ED25519-SK SHA256:x?",
         }) {
      TEST_CHECK(!parseSecurityKeyPrompt(text));
    }
  }

} // namespace

int main() {
  testPrompts();
  testOthers();
  return 0;
}
