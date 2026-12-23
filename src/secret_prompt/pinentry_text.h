#pragma once

#include "secret_prompt/protocol.h"

#include <string>
#include <string_view>
#include <vector>

// What the secret prompt panel shows of gpg-agent's texts, in the polkit panel's anatomy: the
// description's first sentence heads, the lines after it follow (the key's user ID and ID, a card's
// number and holder):
//
//   "Please enter the passphrase to unlock the OpenPGP secret key:\n
//    \"Alice <alice@example.org>\"\n255-bit EDDSA key, ID ABCD,\ncreated 2025-01-01."
//     -> Please enter the passphrase to unlock the OpenPGP secret key
//        "Alice <alice@example.org>"
//        255-bit EDDSA key, ID ABCD, created 2025-01-01.
//
// gpg-agent writes these texts in the user's language already, so they are only split into lines
// here, never read for their meaning.
namespace secret_prompt {

  struct PinentryText {
    // The description's first sentence without the colon that ends a prompt; the title when there
    // is no description; empty when there is neither (the panel then names GnuPG).
    std::string heading;
    // The description's other lines.
    std::vector<std::string> details;
    // gpg-agent's error (a wrong passphrase, the tries left) on one line.
    std::string error;
  };

  // Runs of white space, newlines included, as one space, trimmed.
  [[nodiscard]] std::string singleLine(std::string_view text);

  [[nodiscard]] PinentryText
  splitPinentryText(std::string_view title, std::string_view description, std::string_view error);

  // gpg-agent's SETPROMPT asks for a card's PIN (or PUK) rather than a key's passphrase. Its text is
  // translated, but the word "PIN" stays in every catalog.
  [[nodiscard]] bool pinentryAsksForPin(std::string_view prompt);

  // The prompt's title, an i18n key, from what is asked for only: gpg-agent's texts go under it.
  //   GETPIN          -> Unlock GnuPG Key, or Unlock OpenPGP Card for a PIN;
  //                      Set Passphrase or Set PIN when asked twice (a new one);
  //   CONFIRM/MESSAGE -> GnuPG Confirmation / GnuPG Notice.
  [[nodiscard]] std::string_view pinentryTitleKey(PromptKind kind, bool asksForPin, bool wantsRepeat);

} // namespace secret_prompt
