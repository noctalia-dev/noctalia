#include "secret_prompt/askpass_plan.h"

#include "secret_prompt/askpass_text.h"
#include "secret_prompt/assuan_session.h"

#include <algorithm>
#include <cctype>

namespace secret_prompt {

  namespace {

    std::string lowercase(std::string_view text) {
      std::string out(text);
      std::ranges::transform(out, out.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
      return out;
    }

  } // namespace

  bool askpassWantsVisibleInput(std::string_view prompt) {
    // Git's HTTPS username exactly; anything else that mentions a user (a server's prompt, Git's
    // password) stays secret.
    return isGitUsernamePrompt(prompt) || lowercase(prompt).contains("(yes/no");
  }

  std::string touchNoticeAfterPin(std::string_view prompt) {
    constexpr std::string_view kPrefix = "Enter PIN and confirm user presence for ";
    constexpr std::string_view kKey = " key ";
    if (!prompt.starts_with(kPrefix)) {
      return {};
    }
    std::string_view rest = prompt.substr(kPrefix.size());
    const auto key = rest.find(kKey);
    if (key == std::string_view::npos || key == 0) {
      return {};
    }
    const std::string_view type = rest.substr(0, key);
    std::string_view fingerprint = rest.substr(key + kKey.size());
    while (!fingerprint.empty()
           && (fingerprint.back() == ' ' || fingerprint.back() == '\n' || fingerprint.back() == ':')) {
      fingerprint.remove_suffix(1);
    }
    if (fingerprint.empty() || type.contains(' ') || fingerprint.contains(' ')) {
      return {};
    }
    return "Confirm user presence for key " + std::string(type) + " " + std::string(fingerprint);
  }

  std::string touchNoticeAfterClientPin(std::string_view prompt) {
    constexpr std::string_view kPrefix = "Enter PIN for ";
    constexpr std::string_view kKey = " key ";
    if (!prompt.starts_with(kPrefix)) {
      return {};
    }
    std::string_view rest = prompt.substr(kPrefix.size());
    const auto key = rest.find(kKey);
    if (key == std::string_view::npos) {
      return {};
    }
    // Only security key types ("ED25519-SK", "ECDSA-SK"), not "Enter PIN for authenticator".
    const std::string_view type = rest.substr(0, key);
    if (type.empty() || type.contains(' ') || !type.ends_with("-SK")) {
      return {};
    }
    std::string_view file = rest.substr(key + kKey.size());
    while (!file.empty() && (file.back() == ' ' || file.back() == '\n')) {
      file.remove_suffix(1);
    }
    if (file.ends_with(':')) {
      file.remove_suffix(1);
    }
    if (file.empty()) {
      return {};
    }
    return "Confirm user presence for key " + std::string(type) + " " + std::string(file);
  }

  AskpassPlan planAskpass(std::string_view prompt, const char* promptEnv) {
    AskpassPlan plan;
    const std::string_view mode = promptEnv != nullptr ? promptEnv : "";
    if (mode == "confirm") {
      plan.mode = AskpassMode::Confirm;
    } else if (mode == "none") {
      plan.mode = AskpassMode::Info;
    }

    if (plan.mode == AskpassMode::Secret && askpassWantsVisibleInput(prompt)) {
      plan.commands.emplace_back("OPTION noctalia-visible-input");
    }
    if (plan.mode == AskpassMode::Info) {
      plan.commands.emplace_back("OPTION noctalia-no-buttons");
    }
    // ssh prompts end with ": " or a newline; the panel has its own spacing.
    std::string_view text = prompt;
    while (!text.empty() && (text.back() == ' ' || text.back() == '\n')) {
      text.remove_suffix(1);
    }
    plan.commands.push_back("SETDESC " + percentEncode(text));
    switch (plan.mode) {
    case AskpassMode::Secret:
      plan.commands.emplace_back("GETPIN");
      break;
    case AskpassMode::Confirm:
      plan.commands.emplace_back("CONFIRM");
      break;
    case AskpassMode::Info:
      plan.commands.emplace_back("MESSAGE");
      break;
    }
    return plan;
  }

} // namespace secret_prompt
