#pragma once

#include "core/timer_manager.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <sdbus-c++/Error.h>
#include <sdbus-c++/Types.h>
#include <string>
#include <string_view>
#include <vector>

class SystemBus;

namespace sdbus {
  class IProxy;
}

namespace user_switch {

  // One logind session as ListSessions and the session's own properties describe it.
  struct LogindSession {
    std::string id;
    std::string seat;
    std::string objectPath;
    std::string sessionClass; // "user", "greeter", "lock-screen", "background", ...
    std::string state;        // "online", "active", "closing"
    bool remote = false;
  };

  // A login screen already running on this seat (another VT), that logind can hand the seat to.
  struct LoginScreen {
    std::string sessionId;
    std::string objectPath;

    bool operator==(const LoginScreen&) const = default;
  };

  // A local greeter session that is still open. Only a login screen: handing the seat to another
  // user's session would show, to whoever is in front of this locked one, who else is logged in.
  [[nodiscard]] bool isLoginScreen(const LogindSession& session);
  // The first login screen on `seat` other than `ownSessionId`, in logind's order.
  [[nodiscard]] std::optional<LoginScreen>
  findLoginScreen(const std::vector<LogindSession>& sessions, std::string_view ownSessionId, std::string_view seat);

  // XDG_SEAT_PATH as a DisplayManager seat object path, or nullopt when it is not one.
  [[nodiscard]] std::optional<std::string> normalizeDisplayManagerSeatPath(std::string_view seatPath);

} // namespace user_switch

// "Switch user": hands the seat to a login screen, so someone else can log in while this session
// stays locked. Asked of, in order: a configured command; the display manager's seat
// (org.freedesktop.DisplayManager: LightDM, SDDM); GDM's transient display; and a login screen
// session already open on this seat (logind), which covers greetd and other display managers that
// keep their greeter running. Never another user's session.
class UserSwitcher {
public:
  using ChangedCallback = std::function<void()>;
  using DoneCallback = std::function<void()>;

  // What became of a switch request, as far as the way that answered can tell.
  //  - Accepted: a login screen was asked for (or a command launched); logind confirms the seat moved.
  //  - Uncertain: no answer in time; the switch may be under way, and nothing else was asked.
  //  - Denied: the system's policy said no (polkit, the bus policy); nothing else was asked.
  //  - Failed: nowhere to go, the request was withdrawn, or the way failed for its own reasons.
  enum class Result : std::uint8_t { Accepted, Uncertain, Denied, Failed };
  using ResultCallback = std::function<void(Result)>;

  explicit UserSwitcher(SystemBus& bus);
  ~UserSwitcher();

  UserSwitcher(const UserSwitcher&) = delete;
  UserSwitcher& operator=(const UserSwitcher&) = delete;

  // `[shell.session.power].switch_user`: run instead of asking a display manager.
  void setCommandOverride(std::optional<std::string> command);
  // Called after refresh() whenever availability changes.
  void setChangedCallback(ChangedCallback callback);

  // Re-reads which display manager answers and whether a login screen is open, without blocking:
  // every call to logind or a display manager is asynchronous and bounded. `done` runs once the
  // newest refresh has landed (possibly right away, when there is nothing to ask).
  void refresh(DoneCallback done = {});

  // Somewhere to switch to: a command, a display manager that switches, or an open login screen. A
  // display manager that refused to say whether it switches counts too: a request then reports that
  // refusal rather than going around it.
  [[nodiscard]] bool available() const noexcept;
  // What a request would end with before anyone is asked: the display manager refused (Denied) or
  // failed (Failed) to say whether it switches. nullopt when a request would go ahead.
  [[nodiscard]] std::optional<Result> blockedResult() const noexcept;

  // `done` reports what became of the request; the seat moving is logind's to confirm.
  // `stillWanted` is asked before each way, the first and a configured command included: once it
  // says no (the request was cancelled, an output lost its lock frame), nothing else is asked and
  // `done` reports Failed.
  // `onCommandFailed` runs on the main loop if a configured command exits with an error.
  void switchToLoginScreen(
      ResultCallback done, std::function<bool()> stillWanted = {}, std::function<void()> onCommandFailed = {}
  );
  // A switch_user row's own command, in place of the request above. Returns whether it launched;
  // `onFailed` runs on the main loop if it then exits with an error.
  bool runCommand(const std::string& command, std::function<void()> onFailed = {});

private:
  // How one way of reaching the login screen answered.
  //  - Unavailable: that way does not exist (no such service, object, interface or method, or the
  //    login screen closed meanwhile); the next way is tried.
  //  - Denied, Failed: it exists and said no (a polkit denial; a display manager's own error). That is
  //    a decision, not a fault, and is not worked around through another way.
  //  - Uncertain: no answer in time, so the switch may be under way; asking again could open a second
  //    login screen, and logind will tell whether the seat moved.
  enum class Outcome : std::uint8_t { Accepted, Unavailable, Denied, Failed, Uncertain };
  using OutcomeCallback = std::function<void(Outcome)>;
  using Attempt = std::function<void(OutcomeCallback)>;
  [[nodiscard]] static Outcome outcomeOf(const std::optional<sdbus::Error>& error);

