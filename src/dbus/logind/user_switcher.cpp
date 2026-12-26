#include "dbus/logind/user_switcher.h"

#include "core/deferred_call.h"
#include "core/log.h"
#include "dbus/system_bus.h"
#include "system/process.h"
#include "util/string_utils.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <map>
#include <sdbus-c++/Error.h>
#include <sdbus-c++/IConnection.h>
#include <sdbus-c++/IProxy.h>
#include <sdbus-c++/Message.h>
#include <sdbus-c++/Types.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {
  constexpr Logger kLog("user-switch");

  const sdbus::ServiceName kLogindBusName{"org.freedesktop.login1"};
  const sdbus::ObjectPath kLogindPath{"/org/freedesktop/login1"};
  constexpr auto kLogindManagerInterface = "org.freedesktop.login1.Manager";
  constexpr auto kLogindSessionInterface = "org.freedesktop.login1.Session";
  constexpr auto kPropertiesInterface = "org.freedesktop.DBus.Properties";

  // LightDM and SDDM. They export the seat a session runs on in XDG_SEAT_PATH, which a shell started by
  // a systemd user unit may not inherit; then the display manager's only seat is the one.
  const sdbus::ServiceName kDisplayManagerBusName{"org.freedesktop.DisplayManager"};
  const sdbus::ObjectPath kDisplayManagerPath{"/org/freedesktop/DisplayManager"};
  constexpr auto kDisplayManagerInterface = "org.freedesktop.DisplayManager";
  constexpr auto kDisplayManagerSeatInterface = "org.freedesktop.DisplayManager.Seat";

  // What gdmflexiserver does: GDM starts a greeter on a new VT and switches to it.
  const sdbus::ServiceName kGdmBusName{"org.gnome.DisplayManager"};
  const sdbus::ObjectPath kGdmFactoryPath{"/org/gnome/DisplayManager/LocalDisplayFactory"};
  constexpr auto kGdmFactoryInterface = "org.gnome.DisplayManager.LocalDisplayFactory";

  const sdbus::ServiceName kBusDaemonName{"org.freedesktop.DBus"};
  const sdbus::ObjectPath kBusDaemonPath{"/org/freedesktop/DBus"};
  constexpr auto kBusDaemonInterface = "org.freedesktop.DBus";

  // Bounds every call so a stuck logind or display manager cannot freeze the lock screen.
  constexpr auto kCallTimeout = std::chrono::seconds(2);
  constexpr auto kRefreshDebounce = std::chrono::milliseconds(250);
  constexpr std::string_view kDisplayManagerPathPrefix = "/org/freedesktop/DisplayManager/";

  // XDG_SEAT_PATH: absent (look the seat up), or set, in which case only a valid one is used. A set but
  // malformed value means something is off; it is never replaced by a guess.
  struct EnvSeatPath {
    bool set = false;
    std::optional<std::string> path;
  };

  EnvSeatPath seatPathFromEnv() {
    const char* path = std::getenv("XDG_SEAT_PATH");
    if (path == nullptr || path[0] == '\0') {
      return {};
    }
    return {.set = true, .path = user_switch::normalizeDisplayManagerSeatPath(path)};
  }

  // No reply in time is not a refusal: the request may have gone through.
  bool isUncertain(const sdbus::Error& error) {
    const std::string& name = error.getName();
    return name == "org.freedesktop.DBus.Error.NoReply"
        || name == "org.freedesktop.DBus.Error.Timeout"
        || name == "org.freedesktop.DBus.Error.TimedOut";
  }

  // The way asked does not exist here: nothing was decided, so another way may be asked.
  bool isUnavailable(const sdbus::Error& error) {
    const std::string& name = error.getName();
    return name == "org.freedesktop.DBus.Error.ServiceUnknown"
        || name == "org.freedesktop.DBus.Error.NameHasNoOwner"
        || name == "org.freedesktop.DBus.Error.UnknownObject"
        || name == "org.freedesktop.DBus.Error.UnknownInterface"
        || name == "org.freedesktop.DBus.Error.UnknownMethod";
  }

  // The system's policy said no, rather than the service itself failing.
  bool isDenied(const sdbus::Error& error) {
    const std::string& name = error.getName();
    return name == "org.freedesktop.DBus.Error.AccessDenied"
        || name == "org.freedesktop.DBus.Error.AuthFailed"
        || name == "org.freedesktop.DBus.Error.InteractiveAuthorizationRequired";
  }

  // Reading a display manager property failed. A missing service, object or property means no display
  // manager to switch with; any other error is the display manager there and saying no.
  bool probeFoundNothing(const sdbus::Error& error) {
    const std::string& name = error.getName();
    return isUnavailable(error)
        || name == "org.freedesktop.DBus.Error.UnknownProperty"
        || name == "org.freedesktop.DBus.Error.InvalidArgs";
  }

  template <typename T> T variantOr(const std::map<std::string, sdbus::Variant>& props, const char* key, T fallback) {
    const auto it = props.find(key);
    if (it == props.end()) {
      return fallback;
    }
    try {
      return it->second.get<T>();
    } catch (const sdbus::Error&) {
      return fallback;
    }
  }
} // namespace

