#include "secret_prompt/prompt_queue.h"

#include "core/log.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <nlohmann/json.hpp>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace secret_prompt {

  namespace {

    constexpr Logger kLog("secret-prompt");

    void wipe(std::string& text) noexcept {
      if (!text.empty()) {
        ::explicit_bzero(text.data(), text.size());
      }
      text.clear();
    }

    constexpr std::size_t kMaxShortFieldBytes = 256;
    constexpr std::size_t kMaxBodyFieldBytes = 4096;

    // parseRequest's JSON decoder already rejects malformed UTF-8. Strip C0/C1
    // and bidirectional controls without splitting a code point at the byte limit.
    std::string sanitizeDisplayText(std::string_view raw, std::size_t maxBytes, bool allowNewlines) {
      std::string out;
      out.reserve(std::min(raw.size(), maxBytes));
      for (std::size_t i = 0; i < raw.size() && out.size() < maxBytes;) {
        const auto b0 = static_cast<unsigned char>(raw[i]);
        if (b0 < 0x80) {
          ++i;
          if (b0 == '\n' && allowNewlines) {
            out.push_back('\n');
          } else if (b0 == '\t') {
            out.push_back(' ');
          } else if (b0 >= 0x20 && b0 != 0x7f) {
            out.push_back(static_cast<char>(b0));
          }
          continue;
        }
        // U+0080..U+009F and U+061C.
        if (b0 == 0xC2 && i + 1 < raw.size() && static_cast<unsigned char>(raw[i + 1]) <= 0x9F) {
          i += 2;
          continue;
        }
        if (b0 == 0xD8 && i + 1 < raw.size() && static_cast<unsigned char>(raw[i + 1]) == 0x9C) {
          i += 2;
          continue;
        }
        if (b0 == 0xE2 && i + 2 < raw.size()) {
          const auto b1 = static_cast<unsigned char>(raw[i + 1]);
          const auto b2 = static_cast<unsigned char>(raw[i + 2]);
          // Treat line and paragraph separators like line breaks, including in button labels.
          if (b1 == 0x80 && (b2 == 0xA8 || b2 == 0xA9)) {
            out.push_back(allowNewlines ? '\n' : ' ');
            i += 3;
            continue;
          }
          const bool bidi = (b1 == 0x80 && ((b2 >= 0x8E && b2 <= 0x8F) || (b2 >= 0xAA && b2 <= 0xAE)))
              || (b1 == 0x81 && (b2 >= 0xA6 && b2 <= 0xA9));
          if (bidi) {
            i += 3;
            continue;
          }
        }
        // Copy a complete UTF-8 sequence without splitting multibyte chars at maxBytes.
        std::size_t seqLen = 1;
        if ((b0 & 0xE0U) == 0xC0U) {
          seqLen = 2;
        } else if ((b0 & 0xF0U) == 0xE0U) {
          seqLen = 3;
        } else if ((b0 & 0xF8U) == 0xF0U) {
          seqLen = 4;
        }
        if (i + seqLen > raw.size()) {
          break;
        }
        if (out.size() + seqLen > maxBytes) {
          break;
        }
        out.append(raw.substr(i, seqLen));
        i += seqLen;
      }
      return out;
    }

    std::string stringField(const nlohmann::json& object, const char* key) {
      const auto it = object.find(key);
      return it != object.end() && it->is_string() ? it->get<std::string>() : std::string();
    }

    std::string displayField(const nlohmann::json& object, const char* key, std::size_t maxBytes, bool allowNewlines) {
      return sanitizeDisplayText(stringField(object, key), maxBytes, allowNewlines);
    }

    bool boolField(const nlohmann::json& object, const char* key) {
      const auto it = object.find(key);
      return it != object.end() && it->is_boolean() && it->get<bool>();
    }

    class Fd {
    public:
      explicit Fd(int fd) noexcept : m_fd(fd) {}
      ~Fd() {
        if (m_fd >= 0) {
          ::close(m_fd);
        }
      }
      Fd(const Fd&) = delete;
      Fd& operator=(const Fd&) = delete;
      [[nodiscard]] int get() const noexcept { return m_fd; }

    private:
      int m_fd;
    };

  } // namespace

  PromptQueue::PromptQueue(std::string baseDir) : m_baseDir(std::move(baseDir)) {}

  bool PromptQueue::parseRequest(std::string_view json, QueuedPrompt& out) {
    const auto raw = nlohmann::json::parse(json, nullptr, false);
    if (!raw.is_object()) {
      return false;
    }
    out = QueuedPrompt{};
    out.id = stringField(raw, "id");
    const std::string kind = stringField(raw, "kind");
    if (!validId(out.id)) {
      return false;
    }
    PromptRequest& request = out.request;
    if (kind == "pin") {
      request.kind = PromptKind::Pin;
    } else if (kind == "confirm") {
      request.kind = PromptKind::Confirm;
    } else if (kind == "message") {
      request.kind = PromptKind::Message;
    } else {
      return false;
    }
    request.origin = stringField(raw, "origin") == "ssh" ? PromptOrigin::Ssh : PromptOrigin::Gpg;
    request.title = displayField(raw, "title", kMaxShortFieldBytes, false);
    request.description = displayField(raw, "description", kMaxBodyFieldBytes, true);
    request.prompt = displayField(raw, "prompt", kMaxShortFieldBytes, false);
    request.error = displayField(raw, "error", kMaxBodyFieldBytes, true);
    request.okLabel = displayField(raw, "ok", kMaxShortFieldBytes, false);
    request.cancelLabel = displayField(raw, "cancel", kMaxShortFieldBytes, false);
    request.notOkLabel = displayField(raw, "notok", kMaxShortFieldBytes, false);
    request.wantsRepeat = boolField(raw, "repeat");
    request.repeatPrompt = displayField(raw, "repeat_prompt", kMaxShortFieldBytes, false);
    request.repeatError = displayField(raw, "repeat_error", kMaxShortFieldBytes, false);
    request.oneButton = boolField(raw, "one_button");
    request.visibleInput = boolField(raw, "visible");
    request.noButtons = boolField(raw, "no_buttons");
    request.offerSave = boolField(raw, "save");
    request.saveLabel = displayField(raw, "save_label", kMaxShortFieldBytes, false);
    // A GnuPG secret is always masked and always has buttons, whatever the request says.
    if (request.origin == PromptOrigin::Gpg) {
      request.visibleInput = false;
      request.noButtons = false;
    }
    // Only a secret is asked twice.
    if (request.kind != PromptKind::Pin) {
      request.wantsRepeat = false;
    }
    // Only a masked secret can be saved in the keyring.
    if (request.kind != PromptKind::Pin || request.visibleInput) {
      request.offerSave = false;
    }
    return true;
  }

  std::string PromptQueue::promptDir(std::string_view id) const { return m_baseDir + "/" + std::string(id); }

  bool PromptQueue::writeFile(
      std::string_view id, std::string_view name, std::string_view tempName, std::string_view content
  ) const {
    // The client's own directory: ours, private, and not a link to somewhere else.
    const Fd dir(::open(promptDir(id).c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    struct stat st{};
    if (dir.get() < 0 || ::fstat(dir.get(), &st) < 0 || st.st_uid != ::geteuid() || (st.st_mode & 077) != 0) {
      return false;
    }
    const std::string target(name);
    const std::string written = tempName.empty() ? target : std::string(tempName);
    bool ok = false;
    {
      const Fd file(::openat(dir.get(), written.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
      if (file.get() < 0) {
        return false;
      }
      ok = true;
      std::string_view rest = content;
      while (ok && !rest.empty()) {
        const auto n = ::write(file.get(), rest.data(), rest.size());
        if (n < 0 && errno == EINTR) {
          continue;
        }
        ok = n > 0;
        if (ok) {
          rest.remove_prefix(static_cast<std::size_t>(n));
        }
      }
    }
    if (ok && written != target) {
      ok = ::renameat(dir.get(), written.c_str(), dir.get(), target.c_str()) == 0;
    }
    if (!ok) {
      ::unlinkat(dir.get(), written.c_str(), 0);
    }
    return ok;
  }

  std::string PromptQueue::onRequest(std::string_view json) {
    QueuedPrompt prompt;
    if (!parseRequest(json, prompt)) {
      return "error: malformed secret prompt request\n";
    }
    if (std::ranges::any_of(m_queue, [&prompt](const QueuedPrompt& queued) { return queued.id == prompt.id; })
        || std::ranges::any_of(m_notices, [&prompt](const auto& notice) { return notice.first == prompt.id; })) {
      return "error: duplicate secret prompt request\n";
    }
    if (!writeFile(prompt.id, kAckName, {}, "1")) {
      return "error: secret prompt directory unavailable\n";
    }
    // A notice asks nothing: a notification shows it, and the panel stays free.
    if (prompt.request.kind == PromptKind::Message
        && prompt.request.noButtons
        && m_postNotice
        && m_notices.size() < kMaxQueued) {
      if (const auto notification = m_postNotice(prompt.request)) {
        kLog.debug("secret prompt {} shown as notification #{}", prompt.id, *notification);
        m_notices.emplace_back(prompt.id, *notification);
        return "ok\n";
      }
    }
    if (m_queue.size() >= kMaxQueued) {
      kLog.warn("too many pending secret prompts; cancelling one");
      (void)writeFile(prompt.id, kReplyName, kReplyTempName, "cancel");
      return "ok\n";
    }
    kLog.debug("secret prompt {} queued ({} waiting)", prompt.id, m_queue.size());
    m_queue.push_back(std::move(prompt));
    notifyChanged();
    return "ok\n";
  }

  std::string PromptQueue::onCancel(std::string_view id) {
    while (!id.empty() && (id.back() == '\n' || id.back() == ' ')) {
      id.remove_suffix(1);
    }
    if (const auto notice = std::ranges::find_if(m_notices, [id](const auto& each) { return each.first == id; });
        notice != m_notices.end()) {
      const std::uint32_t notification = notice->second;
      // Forgotten first, so the close this causes doesn't answer a client that is gone.
      m_notices.erase(notice);
      kLog.debug("secret prompt {} withdrawn by its client; closing notification #{}", id, notification);
      if (m_withdrawNotice) {
        m_withdrawNotice(notification);
      }
      return "ok\n";
    }
    const auto it = std::ranges::find_if(m_queue, [id](const QueuedPrompt& queued) { return queued.id == id; });
    if (it != m_queue.end()) {
      kLog.debug("secret prompt {} withdrawn by its client", id);
      m_queue.erase(it);
      notifyChanged();
    }
    return "ok\n";
  }

  void PromptQueue::onNoticeClosed(std::uint32_t notificationId) {
    const auto notice =
        std::ranges::find_if(m_notices, [notificationId](const auto& each) { return each.second == notificationId; });
    if (notice == m_notices.end()) {
      return;
    }
    const std::string id = notice->first;
    m_notices.erase(notice);
    kLog.debug("secret prompt {} dismissed with its notification", id);
    (void)writeFile(id, kReplyName, kReplyTempName, "cancel");
  }

  void PromptQueue::settle(std::string_view reply) {
    if (m_queue.empty()) {
      return;
    }
    const std::string id = m_queue.front().id;
    m_queue.pop_front();
    kLog.debug("secret prompt {} settled: {}", id, reply.substr(0, reply.find('\n')));
    if (!writeFile(id, kReplyName, kReplyTempName, reply)) {
      kLog.debug("secret prompt {} went away before its answer", id);
    }
    notifyChanged();
  }

  void PromptQueue::answer(std::string& value, bool save) {
    const bool offered = !m_queue.empty() && m_queue.front().request.offerSave;
    std::string reply = save && offered ? "ok save\n" : "ok\n";
    reply += value;
    wipe(value);
    settle(reply);
    wipe(reply);
  }

  void PromptQueue::confirm(bool confirmed) { settle(confirmed ? "ok" : "notok"); }

  void PromptQueue::cancelCurrent() { settle("cancel"); }

  void PromptQueue::prune() {
    const auto gone = [this](const QueuedPrompt& queued) {
      struct stat st{};
      return ::lstat(promptDir(queued.id).c_str(), &st) != 0 && errno == ENOENT;
    };
    std::erase_if(m_queue, gone);
  }

  void PromptQueue::notifyChanged() const {
    if (m_changed) {
      m_changed();
    }
  }

} // namespace secret_prompt
