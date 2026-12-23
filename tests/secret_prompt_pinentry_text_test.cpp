#include "secret_prompt/pinentry_text.h"
#include "tests/test_check.h"

#include <string>
#include <vector>

namespace {

  using secret_prompt::pinentryAsksForPin;
  using secret_prompt::singleLine;
  using secret_prompt::splitPinentryText;
  using Lines = std::vector<std::string>;

  void testKeyPassphrase() {
    const auto text = splitPinentryText(
        "",
        "Please enter the passphrase to unlock the OpenPGP secret key:\n\"Alice <alice@example.org>\"\n"
        "255-bit EDDSA key, ID 0123456789ABCDEF,\ncreated 2025-01-01.\n",
        ""
    );
    TEST_CHECK(text.heading == "Please enter the passphrase to unlock the OpenPGP secret key");
    TEST_CHECK(
        text.details
        == Lines{"\"Alice <alice@example.org>\"", "255-bit EDDSA key, ID 0123456789ABCDEF, created 2025-01-01."}
    );
    TEST_CHECK(text.error.empty());
  }

  void testUserLanguageUnread() {
    const auto text = splitPinentryText(
        "", "Por favor digite a frase secreta para desbloquear a chave secreta OpenPGP:\n\"Alice\"\n", ""
    );
    TEST_CHECK(text.heading == "Por favor digite a frase secreta para desbloquear a chave secreta OpenPGP");
    TEST_CHECK(text.details == Lines{"\"Alice\""});
  }

  void testCardPin() {
    const auto text = splitPinentryText("", "Please unlock the card\n\nNumber: 0006 12345678\nHolder: Alice\n", "");
    TEST_CHECK(text.heading == "Please unlock the card");
    TEST_CHECK(text.details == Lines{"Number: 0006 12345678", "Holder: Alice"});
  }

  void testTitleOnlyWithoutDescription() {
    TEST_CHECK(splitPinentryText("Unlock", "Body", "").heading == "Body");
    const auto titled = splitPinentryText("Unlock:", "", "");
    TEST_CHECK(titled.heading == "Unlock");
    TEST_CHECK(titled.details.empty());
    TEST_CHECK(splitPinentryText("", "", "").heading.empty());
  }

  void testErrorOneLine() {
    TEST_CHECK(splitPinentryText("", "x", "Bad PIN\n(2 tries left)").error == "Bad PIN (2 tries left)");
  }

  void testWhiteSpaceFolds() {
    TEST_CHECK(singleLine("  a\n\tb  ") == "a b");
    const auto text = splitPinentryText(
        "", "  An ssh process requested the use of key\n  ED25519 SHA256:x\n  (comment)\nDo you want to allow this?", ""
    );
    TEST_CHECK(text.details == Lines{"ED25519 SHA256:x", "(comment)", "Do you want to allow this?"});
  }

  void testWrappedSentenceHeadsWhole() {
    const auto wrapped = splitPinentryText("", "Introduza a frase-secreta para\nproteger a sua nova chave", "");
    TEST_CHECK(wrapped.heading == "Introduza a frase-secreta para proteger a sua nova chave");
    TEST_CHECK(wrapped.details.empty());
    const auto two =
        splitPinentryText("", "You have not entered a passphrase!\nAn empty passphrase is not allowed.", "");
    TEST_CHECK(two.heading == "You have not entered a passphrase!");
    TEST_CHECK(two.details == Lines{"An empty passphrase is not allowed."});
  }

  void testSshKeyIndentedLines() {
    const auto text =
        splitPinentryText("", "Please enter the passphrase for the ssh key\n  ED25519 SHA256:x\n  (alice@laptop)", "");
    TEST_CHECK(text.heading == "Please enter the passphrase for the ssh key");
    TEST_CHECK(text.details == Lines{"ED25519 SHA256:x", "(alice@laptop)"});
  }

  void testAsksForPin() {
    TEST_CHECK(pinentryAsksForPin("PIN:"));
    TEST_CHECK(pinentryAsksForPin("Admin PIN"));
    TEST_CHECK(pinentryAsksForPin("PUK"));
    TEST_CHECK(!pinentryAsksForPin("Passphrase:"));
    TEST_CHECK(!pinentryAsksForPin("Frase secreta:"));
    TEST_CHECK(!pinentryAsksForPin("PINGUIM"));
  }

  void testTitleKeys() {
    using secret_prompt::pinentryTitleKey;
    using secret_prompt::PromptKind;
    TEST_CHECK(pinentryTitleKey(PromptKind::Pin, false, false) == "auth.secret-prompt.unlock-gpg-key");
    TEST_CHECK(pinentryTitleKey(PromptKind::Pin, true, false) == "auth.secret-prompt.unlock-card");
    TEST_CHECK(pinentryTitleKey(PromptKind::Pin, false, true) == "auth.secret-prompt.set-passphrase");
    TEST_CHECK(pinentryTitleKey(PromptKind::Pin, true, true) == "auth.secret-prompt.set-pin");
    TEST_CHECK(pinentryTitleKey(PromptKind::Confirm, true, true) == "auth.secret-prompt.gpg-confirm");
    TEST_CHECK(pinentryTitleKey(PromptKind::Message, false, false) == "auth.secret-prompt.gpg-notice");
  }

} // namespace

int main() {
  testKeyPassphrase();
  testUserLanguageUnread();
  testCardPin();
  testTitleOnlyWithoutDescription();
  testErrorOneLine();
  testWhiteSpaceFolds();
  testWrappedSentenceHeadsWhole();
  testSshKeyIndentedLines();
  testAsksForPin();
  testTitleKeys();
  return 0;
}
