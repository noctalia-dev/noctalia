#include "secret_prompt/prompt_bridge.h"

#include "secret_prompt/protocol.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <glob.h>
#include <poll.h>
#include <sys/inotify.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace secret_prompt {

  namespace {

    // Same separator `noctalia msg` puts between the caller's cwd and the command.
    constexpr char kCallerCwdSeparator = '\x1e';
    constexpr auto kAckTimeout = std::chrono::seconds(3);
    constexpr auto kAlivePeriod = std::chrono::seconds(2);
    constexpr std::size_t kReplyMax = 64 * 1024;

    int g_signalPipe[2] = {-1, -1};

    void onSignal(int /*sig*/) {
      const char byte = 1;
      const int saved = errno;
      (void)!::write(g_signalPipe[1], &byte, 1);
      errno = saved;
    }

    // The shell's IPC socket. Without WAYLAND_DISPLAY (a gpg-agent started before the session
    // exported it), the only Noctalia socket in the runtime dir.
    std::string ipcSocketPath() {
      const std::string runtime = runtimeDir();
      if (const char* display = std::getenv("WAYLAND_DISPLAY"); display != nullptr && display[0] != '\0') {
        return runtime + "/noctalia-" + display + ".sock";
      }
      const std::string pattern = runtime + "/noctalia-*.sock";
      glob_t matches{};
      std::string path;
      if (::glob(pattern.c_str(), 0, nullptr, &matches) == 0 && matches.gl_pathc == 1) {
        path = matches.gl_pathv[0];
      }
      ::globfree(&matches);
      return path;
    }

    int connectIpc() {
      const std::string path = ipcSocketPath();
      sockaddr_un addr{};
      addr.sun_family = AF_UNIX;
      if (path.empty() || path.size() >= sizeof(addr.sun_path)) {
        return -1;
      }
      std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
      const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
      if (fd < 0) {
        return -1;
      }
      timeval tv{.tv_sec = 2, .tv_usec = 0};
      ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
      ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
      if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        return -1;
      }
      return fd;
    }

    // One `noctalia msg` round trip. False when the shell is not running or answered "error:" (an
    // older shell without the command, for one).
    bool sendIpc(const std::string& command) {
      const int fd = connectIpc();
      if (fd < 0) {
        return false;
      }
      std::string line = "/";
      line += kCallerCwdSeparator;
      line += command;
      std::size_t sent = 0;
      while (sent < line.size()) {
        const auto n = ::write(fd, line.data() + sent, line.size() - sent);
        if (n < 0) {
          if (errno == EINTR) {
            continue;
          }
          ::close(fd);
          return false;
        }
        sent += static_cast<std::size_t>(n);
      }
      ::shutdown(fd, SHUT_WR);
      std::string response;
      char buf[512];
      while (true) {
        const auto n = ::read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) {
          continue;
        }
        if (n <= 0) {
          break;
        }
        response.append(buf, static_cast<std::size_t>(n));
      }
      ::close(fd);
      return !response.starts_with("error:");
    }

    bool shellAlive() {
      const int fd = connectIpc();
      if (fd < 0) {
        return false;
      }
      ::close(fd);
      return true;
    }

    std::string randomId() {
      unsigned char bytes[16];
      std::size_t got = 0;
      while (got < sizeof(bytes)) {
        const auto n = ::getrandom(bytes + got, sizeof(bytes) - got, 0);
        if (n < 0) {
          if (errno == EINTR) {
            continue;
          }
          std::abort();
        }
        got += static_cast<std::size_t>(n);
      }
      std::string id;
      for (const unsigned char b : bytes) {
        id += std::format("{:02x}", b);
      }
      return id;
    }

    const char* kindName(PromptKind kind) {
      switch (kind) {
      case PromptKind::Pin:
        return "pin";
      case PromptKind::Confirm:
        return "confirm";
      case PromptKind::Message:
        return "message";
      }
      return "pin";
    }

    enum class Take : std::uint8_t {
      Missing, // not written yet
      Whole,   // read and removed
      Bad,     // unreadable, invalid or too large
    };

    // Reads and removes `path`.
    Take takeFile(const std::string& path, std::string& contents) {
      int fd;
      do {
        fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
      } while (fd < 0 && errno == EINTR);
      if (fd < 0) {
        return errno == ENOENT ? Take::Missing : Take::Bad;
      }
      struct stat st{};
      if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != ::getuid()) {
        ::close(fd);
        return Take::Bad;
      }
      // The whole buffer up front: growing it would leave copies of the secret behind.
      wipe(contents);
      contents.resize(kReplyMax + 1);
      std::size_t len = 0;
      bool whole = false;
      while (len < contents.size()) {
        const auto n = ::read(fd, contents.data() + len, contents.size() - len);
        if (n < 0 && errno == EINTR) {
          continue;
        }
        if (n <= 0) {
          whole = n == 0;
          break;
        }
        len += static_cast<std::size_t>(n);
      }
      ::close(fd);
      ::unlink(path.c_str());
      if (!whole) {
        wipe(contents);
        return Take::Bad;
      }
      contents.resize(len);
      return Take::Whole;
    }

    class PromptDir {
    public:
      explicit PromptDir(const std::string& id) {
        const std::string base = promptBaseDir();
        if (::mkdir(base.c_str(), 0700) < 0 && errno != EEXIST) {
          return;
        }
        struct stat st{};
        if (::lstat(base.c_str(), &st) < 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::getuid()) {
          return;
        }
        ::chmod(base.c_str(), 0700);
        m_path = base + "/" + id;
        if (::mkdir(m_path.c_str(), 0700) < 0) {
          m_path.clear();
        }
      }
      ~PromptDir() {
        if (m_path.empty()) {
          return;
        }
        std::error_code ec;
        for (const std::string_view name : {kAckName, kReplyName, kReplyTempName}) {
          std::filesystem::remove(m_path + "/" + std::string(name), ec);
        }
        ::rmdir(m_path.c_str());
      }
      PromptDir(const PromptDir&) = delete;
      PromptDir& operator=(const PromptDir&) = delete;

      [[nodiscard]] bool ok() const { return !m_path.empty(); }
      [[nodiscard]] const std::string& path() const { return m_path; }

    private:
      std::string m_path;
    };

    void installSignalHandlers() {
      if (g_signalPipe[0] >= 0) {
        return;
      }
      if (::pipe2(g_signalPipe, O_CLOEXEC | O_NONBLOCK) < 0) {
        return;
      }
      struct sigaction sa{};
      sa.sa_handler = onSignal;
      sigemptyset(&sa.sa_mask);
      for (const int sig : {SIGTERM, SIGINT, SIGHUP}) {
        ::sigaction(sig, &sa, nullptr);
      }
    }

  } // namespace

  std::string jsonEscape(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 2);
    for (const char ch : text) {
      const auto byte = static_cast<unsigned char>(ch);
      switch (ch) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (byte < 0x20 || byte == 0x7f) {
          out += std::format("\\u{:04x}", byte);
        } else {
          out.push_back(ch);
        }
      }
    }
    return out;
  }

  std::string requestJson(const PromptRequest& r, std::string_view id) {
    const auto str = [](std::string_view key, std::string_view value) {
      return std::format(R"("{}":"{}")", key, jsonEscape(value));
    };
    const auto boolean = [](std::string_view key, bool value) {
      return std::format("\"{}\":{}", key, value ? "true" : "false");
    };
    std::string out = "{";
    out += str("id", id) + ",";
    out += str("origin", r.origin == PromptOrigin::Gpg ? "gpg" : "ssh") + ",";
    out += str("kind", kindName(r.kind)) + ",";
    out += str("title", r.title) + ",";
    out += str("description", r.description) + ",";
    out += str("prompt", r.prompt) + ",";
    out += str("error", r.error) + ",";
    out += str("ok", r.okLabel) + ",";
    out += str("cancel", r.cancelLabel) + ",";
    out += str("notok", r.notOkLabel) + ",";
    out += boolean("repeat", r.wantsRepeat) + ",";
    out += str("repeat_prompt", r.repeatPrompt) + ",";
    out += str("repeat_error", r.repeatError) + ",";
    out += boolean("one_button", r.oneButton) + ",";
    out += boolean("visible", r.visibleInput) + ",";
    out += boolean("no_buttons", r.noButtons) + ",";
    out += boolean("save", r.offerSave) + ",";
    out += str("save_label", r.saveLabel);
    out += '}';
    return out;
  }

  void parseReply(const PromptRequest& request, std::string_view reply, BridgeAnswer& answer) {
    constexpr std::string_view kOk = "ok\n";
    constexpr std::string_view kOkSave = "ok save\n";
    if (reply.starts_with(kOk) || reply == "ok") {
      answer.status = BridgeStatus::Ok;
      answer.value = reply.substr(std::min(kOk.size(), reply.size()));
    } else if (reply.starts_with(kOkSave) && request.offerSave) {
      answer.status = BridgeStatus::Ok;
      answer.value = reply.substr(kOkSave.size());
      answer.save = true;
    } else if (reply.starts_with("notok")) {
      answer.status = BridgeStatus::NotOk;
    } else {
      answer.status = BridgeStatus::Cancelled;
    }
  }

  bool shellReachable() { return sendIpc("secret-prompt-ping"); }

  BridgeAnswer askShell(const PromptRequest& request, int watchFd, short watchEvents) {
    BridgeAnswer answer;
    installSignalHandlers();

    const std::string id = randomId();
    PromptDir dir(id);
    if (!dir.ok()) {
      return answer;
    }

    const int inotifyFd = ::inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    if (inotifyFd < 0 || ::inotify_add_watch(inotifyFd, dir.path().c_str(), IN_CLOSE_WRITE | IN_MOVED_TO) < 0) {
      if (inotifyFd >= 0) {
        ::close(inotifyFd);
      }
      return answer;
    }

    if (!sendIpc("secret-prompt-request " + requestJson(request, id))) {
      ::close(inotifyFd);
      return answer;
    }

    const auto cancelRemote = [&id] { (void)sendIpc("secret-prompt-cancel " + id); };

    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    const auto deadline =
        request.timeoutSeconds > 0 ? start + std::chrono::seconds(request.timeoutSeconds) : Clock::time_point::max();
    auto nextAlive = start + kAlivePeriod;
    bool acked = false;
    const std::string ackPath = dir.path() + "/" + std::string(kAckName);
    const std::string replyPath = dir.path() + "/" + std::string(kReplyName);

    while (true) {
      std::string contents;
      if (!acked) {
        const Take ack = takeFile(ackPath, contents);
        if (ack == Take::Bad || (ack == Take::Whole && contents != "1")) {
          wipe(contents);
          cancelRemote();
          answer.status = BridgeStatus::Cancelled;
          break;
        }
        acked = ack == Take::Whole;
      }
      if (const Take reply = takeFile(replyPath, contents); reply == Take::Whole) {
        parseReply(request, contents, answer);
        wipe(contents);
        break;
      } else if (reply == Take::Bad) {
        cancelRemote();
        // Never a cut-off secret: the asker gets a cancel and may ask again.
        answer.status = BridgeStatus::Cancelled;
        break;
      }

      const auto now = Clock::now();
      if (!acked && now - start > kAckTimeout) {
        cancelRemote();
        answer.status = BridgeStatus::Unreachable;
        break;
      }
      if (now >= deadline) {
        cancelRemote();
        answer.status = BridgeStatus::TimedOut;
        break;
      }
      if (now >= nextAlive) {
        nextAlive = now + kAlivePeriod;
        if (!shellAlive()) {
          answer.status = BridgeStatus::Cancelled;
          break;
        }
      }

      pollfd fds[3] = {
          {.fd = inotifyFd, .events = POLLIN, .revents = 0},
          {.fd = g_signalPipe[0], .events = POLLIN, .revents = 0},
          {.fd = watchFd, .events = watchEvents, .revents = 0}, // POLLHUP/POLLERR are always reported
      };
      const auto until = std::min({deadline, nextAlive, acked ? Clock::time_point::max() : start + kAckTimeout});
      const auto waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(until - now).count();
      const int timeout = static_cast<int>(std::clamp<long long>(waitMs, 0, 1000));
      if (::poll(fds, watchFd >= 0 ? 3 : 2, timeout) < 0 && errno != EINTR) {
        cancelRemote();
        answer.status = BridgeStatus::Aborted;
        break;
      }
      if (fds[1].revents != 0) {
        cancelRemote();
        answer.status = BridgeStatus::Aborted;
        break;
      }
      if (watchFd >= 0 && (fds[2].revents & (POLLHUP | POLLERR | POLLNVAL | watchEvents)) != 0) {
        cancelRemote();
        answer.status = BridgeStatus::Aborted;
        break;
      }
      if (fds[0].revents != 0) {
        char buf[sizeof(inotify_event) + NAME_MAX + 1];
        while (::read(inotifyFd, buf, sizeof(buf)) > 0) {
        }
      }
    }

    ::close(inotifyFd);
    return answer;
  }

} // namespace secret_prompt
