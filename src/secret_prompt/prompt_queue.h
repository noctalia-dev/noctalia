#pragma once

#include "secret_prompt/protocol.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// The shell's half of the secret prompt protocol (protocol.h): the requests noctalia-pinentry and
// noctalia-askpass send over IPC, shown one at a time by SecretPromptPanel. Only display text
// arrives here; an answer goes straight to the client's private directory and is not kept.
namespace secret_prompt {

  struct QueuedPrompt {
    std::string id;
    PromptRequest request;
  };

  class PromptQueue {
  public:
    static constexpr std::size_t kMaxQueued = 16;

    // `baseDir` holds the clients' directories ($XDG_RUNTIME_DIR/noctalia-secret-prompts).
    explicit PromptQueue(std::string baseDir = promptBaseDir());

    // IPC handlers; each returns the IPC response.
    std::string onRequest(std::string_view json);
    std::string onCancel(std::string_view id);

    // Called after every change, to open, refresh or close the panel.
    void setChangedCallback(std::function<void()> callback) { m_changed = std::move(callback); }

    // ssh's notices (SSH_ASKPASS_PROMPT=none) can go to the shell's notifications instead of the
    // panel, so they don't hold it while a passphrase is asked meanwhile. `post` shows one and
    // returns its notification id, or nothing to queue it for the panel instead; `withdraw` closes
    // it when its client goes away.
    using NoticePoster = std::function<std::optional<std::uint32_t>(const PromptRequest&)>;
    using NoticeWithdrawer = std::function<void(std::uint32_t)>;
    void setNoticeHandlers(NoticePoster post, NoticeWithdrawer withdraw) {
      m_postNotice = std::move(post);
      m_withdrawNotice = std::move(withdraw);
    }
    // A notice's notification closed (dismissed or expired): its client is answered "cancel".
    void onNoticeClosed(std::uint32_t notificationId);
    [[nodiscard]] std::size_t noticeCount() const noexcept { return m_notices.size(); }

    [[nodiscard]] bool empty() const noexcept { return m_queue.empty(); }
    [[nodiscard]] const QueuedPrompt* current() const noexcept { return m_queue.empty() ? nullptr : &m_queue.front(); }

    // Settle the current prompt: a GETPIN answer (wiped from `value`), CONFIRM yes or no (MESSAGE
    // dismissed), or cancel.
    void answer(std::string& value, bool save = false);
    void confirm(bool confirmed);
    void cancelCurrent();

    // Drops prompts whose client went away without cancelling (its directory is gone). Doesn't
    // call the changed callback: the caller is deciding what to show.
    void prune();

    // A request in its checked shape, or nothing when it is malformed. Exposed for tests.
    [[nodiscard]] static bool parseRequest(std::string_view json, QueuedPrompt& out);

  private:
    [[nodiscard]] std::string promptDir(std::string_view id) const;
    bool
    writeFile(std::string_view id, std::string_view name, std::string_view tempName, std::string_view content) const;
    void settle(std::string_view reply);
    void notifyChanged() const;

    std::string m_baseDir;
    std::deque<QueuedPrompt> m_queue;
    std::function<void()> m_changed;
    NoticePoster m_postNotice;
    NoticeWithdrawer m_withdrawNotice;
    // Notices shown as notifications: prompt id, notification id.
    std::vector<std::pair<std::string, std::uint32_t>> m_notices;
  };

} // namespace secret_prompt
