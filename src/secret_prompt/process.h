#pragma once

#include <string>
#include <string_view>
#include <sys/types.h>
#include <utility>
#include <vector>

namespace secret_prompt {

  // Writes everything to `fd`, with no buffer that would keep a copy. False on error.
  bool writeAll(int fd, std::string_view data);

  // Reads `fd` to its end into `out`, at most `max` bytes. False, with `out` wiped, on an error
  // or when there is more.
  bool readSecret(int fd, std::string& out, std::size_t max);

  // Keeps this process, and the programs it runs, from dumping core with a secret in memory.
  void forbidCoreDumps();

  // A program run with pipes for the streams asked for and /dev/null for the others.
  class Child {
  public:
    enum Pipes : unsigned { Stdin = 1U, Stdout = 2U, Stderr = 4U };

    Child() = default;
    ~Child();
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;

    // `args` includes the program, by absolute path. `env` overrides or (empty value) removes
    // variables. Returns 0 or an errno.
    [[nodiscard]] int start(
        const std::vector<std::string>& args, unsigned pipes,
        const std::vector<std::pair<std::string, std::string>>& env = {}
    );

    [[nodiscard]] int in() const noexcept { return m_fds[0]; }
    [[nodiscard]] int out() const noexcept { return m_fds[1]; }
    [[nodiscard]] int err() const noexcept { return m_fds[2]; }
    void closeIn() { closeFd(0); }
    void closeOut() { closeFd(1); }

    // Closes the pipes and waits: the exit status, or -1 when it did not exit by itself.
    int wait();

  private:
    void closeFd(int index);

    int m_fds[3] = {-1, -1, -1};
    pid_t m_pid = -1;
  };

} // namespace secret_prompt
