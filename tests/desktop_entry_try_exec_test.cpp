#include "system/desktop_entry.h"
#include "tests/test_check.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

  namespace fs = std::filesystem;

  void writeFile(const fs::path& path, std::string_view contents, mode_t mode) {
    std::ofstream out(path);
    out << contents;
    out.close();
    chmod(path.c_str(), mode);
  }

  void writeDesktopEntry(const fs::path& path, std::string_view name, std::string_view tryExec) {
    std::ofstream out(path);
    out << "[Desktop Entry]\nType=Application\nName=" << name << "\nExec=true\n";
    if (!tryExec.empty()) {
      out << "TryExec=" << tryExec << '\n';
    }
  }

  bool hasId(const std::vector<DesktopEntry>& entries, std::string_view id) {
    return std::ranges::any_of(entries, [id](const DesktopEntry& entry) { return entry.id == id; });
  }

  void restoreEnv(const char* name, const std::optional<std::string>& saved) {
    if (saved.has_value()) {
      setenv(name, saved->c_str(), 1);
    } else {
      unsetenv(name);
    }
  }

} // namespace

int main() {
  const fs::path root = fs::temp_directory_path() / ("noctalia-desktop-entry-try-exec-" + std::to_string(getpid()));
  std::error_code ec;
  fs::remove_all(root, ec);

  const fs::path userApps = root / "data/applications";
  const fs::path systemApps = root / "system/applications";
  const fs::path binFirst = root / "bin1";
  const fs::path binSecond = root / "bin2";
  const fs::path spacedDir = root / "my tools";
  const fs::path someDir = root / "dir-not-exec";
  fs::create_directories(userApps);
  fs::create_directories(systemApps);
  fs::create_directories(binFirst);
  fs::create_directories(binSecond);
  fs::create_directories(spacedDir);
  fs::create_directories(someDir);

  const fs::path absExec = root / "abs-tool";
  const fs::path absNonExec = root / "abs-non-exec";
  const fs::path spacedExec = spacedDir / "tool";
  writeFile(absExec, "#!/bin/sh\nexit 0\n", 0755);
  writeFile(absNonExec, "#!/bin/sh\nexit 0\n", 0644);
  writeFile(spacedExec, "#!/bin/sh\nexit 0\n", 0755);

  writeFile(binFirst / "path-tool", "#!/bin/sh\nexit 0\n", 0755);
  writeFile(binFirst / "non-exec-only", "#!/bin/sh\nexit 0\n", 0644);
  writeFile(binFirst / "fallback-tool", "#!/bin/sh\nexit 0\n", 0644);
  writeFile(binSecond / "fallback-tool", "#!/bin/sh\nexit 0\n", 0755);

  const fs::path symlinkExec = root / "symlink-exec";
  const fs::path brokenSymlink = root / "broken-symlink";
  fs::create_symlink(absExec, symlinkExec);
  fs::create_symlink(root / "missing-target", brokenSymlink);

  writeDesktopEntry(userApps / "path-present.desktop", "Path Present", "path-tool");
  writeDesktopEntry(userApps / "path-missing.desktop", "Path Missing", "no-such-binary-anywhere");
  writeDesktopEntry(userApps / "path-non-exec.desktop", "Path Non Exec", "non-exec-only");
  writeDesktopEntry(userApps / "path-fallback.desktop", "Path Fallback", "fallback-tool");
  writeDesktopEntry(userApps / "abs-present.desktop", "Abs Present", absExec.string());
  writeDesktopEntry(userApps / "abs-missing.desktop", "Abs Missing", (root / "missing-abs").string());
  writeDesktopEntry(userApps / "abs-non-exec.desktop", "Abs Non Exec", absNonExec.string());
  writeDesktopEntry(userApps / "dir-try-exec.desktop", "Dir TryExec", someDir.string());
  writeDesktopEntry(userApps / "symlink-exec.desktop", "Symlink Exec", symlinkExec.string());
  writeDesktopEntry(userApps / "broken-symlink.desktop", "Broken Symlink", brokenSymlink.string());
  writeDesktopEntry(userApps / "escaped-space.desktop", "Escaped Space", (root / "my\\stools" / "tool").string());

  {
    std::ofstream out(userApps / "empty-try-exec.desktop");
    out << "[Desktop Entry]\nType=Application\nName=Empty TryExec\nExec=true\nTryExec=\n";
  }

  // A user-local override whose TryExec fails still claims the ID and hides the system entry.
  writeDesktopEntry(userApps / "shadowed.desktop", "Shadowed User", "no-such-binary-anywhere");
  writeDesktopEntry(systemApps / "shadowed.desktop", "Shadowed System", "path-tool");

  const char* oldDataHome = std::getenv("XDG_DATA_HOME");
  const char* oldDataDirs = std::getenv("XDG_DATA_DIRS");
  const char* oldPath = std::getenv("PATH");
  const std::optional<std::string> savedDataHome =
      oldDataHome == nullptr ? std::nullopt : std::optional<std::string>(oldDataHome);
  const std::optional<std::string> savedDataDirs =
      oldDataDirs == nullptr ? std::nullopt : std::optional<std::string>(oldDataDirs);
  const std::optional<std::string> savedPath = oldPath == nullptr ? std::nullopt : std::optional<std::string>(oldPath);

  const std::string testPath = binFirst.string() + ':' + binSecond.string();
  setenv("XDG_DATA_HOME", (root / "data").c_str(), 1);
  setenv("XDG_DATA_DIRS", (root / "system").c_str(), 1);
  setenv("PATH", testPath.c_str(), 1);

  const auto entries = scanDesktopEntries();

  restoreEnv("XDG_DATA_HOME", savedDataHome);
  restoreEnv("XDG_DATA_DIRS", savedDataDirs);
  restoreEnv("PATH", savedPath);
  fs::remove_all(root, ec);

  TEST_CHECK(hasId(entries, "path-present"));
  TEST_CHECK(!hasId(entries, "path-missing"));
  TEST_CHECK(!hasId(entries, "path-non-exec"));
  TEST_CHECK(hasId(entries, "path-fallback"));
  TEST_CHECK(hasId(entries, "abs-present"));
  TEST_CHECK(!hasId(entries, "abs-missing"));
  TEST_CHECK(!hasId(entries, "abs-non-exec"));
  TEST_CHECK(!hasId(entries, "dir-try-exec"));
  TEST_CHECK(hasId(entries, "symlink-exec"));
  TEST_CHECK(!hasId(entries, "broken-symlink"));
  TEST_CHECK(hasId(entries, "escaped-space"));
  TEST_CHECK(hasId(entries, "empty-try-exec"));
  TEST_CHECK(!hasId(entries, "shadowed"));

  return 0;
}