std::optional<std::string> user_switch::normalizeDisplayManagerSeatPath(std::string_view seatPath) {
  if (seatPath.size() <= kDisplayManagerPathPrefix.size()
      || !seatPath.starts_with(kDisplayManagerPathPrefix)
      || seatPath.back() == '/') {
    return std::nullopt;
  }
  // The prefix ends in a slash: a second one right after it is an empty path element.
  bool previousSlash = true;
  for (const char ch : seatPath.substr(kDisplayManagerPathPrefix.size())) {
    if (ch == '/') {
      if (previousSlash) {
        return std::nullopt;
      }
      previousSlash = true;
      continue;
    }
    previousSlash = false;
    if (std::isalnum(static_cast<unsigned char>(ch)) == 0 && ch != '_') {
      return std::nullopt;
    }
  }
  return std::string(seatPath);
}

bool user_switch::isLoginScreen(const LogindSession& session) {
  return session.sessionClass == "greeter"
      && !session.remote
      && (session.state == "online" || session.state == "active");
}

std::optional<user_switch::LoginScreen> user_switch::findLoginScreen(
    const std::vector<LogindSession>& sessions, std::string_view ownSessionId, std::string_view seat
) {
  if (seat.empty()) {
    return std::nullopt;
  }
  for (const auto& session : sessions) {
    if (session.id != ownSessionId && session.seat == seat && isLoginScreen(session)) {
      return LoginScreen{.sessionId = session.id, .objectPath = session.objectPath};
    }
  }
  return std::nullopt;
}

UserSwitcher::UserSwitcher(SystemBus& bus) : m_bus(bus) {
  connectLogind();
  // A display manager or logind that starts, stops or restarts changes where the seat can go. One rule
  // per name (arg0), so other bus traffic does not wake us.
  for (const char* name : {"org.freedesktop.DisplayManager", "org.gnome.DisplayManager", "org.freedesktop.login1"}) {
    try {
      m_ownerMatches.push_back(m_bus.connection().addMatch(
          std::string(
              "type='signal',sender='org.freedesktop.DBus',path='/org/freedesktop/DBus',"
              "interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='"
          )
              + name
              + "'",
          [this, logind = std::string_view{name} == kLogindBusName.c_str()](const sdbus::Message& message) {
            const char* sender = message.getSender();
            if (sender == nullptr || std::string_view{sender} != "org.freedesktop.DBus") {
              return;
            }
            if (logind) {
              handleLogindOwnerChanged();
            }
            scheduleRefresh();
          },
          sdbus::return_slot
      ));
    } catch (const sdbus::Error& e) {
      kLog.debug("cannot watch {}: {}", name, e.what());
    }
  }
  resolveOwnSessionFromEnv();
  refresh();
}

void UserSwitcher::resolveOwnSessionFromEnv() {
  std::vector<std::optional<std::string>> lookups;
  if (const char* envId = std::getenv("XDG_SESSION_ID"); envId != nullptr && envId[0] != '\0') {
    lookups.emplace_back(envId);
  }
  lookups.emplace_back(std::nullopt);
  lookups.emplace_back("auto");
  m_resolvingOwnSession = true;
  m_sessionsChangedDuringLookup = false;
  resolveOwnSession(std::move(lookups));
}

