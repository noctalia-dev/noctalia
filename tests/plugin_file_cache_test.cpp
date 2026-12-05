#include "config/config_types.h"
#include "scripting/plugin_file_cache.h"
#include "tests/test_check.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <print>
#include <string>
#include <system_error>

namespace {

  namespace fs = std::filesystem;

  fs::path tempRoot;

  void removeTempRoot() {
    std::error_code ec;
    fs::remove_all(tempRoot, ec);
  }

  void writeFile(const fs::path& path) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path);
    out << "plugin file";
    TEST_CHECK(out.good());
  }

} // namespace

int main() {
  char pattern[] = "/tmp/noctalia-plugin-file-cache-XXXXXX";
  const char* made = ::mkdtemp(pattern);
  TEST_CHECK(made != nullptr);
  tempRoot = made;
  std::atexit(removeTempRoot);

  const char* home = std::getenv("HOME");
  TEST_CHECK(home != nullptr);
  const auto sourceRoot = tempRoot / "source";
  const auto thumbnail = sourceRoot / "upbeat/thumbnail.webp";
  writeFile(thumbnail);

  scripting::PluginFileCache cache;
  const PluginSourceConfig source{
      .kind = PluginSourceKind::Path,
      .name = "dev",
      .location = "~/" + sourceRoot.lexically_relative(home).string(),
  };

  // Browsing uses the same home expansion as catalog and runtime discovery.
  const auto resolvedThumbnail = cache.resolve("test/upbeat", source, "", "thumbnail.webp");
  TEST_CHECK(!resolvedThumbnail.empty());
  TEST_CHECK(fs::equivalent(resolvedThumbnail, thumbnail));
  TEST_CHECK(cache.resolve("test/upbeat", source, "", "README.md").empty());
  const auto readme = sourceRoot / "upbeat/README.md";
  writeFile(readme);
  TEST_CHECK(fs::equivalent(cache.resolve("test/upbeat", source, "", "README.md"), readme));

  const PluginSourceConfig absoluteSource{
      .kind = PluginSourceKind::Path,
      .name = "absolute",
      .location = sourceRoot.string(),
  };

  // Access failures must not escape to the shell, and a repaired path is retried.
  const auto blockedRoot = sourceRoot / "blocked";
  const auto blockedThumbnail = blockedRoot / "thumbnail.webp";
  writeFile(blockedThumbnail);
  fs::permissions(blockedRoot, fs::perms::none);
  std::error_code ec;
  (void)fs::status(blockedThumbnail, ec);
  fs::permissions(blockedRoot, fs::perms::owner_all);
  if (ec == std::errc::permission_denied) {
    fs::permissions(blockedRoot, fs::perms::none);
    const auto inaccessible = cache.resolve("test/blocked", absoluteSource, "", "thumbnail.webp");
    fs::permissions(blockedRoot, fs::perms::owner_all);
    TEST_CHECK(inaccessible.empty());
  } else {
    TEST_CHECK(!ec);
    std::println("Skipping permission-denied check: filesystem permits access to a mode-000 directory");
  }
  TEST_CHECK(fs::equivalent(cache.resolve("test/blocked", absoluteSource, "", "thumbnail.webp"), blockedThumbnail));

  const auto loop = sourceRoot / "loop";
  fs::create_directory_symlink("loop", loop);
  TEST_CHECK(cache.resolve("test/loop", absoluteSource, "", "thumbnail.webp").empty());
  return 0;
}
