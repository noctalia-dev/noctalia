#include "xdg_paths.h"

#include <cstdlib>
#include <filesystem>

namespace xdg_paths {

  std::filesystem::path cacheDir() {
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg != nullptr && xdg[0] != '\0') {
      return std::filesystem::path(xdg) / "noctalia";
    }
    if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
      return std::filesystem::path(home) / ".cache" / "noctalia";
    }
    return std::filesystem::path("/tmp") / "noctalia";
  }
} // namespace xdg_paths
