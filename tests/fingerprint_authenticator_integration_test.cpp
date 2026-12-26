#include "auth/fingerprint_authenticator.h"
#include "core/timer_manager.h"
#include "dbus/system_bus.h"
#include "i18n/i18n.h"
#include "tests/test_check.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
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

  class FakeLogind {
  public:
    FakeLogind()
        : m_connection(sdbus::createSessionBusConnection(sdbus::ServiceName{"org.freedesktop.login1"})),
          m_manager(sdbus::createObject(*m_connection, sdbus::ObjectPath{"/org/freedesktop/login1"})) {
      m_manager->addVTable(sdbus::registerSignal("PrepareForSleep").withParameters<bool>("start"))
          .forInterface("org.freedesktop.login1.Manager");
      m_connection->enterEventLoopAsync();
    }

    ~FakeLogind() { m_connection->leaveEventLoop(); }

    FakeLogind(const FakeLogind&) = delete;
    FakeLogind& operator=(const FakeLogind&) = delete;

    void emitPrepareForSleep(bool start) {
      m_manager->emitSignal("PrepareForSleep").onInterface("org.freedesktop.login1.Manager").withArguments(start);
    }

  private:
    std::unique_ptr<sdbus::IConnection> m_connection;
    std::unique_ptr<sdbus::IObject> m_manager;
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

  // Lets any stray follow-up calls (re-arms, retries) reach the fake before asserting on counts.
  void settle(SystemBus& bus) {
    for (int i = 0; i < 100; ++i) {
      pump(bus);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  // Outlasts the authenticator's 250 ms re-arm delay, so a pending retry has reached the fake.
  void settlePastRetryDelay(SystemBus& bus) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(600);
    while (std::chrono::steady_clock::now() < end) {
      pump(bus);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  void failVerifyUntilLimit(SystemBus& bus, FakeFprintd& fake, const std::string& self) {
    const long started = fake.accepted("VerifyStart", self);
    for (long attempt = 1; attempt < 3; ++attempt) {
      fake.emitVerifyStatus("verify-no-match", true);
      drainUntil(bus, [&] { return fake.accepted("VerifyStart", self) == started + attempt; });
    }
    const long stopped = fake.calls("VerifyStop", self);
    fake.emitVerifyStatus("verify-no-match", true);
    drainUntil(bus, [&] { return fake.calls("VerifyStop", self) == stopped + 1; });
    settlePastRetryDelay(bus);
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
    TEST_CHECK(fake.calls("Claim", self) == 1); // no reclaim loop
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

  void noMatchStopsAfterThreeAttempts() {
    FakeFprintd fake;
    SystemBus bus;
    FingerprintAuthenticator auth(bus);
    const std::string self = bus.connection().getUniqueName();

    armAndWaitForVerify(auth, bus, fake, self);
    failVerifyUntilLimit(bus, fake, self);
    TEST_CHECK(fake.accepted("VerifyStart", self) == 3); // three tries, no fourth re-arm

    auth.stop();
    TEST_CHECK(fake.owner().empty());
  }

  void restartKeepsAttemptLimitUntilReset() {
    FakeFprintd fake;
    SystemBus bus;
    FingerprintAuthenticator auth(bus);
    const std::string self = bus.connection().getUniqueName();

    armAndWaitForVerify(auth, bus, fake, self);
    failVerifyUntilLimit(bus, fake, self);

    // A wrong password stops and restarts fingerprint auth; the used-up tries stay used up.
    auth.stop();
    auth.start();
    settlePastRetryDelay(bus);
    TEST_CHECK(fake.calls("Claim", self) == 1);
    TEST_CHECK(fake.accepted("VerifyStart", self) == 3);

    // The next lock starts with a fresh set of tries.
    auth.stop();
    auth.resetAttempts();
    armAndWaitForVerify(auth, bus, fake, self);
    TEST_CHECK(fake.accepted("VerifyStart", self) == 4);

    auth.stop();
  }

  void resumeKeepsAttemptLimit() {
    FakeFprintd fake;
    FakeLogind logind;
    SystemBus bus;
    FingerprintAuthenticator auth(bus);
    const std::string self = bus.connection().getUniqueName();

    armAndWaitForVerify(auth, bus, fake, self);
    failVerifyUntilLimit(bus, fake, self);

    // Suspending and resuming while locked must not bring back a used-up fingerprint.
    logind.emitPrepareForSleep(true);
    settle(bus);
    logind.emitPrepareForSleep(false);
    settlePastRetryDelay(bus);
    TEST_CHECK(fake.accepted("VerifyStart", self) == 3);

    auth.stop();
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
  noMatchStopsAfterThreeAttempts();
  restartKeepsAttemptLimitUntilReset();
  resumeKeepsAttemptLimit();
  return 0;
}
