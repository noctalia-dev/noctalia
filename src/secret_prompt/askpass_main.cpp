// noctalia-askpass: SSH_ASKPASS for ssh, ssh-add and git. The prompt comes in argv[1] and
// SSH_ASKPASS_PROMPT selects the kind ("confirm", "none" or a secret). The prompt is shown in the
// shell's secret prompt panel; answers are printed on stdout and cancelling exits with status 1.
// The passphrase of a key file can be saved in, and then comes from, the user's keyring.
// Without a reachable shell it runs $NOCTALIA_ASKPASS_FALLBACK, or fails.

#include "secret_prompt/askpass_plan.h"
#include "secret_prompt/assuan_session.h"
#include "secret_prompt/keyring.h"
#include "secret_prompt/process.h"
#include "secret_prompt/prompt_bridge.h"
#include "secret_prompt/sk_helper.h"
#include "secret_prompt/ssh_key.h"

#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <poll.h>
#include <print>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <system_error>
#include <thread>
#include <unistd.h>

namespace {

  bool printSecret(const std::string& secret) {
    return secret_prompt::writeAll(STDOUT_FILENO, secret) && secret_prompt::writeAll(STDOUT_FILENO, "\n");
  }

  // Run by ssh-keygen while checkPassphrase() tries a passphrase.
  int relay() {
    std::string secret;
    const bool ok = secret_prompt::readSecret(STDIN_FILENO, secret, secret_prompt::kSavedSecretMax)
        && secret_prompt::writeAll(STDOUT_FILENO, secret);
    secret_prompt::wipe(secret);
    if (ok) {
      if (const char* ackVar = std::getenv(secret_prompt::kAskpassRelayAckFdVar); ackVar != nullptr) {
        int ackFd = -1;
        const std::string_view text(ackVar);
        const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), ackFd);
        if (ec == std::errc{} && end == text.data() + text.size() && ackFd >= 3) {
          (void)secret_prompt::writeAll(ackFd, "1");
        }
      }
    }
    return ok ? 0 : 1;
  }

  // How long the agent (or ssh) may take, once it has the PIN, to start the ssh-sk-helper that
  // waits for the touch.
  constexpr auto kHelperWait = std::chrono::seconds(5);
  constexpr auto kHelperPoll = std::chrono::milliseconds(50);
  // Set, to the pid of the agent (or ssh) that runs the helper, when this program runs again to
  // show the touch notice.
  constexpr const char* kTouchAgentVar = "NOCTALIA_ASKPASS_TOUCH_AGENT";

  // ssh-agent shows nothing between taking a security key's PIN and the touch, nor does ssh in a
  // terminal (it writes there instead): show `notice` for it. The agent reads the PIN until every
  // copy of the pipe it gave us is closed and only then signs, so the notice runs in a detached
  // copy of this program that keeps none of our descriptors (ssh leaves the pipe open on another
  // descriptor besides stdout) and starts from a clean state.
  void touchNoticeInBackground(const std::string& notice) {
    const pid_t agent = ::getppid();
    const pid_t pid = ::fork();
    if (pid != 0) {
      return; // the parent, or no child: exit as usual
    }
    ::setsid();
    if (const int null = ::open("/dev/null", O_RDWR); null >= 0) {
      ::dup2(null, STDIN_FILENO);
      ::dup2(null, STDOUT_FILENO);
      ::dup2(null, STDERR_FILENO);
    }
    ::close_range(3, ~0U, 0);
    const std::string agentText = std::to_string(agent);
    ::setenv(kTouchAgentVar, agentText.c_str(), 1);
    ::setenv("SSH_ASKPASS_PROMPT", "none", 1);
    ::execl("/proc/self/exe", "noctalia-askpass", notice.c_str(), static_cast<char*>(nullptr));
    ::_exit(0);
  }

  bool isSameExecutable(const char* program) {
    struct stat selfSt{};
    struct stat targetSt{};
    return ::stat("/proc/self/exe", &selfSt) == 0
        && ::stat(program, &targetSt) == 0
        && selfSt.st_dev == targetSt.st_dev
        && selfSt.st_ino == targetSt.st_ino;
  }

  // The copy started above: the notice stays while the agent's ssh-sk-helper runs, that is, until
  // the key is touched or gives up. Nothing is shown when no helper turns up.
  int touchNotice(const std::string& notice, const char* agentText) {
    pid_t agent = 0;
    const std::string_view text(agentText);
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), agent);
    if (ec != std::errc{} || end != text.data() + text.size() || agent <= 1) {
      return 1;
    }
    std::optional<pid_t> helper;
    const auto deadline = std::chrono::steady_clock::now() + kHelperWait;
    while (!(helper = secret_prompt::findChild(agent, secret_prompt::kSkHelperName))) {
      if (std::chrono::steady_clock::now() >= deadline) {
        return 0;
      }
      std::this_thread::sleep_for(kHelperPoll);
    }
    const int pidfd = static_cast<int>(::syscall(SYS_pidfd_open, *helper, 0));
    if (pidfd < 0) {
      return 0; // already gone
    }
    // Re-verify after opening pidfd to rule out PID reuse between findChild() and pidfd_open().
    if (secret_prompt::findChild(agent, secret_prompt::kSkHelperName) != *helper) {
      ::close(pidfd);
      return 0;
    }
    const auto plan = secret_prompt::planAskpass(notice, "none");
    secret_prompt::AssuanSession session(secret_prompt::PromptOrigin::Ssh);
    std::string out;
    for (const auto& command : plan.commands) {
      if (session.feedLine(command, out) == secret_prompt::AssuanSession::Action::Prompt) {
        break;
      }
    }
    if (session.waiting()) {
      // Ends when the helper exits (the pidfd turns readable), which closes the panel.
      (void)secret_prompt::askShell(session.request(), pidfd, POLLIN);
    }
    ::close(pidfd);
    return 0;
  }

} // namespace

