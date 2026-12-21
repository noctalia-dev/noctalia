#include "secret_prompt/askpass_text.h"

#include <algorithm>
#include <array>
#include <regex>

namespace secret_prompt {

  namespace {

    bool isSpace(char ch) { return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f' || ch == '\v'; }

    // Runs of white space as one space, trimmed.
    std::string singleLine(std::string_view text) {
      std::string out;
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

    // The prompt's lines, each on one line, without the empty ones.
    std::vector<std::string> lines(std::string_view prompt) {
      std::vector<std::string> out;
      while (true) {
        const auto newline = prompt.find('\n');
        if (std::string line = singleLine(prompt.substr(0, newline)); !line.empty()) {
          out.push_back(std::move(line));
        }
        if (newline == std::string_view::npos) {
          return out;
        }
        prompt.remove_prefix(newline + 1);
      }
    }

    // A line without the colon that ends a prompt.
    std::string withoutColon(const std::string& line) {
      static const std::regex kColon(R"(\s*:$)");
      return std::regex_replace(line, kColon, "");
    }

    // A key's path as OpenSSH quotes it: 'path', "path" or bare.
    std::string unquoted(const std::string& text) {
      if (text.size() >= 2
          && ((text.front() == '\'' && text.back() == '\'') || (text.front() == '"' && text.back() == '"'))) {
        return text.substr(1, text.size() - 2);
      }
      return text;
    }

    bool matches(const std::string& line, const std::regex& re) { return std::regex_search(line, re); }

    // The questions OpenSSH asks again after an answer it didn't take, and for UpdateHostKeys=ask.
    constexpr std::array<std::string_view, 2> kRetryQuestions{
        "Please type 'yes', 'no' or the fingerprint:",
        "Please type 'yes' or 'no':",
    };
    constexpr std::string_view kUpdateQuestion = "Accept updated hostkeys? (yes/no):";

    // ssh-keygen's other passphrase prompts.
    constexpr std::array<std::string_view, 2> kNewPassphrases{"Enter old passphrase:", "Enter same passphrase again:"};

    // Keyboard-interactive prompts carry the server's "(user@host) " in front: what follows is the
    // server's text, never OpenSSH's.
    bool fromServer(const std::string& line) {
      static const std::regex kServer(R"(^\([^()\s]*@[^()\s]*\) )");
      return matches(line, kServer);
    }

    // A prompt in its own words (a server's, ssh-keygen's, another program's): a translated title
    // for its kind, and all of its lines under it.
    AskpassText ownWords(AskpassKind kind, const std::vector<std::string>& all) {
      AskpassText text;
      text.kind = kind;
      switch (kind) {
      case AskpassKind::Passphrase:
        text.headingKey = "auth.secret-prompt.key-passphrase";
        text.heading = "Key Passphrase";
        break;
      case AskpassKind::Password:
        text.headingKey = "auth.secret-prompt.password-required";
        text.heading = "Password Required";
        break;
      case AskpassKind::Username:
        text.headingKey = "auth.secret-prompt.username-required";
        text.heading = "Username Required";
        break;
      case AskpassKind::Confirm:
        text.headingKey = "auth.secret-prompt.confirm-title";
        text.heading = "Confirmation Required";
        break;
      case AskpassKind::Notify:
        text.headingKey = "auth.secret-prompt.ssh-notice";
        text.heading = "SSH Notice";
        break;
      default:
        text.headingKey = "auth.secret-prompt.ssh-title";
        text.heading = "SSH Authentication";
        break;
      }
      if (!all.empty()) {
        text.details.push_back(withoutColon(all.front()));
        text.details.insert(text.details.end(), all.begin() + 1, all.end());
      }
      return text;
    }

    AskpassText translated(
        AskpassKind kind, std::string key, std::string heading, std::vector<std::string> details, bool retry = false
    ) {
      AskpassText text;
      text.kind = kind;
      text.headingKey = std::move(key);
      text.heading = std::move(heading);
      text.details = std::move(details);
      text.retry = retry;
      return text;
    }

    // Password prompts of other kinds: ssh's when the server asks to change the password, ssh-add's
    // lock password (asked twice: "Again:"), the fallback with no prompt, Git's over HTTPS, and a
    // keyboard-interactive server's plain "Password:".
    bool otherPassword(const std::string& line) {
      static const std::array<std::regex, 7> kPasswords{
          std::regex(R"(^Enter [^\s@']+@[^\s']+'s (old|new) password:$)"),
          std::regex(R"(^Retype [^\s@']+@[^\s']+'s new password:$)"),
          std::regex(R"(^Enter lock password:$)"),
          std::regex(R"(^Again:$)"),
          std::regex(R"(^Enter password:$)"),
          std::regex(R"(^Password( for '.+')?:$)"),
          std::regex(R"(^\([^()\s]*@[^()\s]*\) Password:$)", std::regex::icase),
      };
      return std::ranges::any_of(kPasswords, [&line](const std::regex& re) { return matches(line, re); });
    }

    // A passphrase, PIN or password prompt, or something unknown to type.
    AskpassText secretPrompt(const std::vector<std::string>& all) {
      if (all.size() != 1) {
        return ownWords(AskpassKind::Unknown, all);
      }
      const std::string& line = all.front();
      std::smatch m;
      // ssh-keygen setting or changing a key's passphrase isn't unlocking anything: its own words,
      // over a passphrase field.
      if (line.contains("(empty for no passphrase)")
          || std::ranges::find(kNewPassphrases, line) != kNewPassphrases.end()) {
        return ownWords(AskpassKind::Passphrase, all);
      }
      // Passwords that aren't a login: changing one, locking ssh-agent, Git's and a server's.
      if (otherPassword(line)) {
        return ownWords(AskpassKind::Password, all);
      }
      static const std::regex kPassphrase(R"(^(Enter passphrase for|Bad passphrase, try again for) (.+?)\s*:$)");
      if (std::regex_search(line, m, kPassphrase)) {
        static const std::regex kConfirmEach(R"( \(will confirm each use\)$)");
        static const std::regex kKeyPrefix(R"(^key )");
        std::string subject = std::regex_replace(m[2].str(), kConfirmEach, "");
        subject = unquoted(std::regex_replace(subject, kKeyPrefix, ""));
        return translated(
            AskpassKind::Passphrase, "auth.secret-prompt.unlock-ssh-key", "Unlock SSH Key", {subject},
            m[1].str() != "Enter passphrase for"
        );
      }
      static const std::regex kBarePassphrase(R"(^Enter passphrase\s*:$)");
      if (matches(line, kBarePassphrase)) {
        return translated(AskpassKind::Passphrase, "auth.secret-prompt.unlock-ssh-key", "Unlock SSH Key", {});
      }
      // ssh-agent asks for a verify-required key's PIN and its touch at once.
      static const std::regex kPin(R"(^Enter PIN (and confirm user presence )?for (.+?)\s*:$)");
      if (std::regex_search(line, m, kPin)) {
        AskpassText pin = translated(
            AskpassKind::Pin, "auth.secret-prompt.unlock-security-key", "Unlock Security Key", {unquoted(m[2].str())}
        );
        pin.touchAfter = m[1].matched;
        return pin;
      }
      static const std::regex kLogin(R"(^([^\s@']+@[^\s']+)'s password\s*:$)");
      if (std::regex_search(line, m, kLogin)) {
        return translated(AskpassKind::Password, "auth.secret-prompt.ssh-login", "Log In over SSH", {m[1].str()});
      }
      return ownWords(AskpassKind::Unknown, all);
    }

    // One of OpenSSH's yes/no questions: its last line is the question, and the lines above it name
    // the host and its key. Or Git's username prompt.
    AskpassText question(const std::vector<std::string>& all) {
      if (all.size() == 1 && isGitUsernamePrompt(all.front())) {
        return ownWords(AskpassKind::Username, all);
      }
      if (all.empty()) {
        return translated(AskpassKind::Question, "auth.secret-prompt.verify-host-key", "Verify Host Key", {});
      }
      const std::string& last = all.back();
      std::vector<std::string> above(all.begin(), all.end() - 1);
      if (!above.empty() && fromServer(above.front())) {
        return ownWords(AskpassKind::Question, all);
      }
      AskpassText text = last == kUpdateQuestion
          ? translated(AskpassKind::Question, "auth.secret-prompt.accept-host-keys", "Accept Updated Host Keys", above)
          : translated(
                AskpassKind::Question, "auth.secret-prompt.verify-host-key", "Verify Host Key", above,
                std::ranges::find(kRetryQuestions, last) != kRetryQuestions.end()
            );
      text.fingerprint = last.contains("fingerprint");
      return text;
    }

    // ssh-agent's question for a key added with ssh-add -c:
    // "Allow use of key <path>?\nKey fingerprint <fp>." and maybe more lines.
    AskpassText confirmation(const std::vector<std::string>& all) {
      static const std::regex kAllow(R"(^Allow use of key (.+)\?$)");
      std::smatch m;
      if (all.empty() || !std::regex_search(all.front(), m, kAllow)) {
        return ownWords(AskpassKind::Confirm, all);
      }
      std::vector<std::string> details{m[1].str()};
      details.insert(details.end(), all.begin() + 1, all.end());
      return translated(AskpassKind::Confirm, "auth.secret-prompt.allow-key", "Allow Use of SSH Key?", details);
    }

    // OpenSSH's notifier for FIDO keys: "Confirm user presence for key …".
    AskpassText notification(const std::vector<std::string>& all) {
      static const std::regex kTouch(R"(^Confirm user presence for key (.+)$)");
      std::smatch m;
      if (all.empty() || !std::regex_search(all.front(), m, kTouch)) {
        return ownWords(AskpassKind::Notify, all);
      }
      std::vector<std::string> details{m[1].str()};
      details.insert(details.end(), all.begin() + 1, all.end());
      return translated(AskpassKind::Touch, "auth.secret-prompt.use-security-key", "Use Security Key", details);
    }

  } // namespace

  AskpassText classifyAskpass(AskpassAsk ask, std::string_view prompt) {
    const std::vector<std::string> all = lines(prompt);
    switch (ask) {
    case AskpassAsk::Text:
      return question(all);
    case AskpassAsk::Confirm:
      return confirmation(all);
    case AskpassAsk::Notify:
      return notification(all);
    case AskpassAsk::Secret:
      break;
    }
    return secretPrompt(all);
  }

} // namespace secret_prompt
