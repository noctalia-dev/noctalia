#pragma once

#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace shell {

  // What was last sent to AccountsService: the source picture, and the IconFile AccountsService answered with.
  struct AvatarAccountsRecord {
    std::string source;
    std::string iconFile;
  };

  // Identifies a picture file by path, size and modification time, so a replaced file counts as another picture.
  // Empty when the path is not a regular file.
  [[nodiscard]] inline std::optional<std::string> avatarSourceIdentity(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec) {
      return std::nullopt;
    }
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) {
      return std::nullopt;
    }
    const auto modified = std::filesystem::last_write_time(path, ec);
    if (ec) {
      return std::nullopt;
    }
    return std::format("{}|{}|{}", size, modified.time_since_epoch().count(), path.string());
  }

  // True when the configured picture still has to be sent to AccountsService: it was never sent, another picture
  // is configured now, or AccountsService no longer holds what it answered with.
  [[nodiscard]] inline bool avatarNeedsAccountsSync(
      const std::optional<AvatarAccountsRecord>& last, std::string_view source, std::string_view currentIconFile
  ) {
    return !last.has_value() || last->source != source || last->iconFile != currentIconFile;
  }

} // namespace shell
