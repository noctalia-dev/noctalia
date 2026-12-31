#pragma once

#include "core/timer_manager.h"

#include <chrono>
#include <functional>
#include <memory>
#include <string>

class SystemBus;

namespace sdbus {
  class IProxy;
}

class FingerprintAuthenticator {
public:
  using AuthenticatedCallback = std::function<void()>;
  using StatusCallback = std::function<void(const std::string& message, bool isError)>;

  explicit FingerprintAuthenticator(SystemBus& bus);
  ~FingerprintAuthenticator();

  FingerprintAuthenticator(const FingerprintAuthenticator&) = delete;
  FingerprintAuthenticator& operator=(const FingerprintAuthenticator&) = delete;

  void retryOnActivity();

  void setAuthenticatedCallback(AuthenticatedCallback callback);
  void setStatusCallback(StatusCallback callback);

  void start();
  void stop();

private:
  friend class FingerprintAuthenticatorTestAccess;

  bool createDeviceProxy();
  bool deferForInactiveSession(bool claiming, bool isRetry);
  bool scheduleAuthorizationRetry(bool claiming, bool isRetry);
  void claimDevice();
  void startVerify(bool isRetry);
  void stopVerify();
  void releaseDevice();
  void handleVerifyStatus(const std::string& result, bool done);
  auto parseVerifyResult(const std::string& result);
  void armVerification();
  void emitStatus(const std::string& message, bool isError);

  SystemBus& m_bus;
  std::unique_ptr<sdbus::IProxy> m_loginManager;
  std::unique_ptr<sdbus::IProxy> m_device;

  bool m_disconnected = false;
  std::chrono::steady_clock::time_point m_nextActivityRetry;

  AuthenticatedCallback m_onAuthenticated;
  StatusCallback m_onStatus;

  Timer m_retryTimer;

  bool m_active = false;
  bool m_verifying = false;
  bool m_claiming = false;
  bool m_sleeping = false;
  bool m_abort = false;
  bool m_reclaimAttempted = false;
  int m_retries = 0;
  int m_authorizationRetries = 0;
};