int main(int argc, char** argv) {
  using secret_prompt::AskpassMode;
  using secret_prompt::AssuanSession;
  using secret_prompt::BridgeStatus;
  using secret_prompt::KeyCheck;

  std::signal(SIGPIPE, SIG_IGN);
  secret_prompt::forbidCoreDumps();
  if (std::getenv(secret_prompt::kAskpassRelayVar) != nullptr) {
    return relay();
  }
  const std::string prompt = argc > 1 ? argv[1] : "";
  if (const char* agent = std::getenv(kTouchAgentVar); agent != nullptr) {
    ::unsetenv(kTouchAgentVar);
    return touchNotice(prompt, agent);
  }
  const secret_prompt::AskpassPlan plan = secret_prompt::planAskpass(prompt, std::getenv("SSH_ASKPASS_PROMPT"));

  // ssh repeats the same prompt after a wrong passphrase, so a wrong one from the keyring would
  // be tried until it gave up, without a panel. Hence a passphrase is only saved, and only used,
  // after it unlocks the key.
  auto keyring = secret_prompt::Keyring::fromEnv();
  std::optional<secret_prompt::SshKey> key;
  if (keyring.enabled() && plan.mode == AskpassMode::Secret && !secret_prompt::askpassWantsVisibleInput(prompt)) {
    key = secret_prompt::keyFromPrompt(prompt);
  }
  if (std::string saved; key && !key->retry && keyring.lookup(secret_prompt::sshKeyringItem(key->path), saved)) {
    const auto check = secret_prompt::checkPassphrase(*key, saved);
    const bool printed = check == KeyCheck::Unlocks && printSecret(saved);
    secret_prompt::wipe(saved);
    if (check == KeyCheck::Unlocks) {
      return printed ? 0 : 1;
    }
    if (check == KeyCheck::Rejects) {
      // Out of date (the key's passphrase changed): drop it rather than try it on every use.
      std::println(stderr, "noctalia-askpass: the saved passphrase doesn't unlock this key; forgetting it");
      (void)keyring.clear(secret_prompt::sshKeyringItem(key->path));
    }
  }

  if (!secret_prompt::shellReachable()) {
    if (const char* program = std::getenv("NOCTALIA_ASKPASS_FALLBACK"); program != nullptr && program[0] != '\0') {
      if (isSameExecutable(program)) {
        std::println(stderr, "noctalia-askpass: refusing recursive fallback to {}", program);
        return 1;
      }
      argv[0] = const_cast<char*>(program);
      ::execv(program, argv);
      std::println(stderr, "noctalia-askpass: cannot run {}: {}", program, std::strerror(errno));
      return 1;
    }
    std::println(stderr, "noctalia-askpass: Noctalia is not reachable");
    return 1;
  }

  // The same Assuan commands a pinentry client would send, run through a local session so the
  // shell gets one request shape for both clients.
  AssuanSession session(secret_prompt::PromptOrigin::Ssh);
  std::string out;
  for (const auto& command : plan.commands) {
    if (session.feedLine(command, out) == AssuanSession::Action::Prompt) {
      break;
    }
  }
  if (!session.waiting()) {
    std::println(stderr, "noctalia-askpass: malformed prompt");
    return 1;
  }

  auto request = session.request();
  request.offerSave = key.has_value() && keyring.enabled();
  auto answer = secret_prompt::askShell(request, -1);
  int status = answer.status == BridgeStatus::Ok ? 0 : 1;
  switch (plan.mode) {
  case AskpassMode::Secret:
    if (status == 0) {
      if (!printSecret(answer.value)) {
        status = 1;
      } else if (
          answer.save && key.has_value() && secret_prompt::checkPassphrase(*key, answer.value) == KeyCheck::Unlocks
      ) {
        // ssh waits for us to exit. A wrong passphrase is not saved; ssh asks again.
        keyring.store(secret_prompt::sshKeyringItem(key->path), answer.value);
      }
    }
    break;
  case AskpassMode::Confirm:
    break;
  case AskpassMode::Info:
    // ssh kills the notice once the key was used; that is not a failure.
    if (answer.status == BridgeStatus::Aborted) {
      status = 0;
    }
    break;
  }
  secret_prompt::wipe(answer.value);
  if (plan.mode == AskpassMode::Secret && status == 0) {
    if (const std::string notice = secret_prompt::touchNoticeAfterPin(prompt); !notice.empty()) {
      touchNoticeInBackground(notice);
    } else if (::isatty(STDERR_FILENO) == 1) {
      // ssh's stderr, which we share: off a terminal ssh runs us again for its own notice.
      if (const std::string clientNotice = secret_prompt::touchNoticeAfterClientPin(prompt); !clientNotice.empty()) {
        touchNoticeInBackground(clientNotice);
      }
    }
  }
  return status;
}
