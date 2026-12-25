#pragma once

#include <filesystem>
#include <optional>

namespace xdg_paths {

  std::optional<std::filesystem::path> cacheDir();

} // namespace xdg_paths
