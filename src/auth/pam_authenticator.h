#pragma once

#include <functional>
#include <string>
#include <string_view>

class PamAuthenticator {
public:
  struct [[nodiscard]] Result {
    bool success = false;
    std::string message;
    bool declined = false;
  };

  // Pre-translated texts: authentication runs off the main thread.
  struct Messages {
    std::string startFailed;
    std::string userUnavailable;
    std::string authenticationFailed;
  };

  // Both run on the authenticating thread.
  struct Hooks {
    std::function<void(const std::string& token, bool isError)> onMessage;
    // Blocks until the user confirms or declines. Without it a confirmation is declined.
    std::function<bool()> onConfirm;
  };

  Result authenticateCurrentUser(std::string_view password, const Messages& messages, const Hooks& hooks = {}) const;
  static std::string currentUsername();
};
