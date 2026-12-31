#include "dbus/logind/logind_service.h"

#include "core/log.h"
#include "dbus/system_bus.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <map>
#include <memory>
#include <optional>
#include <sdbus-c++/Error.h>
#include <sdbus-c++/IConnection.h>
#include <sdbus-c++/IProxy.h>
#include <sdbus-c++/Message.h>
#include <sdbus-c++/Types.h>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {
  constexpr Logger kLog("logind");

  const sdbus::ServiceName kLogindBusName{"org.freedesktop.login1"};
  const sdbus::ObjectPath kLogindObjectPath{"/org/freedesktop/login1"};
  constexpr auto kLogindManagerInterface = "org.freedesktop.login1.Manager";
  constexpr auto kLogindSessionInterface = "org.freedesktop.login1.Session";

  // Inhibit locks stay alive until every duplicate of the fd is closed. Our detached
  // process launcher double-forks without closing fds, so without CLOEXEC `systemctl
  // suspend` inherits the sleep-delay inhibit and logind waits the full InhibitDelayMaxSec.
  [[nodiscard]] bool setCloexec(int fd) {
    if (fd < 0) {
      return false;
    }
    const int flags = ::fcntl(fd, F_GETFD);
    if (flags < 0) {
      return false;
    }
    return ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == 0;
  }

  // Synchronous lookups at startup run on the UI thread: never let one hang.
  constexpr auto kResolveTimeout = std::chrono::seconds(1);
  constexpr auto kSessionLookupInterval = std::chrono::seconds(30);

  struct ResolvedSession {
    sdbus::ObjectPath path;
    // Found only through "auto": possibly another session of the same user, so looked at again
    // when a session appears or logind restarts.
    bool provisional = false;
  };

  // Our session: XDG_SESSION_ID, then by PID, then logind's "auto" (the caller's session, which
  // also finds the graphical session for a shell started by a systemd user unit, outside the
  // session's scope).
  std::optional<ResolvedSession> resolveSessionPath(sdbus::IConnection& connection) {
    std::unique_ptr<sdbus::IProxy> managerProxy;
    try {
      managerProxy = sdbus::createProxy(connection, kLogindBusName, kLogindObjectPath);
    } catch (const sdbus::Error& e) {
      kLog.warn("failed to resolve logind session: {}", e.what());
      return std::nullopt;
    }
    const auto getSession = [&managerProxy](const std::string& id) -> std::optional<sdbus::ObjectPath> {
      try {
        sdbus::ObjectPath sessionPath;
        managerProxy->callMethod("GetSession")
            .onInterface(kLogindManagerInterface)
            .withTimeout(kResolveTimeout)
            .withArguments(id)
            .storeResultsTo(sessionPath);
        return sessionPath;
      } catch (const sdbus::Error& e) {
        kLog.debug("failed to resolve logind session {}: {}", id, e.what());
        return std::nullopt;
      }
    };
    if (const char* sessionId = std::getenv("XDG_SESSION_ID"); sessionId != nullptr && sessionId[0] != '\0') {
      if (auto path = getSession(sessionId); path.has_value()) {
        return ResolvedSession{.path = std::move(*path)};
      }
    }
    // Our own process's session next: with two sessions of the same user, "auto" may name the other
    // one. "auto" last, for a shell started by a systemd user unit, outside any session scope.
    try {
      sdbus::ObjectPath sessionPath;
      managerProxy->callMethod("GetSessionByPID")
          .onInterface(kLogindManagerInterface)
          .withTimeout(kResolveTimeout)
          .withArguments(static_cast<std::uint32_t>(::getpid()))
          .storeResultsTo(sessionPath);
      return ResolvedSession{.path = std::move(sessionPath)};
    } catch (const sdbus::Error& e) {
      kLog.debug("failed to resolve logind session by PID: {}", e.what());
    }
    if (auto path = getSession("auto"); path.has_value()) {
      return ResolvedSession{.path = std::move(*path), .provisional = true};
    }
    kLog.warn("failed to resolve logind session");
    return std::nullopt;
  }
} // namespace

