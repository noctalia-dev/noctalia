#pragma once

#include <string>
#include <string_view>
#include <vector>

// Passphrases saved in the user's keyring: whatever provides the Secret Service
// (org.freedesktop.secrets), such as oo7, GNOME Keyring or KWallet. It is reached through
// libsecret's secret-tool, which takes and gives the passphrase over pipes, never as an argument.
namespace secret_prompt {

  // `secret-tool store` reads no more than 8 KiB, and cuts the rest.
  inline constexpr std::size_t kSavedSecretMax = 8 * 1024 - 1;

  struct KeyringItem {
    std::string label;
    // secret-tool attributes, as name and value arguments.
    std::vector<std::string> match;
    std::vector<std::string> extra; // stored, but not needed to find the item
  };

  // The entry the stock pinentries use for a key ("n/KEYGRIP").
  [[nodiscard]] KeyringItem gpgKeyringItem(std::string_view keyInfo);
  // The entry GNOME's SSH agent (gcr-ssh-agent) uses for a key file.
  [[nodiscard]] KeyringItem sshKeyringItem(std::string_view path);

  class Keyring {
  public:
    enum class Cleared { Yes, NotFound, Failed };

    // An empty program turns the keyring off.
    explicit Keyring(std::string program) : m_program(std::move(program)) {}
    // $NOCTALIA_SECRET_TOOL, or the one set at build time.
    [[nodiscard]] static Keyring fromEnv();

    // A keyring that fails is off from then on: the panel asks instead.
    [[nodiscard]] bool enabled() const noexcept { return !m_program.empty(); }

    // True when there is a saved passphrase. wipe() it after use.
    [[nodiscard]] bool lookup(const KeyringItem& item, std::string& secret);
    void store(const KeyringItem& item, std::string_view secret);
    [[nodiscard]] Cleared clear(const KeyringItem& item);

  private:
    void fail(const char* what, std::string_view why);

    std::string m_program;
  };

} // namespace secret_prompt
