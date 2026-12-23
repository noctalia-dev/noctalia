// noctalia-pinentry: gpg-agent's pinentry-program. Speaks the pinentry Assuan protocol with the
// agent on stdin/stdout and shows each GETPIN/CONFIRM/MESSAGE in the shell's secret prompt panel.
// Without a reachable shell (TTY, SSH session, Noctalia not running) it execs
// $NOCTALIA_PINENTRY_FALLBACK with the same arguments, e.g. pinentry-curses.

#include "secret_prompt/assuan_session.h"
#include "secret_prompt/prompt_bridge.h"
#include "secret_prompt/secure_io.h"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {

  bool isSameExecutable(const char* program) {
    struct stat selfSt{};
    struct stat targetSt{};
    return ::stat("/proc/self/exe", &selfSt) == 0
        && ::stat(program, &targetSt) == 0
        && selfSt.st_dev == targetSt.st_dev
        && selfSt.st_ino == targetSt.st_ino;
  }

  [[noreturn]] void fallback(char** argv) {
    const char* program = std::getenv("NOCTALIA_PINENTRY_FALLBACK");
    if (program != nullptr && program[0] != '\0') {
      if (isSameExecutable(program)) {
        std::println(stderr, "noctalia-pinentry: refusing recursive fallback to {}", program);
      } else {
        argv[0] = const_cast<char*>(program);
        ::execv(program, argv);
        std::println(stderr, "noctalia-pinentry: cannot run {}: {}", program, std::strerror(errno));
      }
    } else {
      std::println(stderr, "noctalia-pinentry: Noctalia is not reachable and no fallback is set");
    }
    std::_Exit(1);
  }

  // Shows the waiting request and answers it in `out`. False when the agent went away.
  bool prompt(secret_prompt::AssuanSession& session, std::string& out) {
    using secret_prompt::BridgeStatus;
    auto answer = secret_prompt::askShell(session.request(), STDIN_FILENO);
    bool alive = true;
    switch (answer.status) {
    case BridgeStatus::Ok:
      if (session.request().kind == secret_prompt::PromptKind::Pin) {
        session.answerPin(answer.value, out);
      } else {
        session.answerConfirm(true, out);
      }
      break;
    case BridgeStatus::NotOk:
      session.answerConfirm(false, out);
      break;
    case BridgeStatus::TimedOut:
      session.answerTimeout(out);
      break;
    case BridgeStatus::Aborted:
      alive = false;
      break;
    case BridgeStatus::Unreachable:
    case BridgeStatus::Cancelled:
      session.answerCancel(out);
      break;
    }
    secret_prompt::wipe(answer.value);
    return alive;
  }

} // namespace

int main(int /*argc*/, char** argv) {
  using secret_prompt::AssuanSession;

  std::signal(SIGPIPE, SIG_IGN);
  secret_prompt::forbidCoreDumps();
  if (!secret_prompt::shellReachable()) {
    fallback(argv);
  }

  AssuanSession session(secret_prompt::PromptOrigin::Gpg);
  if (!secret_prompt::writeAll(STDOUT_FILENO, AssuanSession::greeting())) {
    return 1;
  }

  std::string buffer;
  std::string out;
  char chunk[1024];
  while (true) {
    const auto newline = buffer.find('\n');
    if (newline == std::string::npos) {
      if (buffer.size() > secret_prompt::kAssuanLineMax) {
        return 1;
      }
      const auto n = ::read(STDIN_FILENO, chunk, sizeof(chunk));
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n <= 0) {
        return 0;
      }
      buffer.append(chunk, static_cast<std::size_t>(n));
      continue;
    }
    const std::string line = buffer.substr(0, newline);
    buffer.erase(0, newline + 1);

    out.clear();
    const auto action = session.feedLine(line, out);
    if (action == AssuanSession::Action::Prompt && !prompt(session, out)) {
      return 1;
    }
    const bool written = secret_prompt::writeAll(STDOUT_FILENO, out);
    secret_prompt::wipe(out);
    if (!written) {
      return 1;
    }
    if (action == AssuanSession::Action::Close) {
      return 0;
    }
  }
}
