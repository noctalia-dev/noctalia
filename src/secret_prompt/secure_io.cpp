#include "secret_prompt/secure_io.h"

#include <algorithm>
#include <cerrno>
#include <sys/resource.h>
#include <unistd.h>

namespace secret_prompt {

  bool writeAll(int fd, std::string_view data) {
    while (!data.empty()) {
      const auto n = ::write(fd, data.data(), data.size());
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        return false;
      }
      data.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
  }

  void forbidCoreDumps() {
    rlimit limit{};
    if (::getrlimit(RLIMIT_CORE, &limit) == 0) {
      // 1 byte: at 0 the kernel still pipes the core to systemd-coredump.
      limit.rlim_cur = std::min<rlim_t>(limit.rlim_max, 1);
      (void)::setrlimit(RLIMIT_CORE, &limit);
    }
  }

} // namespace secret_prompt
