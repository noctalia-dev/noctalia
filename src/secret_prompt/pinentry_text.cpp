#include "secret_prompt/pinentry_text.h"

#include <array>
#include <cctype>
#include <iterator>

namespace secret_prompt {

  namespace {

    bool isSpace(char ch) { return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f' || ch == '\v'; }

    // A line that ends a sentence or introduces what follows. gpg-agent wraps its sentences in the
    // text itself ("Please enter a passphrase to\nprotect the new key"); a line without these runs
    // on into the next.
    bool endsSentence(std::string_view line) {
      static constexpr std::array<std::string_view, 7> kEnds{":", ".", "?", "!", "…", "。", "？"};
      for (const std::string_view end : kEnds) {
        if (line.ends_with(end)) {
          return true;
        }
      }
      return line.ends_with("！");
    }

    std::string withoutColon(std::string_view text) {
      if (text.ends_with(':')) {
        text.remove_suffix(1);
        while (!text.empty() && isSpace(text.back())) {
          text.remove_suffix(1);
        }
      }
      return std::string(text);
    }

    // The text's lines on one line each, empty ones dropped, gpg-agent's wrapped sentences joined
    // back: the first line runs on until a sentence ends (or an empty or indented line), and a line
    // ending in a comma ("…key, ID ABCD,\ncreated 2025-01-01.") runs into the next. Indented lines
    // (an ssh key's fingerprint and comment) stand alone.
    std::vector<std::string> lines(std::string_view text) {
      std::vector<std::string> out;
      bool heading = true;
      bool joinNext = false;
      while (true) {
        const auto newline = text.find('\n');
        const std::string_view raw = text.substr(0, newline);
        const std::string line = singleLine(raw);
        if (line.empty()) {
          heading = false;
          joinNext = false;
        } else {
          const bool indented = isSpace(raw.front());
          if (joinNext && !indented) {
            out.back() += ' ';
            out.back() += line;
          } else {
            if (!out.empty()) {
              heading = false;
            }
            out.push_back(line);
          }
          const std::string& last = out.back();
          joinNext = !indented && (heading ? !endsSentence(last) : last.ends_with(','));
          if (indented) {
            heading = false;
          }
        }
        if (newline == std::string_view::npos) {
          break;
        }
        text.remove_prefix(newline + 1);
      }
      return out;
    }

  } // namespace

  std::string singleLine(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    bool pendingSpace = false;
    for (const char ch : text) {
      if (isSpace(ch)) {
        pendingSpace = !out.empty();
        continue;
      }
      if (pendingSpace) {
        out.push_back(' ');
        pendingSpace = false;
      }
      out.push_back(ch);
    }
    return out;
  }

  PinentryText splitPinentryText(std::string_view title, std::string_view description, std::string_view error) {
    std::vector<std::string> all = lines(description);
    PinentryText text;
    if (all.empty()) {
      text.heading = withoutColon(singleLine(title));
    } else {
      text.heading = withoutColon(all.front());
      text.details.assign(std::make_move_iterator(all.begin() + 1), std::make_move_iterator(all.end()));
    }
    text.error = singleLine(error);
    return text;
  }

  bool pinentryAsksForPin(std::string_view prompt) {
    for (auto at = prompt.find("PIN"); at != std::string_view::npos; at = prompt.find("PIN", at + 1)) {
      const bool startsWord = at == 0 || !std::isalpha(static_cast<unsigned char>(prompt[at - 1]));
      const std::size_t end = at + 3;
      const bool endsWord = end >= prompt.size() || !std::isalpha(static_cast<unsigned char>(prompt[end]));
      if (startsWord && endsWord) {
        return true;
      }
    }
    return prompt.find("PUK") != std::string_view::npos;
  }

  std::string_view pinentryTitleKey(PromptKind kind, bool asksForPin, bool wantsRepeat) {
    switch (kind) {
    case PromptKind::Confirm:
      return "auth.secret-prompt.gpg-confirm";
    case PromptKind::Message:
      return "auth.secret-prompt.gpg-notice";
    case PromptKind::Pin:
      break;
    }
    if (wantsRepeat) {
      return asksForPin ? "auth.secret-prompt.set-pin" : "auth.secret-prompt.set-passphrase";
    }
    return asksForPin ? "auth.secret-prompt.unlock-card" : "auth.secret-prompt.unlock-gpg-key";
  }

} // namespace secret_prompt
