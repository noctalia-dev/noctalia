#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <string>
#include <string_view>
#include <unistd.h>

// What noctalia-pinentry / noctalia-askpass and the shell agree on. Only display text crosses the
// IPC socket; the answer travels through a private directory the client makes:
//
//   $XDG_RUNTIME_DIR/noctalia-secret-prompts/<id>/   0700, made by the client
//     ack     written by the shell as soon as the request is queued
//     reply   "ok\n<value>", "ok save\n<value>" (the client also saves the value in the keyring;
//             only for a request that offers it), "notok" or "cancel": a new 0600 file, renamed
//             into place
//
// The client reads the reply and removes the directory.
namespace secret_prompt {

  // Who is asking: the gpg-agent (noctalia-pinentry) or ssh/git (noctalia-askpass). Decided by the
  // binary that runs the session, never by anything the peer sends.
  enum class PromptOrigin : std::uint8_t {
    Gpg,
    Ssh,
  };

  enum class PromptKind : std::uint8_t {
    Pin,     // GETPIN: a secret (or, for askpass, a visible answer) goes back to the client
    Confirm, // CONFIRM: OK / not OK / cancel
    Message, // MESSAGE: informational, dismissed with OK
  };

  struct PromptRequest {
    PromptKind kind = PromptKind::Pin;
    PromptOrigin origin = PromptOrigin::Gpg;
    std::string title;
    std::string description;
    std::string prompt;
    std::string error;
    std::string okLabel;
    std::string cancelLabel;
    std::string notOkLabel;
    // SETKEYINFO, checked: the key a passphrase is for, as gpg-agent names it. Empty when it may
    // not be saved (smartcard PINs, for one). Never sent to the shell.
    std::string keyInfo;
    // Offer to save the passphrase in the keyring. Set by the client, not by the session.
    bool offerSave = false;
    // gpg-agent's translated label for that option; the panel has its own when empty.
    std::string saveLabel;
    // SETREPEAT: ask the secret twice; the panel checks the match before answering.
    bool wantsRepeat = false;
    std::string repeatPrompt;
    std::string repeatError;
    // CONFIRM --one-button: a single OK, no cancel.
    bool oneButton = false;
    // Extensions sent by noctalia-askpass.
    bool visibleInput = false;
    bool noButtons = false;
    int timeoutSeconds = 0;
  };

  inline constexpr std::string_view kRuntimeSubdir = "noctalia-secret-prompts";
  inline constexpr std::string_view kAckName = "ack";
  inline constexpr std::string_view kReplyName = "reply";
  // The shell writes the reply here first and renames it, so the client never reads half of it.
  inline constexpr std::string_view kReplyTempName = "reply.tmp";

  // 16 random bytes in lowercase hex, made by the client. Anything else is refused, so a request
  // can never point the shell at another path.
  [[nodiscard]] constexpr bool validId(std::string_view id) noexcept {
    return id.size() == 32
        && std::ranges::all_of(id, [](char ch) { return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'); });
  }

  [[nodiscard]] inline std::string runtimeDir() {
    if (const char* dir = std::getenv("XDG_RUNTIME_DIR"); dir != nullptr && dir[0] != '\0') {
      return dir;
    }
    return std::format("/run/user/{}", ::getuid());
  }

  [[nodiscard]] inline std::string promptBaseDir() { return runtimeDir() + "/" + std::string(kRuntimeSubdir); }

} // namespace secret_prompt
