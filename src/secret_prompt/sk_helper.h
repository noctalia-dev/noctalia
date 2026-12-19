#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <utility>

// ssh-agent signs with a security key through a child it runs for each signature, ssh-sk-helper,
// which lives until the key is touched (or gives up). While it runs, the key is waiting for the
// touch.
namespace secret_prompt {

  inline constexpr std::string_view kSkHelperName = "ssh-sk-helper";

  // A child of `parent` whose command name is `name`, read from `<procRoot>/<pid>/stat`.
  [[nodiscard]] std::optional<pid_t>
  findChild(pid_t parent, std::string_view name, const std::string& procRoot = "/proc");

  // The parent and command name in the text of a /proc/<pid>/stat file. The name may hold spaces
  // and parentheses; it ends at the last ')'.
  [[nodiscard]] std::optional<std::pair<pid_t, std::string>> parseStat(std::string_view stat);

} // namespace secret_prompt
