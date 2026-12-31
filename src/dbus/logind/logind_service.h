#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <sdbus-c++/TypeTraits.h>

class SystemBus;

namespace sdbus {
  class IProxy;
}

class LogindService {
public:
  using PrepareForSleepCallback = std::function<void(bool sleeping)>;
  using SessionLockCallback = std::function<void()>;
  // nullopt: logind did not answer or is restarting; true/false: whether this session has the seat.
  using ActiveCallback = std::function<void(std::optional<bool> active)>;

  explicit LogindService(SystemBus& bus);
  ~LogindService();

  void setPrepareForSleepCallback(PrepareForSleepCallback callback);
  void setLockCallback(SessionLockCallback callback);
  void setUnlockCallback(SessionLockCallback callback);
  // The session's Active property: false while another session (a greeter, another user) has the seat.
  // Called with the current value once the session lock monitor starts.
  void setActiveCallback(ActiveCallback callback);
  // Asks logind again (asynchronously, bounded); the answer arrives through the Active callback.
  void refreshActive();

  void setSessionLockIntegrationEnabled(bool enabled);
  // Sleep-delay inhibit for lock-before-suspend. Released when session lock integration is off.
  void setLockBeforeSuspendEnabled(bool enabled);
  void setSessionLockedHint(bool locked);

  bool supportsIdleInhibit() const noexcept;
  bool hasIdleInhibit() const noexcept;
  bool acquireIdleInhibit();
  void releaseIdleInhibit();

  bool acquireSleepDelayInhibit();
  void releaseSleepDelayInhibit();

private:
  void handleLogindRestart(bool present);
  void ensureSessionLockMonitor();
  void bindSession(const sdbus::ObjectPath& sessionPath, bool provisional);
  // Our session was found only through logind's "auto": look it up again, and follow ours if it
  // turns out to be another one.
  void revisitProvisionalSession();

  SystemBus& m_bus;
  std::unique_ptr<sdbus::IProxy> m_managerProxy;
  std::unique_ptr<sdbus::IProxy> m_sessionProxy;
  bool m_sessionLockIntegrationEnabled = false;
  bool m_sessionProvisional = false;
  PrepareForSleepCallback m_prepareForSleepCallback;
  SessionLockCallback m_lockCallback;
  SessionLockCallback m_unlockCallback;
  ActiveCallback m_activeCallback;
  // Drops answers to an earlier query once a newer one, or a signal, superseded them.
  std::uint64_t m_activityQuery = 0;
  // When this session was last looked up; refreshActive retries a failed lookup after a while.
  std::chrono::steady_clock::time_point m_lastSessionLookup;
  // NameOwnerChanged for org.freedesktop.login1 only.
  sdbus::Slot m_logindOwnerMatch;
  int m_idleInhibitFd = -1;
  int m_sleepDelayInhibitFd = -1;
};
