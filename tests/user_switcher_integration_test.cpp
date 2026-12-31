#include "auth/fingerprint_authenticator.h"
#include "core/deferred_call.h"
#include "core/timer_manager.h"
#include "dbus/logind/user_switcher.h"
#include "dbus/system_bus.h"
#include "i18n/i18n.h"
#include "shell/lockscreen/lock_screen.h"
#include "shell/lockscreen/lock_surface.h"
#include "tests/test_check.h"
#include "wayland/wayland_connection.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sdbus-c++/sdbus-c++.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

// Runs under dbus-run-session with the system bus pointed at the session bus: logind, a
// DisplayManager and GDM are faked there, and UserSwitcher talks to them as it would on a real seat.

namespace {

  constexpr auto kLogindManagerInterface = "org.freedesktop.login1.Manager";
  constexpr auto kLogindSessionInterface = "org.freedesktop.login1.Session";
  constexpr auto kDisplayManagerInterface = "org.freedesktop.DisplayManager";
  constexpr auto kDisplayManagerSeatInterface = "org.freedesktop.DisplayManager.Seat";
  constexpr auto kGdmFactoryInterface = "org.gnome.DisplayManager.LocalDisplayFactory";

  // How a fake service answers a switch request.
  enum class Reply {
    Accept,
    Missing, // the method is not implemented: nothing was decided
    Deny,    // polkit said no
    Fail,    // the display manager's own error
    NoReply, // no answer in time: the request may still be under way
    // Reading a property the object does not have: sd-bus says UnknownProperty, GLib InvalidArgs.
    NoProperty,
    BadArgs,
    WrongType, // CanSwitch answered with something other than a bool
    Absent,    // the seat has no CanSwitch property at all (SDDM, older LightDM)
  };

  void answer(Reply reply) {
    switch (reply) {
    case Reply::Accept:
      return;
    case Reply::Missing:
      throw sdbus::Error(sdbus::Error::Name{"org.freedesktop.DBus.Error.UnknownMethod"}, "not implemented");
    case Reply::Deny:
      throw sdbus::Error(sdbus::Error::Name{"org.freedesktop.DBus.Error.AccessDenied"}, "policy");
    case Reply::Fail:
      throw sdbus::Error(sdbus::Error::Name{"org.freedesktop.DisplayManager.Error.NotAllowed"}, "refused");
    case Reply::NoReply:
      throw sdbus::Error(sdbus::Error::Name{"org.freedesktop.DBus.Error.NoReply"}, "no reply");
    case Reply::NoProperty:
      throw sdbus::Error(sdbus::Error::Name{"org.freedesktop.DBus.Error.UnknownProperty"}, "no such property");
    case Reply::BadArgs:
      throw sdbus::Error(sdbus::Error::Name{"org.freedesktop.DBus.Error.InvalidArgs"}, "no such property");
    case Reply::WrongType:
    case Reply::Absent:
      return;
    }
  }

  class FakeLogind {
  public:
    struct Session {
      std::string id;
      std::string seat;
      std::string sessionClass;
      std::string state = "online";
    };

    // `pidSession`: what GetSessionByPID answers (empty: no session for our PID). `autoSession`: what
    // GetSession("auto") answers (empty: none).
    explicit FakeLogind(
        std::vector<Session> sessions, const std::string& pidSession = {}, const std::string& autoSession = {}
    )
        : m_sessions(std::move(sessions)), m_pidSession(pidSession),
          m_connection(sdbus::createSessionBusConnection(sdbus::ServiceName{"org.freedesktop.login1"})),
          m_manager(sdbus::createObject(*m_connection, sdbus::ObjectPath{"/org/freedesktop/login1"})) {
      m_manager
          ->addVTable(
              sdbus::registerMethod("GetSession").implementedAs([this, autoSession](const std::string& id) {
                const std::string resolved = id == "auto" ? autoSession : id;
                std::string appears;
                if (id == "auto") {
                  std::scoped_lock lock(m_mutex);
                  appears = std::exchange(m_appearsOnAuto, {});
                }
                if (!appears.empty()) {
                  // Registered while the lookup runs: announced before "auto" is answered.
                  ownSessionAppears(appears);
                }
                std::scoped_lock lock(m_mutex);
                if (resolved.empty() || find(resolved) == nullptr) {
                  throw sdbus::Error(sdbus::Error::Name{"org.freedesktop.login1.NoSuchSession"}, id);
                }
                return pathOf(resolved);
              }),
              sdbus::registerMethod("GetSessionByPID").implementedAs([this](std::uint32_t /*pid*/) {
                std::scoped_lock lock(m_mutex);
                if (m_pidSession.empty()) {
                  throw sdbus::Error(sdbus::Error::Name{"org.freedesktop.login1.NoSessionForPID"}, "no session");
                }
                return pathOf(m_pidSession);
              }),
              sdbus::registerMethod("ListSessions").implementedAs([this] {
                std::scoped_lock lock(m_mutex);
                std::vector<sdbus::Struct<std::string, std::uint32_t, std::string, std::string, sdbus::ObjectPath>>
                    rows;
                rows.reserve(m_sessions.size());
                for (const auto& session : m_sessions) {
                  rows.emplace_back(session.id, 1000U, std::string("user"), session.seat, pathOf(session.id));
                }
                return rows;
              }),
              sdbus::registerSignal("SessionNew").withParameters<std::string, sdbus::ObjectPath>("id", "path"),
              sdbus::registerSignal("SessionRemoved").withParameters<std::string, sdbus::ObjectPath>("id", "path")
          )
          .forInterface(kLogindManagerInterface);
      for (const auto& session : m_sessions) {
        const std::string id = session.id;
        auto object = sdbus::createObject(*m_connection, pathOf(id));
        object
            ->addVTable(
                sdbus::registerProperty("Id").withGetter([id] { return std::string{id}; }),
                sdbus::registerProperty("Seat").withGetter([this, id] {
                  std::scoped_lock lock(m_mutex);
                  const std::string seat = find(id)->seat;
                  return sdbus::Struct<std::string, sdbus::ObjectPath>(
                      seat, sdbus::ObjectPath{"/org/freedesktop/login1/seat/" + seat}
                  );
                }),
                sdbus::registerProperty("Class").withGetter([this, id] {
                  std::scoped_lock lock(m_mutex);
                  return find(id)->sessionClass;
                }),
                sdbus::registerProperty("State").withGetter([this, id] {
                  std::scoped_lock lock(m_mutex);
                  return find(id)->state;
                }),
                sdbus::registerProperty("Remote").withGetter([] { return false; }),
                sdbus::registerMethod("Activate").implementedAs([this, id] {
                  std::scoped_lock lock(m_mutex);
                  m_activated.push_back(id);
                })
            )
            .forInterface(kLogindSessionInterface);
        m_sessionObjects.push_back(std::move(object));
      }
      m_connection->enterEventLoopAsync();
    }

    ~FakeLogind() { m_connection->leaveEventLoop(); }

    FakeLogind(const FakeLogind&) = delete;
    FakeLogind& operator=(const FakeLogind&) = delete;

    void setClass(const std::string& id, std::string sessionClass) {
      std::scoped_lock lock(m_mutex);
      find(id)->sessionClass = std::move(sessionClass);
    }

    // Our PID's session becomes known (registered late, say), and logind announces a new session.
    void ownSessionAppears(const std::string& id) {
      {
        std::scoped_lock lock(m_mutex);
        m_pidSession = id;
      }
      m_manager->emitSignal("SessionNew").onInterface(kLogindManagerInterface).withArguments(id, pathOf(id));
    }

    // Our PID's session shows up the moment "auto" is asked for, mid-lookup.
    void appearWhenAskedForAuto(const std::string& id) {
      std::scoped_lock lock(m_mutex);
      m_appearsOnAuto = id;
    }

    std::vector<std::string> activated() const {
      std::scoped_lock lock(m_mutex);
      return m_activated;
    }

  private:
    static sdbus::ObjectPath pathOf(const std::string& id) {
      return sdbus::ObjectPath{"/org/freedesktop/login1/session/" + id};
    }

