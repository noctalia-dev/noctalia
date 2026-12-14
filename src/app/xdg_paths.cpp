#include "app/xdg_paths.h"

#include "core/log.h"

#include <cstdlib>
#include <filesystem>
#include <optional>

namespace xdg_paths {

  constexpr Logger kLog("app");

  std::optional<std::filesystem::path> cacheDir() {
    static bool relativeXdgCacheHomeWarned = false;
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg != nullptr && xdg[0] != '\0') {
      if (xdg[0] == '/') {
        return std::filesystem::path(xdg) / "noctalia";
      }
      if (!relativeXdgCacheHomeWarned) {
        kLog.warn("XDG_CACHE_HOME is not an absolute path, ignoring value");
        relativeXdgCacheHomeWarned = true;
      }
    }

    static bool relativeHomeWarned = false;
    if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
      if (home[0] == '/') {
        return std::filesystem::path(home) / ".cache" / "noctalia";
      }
      if (!relativeHomeWarned) {
        kLog.warn("HOME is not an absolute path, ignoring value");
        relativeHomeWarned = true;
      }
    }

    static bool noCacheWarned = false;
    if (!noCacheWarned) {
      kLog.warn("No valid cache directory, disabling functionality");
      noCacheWarned = true;
    }

    return std::nullopt;
  }

} // namespace xdg_paths
