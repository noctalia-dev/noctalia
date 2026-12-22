#include "secret_prompt/process.h"

#include "secret_prompt/assuan_session.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <format>
#include <poll.h>
#include <spawn.h>
#ifdef __linux__
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif
#include <sys/resource.h>
#include <sys/wait.h>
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

  bool readSecret(int fd, std::string& out, std::size_t max) {
    // Full size from the start: growing would leave copies behind.
    wipe(out);
    out.resize(max + 1);
    std::size_t len = 0;
    const auto deadline = std::chrono::steady_clock::now() + kChildTimeout;
    while (len < out.size()) {
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        break;
      }
      const auto remainingMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
      pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
      const int ready = ::poll(&pfd, 1, static_cast<int>(std::min<long long>(remainingMs, 1000)));
      if (ready < 0 && errno == EINTR) {
        continue;
      }
      if (ready == 0) {
        continue;
      }
      if (ready < 0) {
        break;
      }
      const auto n = ::read(fd, out.data() + len, out.size() - len);
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n < 0) {
        break;
      }
      if (n == 0) {
        out.resize(len);
        return true;
      }
      len += static_cast<std::size_t>(n);
    }
    wipe(out);
    return false;
  }

  void forbidCoreDumps() {
#ifdef __linux__
    // Also keeps other processes of the same user from ptracing us or reading /proc/<pid>/mem.
    (void)::prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
#endif
    rlimit limit{};
    if (::getrlimit(RLIMIT_CORE, &limit) == 0) {
      // 1 byte: at 0 the kernel still pipes the core to systemd-coredump.
      limit.rlim_cur = std::min<rlim_t>(limit.rlim_max, 1);
      (void)::setrlimit(RLIMIT_CORE, &limit);
    }
  }

  Child::~Child() { (void)wait(); }

  void Child::closeFd(int index) {
    if (m_fds[index] >= 0) {
      ::close(m_fds[index]);
      m_fds[index] = -1;
    }
  }

  int Child::start(
      const std::vector<std::string>& args, unsigned pipes, const std::vector<std::pair<std::string, std::string>>& env,
      int inheritFd, int inheritTargetFd
  ) {
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& arg : args) {
      argv.push_back(const_cast<char*>(arg.c_str()));
    }
    argv.push_back(nullptr);

    std::vector<std::string> added;
    for (const auto& [name, value] : env) {
      if (!value.empty()) {
        added.push_back(std::format("{}={}", name, value));
      }
    }
    std::vector<char*> envp;
    for (char** entry = environ; entry != nullptr && *entry != nullptr; ++entry) {
      const std::string_view variable = *entry;
      const auto name = variable.substr(0, variable.find('='));
      if (std::ranges::none_of(env, [name](const auto& change) { return change.first == name; })) {
        envp.push_back(*entry);
      }
    }
    for (auto& entry : added) {
      envp.push_back(entry.data());
    }
    envp.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attributes;
    ::posix_spawn_file_actions_init(&actions);
    ::posix_spawnattr_init(&attributes);
    // This process ignores SIGPIPE, which would be inherited.
    sigset_t defaults;
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGPIPE);
    ::posix_spawnattr_setsigdefault(&attributes, &defaults);
    ::posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGDEF);

    int error = 0;
    int childEnds[3] = {-1, -1, -1};
    int dupedInherit = -1;
    for (int stream = 0; stream < 3 && error == 0; ++stream) {
      if ((pipes & (1U << stream)) == 0) {
        error = ::posix_spawn_file_actions_addopen(&actions, stream, "/dev/null", stream == 0 ? O_RDONLY : O_WRONLY, 0);
        continue;
      }
      int ends[2];
      if (::pipe2(ends, O_CLOEXEC) < 0) {
        error = errno;
        break;
      }
      const int childSide = stream == 0 ? 0 : 1;
      childEnds[stream] = ends[childSide];
      m_fds[stream] = ends[1 - childSide];
      error = ::posix_spawn_file_actions_adddup2(&actions, childEnds[stream], stream);
    }
    if (error == 0 && inheritFd >= 0 && inheritTargetFd >= 3) {
      int sourceFd = inheritFd;
      // dup2(fd, fd) does not clear FD_CLOEXEC; dup to a distinct fd first if needed.
      if (sourceFd == inheritTargetFd) {
        dupedInherit = ::fcntl(inheritFd, F_DUPFD_CLOEXEC, inheritTargetFd + 1);
        if (dupedInherit < 0) {
          error = errno;
        } else {
          sourceFd = dupedInherit;
        }
      }
      if (error == 0) {
        error = ::posix_spawn_file_actions_adddup2(&actions, sourceFd, inheritTargetFd);
      }
    }
    if (error == 0) {
      error = ::posix_spawn(&m_pid, argv[0], &actions, &attributes, argv.data(), envp.data());
      if (error != 0) {
        m_pid = -1;
      }
    }
    if (dupedInherit >= 0) {
      ::close(dupedInherit);
    }
    for (const int fd : childEnds) {
      if (fd >= 0) {
        ::close(fd);
      }
    }
    ::posix_spawnattr_destroy(&attributes);
    ::posix_spawn_file_actions_destroy(&actions);
    return error;
  }

  int Child::wait(std::chrono::milliseconds timeout) {
    for (int i = 0; i < 3; ++i) {
      closeFd(i);
    }
    if (m_pid < 0) {
      return -1;
    }
    const pid_t pid = m_pid;
    m_pid = -1;

    int status = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::max(timeout, std::chrono::milliseconds(0));

#ifdef SYS_pidfd_open
    const int pidfd = static_cast<int>(::syscall(SYS_pidfd_open, pid, 0));
    if (pidfd >= 0) {
      bool exited = false;
      while (true) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
          break;
        }
        const auto remainingMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        pollfd pfd{.fd = pidfd, .events = POLLIN, .revents = 0};
        const int ready = ::poll(&pfd, 1, static_cast<int>(std::min<long long>(remainingMs, 1000)));
        if (ready < 0 && errno == EINTR) {
          continue;
        }
        if (ready > 0) {
          exited = true;
          break;
        }
      }
      ::close(pidfd);
      if (exited) {
        pid_t done = -1;
        do {
          done = ::waitpid(pid, &status, 0);
        } while (done < 0 && errno == EINTR);
        return done > 0 && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
      }
      ::kill(pid, SIGTERM);
      for (int i = 0; i < 10; ++i) {
        if (::waitpid(pid, &status, WNOHANG) == pid) {
          return -1;
        }
        ::poll(nullptr, 0, 10);
      }
      ::kill(pid, SIGKILL);
      while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
      }
      return -1;
    }
#endif

    while (true) {
      const pid_t done = ::waitpid(pid, &status, WNOHANG);
      if (done == pid) {
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
      }
      if (done < 0 && errno != EINTR) {
        return -1;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        ::kill(pid, SIGTERM);
        for (int i = 0; i < 10; ++i) {
          if (::waitpid(pid, &status, WNOHANG) == pid) {
            return -1;
          }
          ::poll(nullptr, 0, 10);
        }
        ::kill(pid, SIGKILL);
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        return -1;
      }
      ::poll(nullptr, 0, 10);
    }
  }

} // namespace secret_prompt
