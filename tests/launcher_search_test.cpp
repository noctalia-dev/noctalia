#include "launcher/app_provider.h"
#include "launcher/dmenu_stdin_provider.h"
#include "tests/test_check.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace {

  namespace fs = std::filesystem;

  void writeEntry(const fs::path& path, std::string_view name, std::string_view extra = {}) {
    std::ofstream entry(path);
    entry << "[Desktop Entry]\nType=Application\nName=" << name << "\nExec=true\n" << extra;
  }

  bool finds(const LauncherProvider& provider, std::string_view query, std::string_view title) {
    const std::vector<LauncherResult> results = provider.query(query);
    return std::ranges::any_of(results, [title](const LauncherResult& result) { return result.title == title; });
  }

} // namespace

int main() {
  const fs::path root = fs::temp_directory_path() / ("noctalia-launcher-search-" + std::to_string(getpid()));
  const fs::path applications = root / "data/applications";
  fs::create_directories(applications);
  writeEntry(applications / "browser.desktop", "Яндекс Браузер");
  writeEntry(applications / "dictionary.desktop", "Từ Điển");
  writeEntry(applications / "greek.desktop", "ΕΠΕΞΕΡΓΑΣΤΗΣ Κειμένου");
  writeEntry(applications / "firefox.desktop", "Firefox");
  writeEntry(applications / "editor.desktop", "Text Editor", "Name[ru]=Текстовый редактор\n");

  setenv("XDG_DATA_HOME", (root / "data").c_str(), 1);
  setenv("XDG_DATA_DIRS", (root / "empty").c_str(), 1);

  AppProvider provider(nullptr);
  provider.initialize();

  TEST_CHECK(finds(provider, "яндекс", "Яндекс Браузер"));
  TEST_CHECK(finds(provider, "БРАУЗЕР", "Яндекс Браузер"));
  TEST_CHECK(finds(provider, "từ điển", "Từ Điển"));
  TEST_CHECK(finds(provider, "ĐIỂN", "Từ Điển"));
  TEST_CHECK(finds(provider, "επεξεργαστης", "ΕΠΕΞΕΡΓΑΣΤΗΣ Κειμένου"));
  TEST_CHECK(finds(provider, "fireFOX", "Firefox"));
  TEST_CHECK(finds(provider, "текстовый", "Text Editor"));
  TEST_CHECK(!finds(provider, "яблоко", "Яндекс Браузер"));

  const DmenuStdinProvider dmenu({"Документы", "Ảnh chụp màn hình"}, "dmenu", [](const std::optional<std::string>&) {});
  TEST_CHECK(finds(dmenu, "документы", "Документы"));
  TEST_CHECK(finds(dmenu, "ẢNH CHỤP", "Ảnh chụp màn hình"));

  std::error_code ec;
  fs::remove_all(root, ec);
  return 0;
}