void UserSwitcher::ownSessionLookupEnded() {
  m_resolvingOwnSession = false;
  // A session appeared while we looked (ours, registered late, say) and we only have "auto"'s
  // answer, or none: look once more before anyone hears back. Notices during one lookup count once,
  // and with nothing changing meanwhile the next lookup is the last.
  if (std::exchange(m_sessionsChangedDuringLookup, false)
      && m_manager != nullptr
      && (m_seat.empty() || m_ownSessionProvisional)) {
    resolveOwnSessionFromEnv();
    return;
  }
  // Only once something was learnt: refresh() itself retries a lookup that found nothing. The new
  // refresh carries the waiters held back meanwhile.
  if (!m_seat.empty()) {
    refresh();
    return;
  }
  // Still no seat: the answer is what the last refresh found, without logind's login screens.
  if (m_refreshGeneration == m_appliedGeneration) {
    for (auto& waiter : std::exchange(m_refreshWaiters, {})) {
      waiter();
    }
  }
}

void UserSwitcher::handleLogindOwnerChanged() {
  // logind was not there when we started: connect now, and find our session.
  if (m_manager == nullptr) {
    connectLogind();
  }
  if (m_resolvingOwnSession) {
    m_sessionsChangedDuringLookup = true;
    return;
  }
  if (m_manager != nullptr && (m_seat.empty() || m_ownSessionProvisional)) {
    resolveOwnSessionFromEnv();
  }
}

void UserSwitcher::connectLogind() {
  try {
    m_manager = sdbus::createProxy(m_bus.connection(), kLogindBusName, kLogindPath);
    const auto onSessionsChanged = [this](const std::string& /*id*/, const sdbus::ObjectPath& /*path*/) {
      if (!m_bus.isNameOwner(kLogindBusName, m_manager->getCurrentlyProcessedMessage().getSender())) {
        kLog.warn("ignoring session signal not sent by logind");
        return;
      }
      // Ours may be the one that just appeared: a seat taken from "auto" is looked up again, and the
      // refresh that follows the lookup goes by its answer.
      if (m_resolvingOwnSession) {
        // Its answer may already be stale: ownSessionLookupEnded() decides whether to look again.
        m_sessionsChangedDuringLookup = true;
      } else if (m_ownSessionProvisional) {
        resolveOwnSessionFromEnv();
        return;
      }
      scheduleRefresh();
    };
    m_manager->uponSignal("SessionNew").onInterface(kLogindManagerInterface).call(onSessionsChanged);
    m_manager->uponSignal("SessionRemoved").onInterface(kLogindManagerInterface).call(onSessionsChanged);
  } catch (const sdbus::Error& e) {
    kLog.info("logind unavailable, no login screen session to switch to: {}", e.what());
    m_manager.reset();
  }
}

// Every reply handler and timer that captures `this` belongs to a proxy, match slot or Timer member:
// destroying them cancels what is still pending, so none runs afterwards. Waiters given to refresh()
// are dropped uncalled (the lock screen bounds its own wait). A command's exit is reported through
// its caller's callback, which does not touch this object.
UserSwitcher::~UserSwitcher() = default;

void UserSwitcher::setCommandOverride(std::optional<std::string> command) {
  if (command.has_value() && StringUtils::trim(*command).empty()) {
    command.reset();
  }
  if (m_commandOverride == command) {
    return;
  }
  m_commandOverride = std::move(command);
  if (m_onChanged) {
    m_onChanged();
  }
}

void UserSwitcher::setChangedCallback(ChangedCallback callback) { m_onChanged = std::move(callback); }

