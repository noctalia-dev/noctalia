#include "auth/fingerprint_authenticator.h"
#include "core/timer_manager.h"
#include "dbus/logind/logind_service.h"
#include "dbus/system_bus.h"
#include "i18n/i18n.h"
#include "tests/test_check.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <sdbus-c++/sdbus-c++.h>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

  const sdbus::ServiceName kFprintBusName{"net.reactivated.Fprint"};
  const sdbus::ObjectPath kManagerPath{"/net/reactivated/Fprint/Manager"};
  const sdbus::ObjectPath kDevicePath{"/net/reactivated/Fprint/Device/0"};
  constexpr auto kManagerInterface = "net.reactivated.Fprint.Manager";
  constexpr auto kDeviceInterface = "net.reactivated.Fprint.Device";

  // Mirrors fprintd's claim rules (_fprint_device_check_claimed in fprintd's device.c): one session per
  // device, Claim fails while any session exists, and only the claiming sender may use or release it.
  class FakeFprintd {
  public:
    struct Call {
      std::string method;
      std::string sender;
      bool accepted = false;
    };

    FakeFprintd()
        : m_connection(sdbus::createSessionBusConnection(kFprintBusName)),
          m_manager(sdbus::createObject(*m_connection, kManagerPath)) {
      m_manager->addVTable(
                   sdbus::registerMethod("GetDefaultDevice").implementedAs([] { return kDevicePath; })
      ).forInterface(kManagerInterface);
      m_device = sdbus::createObject(*m_connection, kDevicePath);
      m_device
          ->addVTable(
              sdbus::registerMethod("Claim")
                  .withInputParamNames("username")
                  .implementedAs([this](const std::string& /*username*/) { claim(currentSender()); }),
              sdbus::registerMethod("Release").implementedAs([this] { requireOwner("Release", true); }),
              sdbus::registerMethod("VerifyStart")
                  .withInputParamNames("finger_name")
                  .implementedAs([this](const std::string& /*fingerName*/) { requireOwner("VerifyStart", false); }),
              sdbus::registerMethod("VerifyStop").implementedAs([this] { requireOwner("VerifyStop", false); }),
              sdbus::registerSignal("VerifyStatus").withParameters<std::string, bool>("result", "done")
          )
          .forInterface(kDeviceInterface);
      m_connection->enterEventLoopAsync();
    }

    ~FakeFprintd() { m_connection->leaveEventLoop(); }

    FakeFprintd(const FakeFprintd&) = delete;
    FakeFprintd& operator=(const FakeFprintd&) = delete;

    void emitVerifyStatus(const std::string& result, bool done) {
      m_device->emitSignal("VerifyStatus").onInterface(kDeviceInterface).withArguments(result, done);
    }

    // fprintd unexports the device object when the reader is unplugged.
    void removeDevice() { m_device->unregister(); }

    // fprintd exits or crashes: the name has no owner and nothing activates it on the test bus.
    void dropBusName() { m_connection->releaseName(kFprintBusName); }

    std::string owner() const {
      std::scoped_lock lock(m_mutex);
      return m_claimOwner;
    }

    long calls(const std::string& method, const std::string& sender) const {
      std::scoped_lock lock(m_mutex);
      return std::ranges::count_if(m_log, [&](const Call& c) { return c.method == method && c.sender == sender; });
    }

    long accepted(const std::string& method, const std::string& sender) const {
      std::scoped_lock lock(m_mutex);
      return std::ranges::count_if(m_log, [&](const Call& c) {
        return c.method == method && c.sender == sender && c.accepted;
      });
    }

    std::vector<std::string> acceptedMethods(const std::string& sender) const {
      std::scoped_lock lock(m_mutex);
      std::vector<std::string> out;
      for (const auto& c : m_log) {
        if (c.sender == sender && c.accepted) {
          out.push_back(c.method);
        }
      }
      return out;
    }

  private:
    std::string currentSender() const { return m_device->getCurrentlyProcessedMessage().getSender(); }

    void claim(const std::string& sender) {
      {
        std::scoped_lock lock(m_mutex);
        const bool free = m_claimOwner.empty();
        m_log.push_back({"Claim", sender, free});
        if (free) {
          m_claimOwner = sender;
          return;
        }
      }
      throw sdbus::Error(sdbus::Error::Name{"net.reactivated.Fprint.Error.AlreadyInUse"}, "Device was already claimed");
    }

    void requireOwner(const std::string& method, bool release) {
      sdbus::Error::Name errorName;
      std::string errorMessage;
      const std::string sender = currentSender();
      {
        std::scoped_lock lock(m_mutex);
        if (m_claimOwner.empty()) {
          errorName = sdbus::Error::Name{"net.reactivated.Fprint.Error.ClaimDevice"};
          errorMessage = "Device was not claimed before use";
        } else if (m_claimOwner != sender) {
          errorName = sdbus::Error::Name{"net.reactivated.Fprint.Error.AlreadyInUse"};
          errorMessage = "Device already in use by another user";
        }
        m_log.push_back({method, sender, errorName.empty()});
        if (errorName.empty()) {
          if (release) {
            m_claimOwner.clear();
          }
          return;
        }
      }
      throw sdbus::Error(std::move(errorName), std::move(errorMessage));
    }

    std::unique_ptr<sdbus::IConnection> m_connection;
    std::unique_ptr<sdbus::IObject> m_manager;
    std::unique_ptr<sdbus::IObject> m_device;
    mutable std::mutex m_mutex;
    std::string m_claimOwner;
    std::vector<Call> m_log;
  };

  void pump(SystemBus& bus) {
    bus.processPendingEvents();
    TimerManager::instance().tick();
  }

  template <typename Predicate> void drainUntil(SystemBus& bus, Predicate&& predicate) {
    for (int attempt = 0; attempt < 2000; ++attempt) {
      pump(bus);
      if (std::invoke(predicate)) {
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    noctalia::test::failCheck("timed out waiting for D-Bus state");
  }

  // Pumps for a while, for timers measured in seconds.
  void drainFor(SystemBus& bus, std::chrono::milliseconds duration) {
    const auto deadline = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < deadline) {
      pump(bus);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  template <typename Predicate>
  void drainUntil(SystemBus& bus, Predicate&& predicate, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
      pump(bus);
      if (std::invoke(predicate)) {
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    noctalia::test::failCheck("timed out waiting for D-Bus state");
  }

  // Lets any stray follow-up calls (re-arms, retries) reach the fake before asserting on counts.
  void settle(SystemBus& bus) {
    for (int i = 0; i < 100; ++i) {
      pump(bus);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  void armAndWaitForVerify(FingerprintAuthenticator& auth, SystemBus& bus, FakeFprintd& fake, const std::string& self) {
    const long before = fake.accepted("VerifyStart", self);
    auth.start();
    drainUntil(bus, [&] { return fake.accepted("VerifyStart", self) == before + 1; });
    TEST_CHECK(fake.owner() == self);
  }

  void disconnectedVerifyReleasesClaimOnStop() {
    FakeFprintd fake;
    SystemBus bus;
    FingerprintAuthenticator auth(bus);
    const std::string self = bus.connection().getUniqueName();

    armAndWaitForVerify(auth, bus, fake, self);

    // libfprint reports TOO_HOT (and PROTO/REMOVED) as verify-disconnected; fprintd keeps the claim.
    fake.emitVerifyStatus("verify-disconnected", true);
    drainUntil(bus, [&] { return fake.calls("VerifyStop", self) == 1; });
    settle(bus);
    TEST_CHECK(fake.calls("VerifyStart", self) == 1); // a disconnect still does not re-arm verification
    TEST_CHECK(fake.owner() == self);                 // the claim is held until cleanup, as before

    auth.stop();
    TEST_CHECK(fake.accepted("Release", self) == 1);
    TEST_CHECK(fake.owner().empty());

    // The next attempt from the same long-lived connection must be able to claim again (#4591).
    armAndWaitForVerify(auth, bus, fake, self);
    TEST_CHECK(fake.calls("Claim", self) == 2);
    TEST_CHECK(fake.accepted("Claim", self) == 2);

    auth.stop();
    TEST_CHECK(fake.owner().empty());
  }

  void matchedVerifyReleasesClaimOnStop() {
    FakeFprintd fake;
    SystemBus bus;
    FingerprintAuthenticator auth(bus);
    const std::string self = bus.connection().getUniqueName();
    int authenticated = 0;
    auth.setAuthenticatedCallback([&authenticated] { ++authenticated; });

    armAndWaitForVerify(auth, bus, fake, self);
    fake.emitVerifyStatus("verify-match", true);
    drainUntil(bus, [&] { return authenticated == 1; });

    auth.stop();
    TEST_CHECK(fake.owner().empty());
    const std::vector<std::string> expected{"Claim", "VerifyStart", "VerifyStop", "Release"};
    TEST_CHECK(fake.acceptedMethods(self) == expected);
  }

  void activityRetriesDisconnectOnce() {
    FakeFprintd fake;
    SystemBus bus;
    FingerprintAuthenticator auth(bus);
    const std::string self = bus.connection().getUniqueName();
    armAndWaitForVerify(auth, bus, fake, self);

    auth.retryOnActivity();
    fake.emitVerifyStatus("verify-disconnected", true);
    drainUntil(bus, [&] { return fake.calls("VerifyStop", self) == 1; });
    settle(bus);
    TEST_CHECK(fake.accepted("VerifyStart", self) == 1);
    auth.retryOnActivity();
    auth.retryOnActivity();
    drainUntil(bus, [&] { return fake.accepted("VerifyStart", self) == 2; });
    fake.emitVerifyStatus("verify-disconnected", true);
    drainUntil(bus, [&] { return fake.calls("VerifyStop", self) == 2; });
    auth.retryOnActivity();
    settle(bus);
    TEST_CHECK(fake.accepted("VerifyStart", self) == 2);
    auth.stop();
    auth.retryOnActivity();
    settle(bus);
    TEST_CHECK(fake.owner().empty());
  }

  void activityPreservesMatchRetryLimit() {
    FakeFprintd fake;
    SystemBus bus;
    FingerprintAuthenticator auth(bus);
    const std::string self = bus.connection().getUniqueName();
    bool exhausted = false;
    auth.setStatusCallback([&](const std::string& message, bool) {
      exhausted = message == i18n::tr("auth.fingerprint.too-many-attempts");
    });
    armAndWaitForVerify(auth, bus, fake, self);
    fake.emitVerifyStatus("verify-no-match", true);
    drainUntil(bus, [&] { return fake.accepted("VerifyStart", self) == 2; });
    fake.emitVerifyStatus("verify-disconnected", true);
    drainUntil(bus, [&] { return fake.calls("VerifyStop", self) == 2; });
    settle(bus);
    auth.retryOnActivity();
    drainUntil(bus, [&] { return fake.accepted("VerifyStart", self) == 3; });
    // Three scans per round (pam_fprintd's max-tries): the activity re-arm does not refill them.
    fake.emitVerifyStatus("verify-no-match", true);
    drainUntil(bus, [&] { return fake.accepted("VerifyStart", self) == 4; });
    fake.emitVerifyStatus("verify-no-match", true);
    drainUntil(bus, [&] { return exhausted; });
    auth.retryOnActivity();
    settle(bus);
    TEST_CHECK(fake.accepted("VerifyStart", self) == 4);
  }

  void foreignClaimIsLeftAlone() {
    FakeFprintd fake;
    auto foreign = sdbus::createSessionBusConnection();
    auto foreignDevice = sdbus::createProxy(*foreign, kFprintBusName, kDevicePath);
    foreignDevice->callMethod("Claim").onInterface(kDeviceInterface).withArguments(std::string{});
    const std::string foreignName = foreign->getUniqueName();
    TEST_CHECK(fake.owner() == foreignName);

    SystemBus bus;
    FingerprintAuthenticator auth(bus);
    const std::string self = bus.connection().getUniqueName();

    auth.start();
    drainUntil(bus, [&] { return fake.calls("Claim", self) == 1; });
    settle(bus);
    TEST_CHECK(fake.accepted("Claim", self) == 0);
    TEST_CHECK(fake.calls("VerifyStart", self) == 0);

    auth.stop();
    settle(bus);
    TEST_CHECK(fake.owner() == foreignName);
    TEST_CHECK(fake.accepted("Release", self) == 0);
    TEST_CHECK(fake.calls("Release", self) == 0); // nothing of ours to give back
    TEST_CHECK(fake.calls("Claim", self) == 1);   // no reclaim loop
  }

  void stopAfterDeviceRemovalIsBounded() {
    FakeFprintd fake;
    SystemBus bus;
    FingerprintAuthenticator auth(bus);
    const std::string self = bus.connection().getUniqueName();

    armAndWaitForVerify(auth, bus, fake, self);
    fake.emitVerifyStatus("verify-disconnected", true);
    drainUntil(bus, [&] { return fake.calls("VerifyStop", self) == 1; });
    fake.removeDevice();

    const auto begin = std::chrono::steady_clock::now();
    auth.stop();
    TEST_CHECK(std::chrono::steady_clock::now() - begin < std::chrono::seconds(2));
    TEST_CHECK(fake.calls("Release", self) == 0); // the unexported object never sees the call
  }

  void stopAfterServiceExitIsBounded() {
    FakeFprintd fake;
    SystemBus bus;
    FingerprintAuthenticator auth(bus);
    const std::string self = bus.connection().getUniqueName();

    armAndWaitForVerify(auth, bus, fake, self);
    fake.emitVerifyStatus("verify-disconnected", true);
    drainUntil(bus, [&] { return fake.calls("VerifyStop", self) == 1; });
    fake.dropBusName();

    const auto begin = std::chrono::steady_clock::now();
    auth.stop();
    TEST_CHECK(std::chrono::steady_clock::now() - begin < std::chrono::seconds(2));
  }

  // The lock screen draws its cue from these states: listening, a rejected scan, attempts used up,
  // and a fresh count once verification is armed again (after a wrong password).
  void stateCallbackFollowsTheReader() {
    FakeFprintd fake;
    SystemBus bus;
    FingerprintAuthenticator auth(bus);
    const std::string self = bus.connection().getUniqueName();
    std::vector<FingerprintState> states;
    auth.setStateCallback([&states](FingerprintState state) { states.push_back(state); });

    armAndWaitForVerify(auth, bus, fake, self);
    drainUntil(bus, [&] { return !states.empty() && states.back() == FingerprintState::Ready; });

    states.clear();
    fake.emitVerifyStatus("verify-no-match", true);
    drainUntil(bus, [&] { return fake.accepted("VerifyStart", self) == 2; });
    drainUntil(bus, [&] { return states.size() >= 2; });
    TEST_CHECK(states.front() == FingerprintState::NoMatch);
    TEST_CHECK(states.back() == FingerprintState::Ready);

    fake.emitVerifyStatus("verify-no-match", true);
    drainUntil(bus, [&] { return fake.accepted("VerifyStart", self) == 3; });
    fake.emitVerifyStatus("verify-no-match", true);
    drainUntil(bus, [&] { return !states.empty() && states.back() == FingerprintState::Exhausted; });
    // Out of attempts, the reader goes back to fprintd at once, not when the lock screen stops it.
    drainUntil(bus, [&] { return fake.owner().empty(); });
    TEST_CHECK(fake.accepted("Release", self) == 1);

    // Restarting within the same lock (a wrong password, a VT switch) does not refill the budget.
    auth.stop();
    const long startsBefore = fake.accepted("VerifyStart", self);
    auth.start();
    settle(bus);
    TEST_CHECK(states.back() == FingerprintState::Exhausted);
    TEST_CHECK(fake.accepted("VerifyStart", self) == startsBefore);
    TEST_CHECK(fake.owner().empty());

    // An unusable scan keeps listening and says so.
    auth.beginLock();
    armAndWaitForVerify(auth, bus, fake, self);
    fake.emitVerifyStatus("verify-swipe-too-short", false);
    drainUntil(bus, [&] { return states.back() == FingerprintState::Retry; });

    auth.stop();
    armAndWaitForVerify(auth, bus, fake, self);
    drainUntil(bus, [&] { return states.back() == FingerprintState::Ready; });

    fake.emitVerifyStatus("verify-disconnected", true);
    drainUntil(bus, [&] { return states.back() == FingerprintState::Disconnected; });
    // A match still queued from the verification given up does not unlock.
    bool authenticated = false;
    auth.setAuthenticatedCallback([&authenticated] { authenticated = true; });
    fake.emitVerifyStatus("verify-match", true);
    settle(bus);
    TEST_CHECK(!authenticated);
    auth.stop();
  }

  // Reader errors have their own budget and never look like a rejected finger; guidance that ends the
  // verification starts a new one without counting as a mismatch.
  void deviceErrorsAndGuidanceDoNotSpendMismatches() {
    FakeFprintd fake;
    SystemBus bus;
    FingerprintAuthenticator auth(bus);
    const std::string self = bus.connection().getUniqueName();
    std::vector<FingerprintState> states;
    auth.setStateCallback([&states](FingerprintState state) { states.push_back(state); });

    armAndWaitForVerify(auth, bus, fake, self);
    fake.emitVerifyStatus("verify-unknown-error", true);
    drainUntil(bus, [&] { return fake.accepted("VerifyStart", self) == 2; });
    TEST_CHECK(std::ranges::find(states, FingerprintState::NoMatch) == states.end());
    TEST_CHECK(std::ranges::find(states, FingerprintState::Retry) != states.end());

    fake.emitVerifyStatus("verify-retry-scan", true);
    drainUntil(bus, [&] { return fake.accepted("VerifyStart", self) == 3; });

    // Still three mismatches left.
    for (int starts = 4; starts <= 5; ++starts) {
      fake.emitVerifyStatus("verify-no-match", true);
      drainUntil(bus, [&] { return fake.accepted("VerifyStart", self) == starts; });
    }
    fake.emitVerifyStatus("verify-no-match", true);
    drainUntil(bus, [&] { return states.back() == FingerprintState::Exhausted; });
    auth.stop();
  }

  void foreignClaimReportsUnavailable() {
    FakeFprintd fake;
    auto foreign = sdbus::createSessionBusConnection();
    auto foreignDevice = sdbus::createProxy(*foreign, kFprintBusName, kDevicePath);
    foreignDevice->callMethod("Claim").onInterface(kDeviceInterface).withArguments(std::string{});

    SystemBus bus;
    FingerprintAuthenticator auth(bus);
    std::vector<FingerprintState> states;
    auth.setStateCallback([&states](FingerprintState state) { states.push_back(state); });
    auth.start();
    drainUntil(bus, [&] { return !states.empty(); });
    TEST_CHECK(states.back() == FingerprintState::Unavailable);
    auth.stop();
  }

  // fprintd can grant the reader before we have read its answer to Claim. A stop() in that window
  // must still give it back, or the reader stays ours until the connection closes (AlreadyInUse
  // for the next lock and for any greeter).
  void claimAnsweredAfterStopIsReleased() {
    FakeFprintd fake;
    SystemBus bus;
    FingerprintAuthenticator auth(bus);
    const std::string self = bus.connection().getUniqueName();

    auth.start();
    // The fake answers on its own thread: wait without reading our replies.
    for (int i = 0; i < 2000 && fake.owner() != self; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    TEST_CHECK(fake.owner() == self);
    auth.stop();
    drainUntil(bus, [&] { return fake.owner().empty(); });
    settle(bus);
    TEST_CHECK(fake.calls("Release", self) == 1);
    TEST_CHECK(fake.calls("VerifyStart", self) == 0);

    armAndWaitForVerify(auth, bus, fake, self);
    TEST_CHECK(fake.calls("Claim", self) == 2);
    TEST_CHECK(fake.accepted("Claim", self) == 2);
    auth.stop();
    TEST_CHECK(fake.owner().empty());
  }

  // A start() right behind such a stop() waits for the old Claim's answer instead of being refused.
  void startRightAfterStopWaitsForTheOldClaim() {
    FakeFprintd fake;
    SystemBus bus;
    FingerprintAuthenticator auth(bus);
    const std::string self = bus.connection().getUniqueName();

    auth.start();
    for (int i = 0; i < 2000 && fake.owner() != self; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    auth.stop();
    auth.start();
    drainUntil(bus, [&] { return fake.accepted("VerifyStart", self) == 1; });
    TEST_CHECK(fake.owner() == self);
    TEST_CHECK(fake.accepted("Claim", self) == 2);
    TEST_CHECK(fake.accepted("Release", self) == 1);
    auth.stop();
    TEST_CHECK(fake.owner().empty());
  }

  // Coming back from a greeter, the reader may still be the greeter's for a moment: the Claim is
  // asked again, and the reader is ours once it is free.
  void busyReaderIsClaimedOnceFreed() {
    FakeFprintd fake;
    auto foreign = sdbus::createSessionBusConnection();
    auto foreignDevice = sdbus::createProxy(*foreign, kFprintBusName, kDevicePath);
    foreignDevice->callMethod("Claim").onInterface(kDeviceInterface).withArguments(std::string{});

    SystemBus bus;
    FingerprintAuthenticator auth(bus);
    const std::string self = bus.connection().getUniqueName();
    std::vector<FingerprintState> states;
    auth.setStateCallback([&states](FingerprintState state) { states.push_back(state); });

    auth.start();
    drainUntil(bus, [&] { return fake.calls("Claim", self) == 1; });
    drainUntil(bus, [&] { return !states.empty(); });
    TEST_CHECK(states.back() == FingerprintState::Unavailable);
    foreignDevice->callMethod("Release").onInterface(kDeviceInterface);
    drainUntil(bus, [&] { return fake.accepted("VerifyStart", self) == 1; });
    TEST_CHECK(fake.owner() == self);
    TEST_CHECK(states.back() == FingerprintState::Ready);
    auth.stop();
    TEST_CHECK(fake.owner().empty());
  }

  // The reader stayed someone else's through every busy retry: once freed, local input claims it
  // again before asking to verify, rather than send VerifyStart on the refused claim.
  void readerFreedAfterTheRetriesIsClaimedOnActivity() {
    FakeFprintd fake;
    auto foreign = sdbus::createSessionBusConnection();
    auto foreignDevice = sdbus::createProxy(*foreign, kFprintBusName, kDevicePath);
    foreignDevice->callMethod("Claim").onInterface(kDeviceInterface).withArguments(std::string{});

    SystemBus bus;
    FingerprintAuthenticator auth(bus);
    const std::string self = bus.connection().getUniqueName();

    auth.start();
    // The first Claim and five retries, a second apart.
    drainUntil(bus, [&] { return fake.calls("Claim", self) == 6; }, std::chrono::seconds(10));
    drainFor(bus, std::chrono::milliseconds(1300));
    TEST_CHECK(fake.calls("Claim", self) == 6);
    foreignDevice->callMethod("Release").onInterface(kDeviceInterface);

    auth.retryOnActivity();
    drainUntil(bus, [&] { return fake.accepted("VerifyStart", self) == 1; });
    TEST_CHECK(fake.accepted("Claim", self) == 1);
    TEST_CHECK(fake.calls("VerifyStart", self) == 1);
    TEST_CHECK(fake.owner() == self);
    auth.stop();
    TEST_CHECK(fake.owner().empty());
  }

} // namespace

namespace {

  // Two sessions of the same user; "auto" names the other one, as a user manager may. With
  // `registered` false, logind knows neither yet, until appear() registers ours and says so.
  class FakeLogindSessions {
  public:
    explicit FakeLogindSessions(bool pidKnown, bool registered = true)
        : m_pidKnown(pidKnown), m_registered(registered),
          m_connection(sdbus::createSessionBusConnection(sdbus::ServiceName{"org.freedesktop.login1"})),
          m_manager(sdbus::createObject(*m_connection, sdbus::ObjectPath{"/org/freedesktop/login1"})) {
      const sdbus::ObjectPath own{"/org/freedesktop/login1/session/own"};
      const sdbus::ObjectPath other{"/org/freedesktop/login1/session/other"};
      m_manager
          ->addVTable(
              sdbus::registerMethod("GetSession").implementedAs([this, other](const std::string& id) {
                ++m_autoQueries;
                if (id != "auto" || !m_registered) {
                  throw sdbus::Error(sdbus::Error::Name{"org.freedesktop.login1.NoSuchSession"}, id);
                }
                return sdbus::ObjectPath{other};
              }),
              sdbus::registerMethod("GetSessionByPID").implementedAs([this, own](std::uint32_t /*pid*/) {
                if (!m_pidKnown || !m_registered) {
                  throw sdbus::Error(sdbus::Error::Name{"org.freedesktop.login1.NoSessionForPID"}, "no session");
                }
                return sdbus::ObjectPath{own};
              }),
              sdbus::registerSignal("PrepareForSleep").withParameters<bool>("start"),
              sdbus::registerSignal("SessionNew").withParameters<std::string, sdbus::ObjectPath>("id", "path")
          )
          .forInterface("org.freedesktop.login1.Manager");
      for (const auto& [path, active] : {std::pair{own, true}, std::pair{other, false}}) {
        auto session = sdbus::createObject(*m_connection, path);
        session
            ->addVTable(
                sdbus::registerProperty("Active").withGetter([active] { return active; }),
                sdbus::registerSignal("Lock"), sdbus::registerSignal("Unlock")
            )
            .forInterface("org.freedesktop.login1.Session");
        m_sessions.push_back(std::move(session));
      }
      m_connection->enterEventLoopAsync();
    }

    ~FakeLogindSessions() {
      m_connection->leaveEventLoop();
      m_connection->releaseName(sdbus::ServiceName{"org.freedesktop.login1"});
    }

    FakeLogindSessions(const FakeLogindSessions&) = delete;
    FakeLogindSessions& operator=(const FakeLogindSessions&) = delete;

    int autoQueries() const { return m_autoQueries.load(); }

    void appear() {
      m_pidKnown = true;
      m_registered = true;
      m_manager->emitSignal("SessionNew")
          .onInterface("org.freedesktop.login1.Manager")
          .withArguments(std::string("own"), sdbus::ObjectPath{"/org/freedesktop/login1/session/own"});
    }

  private:
    std::atomic<bool> m_pidKnown;
    std::atomic<bool> m_registered;
    std::atomic<int> m_autoQueries{0};
    std::unique_ptr<sdbus::IConnection> m_connection;
    std::unique_ptr<sdbus::IObject> m_manager;
    std::vector<std::unique_ptr<sdbus::IObject>> m_sessions;
  };

  // The reader follows our own process's session: looked up by PID before "auto", which may name
  // another session of the same user. "auto" still covers a shell outside any session scope.
  void sessionLookupPrefersOwnProcess(bool pidKnown) {
    ::unsetenv("XDG_SESSION_ID");
    FakeLogindSessions logind(pidKnown);
    SystemBus bus;
    LogindService service(bus);
    std::optional<std::optional<bool>> active;
    service.setActiveCallback([&active](std::optional<bool> value) { active = value; });
    service.setSessionLockIntegrationEnabled(true);
    service.refreshActive();
    drainUntil(bus, [&] { return active.has_value(); });
    // Ours is active; the other one is not.
    TEST_CHECK(*active == std::optional<bool>(pidKnown));
    TEST_CHECK(logind.autoQueries() == (pidKnown ? 0 : 1));
  }

  // Our session registered only after we first looked: the reader waits (activity unknown), and the
  // SessionNew that follows is enough to find it, without waiting for the throttled retry.
  void sessionRegisteredLaterIsFound() {
    ::unsetenv("XDG_SESSION_ID");
    FakeLogindSessions logind(true, false);
    SystemBus bus;
    LogindService service(bus);
    std::vector<std::optional<bool>> answers;
    service.setActiveCallback([&answers](std::optional<bool> value) { answers.push_back(value); });
    service.setSessionLockIntegrationEnabled(true);
    service.refreshActive();
    drainUntil(bus, [&] { return !answers.empty(); });
    TEST_CHECK(answers.back() == std::nullopt);
    logind.appear();
    drainUntil(bus, [&] { return answers.back() == std::optional<bool>(true); });
  }

  // A session found only through "auto" is provisional: once ours registers (SessionNew), the monitor
  // follows it, and answers come from it.
  void autoSessionGivesWayToOurOwn() {
    ::unsetenv("XDG_SESSION_ID");
    FakeLogindSessions logind(false);
    SystemBus bus;
    LogindService service(bus);
    std::vector<std::optional<bool>> answers;
    service.setActiveCallback([&answers](std::optional<bool> value) { answers.push_back(value); });
    service.setSessionLockIntegrationEnabled(true);
    drainUntil(bus, [&] { return !answers.empty(); });
    TEST_CHECK(answers.back() == std::optional<bool>(false));
    logind.appear();
    drainUntil(bus, [&] { return answers.back() == std::optional<bool>(true); });
    answers.clear();
    service.refreshActive();
    drainUntil(bus, [&] { return !answers.empty(); });
    TEST_CHECK(answers.back() == std::optional<bool>(true));
  }

} // namespace

int main() {
  disconnectedVerifyReleasesClaimOnStop();
  matchedVerifyReleasesClaimOnStop();
  activityRetriesDisconnectOnce();
  activityPreservesMatchRetryLimit();
  foreignClaimIsLeftAlone();
  stopAfterDeviceRemovalIsBounded();
  stopAfterServiceExitIsBounded();
  stateCallbackFollowsTheReader();
  foreignClaimReportsUnavailable();
  deviceErrorsAndGuidanceDoNotSpendMismatches();
  sessionLookupPrefersOwnProcess(true);
  sessionLookupPrefersOwnProcess(false);
  sessionRegisteredLaterIsFound();
  claimAnsweredAfterStopIsReleased();
  startRightAfterStopWaitsForTheOldClaim();
  busyReaderIsClaimedOnceFreed();
  readerFreedAfterTheRetriesIsClaimedOnActivity();
  autoSessionGivesWayToOurOwn();
  return 0;
}
