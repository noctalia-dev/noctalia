#include "secret_prompt/keyring.h"

#include "secret_prompt/assuan_session.h"
#include "secret_prompt/process.h"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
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

    // secret-tool may fill stderr before writing stdout or reading stdin. Keep all
    // three moving under one deadline, and retain only the first diagnostic line.
    bool finish(Child& child, std::string& why, std::string* output = nullptr, std::string_view input = {}) {
      using Clock = std::chrono::steady_clock;
      const auto deadline = Clock::now() + kChildTimeout;
      if (output != nullptr) {
        output->resize(kSavedSecretMax + 1);
      }
      std::size_t used = 0;
      bool firstLine = true;
      bool writeFailed = false;
      if (input.empty()) {
        child.closeIn();
      }
      pollfd streams[] = {{child.in(), POLLOUT, 0}, {child.out(), POLLIN, 0}, {child.err(), POLLIN, 0}};
      auto& [writer, reader, errors] = streams;
      const auto abortRun = [&](const char* message) {
        why = message;
        if (output != nullptr) {
          wipe(*output);
        }
        (void)child.wait(std::chrono::milliseconds::zero());
        return false;
      };
      if (writer.fd >= 0) {
        const int flags = ::fcntl(writer.fd, F_GETFL);
        if (flags < 0 || ::fcntl(writer.fd, F_SETFL, flags | O_NONBLOCK) < 0) {
          return abortRun("cannot configure keyring pipe");
        }
      }
      while (writer.fd >= 0 || reader.fd >= 0 || errors.fd >= 0) {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
        if (remaining.count() <= 0) {
          return abortRun("timed out waiting for keyring");
        }
        if (::poll(streams, 3, static_cast<int>(remaining.count())) < 0) {
          if (errno == EINTR) {
            continue;
          }
          return abortRun("keyring poll failed");
        }
        if (writer.revents != 0) {
          const auto n = ::write(writer.fd, input.data(), input.size());
          if (n > 0) {
            input.remove_prefix(static_cast<std::size_t>(n));
            if (input.empty()) {
              child.closeIn();
              writer.fd = -1;
            }
          } else if (n < 0 && errno == EPIPE) {
            // Child closed stdin early (often after printing an error): keep draining stderr so
            // its diagnostic is preserved instead of being masked by "keyring write failed".
            writeFailed = true;
            child.closeIn();
            writer.fd = -1;
          } else if (n == 0 || (errno != EINTR && errno != EAGAIN)) {
            return abortRun("keyring write failed");
          }
        }
        if (reader.revents != 0 && output != nullptr) {
          const auto n = ::read(reader.fd, output->data() + used, output->size() - used);
          if (n > 0) {
            used += static_cast<std::size_t>(n);
            if (used == output->size()) {
              return abortRun("saved passphrase too long");
            }
          } else if (n == 0) {
            reader.fd = -1;
          } else if (errno != EINTR && errno != EAGAIN) {
            return abortRun("keyring read failed");
          }
        }
        if (errors.revents != 0) {
          char buf[4096];
          const auto n = ::read(errors.fd, buf, sizeof(buf));
          if (n > 0) {
            for (const char ch : std::string_view(buf, static_cast<std::size_t>(n))) {
              if (!firstLine || ch == '\n' || why.size() == 1024) {
                firstLine = false;
                break;
              }
              if (static_cast<unsigned char>(ch) >= 0x20 && ch != 0x7f) {
                why.push_back(ch);
              }
            }
          } else if (n == 0) {
            errors.fd = -1;
          } else if (errno != EINTR && errno != EAGAIN) {
            return abortRun("keyring diagnostic read failed");
          }
        }
      }
      if (output != nullptr) {
        output->resize(used);
      }
      const int status = child.wait(std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()));
      if (status == 0 && !writeFailed) {
        why.clear();
        return true;
      }
      if (why.empty()) {
        if (writeFailed) {
          why = "keyring write failed";
        } else if (status != 1) {
          why = std::format("secret-tool failed ({})", status);
        }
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
    wipe(secret);
    if (!enabled()) {
      return false;
    }
    Child child;
    if (const int error = child.start(command(m_program, "lookup", item), Child::Stdout | Child::Stderr); error != 0) {
      fail("look up", std::strerror(error));
      return false;
    }
    std::string why;
    const bool found = finish(child, why, &secret);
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
    std::string why;
    if (!finish(child, why, nullptr, secret)) {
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