void UserSwitcher::resolveOwnSession(std::vector<std::optional<std::string>> lookups) {
  if (m_manager == nullptr || lookups.empty()) {
    ownSessionLookupEnded();
    return;
  }
  const std::optional<std::string> lookup = lookups.front();
  lookups.erase(lookups.begin());
  const bool provisional = lookup == std::optional<std::string>{"auto"};
  const auto onPath = [this, lookup, lookups, provisional](
                          std::optional<sdbus::Error> e, // NOLINT(performance-unnecessary-value-param)
                          const sdbus::ObjectPath& path
                      ) {
    if (e.has_value()) {
      kLog.debug("{} failed: {}", lookup.has_value() ? "GetSession(" + *lookup + ")" : "GetSessionByPID", e->what());
      resolveOwnSession(lookups);
      return;
    }
    auto* session = callProxy(kLogindBusName, path);
    if (session == nullptr) {
      ownSessionLookupEnded();
      return;
    }
    session->callMethodAsync("GetAll")
        .onInterface(kPropertiesInterface)
        .withTimeout(kCallTimeout)
        .withArguments(std::string(kLogindSessionInterface))
        .uponReplyInvoke([this, session, provisional](
                             std::optional<sdbus::Error> error, const std::map<std::string, sdbus::Variant>& props
                         ) {
          if (error.has_value()) {
            kLog.debug("could not read the session's seat: {}", error->what());
          } else {
            std::string seat = std::get<0>(variantOr<sdbus::Struct<std::string, sdbus::ObjectPath>>(props, "Seat", {}));
            if (!m_seat.empty() && seat != m_seat) {
              // Another seat: the login screen found on the old one is not ours (and switching
              // checks the seat again before activating anything).
              kLog.info("own session is on {} now, not {}", seat, m_seat);
              const bool before = available();
              m_loginScreen.reset();
              if (available() != before && m_onChanged) {
                m_onChanged();
              }
            }
            m_ownSessionId = variantOr<std::string>(props, "Id", {});
            m_seat = std::move(seat);
            m_ownSessionProvisional = provisional;
          }
          retire(session);
          ownSessionLookupEnded();
        });
  };
  if (lookup.has_value()) {
    m_manager->callMethodAsync("GetSession")
        .onInterface(kLogindManagerInterface)
        .withTimeout(kCallTimeout)
        .withArguments(*lookup)
        .uponReplyInvoke(onPath);
  } else {
    m_manager->callMethodAsync("GetSessionByPID")
        .onInterface(kLogindManagerInterface)
        .withTimeout(kCallTimeout)
        .withArguments(static_cast<std::uint32_t>(::getpid()))
        .uponReplyInvoke(onPath);
  }
}

namespace {
  void fillSessionProperties(user_switch::LogindSession& session, const std::map<std::string, sdbus::Variant>& props) {
    session.sessionClass = variantOr<std::string>(props, "Class", {});
    session.state = variantOr<std::string>(props, "State", {});
    session.remote = variantOr<bool>(props, "Remote", true);
  }
} // namespace

struct UserSwitcher::RefreshState {
  std::uint64_t generation = 0;
  int pending = 0;
  bool gdm = false;
  std::string displayManagerSeat;
  std::optional<Outcome> displayManagerBlocked;
  // With their position in ListSessions: replies arrive in any order.
  std::vector<std::pair<std::size_t, user_switch::LogindSession>> sessions;
};

sdbus::IProxy* UserSwitcher::callProxy(const sdbus::ServiceName& service, const sdbus::ObjectPath& path) {
  try {
    m_callProxies.push_back({.proxy = sdbus::createProxy(m_bus.connection(), service, path)});
  } catch (const sdbus::Error& e) {
    kLog.debug("could not create a proxy for {}: {}", path.c_str(), e.what());
    return nullptr;
  }
  return m_callProxies.back().proxy.get();
}

void UserSwitcher::retire(sdbus::IProxy* proxy) {
  for (auto& entry : m_callProxies) {
    if (entry.proxy.get() == proxy) {
      entry.retired = true;
    }
  }
  m_cleanupTimer.start(std::chrono::milliseconds(1), [this] {
    std::erase_if(m_callProxies, [](const CallProxy& entry) { return entry.retired; });
  });
}

void UserSwitcher::askNameHasOwner(
    const std::shared_ptr<RefreshState>& state, const char* name, std::function<void(bool owned)> then
) {
  auto* bus = callProxy(kBusDaemonName, kBusDaemonPath);
  if (bus == nullptr) {
    return;
  }
  ++state->pending;
  bus->callMethodAsync("NameHasOwner")
      .onInterface(kBusDaemonInterface)
      .withTimeout(kCallTimeout)
      .withArguments(std::string(name))
      .uponReplyInvoke([this, state, bus, then = std::move(then)](std::optional<sdbus::Error> e, bool owned) {
        if (e.has_value()) {
          kLog.debug("NameHasOwner failed: {}", e->what());
        } else {
          then(owned);
        }
        retire(bus);
        finishRefreshStep(state);
      });
}

