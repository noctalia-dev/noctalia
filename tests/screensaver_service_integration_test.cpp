#include "dbus/idle/screensaver_service.h"
#include "dbus/system_bus.h"
#include "tests/test_check.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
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

  const sdbus::ServiceName kLogindBusName{"org.freedesktop.login1"};
  const sdbus::ObjectPath kManagerPath{"/org/freedesktop/login1"};
  const sdbus::ObjectPath kSessionPath{"/org/freedesktop/login1/session/_31"};
  constexpr auto kManagerInterface = "org.freedesktop.login1.Manager";
  constexpr auto kSessionInterface = "org.freedesktop.login1.Session";

  const sdbus::ServiceName kScreenSaverBusName{"org.freedesktop.ScreenSaver"};
  const sdbus::ObjectPath kScreenSaverPath{"/org/freedesktop/ScreenSaver"};
  constexpr auto kScreenSaverInterface = "org.freedesktop.ScreenSaver";

  class FakeLogind {
  public:
    FakeLogind()
        : m_connection(sdbus::createSessionBusConnection(kLogindBusName)),
          m_manager(sdbus::createObject(*m_connection, kManagerPath)),
          m_session(sdbus::createObject(*m_connection, kSessionPath)) {
      m_manager
          ->addVTable(
              sdbus::registerMethod("GetSession")
                  .withInputParamNames("session_id")
                  .withOutputParamNames("object_path")
                  .implementedAs([](const std::string& /*sessionId*/) { return kSessionPath; }),
              sdbus::registerMethod("GetSessionByPID")
                  .withInputParamNames("pid")
                  .withOutputParamNames("object_path")
                  .implementedAs([](std::uint32_t /*pid*/) { return kSessionPath; }),
              sdbus::registerProperty("BlockInhibited").withGetter([] { return std::string{}; })
          )
          .forInterface(kManagerInterface);
      m_session
          ->addVTable(sdbus::registerProperty("LockedHint").withGetter([this] {
            std::scoped_lock lock(m_mutex);
            ++m_lockedHintReads;
            return m_lockedHint;
          }))
          .forInterface(kSessionInterface);
      m_connection->enterEventLoopAsync();
    }

    ~FakeLogind() { m_connection->leaveEventLoop(); }

    FakeLogind(const FakeLogind&) = delete;
    FakeLogind& operator=(const FakeLogind&) = delete;

    void setLockedHint(bool lockedHint, bool emitSignal = true) {
      {
        std::scoped_lock lock(m_mutex);
        m_lockedHint = lockedHint;
      }
      if (emitSignal) {
        m_session->emitPropertiesChangedSignal(
            kSessionInterface, std::vector<sdbus::PropertyName>{sdbus::PropertyName{"LockedHint"}}
        );
      }
    }

    int lockedHintReads() const {
      std::scoped_lock lock(m_mutex);
      return m_lockedHintReads;
    }

  private:
    std::unique_ptr<sdbus::IConnection> m_connection;
    std::unique_ptr<sdbus::IObject> m_manager;
    std::unique_ptr<sdbus::IObject> m_session;
    mutable std::mutex m_mutex;
    bool m_lockedHint = false;
    int m_lockedHintReads = 0;
  };

  class ScreenSaverClient {
  public:
    ScreenSaverClient()
        : m_connection(sdbus::createSessionBusConnection()),
          m_proxy(sdbus::createProxy(*m_connection, kScreenSaverBusName, kScreenSaverPath)) {
      m_proxy->uponSignal("ActiveChanged").onInterface(kScreenSaverInterface).call([this](bool active) {
        std::scoped_lock lock(m_mutex);
        m_signals.push_back(active);
      });
      m_connection->enterEventLoopAsync();
    }

    ~ScreenSaverClient() { m_connection->leaveEventLoop(); }

    ScreenSaverClient(const ScreenSaverClient&) = delete;
    ScreenSaverClient& operator=(const ScreenSaverClient&) = delete;

    void requestActive() {
      {
        std::scoped_lock lock(m_mutex);
        m_reply.reset();
      }
      m_proxy->callMethodAsync("GetActive")
          .onInterface(kScreenSaverInterface)
          .uponReplyInvoke(
              [this](std::optional<sdbus::Error> error, bool active) { // NOLINT(performance-unnecessary-value-param)
                TEST_CHECK(!error.has_value());
                std::scoped_lock lock(m_mutex);
                m_reply = active;
              }
          );
    }

    std::optional<bool> reply() const {
      std::scoped_lock lock(m_mutex);
      return m_reply;
    }

    std::vector<bool> signals() const {
      std::scoped_lock lock(m_mutex);
      return m_signals;
    }

  private:
    std::unique_ptr<sdbus::IConnection> m_connection;
    std::unique_ptr<sdbus::IProxy> m_proxy;
    mutable std::mutex m_mutex;
    std::optional<bool> m_reply;
    std::vector<bool> m_signals;
  };

  template <typename Predicate>
  void drainUntil(SystemBus& systemBus, ScreenSaverService& service, Predicate&& predicate) {
    for (int attempt = 0; attempt < 2000; ++attempt) {
      systemBus.processPendingEvents();
      service.processPendingEvents();
      if (std::invoke(predicate)) {
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    noctalia::test::failCheck("timed out waiting for D-Bus state");
  }

  // The GetActive reply follows any ActiveChanged the service emitted before it, so the client has seen those
  // signals once the reply arrives.
  bool getActive(SystemBus& systemBus, ScreenSaverService& service, ScreenSaverClient& client) {
    client.requestActive();
    drainUntil(systemBus, service, [&] { return client.reply().has_value(); });
    return *client.reply();
  }

  void
  setLockedHintAndWaitForRead(SystemBus& systemBus, ScreenSaverService& service, FakeLogind& logind, bool lockedHint) {
    // Emitting PropertiesChanged reads the property too, so count reads from the service after it.
    logind.setLockedHint(lockedHint);
    const int readsAfterSignal = logind.lockedHintReads();
    drainUntil(systemBus, service, [&] { return logind.lockedHintReads() > readsAfterSignal; });
  }

} // namespace

int main() {
  FakeLogind logind;
  SystemBus systemBus;
  auto service = std::make_unique<ScreenSaverService>(&systemBus);
  TEST_CHECK(service->hasScreenSaverBus());
  ScreenSaverClient client;

  TEST_CHECK(!getActive(systemBus, *service, client));
  TEST_CHECK(client.signals().empty());

  // A locker outside Noctalia sets and clears the session's LockedHint.
  setLockedHintAndWaitForRead(systemBus, *service, logind, true);
  TEST_CHECK(getActive(systemBus, *service, client));
  TEST_CHECK(client.signals() == std::vector<bool>{true});
  setLockedHintAndWaitForRead(systemBus, *service, logind, false);
  TEST_CHECK(!getActive(systemBus, *service, client));
  TEST_CHECK((client.signals() == std::vector<bool>{true, false}));

  // Noctalia's lock screen sets LockedHint as well; each transition is signalled once.
  service->setLockScreenActive(true);
  TEST_CHECK(getActive(systemBus, *service, client));
  TEST_CHECK((client.signals() == std::vector<bool>{true, false, true}));
  setLockedHintAndWaitForRead(systemBus, *service, logind, true);
  TEST_CHECK(getActive(systemBus, *service, client));
  TEST_CHECK(client.signals().size() == 3);
  service->setLockScreenActive(false);
  TEST_CHECK(getActive(systemBus, *service, client));
  TEST_CHECK(client.signals().size() == 3);
  setLockedHintAndWaitForRead(systemBus, *service, logind, false);
  TEST_CHECK(!getActive(systemBus, *service, client));
  TEST_CHECK((client.signals() == std::vector<bool>{true, false, true, false}));

  // Starting while the session is already locked reports it without a signal.
  service.reset();
  logind.setLockedHint(true, false);
  for (int attempt = 0; attempt < 2000 && systemBus.nameHasOwner(std::string{kScreenSaverBusName}); ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  TEST_CHECK(!systemBus.nameHasOwner(std::string{kScreenSaverBusName}));
  service = std::make_unique<ScreenSaverService>(&systemBus);
  TEST_CHECK(service->hasScreenSaverBus());
  TEST_CHECK(getActive(systemBus, *service, client));
  TEST_CHECK(client.signals().size() == 4);

  return 0;
}
