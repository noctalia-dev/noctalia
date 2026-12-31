#pragma once

#include <string_view>

namespace secret_prompt {

  // Writes everything to `fd`, with no buffer that would keep a copy. False on error.
  [[nodiscard]] bool writeAll(int fd, std::string_view data);

  // Keeps this process, and the programs it runs, from dumping core with a secret in memory.
  void forbidCoreDumps();

} // namespace secret_prompt