void UserSwitcher::detectGreeterBackend(const std::shared_ptr<RefreshState>& state) {
  askNameHasOwner(state, kGdmBusName.c_str(), [state](bool owned) { state->gdm = owned; });
  askNameHasOwner(state, kDisplayManagerBusName.c_str(), [this, state](bool owned) {
    if (!owned) {
      return;
    }
    if (auto env = seatPathFromEnv(); env.set) {
      if (env.path.has_value()) {
        checkDisplayManagerSeat(state, *env.path);
      } else {
        kLog.warn("switch user: ignoring the display manager, XDG_SEAT_PATH is not a seat path");
      }
      return;
    }
    auto* manager = callProxy(kDisplayManagerBusName, kDisplayManagerPath);
    if (manager == nullptr) {
      return;
    }
    ++state->pending;
    manager->callMethodAsync("Get")
        .onInterface(kPropertiesInterface)
        .withTimeout(kCallTimeout)
        .withArguments(std::string(kDisplayManagerInterface), std::string("Seats"))
        .uponReplyInvoke([this, state, manager](std::optional<sdbus::Error> e, const sdbus::Variant& seats) {
          std::vector<sdbus::ObjectPath> paths;
          if (e.has_value()) {
            kLog.debug("display manager did not list its seats: {}", e->what());
            if (!probeFoundNothing(*e)) {
              state->displayManagerBlocked = isDenied(*e) ? Outcome::Denied : Outcome::Failed;
            }
          } else {
            try {
              paths = seats.get<std::vector<sdbus::ObjectPath>>();
            } catch (const sdbus::Error&) {
              // There, but answering nonsense: a failure, not a missing display manager.
              kLog.debug("display manager listed its seats with an unexpected type");
              state->displayManagerBlocked = Outcome::Failed;
            }
          }
          // Several seats and no XDG_SEAT_PATH: no way to tell ours, so do not guess.
          if (paths.size() == 1) {
            if (auto seatPath = user_switch::normalizeDisplayManagerSeatPath(paths.front().c_str());
                seatPath.has_value()) {
              checkDisplayManagerSeat(state, *seatPath);
            } else {
              // Its one seat named with a path that is not one: a failure, as for a reply of the wrong type.
              kLog.debug("display manager listed a malformed seat path");
              state->displayManagerBlocked = Outcome::Failed;
            }
          }
          retire(manager);
          finishRefreshStep(state);
        });
  });
}

void UserSwitcher::checkDisplayManagerSeat(const std::shared_ptr<RefreshState>& state, const std::string& seatPath) {
  auto* seat = callProxy(kDisplayManagerBusName, sdbus::ObjectPath{seatPath});
  if (seat == nullptr) {
    return;
  }
  ++state->pending;
  // A seat without VTs (or a remote one) cannot switch; the display manager says so.
  seat->callMethodAsync("Get")
      .onInterface(kPropertiesInterface)
      .withTimeout(kCallTimeout)
      .withArguments(std::string(kDisplayManagerSeatInterface), std::string("CanSwitch"))
      .uponReplyInvoke([this, state, seat, seatPath](std::optional<sdbus::Error> e, const sdbus::Variant& canSwitch) {
        if (e.has_value()) {
          kLog.debug("display manager seat cannot tell whether it switches: {}", e->what());
          if (!probeFoundNothing(*e)) {
            state->displayManagerBlocked = isDenied(*e) ? Outcome::Denied : Outcome::Failed;
          }
        } else {
          try {
            if (canSwitch.get<bool>()) {
              state->displayManagerSeat = seatPath;
            }
          } catch (const sdbus::Error&) {
            // There, but answering nonsense: a failure, not a missing display manager.
            kLog.debug("display manager seat answered CanSwitch with an unexpected type");
            state->displayManagerBlocked = Outcome::Failed;
          }
        }
        retire(seat);
        finishRefreshStep(state);
      });
}

