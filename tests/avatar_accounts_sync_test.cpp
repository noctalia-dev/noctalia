#include "shell/profile/avatar_accounts_sync.h"
#include "tests/test_check.h"

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>

namespace {

  void writeFile(const std::filesystem::path& path, std::string_view content) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << content;
  }

} // namespace

int main() {
  using shell::AvatarAccountsRecord;
  using shell::avatarNeedsAccountsSync;
  using shell::avatarSourceIdentity;

  const std::string source = "371000|1|/pictures/me.png";
  const std::string iconFile = "/var/lib/AccountsService/icons/me";

  // Nothing was sent yet.
  TEST_CHECK(avatarNeedsAccountsSync(std::nullopt, source, "/home/me/.face"));

  // The same picture was sent and AccountsService still holds it.
  const std::optional<AvatarAccountsRecord> sent = AvatarAccountsRecord{.source = source, .iconFile = iconFile};
  TEST_CHECK(!avatarNeedsAccountsSync(sent, source, iconFile));

  // Another picture is configured now.
  TEST_CHECK(avatarNeedsAccountsSync(sent, "9000|2|/pictures/other.png", iconFile));

  // AccountsService lost the picture, or something else replaced the entry.
  TEST_CHECK(avatarNeedsAccountsSync(sent, source, "/home/me/.face"));
  TEST_CHECK(avatarNeedsAccountsSync(sent, source, ""));

  const std::filesystem::path dir =
      std::filesystem::temp_directory_path() / ("noctalia-avatar-sync-test-" + std::to_string(::getpid()));
  std::filesystem::create_directories(dir);
  const std::filesystem::path picture = dir / "me.png";

  TEST_CHECK(!avatarSourceIdentity(picture).has_value());

  writeFile(picture, "one");
  const std::optional<std::string> first = avatarSourceIdentity(picture);
  TEST_CHECK(first.has_value());
  TEST_CHECK(avatarSourceIdentity(picture) == first);

  // The same path with other content is another picture.
  writeFile(picture, "another");
  const std::optional<std::string> second = avatarSourceIdentity(picture);
  TEST_CHECK(second.has_value());
  TEST_CHECK(second != first);

  // A directory is not a picture.
  TEST_CHECK(!avatarSourceIdentity(dir).has_value());

  std::filesystem::remove_all(dir);
  return 0;
}