    // Callers hold m_mutex (or run before the event loop starts).
    Session* find(const std::string& id) {
      for (auto& session : m_sessions) {
        if (session.id == id) {
          return &session;
        }
      }
      return nullptr;
    }

    mutable std::mutex m_mutex;
    std::vector<Session> m_sessions;
    std::string m_pidSession;
    std::string m_appearsOnAuto;
    std::vector<std::string> m_activated;
    std::unique_ptr<sdbus::IConnection> m_connection;
    std::unique_ptr<sdbus::IObject> m_manager;
    std::vector<std::unique_ptr<sdbus::IObject>> m_sessionObjects;
  };

  class FakeDisplayManager {
  public:
    // `delay`: how long SwitchToGreeter takes to answer. `probe`: how reading CanSwitch answers, after
    // `probeDelay`.
    FakeDisplayManager(
        const std::vector<std::string>& seats, Reply reply,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0), Reply probe = Reply::Accept,
        std::chrono::milliseconds probeDelay = std::chrono::milliseconds(0)
    )
        : m_reply(reply), m_probe(probe),
          m_connection(sdbus::createSessionBusConnection(sdbus::ServiceName{"org.freedesktop.DisplayManager"})),
          m_root(sdbus::createObject(*m_connection, sdbus::ObjectPath{"/org/freedesktop/DisplayManager"})) {
      std::vector<sdbus::ObjectPath> paths;
      paths.reserve(seats.size());
      for (const auto& seat : seats) {
        paths.emplace_back(seat);
      }
      m_root->addVTable(
                sdbus::registerProperty("Seats").withGetter([paths] { return paths; })
      ).forInterface(kDisplayManagerInterface);
      for (const auto& seat : seats) {
        auto object = sdbus::createObject(*m_connection, sdbus::ObjectPath{seat});
        auto switchToGreeter = [this, seat, delay] {
          return sdbus::registerMethod("SwitchToGreeter").implementedAs([this, seat, delay] {
            {
              std::scoped_lock lock(m_mutex);
              m_switched.push_back(seat);
            }
            std::this_thread::sleep_for(delay);
            answer(m_reply);
          });
        };
        if (probe == Reply::Absent) {
          object->addVTable(switchToGreeter()).forInterface(kDisplayManagerSeatInterface);
        } else {
          object
              ->addVTable(
                  probe == Reply::WrongType
                      ? sdbus::registerProperty("CanSwitch").withGetter([] { return std::string("yes"); })
                      : sdbus::registerProperty("CanSwitch").withGetter([this, probeDelay] {
                          std::this_thread::sleep_for(probeDelay);
                          answer(m_probe.load());
                          return true;
                        }),
                  switchToGreeter()
              )
              .forInterface(kDisplayManagerSeatInterface);
        }
        m_seats.push_back(std::move(object));
      }
      m_connection->enterEventLoopAsync();
    }

    ~FakeDisplayManager() { m_connection->leaveEventLoop(); }

    FakeDisplayManager(const FakeDisplayManager&) = delete;
    FakeDisplayManager& operator=(const FakeDisplayManager&) = delete;

    std::vector<std::string> switched() const {
      std::scoped_lock lock(m_mutex);
      return m_switched;
    }

    // The policy changes (an administrator, a polkit rule): read anew on the next lookup.
    void setProbe(Reply probe) { m_probe = probe; }

