#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

class PamAuthenticator {
public:
  struct [[nodiscard]] Result {
    bool success = false;
    std::string message;
  };

  // Pre-translated texts: authentication runs off the main thread.
  struct Messages {
    std::string startFailed;
    std::string userUnavailable;
    std::string authenticationFailed;
  };

  struct [[nodiscard]] Options {
    // Empty runs the service the helper was built with (-Dpam_service).
    std::string service;
    std::chrono::seconds timeout{30};
    // Set to the helper's pid while it runs, -1 otherwise, so a caller can kill it.
    std::atomic<std::int32_t>* pidOut = nullptr;
  };

  Result authenticateCurrentUser(std::string_view password, const Messages& messages) const;
  Result authenticateCurrentUser(std::string_view password, const Messages& messages, const Options& options) const;
  static std::string currentUsername();
};