LogindService::LogindService(SystemBus& bus) : m_bus(bus) {
  m_managerProxy = sdbus::createProxy(m_bus.connection(), kLogindBusName, kLogindObjectPath);
  m_managerProxy->uponSignal("PrepareForSleep").onInterface(kLogindManagerInterface).call([this](bool sleeping) {
    if (!m_bus.isNameOwner(kLogindBusName, m_managerProxy->getCurrentlyProcessedMessage().getSender())) {
      kLog.warn("ignoring PrepareForSleep signal not sent by logind");
      return;
    }
    if (m_prepareForSleepCallback) {
      m_prepareForSleepCallback(sleeping);
    }
  });
  // Our session may not have been known yet when we looked (a shell started before logind registered
  // it): a new session is the moment to look again, rather than waiting for the next throttled retry.
  m_managerProxy->uponSignal("SessionNew")
      .onInterface(kLogindManagerInterface)
      .call([this](const std::string& /*id*/, const sdbus::ObjectPath& /*path*/) {
        if (!m_bus.isNameOwner(kLogindBusName, m_managerProxy->getCurrentlyProcessedMessage().getSender())) {
          return;
        }
        if (!m_sessionLockIntegrationEnabled) {
          return;
        }
        if (m_sessionProxy != nullptr) {
          // A session found only through "auto" may be another one of ours: ours may be this one.
          if (m_sessionProvisional) {
            revisitProvisionalSession();
          }
          return;
        }
        // Asks for Active itself once found.
        ensureSessionLockMonitor();
      });
  // A restarted logind starts with no memory of who had the seat: ask again. The rule names logind
  // (arg0), so the bus does not wake us for every other client that comes and goes.
  try {
    m_logindOwnerMatch = m_bus.connection().addMatch(
        "type='signal',sender='org.freedesktop.DBus',path='/org/freedesktop/DBus',"
        "interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='org.freedesktop.login1'",
        [this](sdbus::Message message) {
          const char* sender = message.getSender();
          if (sender == nullptr || std::string_view{sender} != "org.freedesktop.DBus") {
            return;
          }
          std::string name;
          std::string oldOwner;
          std::string newOwner;
          try {
            message >> name >> oldOwner >> newOwner;
          } catch (const sdbus::Error&) {
            return;
          }
          if (name != kLogindBusName.c_str()) {
            return;
          }
          handleLogindRestart(!newOwner.empty());
        },
        sdbus::return_slot
    );
  } catch (const sdbus::Error& e) {
    kLog.debug("cannot watch logind restarts: {}", e.what());
  }
}

void LogindService::handleLogindRestart(bool present) {
  if (!m_sessionLockIntegrationEnabled) {
    return;
  }
  ++m_activityQuery;
  if (m_activeCallback) {
    m_activeCallback(std::nullopt);
  }
  if (!present) {
    return;
  }
  // No session monitor yet (logind was not up when we started): this is the moment to set it up.
  if (m_sessionProxy == nullptr) {
    ensureSessionLockMonitor();
    return;
  }
  if (m_sessionProvisional) {
    revisitProvisionalSession();
    return;
  }
  refreshActive();
}

void LogindService::revisitProvisionalSession() {
  m_lastSessionLookup = std::chrono::steady_clock::now();
  const auto resolved = resolveSessionPath(m_bus.connection());
  if (!resolved.has_value() || m_sessionProxy == nullptr) {
    refreshActive();
    return;
  }
  if (resolved->path == m_sessionProxy->getObjectPath()) {
    m_sessionProvisional = resolved->provisional;
    refreshActive();
    return;
  }
  kLog.info(
      "logind session is {}, not {}", std::string(resolved->path.c_str()),
      std::string(m_sessionProxy->getObjectPath().c_str())
  );
  // Answers about the old session, still on their way, must not count for the new one.
  ++m_activityQuery;
  m_sessionProxy.reset();
  bindSession(resolved->path, resolved->provisional);
}

LogindService::~LogindService() {
  releaseSleepDelayInhibit();
  releaseIdleInhibit();
}

void LogindService::ensureSessionLockMonitor() {
  if (m_sessionProxy != nullptr) {
    return;
  }
  m_lastSessionLookup = std::chrono::steady_clock::now();

  const auto resolved = resolveSessionPath(m_bus.connection());
  if (!resolved.has_value()) {
    kLog.warn("logind session lock monitor disabled: session path unavailable");
    // logind is there but cannot say which session is ours: whether it has the seat is unknown.
    if (m_activeCallback) {
      m_activeCallback(std::nullopt);
    }
    return;
  }
  bindSession(resolved->path, resolved->provisional);
}

