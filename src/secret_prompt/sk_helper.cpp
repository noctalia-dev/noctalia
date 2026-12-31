#include "secret_prompt/sk_helper.h"

#include <charconv>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

namespace secret_prompt {

  std::optional<std::pair<pid_t, std::string>> parseStat(std::string_view stat) {
    const auto open = stat.find('(');
    const auto close = stat.rfind(')');
    if (open == std::string_view::npos || close == std::string_view::npos || close < open) {
      return std::nullopt;
    }
    std::string name(stat.substr(open + 1, close - open - 1));
    // After the name: " <state> <ppid> ..."
    std::string_view rest = stat.substr(close + 1);
    const auto state = rest.find_first_not_of(' ');
    if (state == std::string_view::npos) {
      return std::nullopt;
    }
    rest = rest.substr(state);
    const auto space = rest.find(' ');
    if (space == std::string_view::npos) {
      return std::nullopt;
    }
    rest = rest.substr(space + 1);
    pid_t ppid = 0;
    const auto [end, error] = std::from_chars(rest.data(), rest.data() + rest.size(), ppid);
    if (error != std::errc{} || end == rest.data()) {
      return std::nullopt;
    }
    return std::pair{ppid, std::move(name)};
  }

  std::optional<pid_t> findChild(pid_t parent, std::string_view name, const std::string& procRoot) {
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(procRoot, ec)) {
      const std::string dir = entry.path().filename().string();
      pid_t pid = 0;
      const auto [end, error] = std::from_chars(dir.data(), dir.data() + dir.size(), pid);
      if (error != std::errc{} || end != dir.data() + dir.size()) {
        continue;
      }
      struct stat st{};
      if (::lstat(entry.path().c_str(), &st) != 0 || st.st_uid != ::geteuid()) {
        continue;
      }
      std::ifstream file(entry.path() / "stat");
      if (!file) {
        continue; // gone in the meantime
      }
      std::stringstream text;
      text << file.rdbuf();
      const auto parsed = parseStat(text.str());
      if (parsed && parsed->first == parent && parsed->second == name) {
        return pid;
      }
    }
    return std::nullopt;
  }

} // namespace secret_prompt