  struct RefreshState;
  struct CallProxy {
    std::unique_ptr<sdbus::IProxy> proxy;
    bool retired = false;
  };

  // Our own session's id and seat, asked asynchronously: XDG_SESSION_ID first, then our own PID (with
  // two sessions of the same user, "auto" may name the other one), then "auto" (a shell started by a
  // systemd user unit, outside any session scope). nullopt in `lookups` stands for the PID.
  void resolveOwnSession(std::vector<std::optional<std::string>> lookups);
  void resolveOwnSessionFromEnv();
  void connectLogind();
  void handleLogindOwnerChanged();
  // The lookup of our session and seat is over, found or not.
  void ownSessionLookupEnded();
  void detectGreeterBackend(const std::shared_ptr<RefreshState>& state);
  // NameHasOwner, asked of the bus daemon without blocking; `then` runs with the answer.
  void
  askNameHasOwner(const std::shared_ptr<RefreshState>& state, const char* name, std::function<void(bool owned)> then);
  void checkDisplayManagerSeat(const std::shared_ptr<RefreshState>& state, const std::string& seatPath);
  void listSessions(const std::shared_ptr<RefreshState>& state);
  void finishRefreshStep(const std::shared_ptr<RefreshState>& state);
  void scheduleRefresh();
  // Tries `attempts` in order while each one is unavailable and the request is still wanted.
  void runAttempts(
      const std::shared_ptr<std::vector<Attempt>>& attempts, std::size_t index,
      const std::shared_ptr<ResultCallback>& done, const std::shared_ptr<std::function<bool()>>& stillWanted
  );
  // Each way gets the destination known when the request was made, not whatever a refresh during an
  // earlier way left behind.
  void requestDisplayManagerSeat(std::string seatPath, OutcomeCallback done);
  void requestGdmTransientDisplay(OutcomeCallback done);
  // Re-reads the login screen right before activating it: it may have closed or changed meanwhile.
  // `stillWanted` is asked again after that read, right before Activate.
  void activateLoginScreen(
      const user_switch::LoginScreen& target, std::function<bool()> stillWanted, OutcomeCallback onDone
  );
  // A proxy for one asynchronous call, kept alive until its reply ran and then dropped outside that
  // reply's handler (destroying a proxy from its own handler would free the running callback).
  sdbus::IProxy* callProxy(const sdbus::ServiceName& service, const sdbus::ObjectPath& path);
  void retire(sdbus::IProxy* proxy);

  SystemBus& m_bus;
  std::unique_ptr<sdbus::IProxy> m_manager;
  std::optional<std::string> m_commandOverride;
  ChangedCallback m_onChanged;
  std::string m_ownSessionId;
  std::string m_seat;
  // A lookup of our own session is under way (refresh() retries one that found nothing).
  bool m_resolvingOwnSession = false;
  // Our session was only found as logind's "auto" (XDG_SESSION_ID and our PID gave nothing), which
  // may name another session of the same user: looked up again when sessions come and go.
  bool m_ownSessionProvisional = false;
  // Sessions came or went (or logind restarted) while that lookup ran: its answer may predate ours.
  bool m_sessionsChangedDuringLookup = false;
  // GDM answers on the bus.
  bool m_gdm = false;
  // The DisplayManager seat asked to switch (empty: none that can): XDG_SEAT_PATH, or the only seat
  // the display manager has.
  std::string m_displayManagerSeat;
  // The display manager is there but would not say which seat it has or whether it switches (Denied),
  // or failed to (an error, no reply, a value of the wrong type: Failed): a request ends with that
  // answer instead of trying GDM or a login screen.
  std::optional<Outcome> m_displayManagerBlocked;
  std::optional<user_switch::LoginScreen> m_loginScreen;
  // Coalesces bursts of SessionNew/SessionRemoved into one refresh.
  Timer m_refreshTimer;
  std::uint64_t m_refreshGeneration = 0;
  // The refresh whose answer is the current one.
  std::uint64_t m_appliedGeneration = 0;
  std::vector<DoneCallback> m_refreshWaiters;
  std::vector<CallProxy> m_callProxies;
  std::vector<sdbus::Slot> m_ownerMatches;
  Timer m_cleanupTimer;
};
