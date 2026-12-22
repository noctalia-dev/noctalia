#include "secret_prompt/keyring.h"

#include "secret_prompt/assuan_session.h"
#include "secret_prompt/process.h"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <poll.h>
#include <print>
#include <unistd.h>

namespace secret_prompt {

  namespace {

    std::vector<std::string> command(const std::string& program, const char* action, const KeyringItem& item) {
      std::vector<std::string> args{program, action, "--"};
      args.insert(args.end(), item.match.begin(), item.match.end());
      return args;
    }

    // The first line of what secret-tool complained about, fit for a log, bounded by timeout.
    std::string complaint(int fd) {
      char buf[1024];
      std::size_t len = 0;
      const auto deadline = std::chrono::steady_clock::now() + kChildTimeout;
      while (len < sizeof(buf)) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
          return "timed out waiting for keyring";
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
        const auto n = ::read(fd, buf + len, sizeof(buf) - len);
        if (n < 0 && errno == EINTR) {
          continue;
        }
        if (n <= 0) {
          break;
        }
        len += static_cast<std::size_t>(n);
      }
      // Drain any remaining stderr briefly so secret-tool does not hit SIGPIPE before exit.
      char discard[512];
      while (std::chrono::steady_clock::now() < deadline) {
        pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
        if (::poll(&pfd, 1, 50) <= 0) {
          break;
        }
        const auto n = ::read(fd, discard, sizeof(discard));
        if (n <= 0) {
          break;
        }
      }
      std::string text;
      for (const char ch : std::string_view(buf, len)) {
        if (ch == '\n') {
          break;
        }
        const auto byte = static_cast<unsigned char>(ch);
        if (byte >= 0x20 && byte != 0x7f) {
          text.push_back(ch);
        }
      }
      return text;
    }

    // Waits for secret-tool. It exits with 1 both when nothing matches and when the keyring
    // fails, but explains itself only in the second case: `why` is then set.
    bool finish(Child& child, std::string& why) {
      why = complaint(child.err());
      const int status = child.wait();
      if (status == 0) {
        why.clear();
        return true;
      }
      if (why.empty() && status != 1) {
        why = std::format("secret-tool failed ({})", status);
      }
      return false;
    }

  } // namespace

  KeyringItem gpgKeyringItem(std::string_view keyInfo) {
    return {
        .label = std::format("GnuPG: {}", keyInfo),
        .match = {"xdg:schema", "org.gnupg.Passphrase", "keygrip", std::string(keyInfo)},
        .extra = {"stored-by", "GnuPG Pinentry"},
    };
  }

  KeyringItem sshKeyringItem(std::string_view path) {
    return {
        .label = std::format("Unlock password for: {}", path),
        .match = {"xdg:schema", "org.freedesktop.Secret.Generic", "unique", std::format("ssh-store:{}", path)},
        .extra = {},
    };
  }

  Keyring Keyring::fromEnv() {
    const char* program = std::getenv("NOCTALIA_SECRET_TOOL");
    return Keyring(program != nullptr ? program : SECRET_TOOL_PATH);
  }

  bool Keyring::lookup(const KeyringItem& item, std::string& secret) {
    if (!enabled()) {
      return false;
    }
    Child child;
    if (const int error = child.start(command(m_program, "lookup", item), Child::Stdout | Child::Stderr); error != 0) {
      fail("look up", std::strerror(error));
      return false;
    }
    const bool complete = readSecret(child.out(), secret, kSavedSecretMax);
    // Closed before waiting, so a child still writing cannot hang this.
    child.closeOut();
    std::string why;
    const bool found = finish(child, why);
    if (!complete) {
      why = "saved passphrase too long";
    }
    if (!why.empty()) {
      wipe(secret);
      fail("look up", why);
      return false;
    }
    if (!found) {
      wipe(secret);
    }
    return !secret.empty();
  }

  void Keyring::store(const KeyringItem& item, std::string_view secret) {
    if (!enabled()) {
      return;
    }
    if (secret.size() > kSavedSecretMax) {
      fail("save", "passphrase too long");
      return;
    }
    std::vector<std::string> args{m_program, "store", "--label=" + item.label, "--collection=default", "--"};
    args.insert(args.end(), item.match.begin(), item.match.end());
    args.insert(args.end(), item.extra.begin(), item.extra.end());
    Child child;
    if (const int error = child.start(args, Child::Stdin | Child::Stderr); error != 0) {
      fail("save", std::strerror(error));
      return;
    }
    const bool written = writeAll(child.in(), secret);
    child.closeIn();
    std::string why;
    if (!finish(child, why) || !written) {
      fail("save", why.empty() ? "secret-tool failed" : why);
    }
  }

  Keyring::Cleared Keyring::clear(const KeyringItem& item) {
    if (!enabled()) {
      return Cleared::NotFound;
    }
    Child child;
    if (const int error = child.start(command(m_program, "clear", item), Child::Stderr); error != 0) {
      fail("clear", std::strerror(error));
      return Cleared::Failed;
    }
    std::string why;
    if (finish(child, why)) {
      return Cleared::Yes;
    }
    if (why.empty()) {
      return Cleared::NotFound;
    }
    fail("clear", why);
    return Cleared::Failed;
  }

  void Keyring::fail(const char* what, std::string_view why) {
    std::println(stderr, "noctalia: couldn't {} the passphrase in the keyring: {}", what, why);
    m_program.clear();
  }

} // namespace secret_prompt
