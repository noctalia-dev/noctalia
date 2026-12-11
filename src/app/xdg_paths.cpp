#include "xdg_paths.h"

#include "core/log.h"

#include <cstdlib>
#include <filesystem>
#include <optional>

namespace xdg_paths {

  constexpr Logger kLog("app");

  std::optional<std::filesystem::path> cacheDir() {
    static bool relative_xdg_cache_home_warning = false;
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg != nullptr && xdg[0] != '\0') {
      if (xdg[0] == '/') {
        return std::filesystem::path(xdg) / "noctalia";
      }
      if (!relative_xdg_cache_home_warning) {
        kLog.warn("XDG_CACHE_HOME is not an absolute path, ignoring value");
        relative_xdg_cache_home_warning = true;
      }
    }

    static bool relative_home_warning = false;
    if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
      if (home[0] == '/') {
        return std::filesystem::path(home) / ".cache" / "noctalia";
      }
      if (!relative_home_warning) {
        kLog.warn("HOME is not an absolute path, ignoring value");
        relative_home_warning = true;
      }
    }

    static bool no_cache_warning = false;
    if (!no_cache_warning) {
      kLog.warn("No valid cache directory, disabling functionality");
      no_cache_warning = true;
    }

    return std::nullopt;
  }

} // namespace xdg_paths