void UserSwitcher::listSessions(const std::shared_ptr<RefreshState>& state) {
  if (m_manager == nullptr || m_seat.empty()) {
    return;
  }
  ++state->pending;
  m_manager->callMethodAsync("ListSessions")
      .onInterface(kLogindManagerInterface)
      .withTimeout(kCallTimeout)
      .uponReplyInvoke(
          [this, state](
              std::optional<sdbus::Error> e,
              std::vector<sdbus::Struct<std::string, std::uint32_t, std::string, std::string, sdbus::ObjectPath>> rows
          ) {
            if (e.has_value()) {
              kLog.debug("ListSessions failed: {}", e->what());
              finishRefreshStep(state);
              return;
            }
            for (std::size_t index = 0; index < rows.size(); ++index) {
              const auto& row = rows[index];
              user_switch::LogindSession session{
                  .id = std::get<0>(row),
                  .seat = std::get<3>(row),
                  .objectPath = std::get<4>(row),
              };
              // Only sessions on our seat can be candidates; skip the property round trip for the rest.
              if (session.seat.empty() || session.seat != m_seat || session.id == m_ownSessionId) {
                continue;
              }
              auto* proxy = callProxy(kLogindBusName, std::get<4>(row));
              if (proxy == nullptr) {
                continue;
              }
              ++state->pending;
              proxy->callMethodAsync("GetAll")
                  .onInterface(kPropertiesInterface)
                  .withTimeout(kCallTimeout)
                  .withArguments(std::string(kLogindSessionInterface))
                  .uponReplyInvoke([this, state, proxy, index, session = std::move(session)](
                                       std::optional<sdbus::Error> error,
                                       const std::map<std::string, sdbus::Variant>& props
                                   ) {
                    if (error.has_value()) {
                      kLog.debug("could not read session {}: {}", session.id, error->what());
                    } else {
                      user_switch::LogindSession filled = session;
                      fillSessionProperties(filled, props);
                      state->sessions.emplace_back(index, std::move(filled));
                    }
                    retire(proxy);
                    finishRefreshStep(state);
                  });
            }
            finishRefreshStep(state);
          }
      );
}

void UserSwitcher::finishRefreshStep(const std::shared_ptr<RefreshState>& state) {
  if (--state->pending > 0) {
    return;
  }
  // A newer refresh is under way: it carries the waiters and the fresher answer.
  if (state->generation != m_refreshGeneration) {
    return;
  }
  std::ranges::sort(state->sessions, {}, &std::pair<std::size_t, user_switch::LogindSession>::first);
  std::vector<user_switch::LogindSession> ordered;
  ordered.reserve(state->sessions.size());
  for (auto& entry : state->sessions) {
    ordered.push_back(std::move(entry.second));
  }
  auto loginScreen = user_switch::findLoginScreen(ordered, m_ownSessionId, m_seat);
  const bool before = available();
  m_gdm = state->gdm;
  m_displayManagerSeat = std::move(state->displayManagerSeat);
  m_displayManagerBlocked = state->displayManagerBlocked;
  m_loginScreen = std::move(loginScreen);
  const bool changed = available() != before;
  m_appliedGeneration = state->generation;
  // Our seat is still being looked up: logind's login screens on it are not known yet, so waiters
  // hear back once that lookup ends (ownSessionLookupEnded).
  std::vector<DoneCallback> waiters;
  if (!m_resolvingOwnSession) {
    // Taken out before anything is called back: nothing here is touched after the callbacks.
    waiters = std::exchange(m_refreshWaiters, {});
  }
  if (changed && m_onChanged) {
    m_onChanged();
  }
  for (auto& waiter : waiters) {
    waiter();
  }
}

void UserSwitcher::scheduleRefresh() {
  m_refreshTimer.start(kRefreshDebounce, [this] { refresh(); });
}

void UserSwitcher::refresh(DoneCallback done) {
  if (done) {
    m_refreshWaiters.push_back(std::move(done));
  }
  // Our session was not found before (logind not ready yet, say): look again. The seat it is on
  // decides which login screen is ours.
  if (m_manager != nullptr && m_seat.empty() && !m_resolvingOwnSession) {
    resolveOwnSessionFromEnv();
  }
  auto state = std::make_shared<RefreshState>();
  state->generation = ++m_refreshGeneration;
  // Held until both lookups are issued, so a reply arriving synchronously cannot finish early.
  state->pending = 1;
  detectGreeterBackend(state);
  listSessions(state);
  finishRefreshStep(state);
}

bool UserSwitcher::available() const noexcept {
  return m_commandOverride.has_value()
      || !m_displayManagerSeat.empty()
      || m_displayManagerBlocked.has_value()
      || m_gdm
      || m_loginScreen.has_value();
}

std::optional<UserSwitcher::Result> UserSwitcher::blockedResult() const noexcept {
  if (m_commandOverride.has_value() || !m_displayManagerBlocked.has_value()) {
    return std::nullopt;
  }
  return *m_displayManagerBlocked == Outcome::Denied ? Result::Denied : Result::Failed;
}

