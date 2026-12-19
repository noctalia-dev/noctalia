#include "secret_prompt/security_key_prompt.h"

namespace secret_prompt {

  namespace {

    // A single word: no spaces, not empty.
    bool word(std::string_view text) { return !text.empty() && !text.contains(' '); }

    // "<type><separator><fingerprint>", with an optional trailing ':'.
    bool split(std::string_view text, std::string_view separator, std::string& type, std::string& fingerprint) {
      if (text.ends_with(':')) {
        text.remove_suffix(1);
      }
      const auto at = text.find(separator);
      if (at == std::string_view::npos) {
        return false;
      }
      const std::string_view first = text.substr(0, at);
      const std::string_view second = text.substr(at + separator.size());
      if (!word(first) || !word(second)) {
        return false;
      }
      type = first;
      fingerprint = second;
      return true;
    }

  } // namespace

  std::optional<SecurityKeyPrompt> parseSecurityKeyPrompt(std::string_view text) {
    const auto newline = text.find('\n');
    std::string_view first = text.substr(0, newline);
    while (!first.empty() && first.back() == ' ') {
      first.remove_suffix(1);
    }
    SecurityKeyPrompt prompt;
    if (newline != std::string_view::npos) {
      prompt.rest = text.substr(newline + 1);
    }
    constexpr std::string_view kPinTouch = "Enter PIN and confirm user presence for ";
    constexpr std::string_view kPin = "Enter PIN for ";
    constexpr std::string_view kTouch = "Confirm user presence for key ";
    if (first.starts_with(kPinTouch)
        && split(first.substr(kPinTouch.size()), " key ", prompt.type, prompt.fingerprint)) {
      prompt.kind = SecurityKeyPromptKind::PinTouch;
      return prompt;
    }
    if (first.starts_with(kPin) && split(first.substr(kPin.size()), " key ", prompt.type, prompt.fingerprint)) {
      prompt.kind = SecurityKeyPromptKind::Pin;
      return prompt;
    }
    if (first.starts_with(kTouch) && split(first.substr(kTouch.size()), " ", prompt.type, prompt.fingerprint)) {
      prompt.kind = SecurityKeyPromptKind::Touch;
      return prompt;
    }
    return std::nullopt;
  }

} // namespace secret_prompt
