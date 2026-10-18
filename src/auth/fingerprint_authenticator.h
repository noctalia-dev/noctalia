#pragma once

#include "core/timer_manager.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

class SystemBus;

class FingerprintAuthenticator {
public:
  using AuthenticatedCallback = std::function<void()>;
  using StatusCallback = std::function<void(const std::string& message, bool isError)>;

  explicit FingerprintAuthenticator(SystemBus& bus);
  ~FingerprintAuthenticator();

  FingerprintAuthenticator(const FingerprintAuthenticator&) = delete;
  FingerprintAuthenticator& operator=(const FingerprintAuthenticator&) = delete;

  void setAuthenticatedCallback(AuthenticatedCallback callback);
  void setStatusCallback(StatusCallback callback);

  void start();
  void stop();
  void retryOnActivity();

private:
  friend struct FingerprintAuthenticatorTestPeer;
  struct Session;
  struct Discovery;
  struct Cleanup;

  void armVerification();
  void invalidate();
  void discover();
  void retryDiscovery();
  void tryCandidate();
  void startVerify();
  void stopVerify(std::function<void()> continuation = {});
  void releaseDevice(Session& session);
  void deferWork();
  void finishDiscovery();
  void cleanupRetiredSessions();
  void continueSelection();
  void confirmMatch();
  bool current(const Session& session) const;
  void handleVerifyStatus(const std::string& result, bool done);
  void emitStatus(const std::string& message, bool isError);

  SystemBus& m_bus;
  // Retired proxies outlive their replies. A pending/uncertain Release blocks only its
  // (unique service owner, object path), never a different reader or a new daemon.
  std::vector<std::unique_ptr<Session>> m_sessions;
  std::vector<std::unique_ptr<Discovery>> m_discoveries;
  Session* m_current = nullptr;
  std::vector<std::string> m_candidates;
  std::string m_owner;
  std::uint64_t m_generation = 0;

  AuthenticatedCallback m_onAuthenticated;
  StatusCallback m_onStatus;

  Timer m_retryTimer;
  Timer m_workTimer;
  std::shared_ptr<int> m_lifetime = std::make_shared<int>(0);
  std::shared_ptr<Cleanup> m_cleanup;
  bool m_active = false;
  bool m_sleeping = false;
  bool m_disconnected = false;
  std::chrono::steady_clock::time_point m_nextActivityRetry{};
  bool m_abort = false;
  enum class Selection { Idle, Discovering, Selecting, Waiting };
  Selection m_selection = Selection::Idle;
  int m_discoveryRounds = 0;
  int m_retries = 0;
};