void LogindService::bindSession(const sdbus::ObjectPath& sessionPath, bool provisional) {
  m_sessionProvisional = provisional;
  m_sessionProxy = sdbus::createProxy(m_bus.connection(), kLogindBusName, sessionPath);
  m_sessionProxy->uponSignal("Lock").onInterface(kLogindSessionInterface).call([this] {
    if (!m_bus.isNameOwner(kLogindBusName, m_sessionProxy->getCurrentlyProcessedMessage().getSender())) {
      kLog.warn("ignoring Lock signal not sent by logind");
      return;
    }
    if (m_lockCallback) {
      m_lockCallback();
    }
  });
  m_sessionProxy->uponSignal("Unlock").onInterface(kLogindSessionInterface).call([this] {
    if (!m_bus.isNameOwner(kLogindBusName, m_sessionProxy->getCurrentlyProcessedMessage().getSender())) {
      kLog.warn("ignoring Unlock signal not sent by logind");
      return;
    }
    if (m_unlockCallback) {
      m_unlockCallback();
    }
  });
  m_sessionProxy->uponSignal("PropertiesChanged")
      .onInterface("org.freedesktop.DBus.Properties")
      .call([this](
                const std::string& interfaceName, const std::map<std::string, sdbus::Variant>& changed,
                const std::vector<std::string>& invalidated
            ) {
        if (interfaceName != kLogindSessionInterface || !m_activeCallback) {
          return;
        }
        const auto it = changed.find("Active");
        const bool wasInvalidated = std::ranges::find(invalidated, "Active") != invalidated.end();
        if (it == changed.end() && !wasInvalidated) {
          return;
        }
        if (!m_bus.isNameOwner(kLogindBusName, m_sessionProxy->getCurrentlyProcessedMessage().getSender())) {
          kLog.warn("ignoring session Active change not sent by logind");
          return;
        }
        ++m_activityQuery;
        if (it != changed.end() && it->second.containsValueOfType<bool>()) {
          m_activeCallback(it->second.get<bool>());
          return;
        }
        // Changed without a usable value: unknown until logind answers.
        m_activeCallback(std::nullopt);
        refreshActive();
      });
  refreshActive();
  kLog.info("logind session lock monitor active ({})", std::string(sessionPath.c_str()));
}

void LogindService::setSessionLockIntegrationEnabled(bool enabled) {
  if (m_sessionLockIntegrationEnabled == enabled) {
    return;
  }
  m_sessionLockIntegrationEnabled = enabled;
  if (!enabled) {
    releaseSleepDelayInhibit();
    ++m_activityQuery;
    m_sessionProxy.reset();
    kLog.info("logind session lock monitor disabled");
    return;
  }
  ensureSessionLockMonitor();
}

void LogindService::setLockBeforeSuspendEnabled(bool enabled) {
  if (!m_sessionLockIntegrationEnabled || !enabled) {
    releaseSleepDelayInhibit();
    return;
  }
  acquireSleepDelayInhibit();
}

void LogindService::setPrepareForSleepCallback(PrepareForSleepCallback callback) {
  m_prepareForSleepCallback = std::move(callback);
}

void LogindService::setLockCallback(SessionLockCallback callback) { m_lockCallback = std::move(callback); }

void LogindService::setUnlockCallback(SessionLockCallback callback) { m_unlockCallback = std::move(callback); }

void LogindService::setActiveCallback(ActiveCallback callback) { m_activeCallback = std::move(callback); }

void LogindService::refreshActive() {
  if (!m_activeCallback || !m_sessionLockIntegrationEnabled) {
    return;
  }
  // Asked again now and then (the lock screen polls while activity is unknown), throttled: the lookup
  // blocks for up to a few seconds when logind is slow. SessionNew triggers it right away.
  if (m_sessionProxy == nullptr) {
    const auto now = std::chrono::steady_clock::now();
    if (now - m_lastSessionLookup >= kSessionLookupInterval) {
      m_lastSessionLookup = now;
      ensureSessionLockMonitor();
    }
  }
  // logind is there but this session was not identified: whether it has the seat is unknown, so the
  // lock screen accepts a password but leaves the reader alone. Only without logind at all (no
  // LogindService) is activity untracked.
  if (m_sessionProxy == nullptr) {
    m_activeCallback(std::nullopt);
    return;
  }
  const auto query = ++m_activityQuery;
  try {
    m_sessionProxy->callMethodAsync("Get")
        .onInterface("org.freedesktop.DBus.Properties")
        .withTimeout(std::chrono::seconds(1))
        .withArguments(std::string{kLogindSessionInterface}, std::string{"Active"})
        .uponReplyInvoke([this, query](
                             std::optional<sdbus::Error> error, // NOLINT(performance-unnecessary-value-param)
                             const sdbus::Variant& value
                         ) {
          if (query != m_activityQuery || !m_activeCallback) {
            return;
          }
          if (error.has_value() || !value.containsValueOfType<bool>()) {
            kLog.debug("could not read the session's Active property");
            m_activeCallback(std::nullopt);
            return;
          }
          m_activeCallback(value.get<bool>());
        });
  } catch (const sdbus::Error& e) {
    kLog.debug("could not ask for the session's Active property: {}", e.what());
    m_activeCallback(std::nullopt);
  }
}

