#pragma once

#include "secret_prompt/protocol.h"

#include <cstddef>
#include <deque>
#include <functional>
#include <string>
#include <string_view>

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

    [[nodiscard]] bool empty() const noexcept { return m_queue.empty(); }
    [[nodiscard]] const QueuedPrompt* current() const noexcept { return m_queue.empty() ? nullptr : &m_queue.front(); }

    // Settle the current prompt: a GETPIN answer (wiped from `value`), CONFIRM yes or no (MESSAGE
    // dismissed), or cancel.
    void answer(std::string& value);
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
  };

} // namespace secret_prompt