bool UserSwitcher::runCommand(const std::string& command, std::function<void()> onFailed) {
  process::RunCallbacks callbacks;
  // Runs on the process thread: hop back to the main loop before touching any UI.
  callbacks.onExit = [onFailed = std::move(onFailed)](process::RunResult result) {
    if (!result) {
      kLog.warn("switch user: custom command exited with {}", result.exitCode);
      if (onFailed) {
        DeferredCall::callLater(onFailed);
      }
    }
  };
  process::RunOptions options;
  options.maxOutputBytes = 0;
  if (process::runAsync(command, std::move(callbacks), std::move(options))) {
    kLog.info("switch user: custom command launched");
    return true;
  }
  kLog.warn("switch user: custom command failed to launch");
  return false;
}

UserSwitcher::Outcome UserSwitcher::outcomeOf(const std::optional<sdbus::Error>& error) {
  if (!error.has_value()) {
    return Outcome::Accepted;
  }
  if (isUncertain(*error)) {
    return Outcome::Uncertain;
  }
  if (isUnavailable(*error)) {
    return Outcome::Unavailable;
  }
  return isDenied(*error) ? Outcome::Denied : Outcome::Failed;
}

void UserSwitcher::switchToLoginScreen(
    ResultCallback done, std::function<bool()> stillWanted, std::function<void()> onCommandFailed
) {
  // Whoever asked checks again right before anyone is asked: the first way too, and the command.
  if (stillWanted && !stillWanted()) {
    kLog.info("switch user: request withdrawn before asking");
    done(Result::Failed);
    return;
  }
  // A configured command replaces asking anyone else.
  if (m_commandOverride.has_value()) {
    done(runCommand(*m_commandOverride, std::move(onCommandFailed)) ? Result::Accepted : Result::Failed);
    return;
  }
  // The display manager is there and said no while being looked at: asking GDM or logind instead
  // would go around it.
  if (const auto blocked = blockedResult(); blocked.has_value()) {
    kLog.warn("switch user: the display manager would not tell whether it switches; not asking anyone else");
    done(*blocked);
    return;
  }
  // Destinations copied now: a refresh while an earlier way answers may change or clear them, and a
  // later way must not then go somewhere this request never meant.
  auto attempts = std::make_shared<std::vector<Attempt>>();
  if (!m_displayManagerSeat.empty()) {
    attempts->emplace_back([this, seatPath = m_displayManagerSeat](OutcomeCallback next) {
      requestDisplayManagerSeat(seatPath, std::move(next));
    });
  }
  if (m_gdm) {
    attempts->emplace_back([this](OutcomeCallback next) { requestGdmTransientDisplay(std::move(next)); });
  }
  if (m_loginScreen.has_value()) {
    attempts->emplace_back([this, target = *m_loginScreen, stillWanted](OutcomeCallback next) {
      activateLoginScreen(target, stillWanted, std::move(next));
    });
  }
  runAttempts(
      attempts, 0, std::make_shared<ResultCallback>(std::move(done)),
      std::make_shared<std::function<bool()>>(std::move(stillWanted))
  );
}

void UserSwitcher::runAttempts(
    const std::shared_ptr<std::vector<Attempt>>& attempts, std::size_t index,
    const std::shared_ptr<ResultCallback>& done, const std::shared_ptr<std::function<bool()>>& stillWanted
) {
  if (index >= attempts->size()) {
    kLog.warn("switch user: no login screen to switch to");
    (*done)(Result::Failed);
    return;
  }
  // Whoever asked may have changed their mind while the previous way was answering.
  if (index > 0 && *stillWanted && !(*stillWanted)()) {
    kLog.info("switch user: request withdrawn; not asking anyone else");
    (*done)(Result::Failed);
    return;
  }
  // Copied out: the next attempt may run from within this one's reply.
  const Attempt attempt = (*attempts)[index];
  attempt([this, attempts, index, done, stillWanted](Outcome outcome) {
    switch (outcome) {
    case Outcome::Unavailable:
      runAttempts(attempts, index + 1, done, stillWanted);
      return;
    case Outcome::Denied:
      (*done)(Result::Denied);
      return;
    case Outcome::Failed:
      (*done)(Result::Failed);
      return;
    case Outcome::Accepted:
      (*done)(Result::Accepted);
      return;
    case Outcome::Uncertain:
      // The lock screen waits for logind as for an accepted request, but knows nobody answered.
      (*done)(Result::Uncertain);
      return;
    }
  });
}

