#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// What the secret prompt panel reads out of OpenSSH's prompts, in the polkit panel's anatomy: the
// heading says what is asked for, translated, and the lines under it name what it is about in
// OpenSSH's own words (a key's path, a host, a fingerprint):
//
//   "Enter passphrase for key '/k/id': "   -> Unlock SSH Key / /k/id
//   "Enter PIN for ED25519-SK key /k/sk: " -> Unlock Security Key / ED25519-SK key /k/sk
//   "Enter PIN and confirm user presence for ED25519-SK key SHA256:x: " (ssh-agent)
//                                          -> Unlock Security Key / ED25519-SK key SHA256:x
//   "Confirm user presence for key ED25519-SK SHA256:x"
//                                          -> Use Security Key / ED25519-SK SHA256:x
//
// Prompts OpenSSH writes from its own fixed text get a heading of their own. Anything else (a
// server's keyboard-interactive prompts, ssh-keygen's, a prompt from another program) gets a heading
// for its kind (SSH Authentication, Password Required, …) and all of its lines under it:
//
//   "(alice@host) Verification code: "    -> SSH Authentication / (alice@host) Verification code
namespace secret_prompt {

  // How ssh asks: the client's request kind (secret, visible answer, confirmation, notice).
  enum class AskpassAsk : std::uint8_t {
    Secret,
    Text,
    Confirm,
    Notify,
  };

  enum class AskpassKind : std::uint8_t {
    Passphrase, // a key's passphrase, or ssh-keygen's new ones
    Pin,        // a security key's or token's PIN
    Password,   // a login or another password
    Unknown,    // something else to type in secret
    Question,   // a yes/no question, typed visibly
    Username,   // Git's HTTPS username, typed visibly
    Confirm,    // ssh-add -c
    Touch,      // a security key waiting for its touch
    Notify,     // any other notice
  };

  struct AskpassText {
    AskpassKind kind = AskpassKind::Unknown;
    // The i18n key of the heading, always set.
    std::string headingKey;
    // The English heading for `headingKey`.
    std::string heading;
    std::vector<std::string> details;
    // A passphrase or yes/no question asked again after an answer OpenSSH didn't take.
    bool retry = false;
    // A host key question that also takes the fingerprint as its answer.
    bool fingerprint = false;
    // ssh-agent's PIN prompt for a verify-required key: the key waits for its touch once the PIN
    // is in, and OpenSSH asks nothing more for it.
    bool touchAfter = false;
  };

  [[nodiscard]] AskpassText classifyAskpass(AskpassAsk ask, std::string_view prompt);

  // Git's prompt for an HTTPS username, exactly: "Username for '<url>':" or "Username:", on one
  // line. Git asks it with the answer echoed, which never reaches the askpass, so only its text
  // tells it from a secret.
  // Header-only: noctalia-askpass, which links only libc, reads it too.
  [[nodiscard]] inline bool isGitUsernamePrompt(std::string_view prompt) {
    while (!prompt.empty() && (prompt.back() == ' ' || prompt.back() == '\n' || prompt.back() == '\t')) {
      prompt.remove_suffix(1);
    }
    if (prompt == "Username:") {
      return true;
    }
    constexpr std::string_view kPrefix = "Username for '";
    constexpr std::string_view kSuffix = "':";
    return prompt.starts_with(kPrefix)
        && prompt.ends_with(kSuffix)
        && prompt.size() > kPrefix.size() + kSuffix.size()
        && !prompt.contains('\n');
  }

} // namespace secret_prompt