  private:
    Reply m_reply;
    std::atomic<Reply> m_probe;
    mutable std::mutex m_mutex;
    std::vector<std::string> m_switched;
    std::unique_ptr<sdbus::IConnection> m_connection;
    std::unique_ptr<sdbus::IObject> m_root;
    std::vector<std::unique_ptr<sdbus::IObject>> m_seats;
  };

  class FakeGdm {
  public:
    explicit FakeGdm(Reply reply)
        : m_reply(reply),
          m_connection(sdbus::createSessionBusConnection(sdbus::ServiceName{"org.gnome.DisplayManager"})),
          m_factory(
              sdbus::createObject(*m_connection, sdbus::ObjectPath{"/org/gnome/DisplayManager/LocalDisplayFactory"})
          ) {
      m_factory
          ->addVTable(sdbus::registerMethod("CreateTransientDisplay").implementedAs([this] {
            ++m_calls;
            answer(m_reply);
            return sdbus::ObjectPath{"/org/gnome/DisplayManager/Displays/1"};
          }))
          .forInterface(kGdmFactoryInterface);
      m_connection->enterEventLoopAsync();
    }

    ~FakeGdm() { m_connection->leaveEventLoop(); }

    FakeGdm(const FakeGdm&) = delete;
    FakeGdm& operator=(const FakeGdm&) = delete;

    int calls() const { return m_calls.load(); }

  private:
    Reply m_reply;
    std::atomic<int> m_calls{0};
    std::unique_ptr<sdbus::IConnection> m_connection;
    std::unique_ptr<sdbus::IObject> m_factory;
  };

  void pump(SystemBus& bus) {
    bus.processPendingEvents();
    TimerManager::instance().tick();
    for (auto& fn : DeferredCall::takePending()) {
      fn();
    }
  }

  template <typename Predicate> bool drainUntil(SystemBus& bus, Predicate&& predicate) {
    for (int attempt = 0; attempt < 3000; ++attempt) {
      pump(bus);
      if (std::invoke(predicate)) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
  }

  void settle(SystemBus& bus) {
    for (int i = 0; i < 150; ++i) {
      pump(bus);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  // Our own session "2" on seat0, plus whatever else the scenario needs.
  FakeLogind::Session own() { return {.id = "2", .seat = "seat0", .sessionClass = "user", .state = "active"}; }

  // Builds a switcher and waits until its view of the bus has settled.
  std::unique_ptr<UserSwitcher> settledSwitcher(SystemBus& bus) {
    auto switcher = std::make_unique<UserSwitcher>(bus);
    settle(bus);
    bool refreshed = false;
    switcher->refresh([&refreshed] { refreshed = true; });
    TEST_CHECK(drainUntil(bus, [&] { return refreshed; }));
    return switcher;
  }

  using Result = UserSwitcher::Result;
  using MaybeResult = std::optional<Result>;

  // Asks for a switch and returns what the switcher reported.
  MaybeResult requestSwitch(SystemBus& bus, UserSwitcher& switcher, std::function<bool()> stillWanted = {}) {
    MaybeResult result;
    switcher.switchToLoginScreen([&result](Result answer) { result = answer; }, std::move(stillWanted));
    drainUntil(bus, [&] { return result.has_value(); });
    settle(bus);
    return result;
  }

  void seatFromEnvironment() {
    ::setenv("XDG_SEAT_PATH", "/org/freedesktop/DisplayManager/Seat0", 1);
    FakeLogind logind({own()});
    FakeDisplayManager dm({"/org/freedesktop/DisplayManager/Seat0"}, Reply::Accept);
    SystemBus bus;
    auto switcher = settledSwitcher(bus);
    TEST_CHECK(switcher->available());
    TEST_CHECK(requestSwitch(bus, *switcher) == MaybeResult(Result::Accepted));
    TEST_CHECK(dm.switched() == std::vector<std::string>({"/org/freedesktop/DisplayManager/Seat0"}));
  }

  // A malformed XDG_SEAT_PATH says something is off: do not fall back to guessing from Seats.
  void invalidSeatPathFailsClosed() {
    ::setenv("XDG_SEAT_PATH", "/org/freedesktop/DisplayManager//Seat0", 1);
    FakeLogind logind({own()});
    FakeDisplayManager dm({"/org/freedesktop/DisplayManager/Seat0"}, Reply::Accept);
    SystemBus bus;
    auto switcher = settledSwitcher(bus);
    TEST_CHECK(!switcher->available());
    TEST_CHECK(requestSwitch(bus, *switcher) == MaybeResult(Result::Failed));
    TEST_CHECK(dm.switched().empty());
  }

  // Without XDG_SEAT_PATH (a shell started by a systemd user unit), the display manager's only seat
  // is ours; with several, there is no telling which.
  void soleSeatWithoutEnvironment() {
    ::unsetenv("XDG_SEAT_PATH");
    {
      FakeLogind logind({own()});
      FakeDisplayManager dm({"/org/freedesktop/DisplayManager/Seat1"}, Reply::Accept);
      SystemBus bus;
      auto switcher = settledSwitcher(bus);
      TEST_CHECK(switcher->available());
      TEST_CHECK(requestSwitch(bus, *switcher) == MaybeResult(Result::Accepted));
      TEST_CHECK(dm.switched() == std::vector<std::string>({"/org/freedesktop/DisplayManager/Seat1"}));
    }
    {
      FakeLogind logind({own()});
      FakeDisplayManager dm(
          {"/org/freedesktop/DisplayManager/Seat0", "/org/freedesktop/DisplayManager/Seat1"}, Reply::Accept
      );
      SystemBus bus;
      auto switcher = settledSwitcher(bus);
      TEST_CHECK(!switcher->available());
      TEST_CHECK(dm.switched().empty());
    }
  }

  // The display manager's one seat, under a path that is not a display manager seat: a failure to
  // report, not a missing display manager to step past.
  void malformedSoleSeatFails() {
    ::unsetenv("XDG_SEAT_PATH");
    FakeLogind logind({own()});
    FakeDisplayManager dm({"/org/example/Seat0"}, Reply::Accept);
    SystemBus bus;
    auto switcher = settledSwitcher(bus);
    TEST_CHECK(switcher->available());
    TEST_CHECK(switcher->blockedResult() == std::optional<Result>(Result::Failed));
    TEST_CHECK(dm.switched().empty());
  }

  // The display manager answers `first`; GDM would accept. Only a missing way moves on to GDM: a
  // refusal is a decision, and no reply in time means the switch may be under way.
  void firstAnswerDecidesWhetherToMoveOn() {
    ::setenv("XDG_SEAT_PATH", "/org/freedesktop/DisplayManager/Seat0", 1);
    struct Case {
      Reply first;
      MaybeResult result;
      int gdmCalls;
    };
    for (const auto& [first, result, gdmCalls] :
         {Case{Reply::Missing, Result::Accepted, 1}, Case{Reply::Deny, Result::Denied, 0},
          Case{Reply::Fail, Result::Failed, 0}, Case{Reply::NoReply, Result::Uncertain, 0}}) {
      FakeLogind logind({own()});
      FakeDisplayManager dm({"/org/freedesktop/DisplayManager/Seat0"}, first);
      FakeGdm gdm(Reply::Accept);
      SystemBus bus;
      auto switcher = settledSwitcher(bus);
      TEST_CHECK(requestSwitch(bus, *switcher) == result);
      TEST_CHECK(dm.switched().size() == 1);
      TEST_CHECK(gdm.calls() == gdmCalls);
    }
    {
      // Every way missing, and the open login screen gone by the click: a failure, each asked once.
      FakeLogind logind({own(), {.id = "c1", .seat = "seat0", .sessionClass = "greeter"}});
      FakeDisplayManager dm({"/org/freedesktop/DisplayManager/Seat0"}, Reply::Missing);
      FakeGdm gdm(Reply::Missing);
      SystemBus bus;
      auto switcher = settledSwitcher(bus);
      logind.setClass("c1", "user");
      TEST_CHECK(requestSwitch(bus, *switcher) == MaybeResult(Result::Failed));
      TEST_CHECK(dm.switched().size() == 1);
      TEST_CHECK(gdm.calls() == 1);
      TEST_CHECK(logind.activated().empty());
    }
  }

  // The display manager is there but will not say whether it switches. A refusal (or its own error)
  // ends the request with that answer, rather than going around it through GDM or a login screen; only
  // a property or object it does not have (an older seat without CanSwitch) counts as no display
  // manager, and the next way is tried.
  void refusedProbeAsksNoOneElse() {
    ::setenv("XDG_SEAT_PATH", "/org/freedesktop/DisplayManager/Seat0", 1);
    struct Case {
      Reply probe;
      MaybeResult result;
      int gdmCalls;
    };
    for (const auto& [probe, result, gdmCalls] :
         {Case{Reply::Deny, Result::Denied, 0}, Case{Reply::Fail, Result::Failed, 0},
          Case{Reply::NoReply, Result::Failed, 0}, Case{Reply::WrongType, Result::Failed, 0},
          Case{Reply::Missing, Result::Accepted, 1}, Case{Reply::NoProperty, Result::Accepted, 1},
          Case{Reply::BadArgs, Result::Accepted, 1}, Case{Reply::Absent, Result::Accepted, 1}}) {
      FakeLogind logind({own(), {.id = "c1", .seat = "seat0", .sessionClass = "greeter"}});
      FakeDisplayManager dm(
          {"/org/freedesktop/DisplayManager/Seat0"}, Reply::Accept, std::chrono::milliseconds(0), probe
      );
      FakeGdm gdm(Reply::Accept);
      SystemBus bus;
      auto switcher = settledSwitcher(bus);
      TEST_CHECK(switcher->available());
      // Known before the click, so the lock screen keeps the reader when nobody will be asked.
      TEST_CHECK(switcher->blockedResult() == (gdmCalls == 0 ? result : MaybeResult{}));
      TEST_CHECK(requestSwitch(bus, *switcher) == result);
      TEST_CHECK(dm.switched().empty());
      TEST_CHECK(gdm.calls() == gdmCalls);
      TEST_CHECK(logind.activated().empty());
    }
  }

  // Cancelled (typing, Escape) or no longer safe (an output without the lock) while the first way was
  // answering: nobody else is asked. Asked before the first way too: withdrawn by then, nobody is.
  void withdrawnRequestAsksNoOneElse() {
    ::setenv("XDG_SEAT_PATH", "/org/freedesktop/DisplayManager/Seat0", 1);
    FakeLogind logind({own(), {.id = "c1", .seat = "seat0", .sessionClass = "greeter"}});
    FakeDisplayManager dm({"/org/freedesktop/DisplayManager/Seat0"}, Reply::Missing);
    FakeGdm gdm(Reply::Accept);
    SystemBus bus;
    auto switcher = settledSwitcher(bus);
    int asked = 0;
    TEST_CHECK(
        requestSwitch(
            bus, *switcher,
            [&asked] {
              ++asked;
              return asked == 1;
            }
        )
        == MaybeResult(Result::Failed)
    );
    TEST_CHECK(dm.switched().size() == 1);
    TEST_CHECK(asked == 2);
    TEST_CHECK(gdm.calls() == 0);
    TEST_CHECK(logind.activated().empty());

    TEST_CHECK(requestSwitch(bus, *switcher, [] { return false; }) == MaybeResult(Result::Failed));
    TEST_CHECK(dm.switched().size() == 1);
    // Not even a configured command.
    const auto marker =
        std::filesystem::temp_directory_path() / ("noctalia-switch-withdrawn-" + std::to_string(::getpid()));
    std::filesystem::remove(marker);
    switcher->setCommandOverride("touch '" + marker.string() + "'");
    TEST_CHECK(requestSwitch(bus, *switcher, [] { return false; }) == MaybeResult(Result::Failed));
    settle(bus);
    TEST_CHECK(!std::filesystem::exists(marker));
  }

  // Destroyed while a lookup is still answering: nothing it was waiting for runs afterwards.
  void destroyedWhileLookingUp() {
    ::setenv("XDG_SEAT_PATH", "/org/freedesktop/DisplayManager/Seat0", 1);
    FakeLogind logind({own()});
    FakeDisplayManager dm(
        {"/org/freedesktop/DisplayManager/Seat0"}, Reply::Accept, std::chrono::milliseconds(0), Reply::Accept,
        std::chrono::milliseconds(200)
    );
    SystemBus bus;
    auto switcher = settledSwitcher(bus);
    bool called = false;
    switcher->refresh([&called] { called = true; });
    switcher.reset();
    for (int i = 0; i < 400; ++i) {
      pump(bus);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    TEST_CHECK(!called);
  }

  // The login screen is read again before it is activated; a request withdrawn during that read (typed
  // into, Escape, seat lost) activates nothing.
  void withdrawnBeforeActivate() {
    ::unsetenv("XDG_SEAT_PATH");
    FakeLogind logind({own(), {.id = "c1", .seat = "seat0", .sessionClass = "greeter"}});
    SystemBus bus;
    auto switcher = settledSwitcher(bus);
    int asked = 0;
    TEST_CHECK(
        requestSwitch(
            bus, *switcher,
            [&asked] {
              ++asked;
              return true;
            }
        )
        == MaybeResult(Result::Accepted)
    );
    TEST_CHECK(logind.activated().size() == 1);
    // The same request once more, now withdrawn at the last question only: the one right before Activate.
    const int last = asked;
    asked = 0;
    TEST_CHECK(
        requestSwitch(
            bus, *switcher,
            [&asked, last] {
              ++asked;
              return asked < last;
            }
        )
        == MaybeResult(Result::Failed)
    );
    TEST_CHECK(asked == last);
    TEST_CHECK(logind.activated().size() == 1);
  }

  // Each way goes where the request meant: a refresh while an earlier way answers (here the login
  // screen closed and the lookup forgot it) neither sends a later way elsewhere nor reads what is gone.
  void targetsKeptForTheRequest() {
    ::setenv("XDG_SEAT_PATH", "/org/freedesktop/DisplayManager/Seat0", 1);
    FakeLogind logind({own(), {.id = "c1", .seat = "seat0", .sessionClass = "greeter"}});
    FakeDisplayManager dm({"/org/freedesktop/DisplayManager/Seat0"}, Reply::Missing, std::chrono::milliseconds(300));
    SystemBus bus;
    auto switcher = settledSwitcher(bus);
    MaybeResult result;
    switcher->switchToLoginScreen([&result](Result answer) { result = answer; }, [] { return true; });
    TEST_CHECK(drainUntil(bus, [&] { return dm.switched().size() == 1; }));
    logind.setClass("c1", "user");
    bool refreshed = false;
    switcher->refresh([&refreshed] { refreshed = true; });
    TEST_CHECK(drainUntil(bus, [&] { return refreshed && result.has_value(); }));
    TEST_CHECK(result == MaybeResult(Result::Failed));
    TEST_CHECK(logind.activated().empty());
  }

  // Without XDG_SESSION_ID, our own process's session decides the seat, even when "auto" names another
  // session of the same user on another seat.
  void ownSessionFoundByProcess() {
    ::unsetenv("XDG_SEAT_PATH");
    ::unsetenv("XDG_SESSION_ID");
    FakeLogind logind(
        {own(),
         {.id = "5", .seat = "seat1", .sessionClass = "user"},
         {.id = "c9", .seat = "seat1", .sessionClass = "greeter"},
         {.id = "c1", .seat = "seat0", .sessionClass = "greeter"}},
        "2", "5"
    );
    SystemBus bus;
    auto switcher = settledSwitcher(bus);
    TEST_CHECK(drainUntil(bus, [&] { return switcher->available(); }));
    TEST_CHECK(requestSwitch(bus, *switcher) == MaybeResult(Result::Accepted));
    TEST_CHECK(logind.activated() == std::vector<std::string>({"c1"}));
    ::setenv("XDG_SESSION_ID", "2", 1);
  }

  // Our PID has no session yet and "auto" names our other session, on seat1: that seat holds only
  // until ours shows up (SessionNew), and then the login screen of seat0 is the one activated. Also
  // when it shows up during the first lookup, after the PID found nothing and before "auto" answers.
  void provisionalSeatGivesWayToOurOwn(bool duringLookup) {
    ::unsetenv("XDG_SEAT_PATH");
    ::unsetenv("XDG_SESSION_ID");
    FakeLogind logind(
        {own(),
         {.id = "5", .seat = "seat1", .sessionClass = "user"},
         {.id = "c9", .seat = "seat1", .sessionClass = "greeter"},
         {.id = "c1", .seat = "seat0", .sessionClass = "greeter"}},
        "", "5"
    );
    if (duringLookup) {
      logind.appearWhenAskedForAuto("2");
    }
    SystemBus bus;
    auto switcher = settledSwitcher(bus);
    if (!duringLookup) {
      logind.ownSessionAppears("2");
    }
    settle(bus);
    bool refreshed = false;
    switcher->refresh([&refreshed] { refreshed = true; });
    TEST_CHECK(drainUntil(bus, [&] { return refreshed; }));
    TEST_CHECK(requestSwitch(bus, *switcher) == MaybeResult(Result::Accepted));
    TEST_CHECK(logind.activated() == std::vector<std::string>({"c1"}));
    ::setenv("XDG_SESSION_ID", "2", 1);
  }

  // Only "auto" ever answers: its seat is kept, and switching goes there.
  void onlyAutoKnowsOurSession() {
    ::unsetenv("XDG_SEAT_PATH");
    ::unsetenv("XDG_SESSION_ID");
    FakeLogind logind(
        {own(),
         {.id = "c9", .seat = "seat1", .sessionClass = "greeter"},
         {.id = "c1", .seat = "seat0", .sessionClass = "greeter"}},
        "", "2"
    );
    SystemBus bus;
    auto switcher = settledSwitcher(bus);
    TEST_CHECK(requestSwitch(bus, *switcher) == MaybeResult(Result::Accepted));
    TEST_CHECK(logind.activated() == std::vector<std::string>({"c1"}));
    ::setenv("XDG_SESSION_ID", "2", 1);
  }

  // A login screen already open on this seat; never one elsewhere, and never a user session.
  void openLoginScreen() {
    ::unsetenv("XDG_SEAT_PATH");
    {
      FakeLogind logind(
          {own(),
           {.id = "3", .seat = "seat0", .sessionClass = "user"},
           {.id = "c9", .seat = "seat1", .sessionClass = "greeter"},
           {.id = "c1", .seat = "seat0", .sessionClass = "greeter"}}
      );
      SystemBus bus;
      auto switcher = settledSwitcher(bus);
      TEST_CHECK(switcher->available());
      TEST_CHECK(requestSwitch(bus, *switcher) == MaybeResult(Result::Accepted));
      TEST_CHECK(logind.activated() == std::vector<std::string>({"c1"}));
    }
    {
      // Became something else between the refresh and the click: not activated.
      FakeLogind logind({own(), {.id = "c1", .seat = "seat0", .sessionClass = "greeter"}});
      SystemBus bus;
      auto switcher = settledSwitcher(bus);
      TEST_CHECK(switcher->available());
      logind.setClass("c1", "user");
      TEST_CHECK(requestSwitch(bus, *switcher) == MaybeResult(Result::Failed));
      TEST_CHECK(logind.activated().empty());
    }
    {
      // Only other users' sessions: nowhere to go.
      FakeLogind logind({own(), {.id = "3", .seat = "seat0", .sessionClass = "user"}});
      SystemBus bus;
      auto switcher = settledSwitcher(bus);
      TEST_CHECK(!switcher->available());
    }
  }

  // A configured command replaces asking anyone.
  void commandOverride() {
    ::setenv("XDG_SEAT_PATH", "/org/freedesktop/DisplayManager/Seat0", 1);
    FakeLogind logind({own()});
    FakeDisplayManager dm({"/org/freedesktop/DisplayManager/Seat0"}, Reply::Accept);
    SystemBus bus;
    auto switcher = settledSwitcher(bus);
    switcher->setCommandOverride(std::string("true"));
    TEST_CHECK(requestSwitch(bus, *switcher) == MaybeResult(Result::Accepted));
    TEST_CHECK(dm.switched().empty());
  }

} // namespace

// The lock screen's side: when a switch may go ahead, and what cancels it. A LockScreen without a
// compositor, with two outputs whose lock frames the test settles by hand.
struct LockScreenUserSwitchTest {
  static void run() {
    ::setenv("XDG_SEAT_PATH", "/org/freedesktop/DisplayManager/Seat0", 1);
    ::setenv("XDG_SESSION_ID", "2", 1);
    FakeLogind logind({own()});
    // Not there, and slow to say so: time to cancel while the next way is still to be asked.
    FakeDisplayManager dm({"/org/freedesktop/DisplayManager/Seat0"}, Reply::Missing, std::chrono::milliseconds(300));
    FakeGdm gdm(Reply::Accept);
    SystemBus bus;
    auto switcher = settledSwitcher(bus);
    TEST_CHECK(switcher->available());

    WaylandConnection wayland;
    LockScreen lock;
    TEST_CHECK(lock.initialize(wayland, nullptr, nullptr, nullptr, &bus, nullptr));
    lock.setUserSwitcher(switcher.get());
    lock.m_locked = true;
    lock.m_authPolicy.setActivity(lockscreen::SessionActivity::Active);
    lock.m_instances.resize(2);
    for (auto& instance : lock.m_instances) {
      instance.surface = std::make_unique<LockSurface>(wayland, nullptr);
    }
    LockSurface& first = *lock.m_instances[0].surface;
    LockSurface& late = *lock.m_instances[1].surface;
    first.m_sleepFrameReady = true;
    late.m_sleepFrameReady = false;

    // 1. One output still without its lock frame: the request waits, and when the deadline passes
    //    it is dropped and reported, with nobody asked.
    lock.requestUserSwitch(std::nullopt);
    TEST_CHECK(lock.userSwitchInProgress());
    lock.armSleepReadyTimeout();
    for (int i = 0; i < 6000 && lock.userSwitchInProgress(); ++i) {
      pump(bus);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    TEST_CHECK(!lock.userSwitchInProgress());
    TEST_CHECK(lock.m_statusIsError);
    TEST_CHECK(dm.switched().empty());
    TEST_CHECK(gdm.calls() == 0);

    // 2. Every output locked: the display manager is asked. Typing while it answers cancels, and GDM
    //    is never asked; the typed text stays.
    late.m_sleepFrameReady = true;
    lock.m_statusIsError = false;
    lock.requestUserSwitch(std::nullopt);
    TEST_CHECK(drainUntil(bus, [&] { return dm.switched().size() == 1; }));
    TEST_CHECK(lock.userSwitchInProgress());
    lock.handlePasswordEdited("a");
    TEST_CHECK(!lock.userSwitchInProgress());
    for (int i = 0; i < 600; ++i) {
      pump(bus);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    TEST_CHECK(gdm.calls() == 0);
    TEST_CHECK(lock.m_password == "a");
    TEST_CHECK(!lock.m_statusIsError);

    // 3. Not cancelled: on to GDM, which accepts, and the lock screen waits for logind. What was typed
    //    is gone once the seat is handed over. A second request meanwhile asks no one; an edit that
    //    changes nothing does not cancel, one that does does.
    lock.requestUserSwitch(std::nullopt);
    TEST_CHECK(drainUntil(bus, [&] { return gdm.calls() == 1 && lock.m_userSwitchTimer.active(); }));
    TEST_CHECK(lock.m_password.empty());
    TEST_CHECK(lock.requestUserSwitch(std::nullopt) == SwitchUserRequest::InProgress);
    settle(bus);
    TEST_CHECK(dm.switched().size() == 2);
    TEST_CHECK(gdm.calls() == 1);
    lock.handlePasswordEdited("");
    TEST_CHECK(lock.userSwitchInProgress());
    lock.handlePasswordEdited("a");
    TEST_CHECK(!lock.userSwitchInProgress());

    // 4. An output plugged in while the display manager answers, still without its lock frame: GDM is
    //    not asked, and the lock screen asks to try again once every display is locked.
    lock.m_statusIsError = false;
    lock.requestUserSwitch(std::nullopt);
    TEST_CHECK(drainUntil(bus, [&] { return dm.switched().size() == 3; }));
    auto& plugged = lock.m_instances.emplace_back();
    plugged.surface = std::make_unique<LockSurface>(wayland, nullptr);
    TEST_CHECK(!lock.isReadyForSleep());
    TEST_CHECK(drainUntil(bus, [&] { return !lock.userSwitchInProgress(); }));
    settle(bus);
    TEST_CHECK(gdm.calls() == 1);
    TEST_CHECK(lock.m_statusIsError);
    TEST_CHECK(lock.m_status == i18n::tr("lockscreen.switch-user.not-ready"));

    lock.m_instances.clear();
    lock.m_locked = false;
  }

  struct Fixture {
    WaylandConnection wayland;
    LockScreen lock;

    Fixture(SystemBus& bus, UserSwitcher& switcher, int outputs = 1) {
      TEST_CHECK(lock.initialize(wayland, nullptr, nullptr, nullptr, &bus, nullptr));
      lock.setUserSwitcher(&switcher);
      lock.m_locked = true;
      lock.m_authPolicy.setActivity(lockscreen::SessionActivity::Active);
      for (int i = 0; i < outputs; ++i) {
        plug(true);
      }
    }
    ~Fixture() {
      lock.cancelPendingUserSwitch();
      lock.m_instances.clear();
      lock.m_locked = false;
    }
    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;

    LockSurface& plug(bool ready) {
      auto& instance = lock.m_instances.emplace_back();
      instance.surface = std::make_unique<LockSurface>(wayland, nullptr);
      instance.surface->m_sleepFrameReady = ready;
      return *instance.surface;
    }
  };

  static void wait(SystemBus& bus, int ms) {
    for (int i = 0; i < ms; ++i) {
      pump(bus);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  // An output plugged in while the lookup made before asking is still answering: nobody is asked (not
  // the display manager, not a configured command) until it shows the lock, and never once the
  // request was dropped for it.
  static void outputPluggedDuringLookup() {
    ::setenv("XDG_SEAT_PATH", "/org/freedesktop/DisplayManager/Seat0", 1);
    FakeLogind logind({own()});
    FakeDisplayManager dm(
        {"/org/freedesktop/DisplayManager/Seat0"}, Reply::Accept, std::chrono::milliseconds(0), Reply::Accept,
        std::chrono::milliseconds(200)
    );
    SystemBus bus;
    auto switcher = settledSwitcher(bus);
    {
      // Shows the lock in time: asked then.
      Fixture f(bus, *switcher);
      TEST_CHECK(f.lock.requestUserSwitch(std::nullopt) == SwitchUserRequest::Taken);
      LockSurface& plugged = f.plug(false);
      wait(bus, 500);
      TEST_CHECK(dm.switched().empty());
      TEST_CHECK(f.lock.userSwitchInProgress());
      plugged.m_sleepFrameReady = true;
      f.lock.handleSleepReady();
      TEST_CHECK(drainUntil(bus, [&] { return dm.switched().size() == 1; }));
    }
    {
      // Never shows it: dropped at the deadline, with its own message, and a late frame asks no one.
      Fixture f(bus, *switcher);
      TEST_CHECK(f.lock.requestUserSwitch(std::nullopt) == SwitchUserRequest::Taken);
      LockSurface& plugged = f.plug(false);
      for (int i = 0; i < 6000 && f.lock.userSwitchInProgress(); ++i) {
        pump(bus);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      TEST_CHECK(!f.lock.userSwitchInProgress());
      TEST_CHECK(f.lock.m_status == i18n::tr("lockscreen.switch-user.not-ready"));
      plugged.m_sleepFrameReady = true;
      f.lock.handleSleepReady();
      wait(bus, 500);
      TEST_CHECK(dm.switched().size() == 1);
    }
    {
      // The configured command waits the same way.
      const auto marker =
          std::filesystem::temp_directory_path() / ("noctalia-switch-plugged-" + std::to_string(::getpid()));
      std::filesystem::remove(marker);
      switcher->setCommandOverride("touch '" + marker.string() + "'");
      Fixture f(bus, *switcher);
      TEST_CHECK(f.lock.requestUserSwitch(std::nullopt) == SwitchUserRequest::Taken);
      LockSurface& plugged = f.plug(false);
      wait(bus, 500);
      TEST_CHECK(!std::filesystem::exists(marker));
      plugged.m_sleepFrameReady = true;
      f.lock.handleSleepReady();
      TEST_CHECK(drainUntil(bus, [&] { return std::filesystem::exists(marker); }));
      std::filesystem::remove(marker);
      switcher->setCommandOverride(std::nullopt);
    }
    TEST_CHECK(dm.switched().size() == 1);
  }

  // What a request is refused for, and what it leaves alone.
  static void refusals() {
    ::setenv("XDG_SEAT_PATH", "/org/freedesktop/DisplayManager/Seat0", 1);
    FakeLogind logind({own()});
    FakeDisplayManager dm({"/org/freedesktop/DisplayManager/Seat0"}, Reply::Accept);
    SystemBus bus;
    auto switcher = settledSwitcher(bus);
    {
      // A password being checked may still unlock: nobody is asked, nothing is queued.
      Fixture f(bus, *switcher);
      f.lock.m_authenticating = true;
      TEST_CHECK(f.lock.requestUserSwitch(std::nullopt) == SwitchUserRequest::Authenticating);
      TEST_CHECK(f.lock.requestUserSwitch(std::string("true")) == SwitchUserRequest::Authenticating);
      TEST_CHECK(!f.lock.userSwitchInProgress());
      wait(bus, 300);
      TEST_CHECK(dm.switched().empty());
      f.lock.m_authenticating = false;
    }
    {
      // A second request while the first waits for an output keeps the first one's command.
      Fixture f(bus, *switcher);
      f.plug(false);
      TEST_CHECK(f.lock.requestUserSwitch(std::string("first")) == SwitchUserRequest::Taken);
      TEST_CHECK(f.lock.requestUserSwitch(std::string("second")) == SwitchUserRequest::InProgress);
      TEST_CHECK(f.lock.requestUserSwitch(std::nullopt) == SwitchUserRequest::InProgress);
      TEST_CHECK(f.lock.m_pendingUserSwitchCommand == std::optional<std::string>("first"));
    }
    {
      // What was typed is gone, and hidden, by the time the seat is handed over.
      Fixture f(bus, *switcher, 2);
      f.lock.m_password = "secret";
      f.lock.m_status = i18n::tr("lockscreen.switch-user.failed");
      f.lock.m_statusIsError = true;
      TEST_CHECK(f.lock.requestUserSwitch(std::nullopt) == SwitchUserRequest::Taken);
      TEST_CHECK(drainUntil(bus, [&] { return dm.switched().size() == 1; }));
      TEST_CHECK(f.lock.m_password.empty());
      // An earlier error says nothing about this request.
      TEST_CHECK(f.lock.m_status.empty());
      TEST_CHECK(!f.lock.m_statusIsError);
    }
  }

  // The display manager already refused, or there is nowhere to go any more: nobody is asked, so
  // what was typed stays.
  static void refusedKeepsPassword() {
    ::setenv("XDG_SEAT_PATH", "/org/freedesktop/DisplayManager/Seat0", 1);
    for (const auto& [probe, status] :
         {std::pair{Reply::Deny, "lockscreen.switch-user.denied"},
          std::pair{Reply::NoProperty, "lockscreen.switch-user.failed"}}) {
      FakeLogind logind({own()});
      FakeDisplayManager dm(
          {"/org/freedesktop/DisplayManager/Seat0"}, Reply::Accept, std::chrono::milliseconds(0), probe
      );
      SystemBus bus;
      auto switcher = settledSwitcher(bus);
      Fixture f(bus, *switcher);
      f.lock.m_password = "secret";
      TEST_CHECK(f.lock.requestUserSwitch(std::nullopt) == SwitchUserRequest::Taken);
      TEST_CHECK(drainUntil(bus, [&] { return !f.lock.userSwitchInProgress(); }));
      TEST_CHECK(f.lock.m_status == i18n::tr(status));
      TEST_CHECK(f.lock.m_password == "secret");
      TEST_CHECK(dm.switched().empty());
    }
  }

  // logind no longer says this session has the seat (it says another one does, or cannot tell) while a
  // request is queued or looked up: it is dropped, and does not come back with the seat.
  static void lostSeatDropsRequest() {
    ::setenv("XDG_SEAT_PATH", "/org/freedesktop/DisplayManager/Seat0", 1);
    FakeLogind logind({own()});
    FakeDisplayManager dm(
        {"/org/freedesktop/DisplayManager/Seat0"}, Reply::Accept, std::chrono::milliseconds(0), Reply::Accept,
        std::chrono::milliseconds(200)
    );
    SystemBus bus;
    auto switcher = settledSwitcher(bus);
    for (const std::optional<bool> lost : {std::optional<bool>(std::nullopt), std::optional<bool>(false)}) {
      {
        // While looking up.
        Fixture f(bus, *switcher);
        TEST_CHECK(f.lock.requestUserSwitch(std::nullopt) == SwitchUserRequest::Taken);
        f.lock.onSessionActiveChanged(lost);
        TEST_CHECK(!f.lock.userSwitchInProgress());
        f.lock.onSessionActiveChanged(true);
        wait(bus, 500);
        TEST_CHECK(dm.switched().empty());
        TEST_CHECK(!f.lock.userSwitchInProgress());
      }
      {
        // While waiting for an output.
        Fixture f(bus, *switcher);
        LockSurface& plugged = f.plug(false);
        TEST_CHECK(f.lock.requestUserSwitch(std::string("true")) == SwitchUserRequest::Taken);
        f.lock.onSessionActiveChanged(lost);
        TEST_CHECK(!f.lock.userSwitchInProgress());
        TEST_CHECK(!f.lock.m_pendingUserSwitchCommand.has_value());
        f.lock.onSessionActiveChanged(true);
        plugged.m_sleepFrameReady = true;
        f.lock.handleSleepReady();
        wait(bus, 500);
        TEST_CHECK(dm.switched().empty());
        TEST_CHECK(!f.lock.userSwitchInProgress());
      }
    }
  }

  // A command that fails after this lock ended belongs to that lock: the next one says nothing of it,
  // and nothing the first one waited for (the reader held back, a confirmation) carries over. Whether
  // the lock was torn down here or finished by the compositor.
  static void lateCommandFailureStaysWithItsLock() {
    FakeLogind logind({own()});
    SystemBus bus;
    auto switcher = settledSwitcher(bus);
    for (const bool byCompositor : {false, true}) {
      Fixture f(bus, *switcher);
      TEST_CHECK(f.lock.requestUserSwitch(std::string("sleep 0.3; exit 1")) == SwitchUserRequest::Taken);
      f.lock.m_readerWaitsForInput = true;
      f.lock.m_readerWaitsForActivity = true;
      // Ended, then locked again.
      if (byCompositor) {
        LockScreen::handleFinished(&f.lock, nullptr);
        f.plug(true);
      } else {
        f.lock.resetLockState();
      }
      TEST_CHECK(!f.lock.userSwitchInProgress());
      TEST_CHECK(!f.lock.m_readerWaitsForInput);
      TEST_CHECK(!f.lock.m_readerWaitsForActivity);
      TEST_CHECK(!f.lock.m_userSwitchTimer.active());
      f.lock.m_locked = true;
      f.lock.m_authPolicy.setActivity(lockscreen::SessionActivity::Active);
      wait(bus, 800);
      TEST_CHECK(!f.lock.m_statusIsError);
    }
  }

  // One lookup deadline per request: queued again for an output plugged in meanwhile, it looks up
  // within what is left, not a fresh allowance each time.
  static void lookupDeadlineKeptAcrossQueue() {
    ::setenv("XDG_SEAT_PATH", "/org/freedesktop/DisplayManager/Seat0", 1);
    FakeLogind logind({own()});
    FakeDisplayManager dm(
        {"/org/freedesktop/DisplayManager/Seat0"}, Reply::Accept, std::chrono::milliseconds(0), Reply::Accept,
        std::chrono::milliseconds(250)
    );
    SystemBus bus;
    auto switcher = settledSwitcher(bus);
    Fixture f(bus, *switcher);
    f.lock.m_userSwitchLookupTimeout = std::chrono::milliseconds(400);
    TEST_CHECK(f.lock.requestUserSwitch(std::nullopt) == SwitchUserRequest::Taken);
    LockSurface& plugged = f.plug(false);
    // The first lookup answers (~250 ms) and finds the new output without its lock: queued again.
    TEST_CHECK(drainUntil(bus, [&] { return f.lock.m_switchUserWhenLocked; }));
    plugged.m_sleepFrameReady = true;
    f.lock.handleSleepReady();
    // The second lookup takes as long, past what is left of the 400 ms: given up, nobody asked.
    TEST_CHECK(drainUntil(bus, [&] { return !f.lock.userSwitchInProgress(); }));
    TEST_CHECK(f.lock.m_status == i18n::tr("lockscreen.switch-user.failed"));
    wait(bus, 400);
    TEST_CHECK(dm.switched().empty());
    TEST_CHECK(!f.lock.m_userSwitchLookupDeadline.has_value());
  }

  // A request queued again for an output, then cancelled (typing, Escape) or not taken up when the
  // frame came: the next request gets the whole allowance, not what was left of that one.
  // A switch queued behind the lock (an output still without its frame) holds the reader back; ended
  // there, by Escape or by typing, it gives the reader back at once, and only once.
  static void cancelledQueueGivesTheReaderBack() {
    ::setenv("XDG_SEAT_PATH", "/org/freedesktop/DisplayManager/Seat0", 1);
    FakeLogind logind({own()});
    FakeDisplayManager dm({"/org/freedesktop/DisplayManager/Seat0"}, Reply::Accept);
    SystemBus bus;
    auto switcher = settledSwitcher(bus);
    for (const bool escape : {true, false}) {
      Fixture f(bus, *switcher);
      TEST_CHECK(f.lock.m_fingerprint != nullptr);
      TEST_CHECK(f.lock.requestUserSwitch(std::nullopt) == SwitchUserRequest::Taken);
      LockSurface& plugged = f.plug(false);
      TEST_CHECK(drainUntil(bus, [&] { return f.lock.m_switchUserWhenLocked; }));
      // As handleLocked() would, with the queue in place: the reader stays off.
      f.lock.startFingerprint();
      TEST_CHECK(!f.lock.m_fingerprint->active());
      if (escape) {
        f.lock.cancelPendingUserSwitch();
      } else {
        f.lock.handlePasswordEdited("a");
      }
      TEST_CHECK(!f.lock.userSwitchInProgress());
      TEST_CHECK(f.lock.m_fingerprint->active());
      // Already listening: cancelling again starts nothing new.
      f.lock.m_fingerprint->stop();
      f.lock.m_fingerprint->start();
      f.lock.cancelPendingUserSwitch();
      TEST_CHECK(f.lock.m_fingerprint->active());
      plugged.m_sleepFrameReady = true;
      f.lock.handleSleepReady();
      wait(bus, 100);
      TEST_CHECK(dm.switched().empty());
      f.lock.m_fingerprint->stop();
    }
  }

  static void cancelledRequestLeavesNoDeadline() {
    ::setenv("XDG_SEAT_PATH", "/org/freedesktop/DisplayManager/Seat0", 1);
    FakeLogind logind({own()});
    FakeDisplayManager dm(
        {"/org/freedesktop/DisplayManager/Seat0"}, Reply::Accept, std::chrono::milliseconds(0), Reply::Accept,
        std::chrono::milliseconds(250)
    );
    SystemBus bus;
    auto switcher = settledSwitcher(bus);
    enum class End { Typing, Escape, PasswordCheck };
    std::size_t sent = 0;
    for (const End end : {End::Typing, End::Escape, End::PasswordCheck}) {
      Fixture f(bus, *switcher);
      f.lock.m_userSwitchLookupTimeout = std::chrono::milliseconds(400);
      TEST_CHECK(f.lock.requestUserSwitch(std::nullopt) == SwitchUserRequest::Taken);
      LockSurface& plugged = f.plug(false);
      TEST_CHECK(drainUntil(bus, [&] { return f.lock.m_switchUserWhenLocked; }));
      switch (end) {
      case End::Typing:
        f.lock.handlePasswordEdited("a");
        break;
      case End::Escape:
        f.lock.cancelPendingUserSwitch();
        break;
      case End::PasswordCheck:
        f.lock.m_authenticating = true;
        break;
      }
      plugged.m_sleepFrameReady = true;
      f.lock.handleSleepReady();
      f.lock.m_authenticating = false;
      TEST_CHECK(!f.lock.userSwitchInProgress());
      TEST_CHECK(!f.lock.m_userSwitchLookupDeadline.has_value());
      // Well past the old deadline: a new request still looks up in full and asks once.
      wait(bus, 500);
      TEST_CHECK(dm.switched().size() == sent);
      f.lock.handlePasswordEdited("");
      TEST_CHECK(f.lock.requestUserSwitch(std::nullopt) == SwitchUserRequest::Taken);
      TEST_CHECK(drainUntil(bus, [&] { return dm.switched().size() == sent + 1; }));
      ++sent;
    }
  }

  // A reader error held on screen (with the reader's "ready" waiting behind it) goes away with a switch
  // failure and with the hand-over: neither message is later replaced by a stale "ready".
  static void heldFingerprintMessageGivesWay() {
    FakeLogind logind({own()});
    SystemBus bus;
    auto switcher = settledSwitcher(bus);
    Fixture f(bus, *switcher);
    auto holdError = [&f] {
      f.lock.m_fingerprintState = FingerprintState::NoMatch;
      f.lock.handleFingerprintStatus("no match", true);
      f.lock.m_fingerprintState = FingerprintState::Ready;
      f.lock.handleFingerprintStatus("ready", false);
      TEST_CHECK(f.lock.m_fingerprintErrorHold.active());
      TEST_CHECK(f.lock.m_heldFingerprintMessage == "ready");
    };
    holdError();
    f.lock.showUserSwitchFailed(Result::Denied);
    TEST_CHECK(!f.lock.m_fingerprintErrorHold.active());
    TEST_CHECK(f.lock.m_heldFingerprintMessage.empty());
    TEST_CHECK(f.lock.m_status == i18n::tr("lockscreen.switch-user.denied"));
    // Nor does the reader taken back right after (its "ready"); a finger on it does.
    f.lock.handleFingerprintStatus("ready", false);
    TEST_CHECK(f.lock.m_status == i18n::tr("lockscreen.switch-user.denied"));
    f.lock.m_fingerprintState = FingerprintState::FingerPresent;
    f.lock.handleFingerprintStatus("finger", false);
    TEST_CHECK(f.lock.m_status == "finger");
    f.lock.m_fingerprintState = FingerprintState::Ready;
    holdError();
    f.lock.forgetPasswordForUserSwitch();
    TEST_CHECK(!f.lock.m_fingerprintErrorHold.active());
    TEST_CHECK(f.lock.m_heldFingerprintMessage.empty());
    holdError();
    f.lock.stopFingerprint();
    TEST_CHECK(!f.lock.m_fingerprintErrorHold.active());
    TEST_CHECK(f.lock.m_heldFingerprintMessage.empty());
  }

  // logind showing up while a lookup runs (no logind, then one that first cannot tell, then says this
  // session has the seat) leaves the lookup and its bound alone.
  static void logindAppearingKeepsTheLookup() {
    ::setenv("XDG_SEAT_PATH", "/org/freedesktop/DisplayManager/Seat0", 1);
    FakeLogind logind({own()});
    FakeDisplayManager dm(
        {"/org/freedesktop/DisplayManager/Seat0"}, Reply::Accept, std::chrono::milliseconds(0), Reply::Accept,
        std::chrono::milliseconds(200)
    );
    SystemBus bus;
    auto switcher = settledSwitcher(bus);
    Fixture f(bus, *switcher);
    f.lock.m_authPolicy.setActivity(lockscreen::SessionActivity::Untracked);
    TEST_CHECK(f.lock.requestUserSwitch(std::nullopt) == SwitchUserRequest::Taken);
    f.lock.onSessionActiveChanged(std::nullopt);
    f.lock.onSessionActiveChanged(true);
    TEST_CHECK(f.lock.m_userSwitchLookupTimer.active());
    TEST_CHECK(drainUntil(bus, [&] { return dm.switched().size() == 1; }));
  }

  // With logind to ask, nothing says this session has the seat before it answers: the reader waits
  // (a lock right at startup must not claim it). Without logind it is used.
  static void activityRefreshWaitsForLogind() {
    SystemBus bus;
    WaylandConnection wayland;
    LockScreen lock;
    TEST_CHECK(lock.initialize(wayland, nullptr, nullptr, nullptr, &bus, nullptr));
    TEST_CHECK(lock.m_authPolicy.activity() == lockscreen::SessionActivity::Untracked);
    TEST_CHECK(lock.m_authPolicy.readerAllowed());
    lock.setActivityRefresh([] {});
    TEST_CHECK(lock.m_authPolicy.activity() == lockscreen::SessionActivity::Unknown);
    TEST_CHECK(!lock.m_authPolicy.readerAllowed());
    lock.onSessionActiveChanged(true);
    TEST_CHECK(lock.m_authPolicy.readerAllowed());
    lock.onSessionActiveChanged(std::nullopt);
    lock.setActivityRefresh({});
    TEST_CHECK(lock.m_authPolicy.activity() == lockscreen::SessionActivity::Untracked);
  }

  // The display manager refused, then the policy changed: the next click asks again and goes through.
  static void policyChangedBetweenClicks() {
    ::setenv("XDG_SEAT_PATH", "/org/freedesktop/DisplayManager/Seat0", 1);
    FakeLogind logind({own()});
    FakeDisplayManager dm(
        {"/org/freedesktop/DisplayManager/Seat0"}, Reply::Accept, std::chrono::milliseconds(0), Reply::Deny
    );
    SystemBus bus;
    auto switcher = settledSwitcher(bus);
    Fixture f(bus, *switcher);
    TEST_CHECK(f.lock.requestUserSwitch(std::nullopt) == SwitchUserRequest::Taken);
    TEST_CHECK(drainUntil(bus, [&] { return !f.lock.userSwitchInProgress(); }));
    TEST_CHECK(f.lock.m_status == i18n::tr("lockscreen.switch-user.denied"));
    TEST_CHECK(switcher->available());
    dm.setProbe(Reply::Accept);
    TEST_CHECK(f.lock.requestUserSwitch(std::nullopt) == SwitchUserRequest::Taken);
    TEST_CHECK(drainUntil(bus, [&] { return dm.switched().size() == 1; }));
  }

  // Without logind: an accepted request ends the wait without an error, but the reader stays released
  // (a login screen may be using it) until input reaches the lock screen. No answer reads "could not
  // confirm"; a policy refusal has its own message, and the reader comes back at once.
  // The confirmation asked when a switch timed out gets no answer from logind either: the wait ends
  // with "could not be confirmed", not silently.
  static void unansweredConfirmationIsReported() {
    FakeLogind logind({own()});
    SystemBus bus;
    auto switcher = settledSwitcher(bus);
    Fixture f(bus, *switcher);
    f.lock.m_authPolicy.setActivity(lockscreen::SessionActivity::Unknown);
    f.lock.m_userSwitchResult = UserSwitcher::Result::Accepted;
    f.lock.m_confirmingUserSwitch = true;
    f.lock.onSessionActiveChanged(std::nullopt);
    TEST_CHECK(!f.lock.userSwitchInProgress());
    TEST_CHECK(f.lock.m_statusIsError);
    TEST_CHECK(f.lock.m_status == i18n::tr("lockscreen.switch-user.unconfirmed"));
  }

  // A command that fails while a password typed since is being checked leaves the "authenticating"
  // message alone: the check's outcome speaks for itself.
  static void commandFailureDuringPasswordCheck() {
    FakeLogind logind({own()});
    SystemBus bus;
    auto switcher = settledSwitcher(bus);
    Fixture f(bus, *switcher);
    TEST_CHECK(f.lock.requestUserSwitch(std::string("sleep 0.2; exit 1")) == SwitchUserRequest::Taken);
    f.lock.m_authenticating = true;
    f.lock.m_status = i18n::tr("lockscreen.authenticating");
    f.lock.m_statusIsError = false;
    wait(bus, 700);
    TEST_CHECK(f.lock.m_status == i18n::tr("lockscreen.authenticating"));
    TEST_CHECK(!f.lock.m_statusIsError);
    TEST_CHECK(!f.lock.m_userSwitchTimer.active());
    f.lock.m_authenticating = false;
  }

  static void withoutLogind() {
    ::setenv("XDG_SEAT_PATH", "/org/freedesktop/DisplayManager/Seat0", 1);
    struct Case {
      Reply reply;
      const char* status; // nullptr: no message
      bool readerWaits;
    };
    for (const auto& [reply, status, readerWaits] :
         {Case{Reply::Accept, nullptr, true}, Case{Reply::NoReply, "lockscreen.switch-user.unconfirmed", true},
          Case{Reply::Deny, "lockscreen.switch-user.denied", false}}) {
      FakeDisplayManager dm({"/org/freedesktop/DisplayManager/Seat0"}, reply);
      SystemBus bus;
      auto switcher = settledSwitcher(bus);
      TEST_CHECK(switcher->available());

      WaylandConnection wayland;
      LockScreen lock;
      TEST_CHECK(lock.initialize(wayland, nullptr, nullptr, nullptr, &bus, nullptr));
      lock.setUserSwitcher(switcher.get());
      lock.m_locked = true;
      TEST_CHECK(lock.m_authPolicy.activity() == lockscreen::SessionActivity::Untracked);
      auto& instance = lock.m_instances.emplace_back();
      instance.surface = std::make_unique<LockSurface>(wayland, nullptr);
      instance.surface->m_sleepFrameReady = true;

      lock.requestUserSwitch(std::nullopt);
      TEST_CHECK(drainUntil(bus, [&] { return dm.switched().size() == 1; }));
      settle(bus);
      if (reply == Reply::NoReply) {
        // Nobody answered: the wait lasts as long as with logind, without a message yet.
        TEST_CHECK(lock.userSwitchInProgress());
        TEST_CHECK(!lock.m_statusIsError);
      }
      for (int i = 0; i < 8000 && lock.userSwitchInProgress(); ++i) {
        pump(bus);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      TEST_CHECK(!lock.userSwitchInProgress());
      TEST_CHECK(lock.m_statusIsError == (status != nullptr));
      if (status != nullptr) {
        TEST_CHECK(lock.m_status == i18n::tr(status));
      }
      TEST_CHECK(lock.m_readerWaitsForInput == readerWaits);
      // Typed text says someone is here, even from an input method without a key press.
      lock.handlePasswordEdited("x");
      TEST_CHECK(!lock.m_readerWaitsForInput);

      lock.m_instances.clear();
      lock.m_locked = false;
    }
  }
};

int main() {
  ::setenv("XDG_SESSION_ID", "2", 1);
  seatFromEnvironment();
  invalidSeatPathFailsClosed();
  soleSeatWithoutEnvironment();
  firstAnswerDecidesWhetherToMoveOn();
  refusedProbeAsksNoOneElse();
  withdrawnRequestAsksNoOneElse();
  withdrawnBeforeActivate();
  targetsKeptForTheRequest();
  destroyedWhileLookingUp();
  ownSessionFoundByProcess();
  provisionalSeatGivesWayToOurOwn(false);
  provisionalSeatGivesWayToOurOwn(true);
  onlyAutoKnowsOurSession();
  openLoginScreen();
  commandOverride();
  malformedSoleSeatFails();
  LockScreenUserSwitchTest::run();
  LockScreenUserSwitchTest::withoutLogind();
  LockScreenUserSwitchTest::outputPluggedDuringLookup();
  LockScreenUserSwitchTest::refusals();
  LockScreenUserSwitchTest::refusedKeepsPassword();
  LockScreenUserSwitchTest::lostSeatDropsRequest();
  LockScreenUserSwitchTest::lateCommandFailureStaysWithItsLock();
  LockScreenUserSwitchTest::lookupDeadlineKeptAcrossQueue();
  LockScreenUserSwitchTest::logindAppearingKeepsTheLookup();
  LockScreenUserSwitchTest::cancelledRequestLeavesNoDeadline();
  LockScreenUserSwitchTest::cancelledQueueGivesTheReaderBack();
  LockScreenUserSwitchTest::heldFingerprintMessageGivesWay();
  LockScreenUserSwitchTest::policyChangedBetweenClicks();
  LockScreenUserSwitchTest::activityRefreshWaitsForLogind();
  LockScreenUserSwitchTest::unansweredConfirmationIsReported();
  LockScreenUserSwitchTest::commandFailureDuringPasswordCheck();
  return 0;
}
