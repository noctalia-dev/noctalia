#include "secret_prompt/askpass_plan.h"
#include "tests/test_check.h"

#include <string>

namespace {

  using secret_prompt::AskpassMode;
  using secret_prompt::planAskpass;

  void testSecret() {
    const auto plan = planAskpass("Enter passphrase for key '/home/u/.ssh/id_ed25519': ", nullptr);
    TEST_CHECK(plan.mode == AskpassMode::Secret);
    TEST_CHECK(plan.commands.size() == 2);
    TEST_CHECK(plan.commands[0] == "SETDESC Enter passphrase for key '/home/u/.ssh/id_ed25519':");
    TEST_CHECK(plan.commands[1] == "GETPIN");
  }

  void testVisible() {
    const auto user = planAskpass("Username for 'https://github.com': ", "");
    TEST_CHECK(user.commands.front() == "OPTION noctalia-visible-input");
    TEST_CHECK(user.commands.back() == "GETPIN");

    const auto host = planAskpass(
        "The authenticity of host 'h' can't be established.\nAre you sure you want to continue connecting "
        "(yes/no/[fingerprint])? ",
        nullptr
    );
    TEST_CHECK(host.commands.front() == "OPTION noctalia-visible-input");
    TEST_CHECK(host.commands[1].contains("%0AAre you sure"));

    TEST_CHECK(!secret_prompt::askpassWantsVisibleInput("Password for 'https://u@github.com': "));
    const auto bare = planAskpass("Username: ", nullptr);
    TEST_CHECK(bare.commands.front() == "OPTION noctalia-visible-input");
    // Only Git's own prompt: a server's or another program's asking for a user stays secret.
    TEST_CHECK(!secret_prompt::askpassWantsVisibleInput("(me@host) Username: "));
    TEST_CHECK(!secret_prompt::askpassWantsVisibleInput("username: "));
    TEST_CHECK(!secret_prompt::askpassWantsVisibleInput("Enter your user name: "));
    TEST_CHECK(!secret_prompt::askpassWantsVisibleInput("Username for 'https://github.com':\nPassword: "));
  }

  void testConfirmAndInfo() {
    const auto confirm = planAskpass("Allow use of key?", "confirm");
    TEST_CHECK(confirm.mode == AskpassMode::Confirm);
    TEST_CHECK(confirm.commands.back() == "CONFIRM");

    const auto info = planAskpass("Confirm user presence for key ED25519-SK SHA256:x\n", "none");
    TEST_CHECK(info.mode == AskpassMode::Info);
    TEST_CHECK(info.commands.front() == "OPTION noctalia-no-buttons");
    TEST_CHECK(info.commands.back() == "MESSAGE");
    TEST_CHECK(info.commands[1] == "SETDESC Confirm user presence for key ED25519-SK SHA256:x");
  }

  void testTouchNotice() {
    using secret_prompt::touchNoticeAfterPin;
    // ssh-agent's prompt, as it is passed to SSH_ASKPASS.
    TEST_CHECK(
        touchNoticeAfterPin("Enter PIN and confirm user presence for ED25519-SK key SHA256:gdqy3E3+/dz97ta: ")
        == "Confirm user presence for key ED25519-SK SHA256:gdqy3E3+/dz97ta"
    );
    TEST_CHECK(
        touchNoticeAfterPin("Enter PIN and confirm user presence for ECDSA-SK key SHA256:abc:\n")
        == "Confirm user presence for key ECDSA-SK SHA256:abc"
    );
    // The ssh client shows its own notice after the PIN; other prompts have no touch.
    TEST_CHECK(touchNoticeAfterPin("Enter PIN for ED25519-SK key SHA256:abc: ").empty());
    TEST_CHECK(touchNoticeAfterPin("Enter PIN for authenticator: ").empty());
    TEST_CHECK(touchNoticeAfterPin("Enter passphrase for key '/home/u/.ssh/id_ed25519': ").empty());
    TEST_CHECK(touchNoticeAfterPin("Enter PIN and confirm user presence for ED25519-SK key : ").empty());
    TEST_CHECK(touchNoticeAfterPin("Enter PIN and confirm user presence for  key SHA256:abc: ").empty());
  }

  void testClientTouchNotice() {
    using secret_prompt::touchNoticeAfterClientPin;
    // The ssh client's own prompt, for a key file it signs with itself.
    TEST_CHECK(
        touchNoticeAfterClientPin("Enter PIN for ED25519-SK key /home/u/.ssh/id_ed25519_sk: ")
        == "Confirm user presence for key ED25519-SK /home/u/.ssh/id_ed25519_sk"
    );
    TEST_CHECK(
        touchNoticeAfterClientPin("Enter PIN for ECDSA-SK key /home/u/my keys/id_ecdsa_sk:\n")
        == "Confirm user presence for key ECDSA-SK /home/u/my keys/id_ecdsa_sk"
    );
    // ssh-agent's prompt has its own notice; others have no touch.
    TEST_CHECK(
        touchNoticeAfterClientPin("Enter PIN and confirm user presence for ED25519-SK key SHA256:abc: ").empty()
    );
    TEST_CHECK(touchNoticeAfterClientPin("Enter PIN for authenticator: ").empty());
    TEST_CHECK(touchNoticeAfterClientPin("Enter PIN for ED25519 key /home/u/.ssh/id_ed25519: ").empty());
    TEST_CHECK(touchNoticeAfterClientPin("Enter PIN for ED25519-SK key : ").empty());
    TEST_CHECK(touchNoticeAfterClientPin("Enter passphrase for key '/home/u/.ssh/id_ed25519': ").empty());
  }

} // namespace

int main() {
  testSecret();
  testVisible();
  testConfirmAndInfo();
  testTouchNotice();
  testClientTouchNotice();
  return 0;
}
