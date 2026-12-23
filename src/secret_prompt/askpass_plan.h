#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace secret_prompt {

  enum class AskpassMode : std::uint8_t {
    Secret,  // answer goes to stdout
    Confirm, // SSH_ASKPASS_PROMPT=confirm: exit status only
    Info,    // SSH_ASKPASS_PROMPT=none: shown until ssh kills us
  };

  struct AskpassPlan {
    AskpassMode mode = AskpassMode::Secret;
    // Assuan commands for a local session, the last one being GETPIN, CONFIRM or MESSAGE.
    std::vector<std::string> commands;
  };

  // `promptEnv` is SSH_ASKPASS_PROMPT (may be null).
  [[nodiscard]] AskpassPlan planAskpass(std::string_view prompt, const char* promptEnv);
  // Prompts that ask for Git's HTTPS username or a yes/no answer rather than a secret.
  [[nodiscard]] bool askpassWantsVisibleInput(std::string_view prompt);

  // ssh-agent asks for a security key's PIN as "Enter PIN and confirm user presence for <type> key
  // <fingerprint>: " and shows nothing while the key then waits for the touch. The notice to show
  // meanwhile, in ssh's own words ("Confirm user presence for key <type> <fingerprint>"), or an
  // empty string for any other prompt.
  [[nodiscard]] std::string touchNoticeAfterPin(std::string_view prompt);

  // ssh (and ssh-keygen) using a security key itself asks for its PIN as "Enter PIN for <type> key
  // <file>: " and then announces the touch through its notifier, which runs SSH_ASKPASS only when
  // stderr is not a terminal: on one it writes the notice there, and no panel shows it. The notice
  // to show in that case ("Confirm user presence for key <type> <file>"), or an empty string for
  // any other prompt.
  [[nodiscard]] std::string touchNoticeAfterClientPin(std::string_view prompt);

} // namespace secret_prompt
