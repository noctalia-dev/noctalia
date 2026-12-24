#pragma once

#include <string>
#include <string_view>

class AccountsService;
class ConfigService;
struct Config;

namespace shell {

  enum class AvatarApplyError {
    None,
    InvalidPath,
    LoadFailed,
    WriteFailed,
    AccountsFailed,
    ConfigFailed,
  };

  struct [[nodiscard]] AvatarApplyResult {
    AvatarApplyError error = AvatarApplyError::None;

    bool success() const noexcept { return error == AvatarApplyError::None; }
  };

  std::string resolvedAvatarPath(const AccountsService* accounts, const Config& config);

  // Prefer shell.avatar_path for rendering when set so UI updates immediately after
  // applyAvatarPath; AccountsService IconFile keeps a stable path and updates async.
  std::string avatarDisplayPath(const AccountsService* accounts, const Config& config);

  // Persists shell.avatar_path and updates AccountsService when it is connected.
  // Large images are center-cropped and downscaled before AccountsService accepts them.
  AvatarApplyResult applyAvatarPath(AccountsService* accounts, ConfigService* config, std::string_view path);

  // Sends the configured shell.avatar_path to AccountsService unless that picture was already sent.
  // applyAvatarPath covers a picture picked in the UI; this covers a path set in a config file.
  void syncConfiguredAvatarToAccounts(AccountsService* accounts, ConfigService* config);

  const char* avatarApplyErrorTranslationKey(AvatarApplyError error) noexcept;

} // namespace shell
