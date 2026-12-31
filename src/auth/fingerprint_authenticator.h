#pragma once

#include "auth/fingerprint_state.h"
#include "core/timer_manager.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

class SystemBus;

namespace sdbus {
  class Error;
  class IProxy;
} // namespace sdbus

class FingerprintAuthenticator {
public:
  using AuthenticatedCallback = std::function<void()>;
  using StatusCallback = std::function<void(const std::string& message, bool isError)>;
  using StateCallback = std::function<void(FingerprintState state)>;

  explicit FingerprintAuthenticator(SystemBus& bus);
  ~FingerprintAuthenticator();

  FingerprintAuthenticator(const FingerprintAuthenticator&) = delete;
  FingerprintAuthenticator& operator=(const FingerprintAuthenticator&) = delete;

  void retryOnActivity();

  void setAuthenticatedCallback(AuthenticatedCallback callback);
  void setStatusCallback(StatusCallback callback);
  void setStateCallback(StateCallback callback);

  // A new lock: fresh budgets. Nothing else refills them, not stop()/start() (a password check, a VT
  // switch, a resume), so one lock never allows more than three non-matching fingerprints.
  void beginLock();
  void start();
  void stop();
  [[nodiscard]] bool active() const noexcept { return m_active; }

private:
  bool createDeviceProxy();
  void claimDevice();
  void startVerify(bool isRetry);
  void stopVerify();
  void releaseDevice();
  void handleVerifyStatus(const std::string& result, bool done);
  auto parseVerifyResult(const std::string& result);
  void armVerification();
  void emitStatus(const std::string& message, bool isError);
  void emitState(FingerprintState state);
  // polkit refuses the reader until logind marks the session active again after a resume.
  [[nodiscard]] bool retryAfterResume(const sdbus::Error& error, std::function<void()> retry);
  // Gives the reader back to fprintd (and so to a greeter or another session) once verification
  // is over for good, without waiting for stop(). Deferred: it must not destroy the proxy from
  // inside one of its own handlers.
  void releaseLater();
  // The Claim of a proxy stop() dropped mid-flight has been answered: give back what it won, then
  // let a start() that waited for it go on.
  void settleOrphanClaim(bool claimed);

  SystemBus& m_bus;
  std::unique_ptr<sdbus::IProxy> m_loginManager;
  std::unique_ptr<sdbus::IProxy> m_device;
  // A device whose Claim was still in flight when stop() ran: kept until fprintd answers, since it
  // may already have handed us the reader, and only Release on it gives the reader back.
  std::unique_ptr<sdbus::IProxy> m_orphanDevice;
  bool m_armAfterOrphan = false;
  Timer m_orphanTimer;

  bool m_disconnected = false;
  // A reader was found during this lock: one missing later was unplugged, and may come back.
  bool m_sawDevice = false;
  std::chrono::steady_clock::time_point m_nextActivityRetry;

  AuthenticatedCallback m_onAuthenticated;
  StatusCallback m_onStatus;
  StateCallback m_onState;

  Timer m_retryTimer;

  bool m_active = false;
  bool m_verifying = false;
  bool m_claiming = false;
  bool m_sleeping = false;
  bool m_abort = false;
  bool m_reclaimAttempted = false;
  int m_mismatches = 0;   // non-matching fingerprints this lock
  int m_deviceErrors = 0; // reader errors this lock: a separate budget, they say nothing about the finger
  bool m_claimed = false; // our Claim succeeded: only then is there anything to Release
  std::chrono::steady_clock::time_point m_resumedAt;
  int m_resumeRetries = 0;
  int m_busyRetries = 0; // Claims refused because another client still holds the reader, this run
  // Bumped by start() and stop(): replies and deferred work from an earlier run are dropped.
  std::uint64_t m_generation = 0;
  Timer m_releaseTimer;
};
