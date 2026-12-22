#include "secret_prompt/ssh_key.h"

#include "secret_prompt/process.h"

#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <system_error>
#include <unistd.h>

namespace secret_prompt {

  namespace {

    // ssh cuts the key's path to this many bytes in its prompt.
    constexpr std::size_t kSshPathBytes = 100;

    bool takePrefix(std::string_view& text, std::string_view prefix) {
      if (!text.starts_with(prefix)) {
        return false;
      }
      text.remove_prefix(prefix.size());
      return true;
    }

    bool takeSuffix(std::string_view& text, std::string_view suffix) {
      if (!text.ends_with(suffix)) {
        return false;
      }
      text.remove_suffix(suffix.size());
      return true;
    }

    // UTF-8 without control characters: what secret-tool takes as an attribute.
    bool isPlainUtf8(std::string_view text) {
      for (std::size_t i = 0; i < text.size();) {
        const auto lead = static_cast<unsigned char>(text[i]);
        std::size_t length = 0;
        char32_t code = 0;
        if (lead < 0x80) {
          length = 1;
          code = lead;
        } else if (lead >= 0xC2 && lead < 0xE0) {
          length = 2;
          code = lead & 0x1FU;
        } else if (lead >= 0xE0 && lead < 0xF0) {
          length = 3;
          code = lead & 0x0FU;
        } else if (lead >= 0xF0 && lead < 0xF5) {
          length = 4;
          code = lead & 0x07U;
        } else {
          return false;
        }
        if (text.size() - i < length) {
          return false;
        }
        for (std::size_t k = 1; k < length; ++k) {
          const auto byte = static_cast<unsigned char>(text[i + k]);
          if ((byte & 0xC0U) != 0x80U) {
            return false;
          }
          code = (code << 6U) | (byte & 0x3FU);
        }
        const bool overlong = (length == 3 && code < 0x800) || (length == 4 && code < 0x10000);
        const bool surrogate = code >= 0xD800 && code <= 0xDFFF;
        const bool control = code < 0x20 || (code >= 0x7F && code < 0xA0);
        if (overlong || surrogate || control || code > 0x10FFFF) {
          return false;
        }
        i += length;
      }
      return true;
    }

  } // namespace

  std::optional<SshKey> parseKeyPrompt(std::string_view prompt) {
    constexpr std::string_view kConfirmNote = " (will confirm each use)";
    (void)takeSuffix(prompt, " ");
    if (!takeSuffix(prompt, ":")) {
      return std::nullopt;
    }
    if (takePrefix(prompt, "Bad passphrase, try again for ")) { // ssh-add
      (void)takeSuffix(prompt, kConfirmNote);
      return SshKey{.path = std::string(prompt), .retry = true};
    }
    if (!takePrefix(prompt, "Enter passphrase for ")) {
      return std::nullopt;
    }
    if (takePrefix(prompt, "key '")) { // ssh
      // A path that long may have been cut, and then be something else's.
      if (!takeSuffix(prompt, "'") || prompt.size() >= kSshPathBytes) {
        return std::nullopt;
      }
    } else if (takePrefix(prompt, "\"")) { // ssh-keygen
      // For a new passphrase, it adds "(empty for no passphrase)".
      if (!takeSuffix(prompt, "\"")) {
        return std::nullopt;
      }
    } else if (prompt == "PKCS#11") { // ssh-add, asking for a token's PIN
      return std::nullopt;
    } else { // ssh-add
      (void)takeSuffix(prompt, kConfirmNote);
    }
    return SshKey{.path = std::string(prompt), .retry = false};
  }

  std::optional<SshKey> keyFromPrompt(std::string_view prompt) {
    auto key = parseKeyPrompt(prompt);
    if (!key || key->path.empty() || !isPlainUtf8(key->path)) {
      return std::nullopt;
    }
    std::error_code ec;
    const auto absolute = std::filesystem::absolute(key->path, ec);
    if (ec || !std::filesystem::is_regular_file(absolute, ec)) {
      return std::nullopt;
    }
    // One spelling per file: no "." nor repeated slashes. ".." stays: it may follow a link.
    std::filesystem::path path;
    for (const auto& part : absolute) {
      if (part != ".") {
        path /= part;
      }
    }
    key->path = path.string();
    if (!isPlainUtf8(key->path)) {
      return std::nullopt;
    }
    return key;
  }

  KeyCheck checkPassphrase(const SshKey& key, std::string_view secret) {
    std::error_code ec;
    const auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (ec) {
      return KeyCheck::Unknown;
    }
    // The relay writes one byte here once ssh-keygen ran it, which tells a key that asked for the
    // passphrase from one that has none (ssh-keygen -y opens that one without asking).
    int ack[2] = {-1, -1};
    if (::pipe2(ack, O_CLOEXEC | O_NONBLOCK) < 0) {
      return KeyCheck::Unknown;
    }
    const char* program = std::getenv("NOCTALIA_SSH_KEYGEN");
    Child child;
    const int error = child.start(
        {program != nullptr ? program : SSH_KEYGEN_PATH, "-y", "-f", key.path}, Child::Stdin,
        {
            {"SSH_ASKPASS", self.string()},
            {"SSH_ASKPASS_REQUIRE", "force"},
            {"SSH_ASKPASS_PROMPT", ""},
            {kAskpassRelayVar, "1"},
            {kAskpassRelayAckFdVar, std::to_string(kAskpassRelayAckFd)},
        },
        ack[1], kAskpassRelayAckFd
    );
    ::close(ack[1]);
    if (error != 0) {
      ::close(ack[0]);
      return KeyCheck::Unknown;
    }
    // ssh-keygen may exit without reading it.
    const bool written = writeAll(child.in(), secret);
    child.closeIn();
    const int status = child.wait();
    char byte = 0;
    ssize_t n = 0;
    do {
      n = ::read(ack[0], &byte, 1); // never blocks: a relay still running wrote nothing usable
    } while (n < 0 && errno == EINTR);
    ::close(ack[0]);
    if (n != 1 || byte != '1' || !written || status < 0) {
      return KeyCheck::Unknown;
    }
    return status == 0 ? KeyCheck::Unlocks : KeyCheck::Rejects;
  }

} // namespace secret_prompt
