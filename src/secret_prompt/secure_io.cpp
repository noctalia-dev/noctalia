#include "secret_prompt/secure_io.h"

#include <algorithm>
#include <cerrno>
#ifdef __linux__
#include <sys/prctl.h>
#endif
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
#ifdef __linux__
    // Also blocks ptrace and /proc/<pid>/mem inspection by other same-UID processes.
    (void)::prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
#endif
    rlimit limit{};
    if (::getrlimit(RLIMIT_CORE, &limit) == 0) {
      // 1 byte: at 0 the kernel still pipes the core to systemd-coredump.
      limit.rlim_cur = std::min<rlim_t>(limit.rlim_max, 1);
      (void)::setrlimit(RLIMIT_CORE, &limit);
    }
  }

} // namespace secret_prompt
