#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

// OpenSSH's security key (FIDO) prompts, recognized so the panel can show them in the user's
// language. The ssh client reads a key's flags and asks "Enter PIN for <type> key <fp>" before
// signing, then shows "Confirm user presence for key <type> <fp>" while the key blinks. ssh-agent
// tries to sign first and, when the key wants the PIN, asks "Enter PIN and confirm user presence
// for <type> key <fp>" instead, with nothing on screen once the PIN is in: the text has to say
// that a touch comes next.
namespace secret_prompt {

  enum class SecurityKeyPromptKind : std::uint8_t {
    Pin,      // "Enter PIN for <type> key <fp>"
    PinTouch, // ssh-agent: "Enter PIN and confirm user presence for <type> key <fp>"
    Touch,    // "Confirm user presence for key <type> <fp>"
  };

  struct SecurityKeyPrompt {
    SecurityKeyPromptKind kind = SecurityKeyPromptKind::Pin;
    std::string type;        // ED25519-SK, ECDSA-SK
    std::string fingerprint; // SHA256:...
    std::string rest;        // the lines after the first (the agent appends where the signature goes)
  };

  // The prompt's first line, if it is one of those; nothing for any other prompt.
  [[nodiscard]] std::optional<SecurityKeyPrompt> parseSecurityKeyPrompt(std::string_view text);

} // namespace secret_prompt