void UserSwitcher::requestDisplayManagerSeat(std::string seatPath, OutcomeCallback done) {
  auto* seat = callProxy(kDisplayManagerBusName, sdbus::ObjectPath{std::move(seatPath)});
  if (seat == nullptr) {
    done(Outcome::Unavailable);
    return;
  }
  seat->callMethodAsync("SwitchToGreeter")
      .onInterface(kDisplayManagerSeatInterface)
      .withTimeout(kCallTimeout)
      .uponReplyInvoke([this, seat, done = std::move(done)](std::optional<sdbus::Error> e) {
        if (e.has_value()) {
          kLog.warn("switch user: display manager greeter request failed: {}", e->what());
        } else {
          kLog.info("switch user: display manager greeter");
        }
        retire(seat);
        done(outcomeOf(e));
      });
}

void UserSwitcher::requestGdmTransientDisplay(OutcomeCallback done) {
  auto* factory = callProxy(kGdmBusName, kGdmFactoryPath);
  if (factory == nullptr) {
    done(Outcome::Unavailable);
    return;
  }
  factory->callMethodAsync("CreateTransientDisplay")
      .onInterface(kGdmFactoryInterface)
      .withTimeout(std::chrono::seconds(5))
      .uponReplyInvoke([this, factory, done = std::move(done)](std::optional<sdbus::Error> e) {
        if (e.has_value()) {
          kLog.warn("switch user: GDM transient display failed: {}", e->what());
        } else {
          kLog.info("switch user: GDM transient display");
        }
        retire(factory);
        done(outcomeOf(e));
      });
}

void UserSwitcher::activateLoginScreen(
    const user_switch::LoginScreen& target, std::function<bool()> stillWanted, OutcomeCallback onDone
) {
  auto* proxy = callProxy(kLogindBusName, sdbus::ObjectPath{target.objectPath});
  if (proxy == nullptr) {
    onDone(Outcome::Unavailable);
    return;
  }
  // sdbus invokes reply handlers as const: share the callback instead of moving it along.
  const auto done = std::make_shared<OutcomeCallback>(std::move(onDone));
  // The session may have closed, or logind reused the path, since the last refresh: check again right
  // before handing the seat over.
  proxy->callMethodAsync("GetAll")
      .onInterface(kPropertiesInterface)
      .withTimeout(kCallTimeout)
      .withArguments(std::string(kLogindSessionInterface))
      .uponReplyInvoke([this, proxy, target, done, stillWanted = std::move(stillWanted)](
                           std::optional<sdbus::Error> e, // NOLINT(performance-unnecessary-value-param)
                           const std::map<std::string, sdbus::Variant>& props
                       ) {
        user_switch::LogindSession current{.objectPath = target.objectPath};
        if (!e.has_value()) {
          fillSessionProperties(current, props);
          current.id = variantOr<std::string>(props, "Id", {});
          current.seat = std::get<0>(variantOr<sdbus::Struct<std::string, sdbus::ObjectPath>>(props, "Seat", {}));
        }
        if (e.has_value()
            || current.id != target.sessionId
            || current.seat != m_seat
            || !user_switch::isLoginScreen(current)) {
          kLog.warn("switch user: session {} is no longer a login screen here; not activating it", target.sessionId);
          retire(proxy);
          scheduleRefresh();
          (*done)(Outcome::Unavailable);
          return;
        }
        // The read took a round trip: typing, Escape, losing the seat or an output without the lock
        // meanwhile ends the request here.
        if (stillWanted && !stillWanted()) {
          kLog.info("switch user: request withdrawn before activating login screen {}", target.sessionId);
          retire(proxy);
          (*done)(Outcome::Failed);
          return;
        }
        proxy->callMethodAsync("Activate")
            .onInterface(kLogindSessionInterface)
            .withTimeout(kCallTimeout)
            .uponReplyInvoke([this, proxy, target, done](std::optional<sdbus::Error> error) {
              if (error.has_value()) {
                kLog.warn("switch user: could not activate login screen {}: {}", target.sessionId, error->what());
              } else {
                kLog.info("switch user: activated login screen {}", target.sessionId);
              }
              retire(proxy);
              (*done)(outcomeOf(error));
            });
      });
}