void LogindService::setSessionLockedHint(bool locked) {
  if (!m_sessionLockIntegrationEnabled || m_sessionProxy == nullptr) {
    return;
  }
  try {
    m_sessionProxy->callMethod("SetLockedHint").onInterface(kLogindSessionInterface).withArguments(locked);
    kLog.debug("logind session locked hint set to {}", locked);
  } catch (const sdbus::Error& e) {
    kLog.warn("failed to set logind session locked hint to {}: {}", locked, e.what());
  }
}

bool LogindService::supportsIdleInhibit() const noexcept { return m_managerProxy != nullptr; }

bool LogindService::hasIdleInhibit() const noexcept { return m_idleInhibitFd >= 0; }

bool LogindService::acquireIdleInhibit() {
  if (m_idleInhibitFd >= 0) {
    return true;
  }
  if (m_managerProxy == nullptr) {
    return false;
  }

  try {
    sdbus::UnixFd fd;
    m_managerProxy->callMethod("Inhibit")
        .onInterface(kLogindManagerInterface)
        .withArguments(std::string("idle"), std::string("noctalia"), std::string("Caffeine"), std::string("block"))
        .storeResultsTo(fd);
    m_idleInhibitFd = fd.release();
    if (m_idleInhibitFd < 0) {
      kLog.warn("logind idle inhibit returned invalid fd");
      return false;
    }
    if (!setCloexec(m_idleInhibitFd)) {
      kLog.warn("failed to set CLOEXEC on logind idle inhibit fd");
      ::close(m_idleInhibitFd);
      m_idleInhibitFd = -1;
      return false;
    }
    kLog.info("logind idle inhibit acquired");
    return true;
  } catch (const sdbus::Error& e) {
    kLog.warn("failed to acquire logind idle inhibit: {}", e.what());
    return false;
  }
}

void LogindService::releaseIdleInhibit() {
  if (m_idleInhibitFd < 0) {
    return;
  }
  ::close(m_idleInhibitFd);
  m_idleInhibitFd = -1;
  kLog.debug("logind idle inhibit released");
}

bool LogindService::acquireSleepDelayInhibit() {
  if (m_sleepDelayInhibitFd >= 0) {
    return true;
  }
  if (m_managerProxy == nullptr) {
    return false;
  }

  try {
    sdbus::UnixFd fd;
    m_managerProxy->callMethod("Inhibit")
        .onInterface(kLogindManagerInterface)
        .withArguments(
            std::string("sleep"), std::string("noctalia"), std::string("Lock before sleep"), std::string("delay")
        )
        .storeResultsTo(fd);
    m_sleepDelayInhibitFd = fd.release();
    if (m_sleepDelayInhibitFd < 0) {
      kLog.warn("logind sleep delay inhibit returned invalid fd");
      return false;
    }
    if (!setCloexec(m_sleepDelayInhibitFd)) {
      kLog.warn("failed to set CLOEXEC on logind sleep delay inhibit fd");
      ::close(m_sleepDelayInhibitFd);
      m_sleepDelayInhibitFd = -1;
      return false;
    }
    kLog.info("logind sleep delay inhibit acquired");
    return true;
  } catch (const sdbus::Error& e) {
    kLog.warn("failed to acquire logind sleep delay inhibit: {}", e.what());
    return false;
  }
}

void LogindService::releaseSleepDelayInhibit() {
  if (m_sleepDelayInhibitFd < 0) {
    return;
  }
  ::close(m_sleepDelayInhibitFd);
  m_sleepDelayInhibitFd = -1;
  kLog.info("logind sleep delay inhibit released");
}
