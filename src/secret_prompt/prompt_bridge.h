#pragma once

#include "secret_prompt/assuan_session.h"

#include <cstdint>
#include <string>
#include <string_view>

// Shows a PromptRequest in the shell's secret prompt panel.
//
// The request goes out over the shell's IPC socket ($XDG_RUNTIME_DIR/noctalia-$WAYLAND_DISPLAY.sock,
// what `noctalia msg` uses) and carries only what the panel shows, never a secret. The answer comes
// back as a file the shell writes into a private directory this process creates (protocol.h). The
// directory is removed before returning.
namespace secret_prompt {

  enum class BridgeStatus : std::uint8_t {
    Unreachable, // no shell, or it never acknowledged the request
    Ok,          // GETPIN answered (value set), CONFIRM confirmed, MESSAGE dismissed
    NotOk,       // CONFIRM answered "no"
    Cancelled,   // the user cancelled, or the shell went away mid-prompt
    TimedOut,    // SETTIMEOUT elapsed
    Aborted,     // a signal, or the watched fd hung up (the agent gave up)
  };

  struct BridgeAnswer {
    BridgeStatus status = BridgeStatus::Unreachable;
    std::string value; // wipe() after use
    bool save = false; // the user asked to save the value in the keyring
  };

  // True when the shell answers on its IPC socket and knows the secret prompt commands.
  [[nodiscard]] bool shellReachable();

  // Blocks until the prompt is settled. `watchFd` (pinentry: stdin from the gpg-agent) hanging
  // up aborts the prompt; pass -1 for none. `watchEvents` adds poll events that abort it as well
  // (POLLIN for a pidfd, which turns readable when its process exits). SIGTERM, SIGINT and SIGHUP
  // abort it too.
  [[nodiscard]] BridgeAnswer askShell(const PromptRequest& request, int watchFd, short watchEvents = 0);

  // Exposed for tests.
  [[nodiscard]] std::string requestJson(const PromptRequest& request, std::string_view id);
  void parseReply(const PromptRequest& request, std::string_view reply, BridgeAnswer& answer);
  [[nodiscard]] std::string jsonEscape(std::string_view text);

} // namespace secret_prompt
