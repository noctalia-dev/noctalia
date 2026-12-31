#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace secret_prompt {

  // Set for the copy of noctalia-askpass that ssh-keygen runs as its askpass, in checkPassphrase():
  // it only hands over what it gets on stdin and writes a single byte to the ack fd so checkPassphrase()
  // can tell an encrypted key apart from one with no passphrase.
  inline constexpr const char* kAskpassRelayVar = "NOCTALIA_ASKPASS_RELAY";
  inline constexpr const char* kAskpassRelayAckFdVar = "NOCTALIA_ASKPASS_RELAY_ACK_FD";
  inline constexpr int kAskpassRelayAckFd = 3;

  // A key file whose passphrase OpenSSH asks for.
  struct SshKey {
    std::string path;
    // ssh-add is asking again, after a wrong passphrase.
    bool retry = false;
  };

  // The path in one of OpenSSH's prompts for an existing key's passphrase. PINs, passwords, new
  // passphrases and anything else give nothing: they are never saved.
  [[nodiscard]] std::optional<SshKey> parseKeyPrompt(std::string_view prompt);
  // The same, with an absolute path, when that key file is there.
  [[nodiscard]] std::optional<SshKey> keyFromPrompt(std::string_view prompt);

  enum class KeyCheck : std::uint8_t {
    Unlocks, // ssh-keygen asked for the passphrase and it opened the key
    Rejects, // ssh-keygen asked for the passphrase and it did not
    Unknown, // nothing to tell: ssh-keygen didn't run, gave up, or never asked
  };

  // Whether the passphrase unlocks the key. ssh-keygen tries it, reading it from a pipe through
  // a copy of this program, which must be noctalia-askpass.
  [[nodiscard]] KeyCheck checkPassphrase(const SshKey& key, std::string_view secret);

} // namespace secret_prompt
