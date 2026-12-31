#include "dbus/logind/logind_service.h"
#include "dbus/system_bus.h"
#include "tests/test_check.h"

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <sdbus-c++/sdbus-c++.h>
#include <spawn.h>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace std::chrono_literals;

namespace {
  constexpr auto kManagerInterface = "org.freedesktop.login1.Manager";

  void waitUntil(const std::function<bool()>& ready) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!ready() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(1ms);
    }
    TEST_CHECK(ready());
  }

  class BusDaemon {
  public:
    explicit BusDaemon(const std::filesystem::path& socket) {
      std::string address = "--address=unix:path=" + socket.string();
      char program[] = "dbus-daemon";
      char session[] = "--session";
      char foreground[] = "--nofork";
      char* args[] = {program, session, foreground, address.data(), nullptr};
      TEST_CHECK(::posix_spawnp(&m_pid, program, nullptr, nullptr, args, environ) == 0);
      waitUntil([&socket] { return std::filesystem::exists(socket); });
    }
    ~BusDaemon() {
      ::kill(m_pid, SIGKILL);
      ::waitpid(m_pid, nullptr, 0);
    }
    BusDaemon(const BusDaemon&) = delete;
    BusDaemon& operator=(const BusDaemon&) = delete;

  private:
    pid_t m_pid = -1;
  };

  class FakeLogind {
  public:
    explicit FakeLogind(bool preparingForSleep = false)
        : m_connection(sdbus::createSystemBusConnection(sdbus::ServiceName{"org.freedesktop.login1"})) {
      m_manager = sdbus::createObject(*m_connection, sdbus::ObjectPath{"/org/freedesktop/login1"});
      m_manager
          ->addVTable(
              sdbus::registerSignal("PrepareForSleep").withParameters<bool>(),
              sdbus::registerProperty("PreparingForSleep").withGetter([preparingForSleep] { return preparingForSleep; })
          )
          .forInterface(kManagerInterface);
      m_connection->enterEventLoopAsync();
    }
    void prepareForSleep(bool sleeping) {
      m_manager->emitSignal("PrepareForSleep").onInterface(kManagerInterface).withArguments(sleeping);
    }

  private:
    std::unique_ptr<sdbus::IConnection> m_connection;
    std::unique_ptr<sdbus::IObject> m_manager;
  };
} // namespace

int main() {
  std::string directory = (std::filesystem::temp_directory_path() / "noctalia-bus-XXXXXX").string();
  TEST_CHECK(::mkdtemp(directory.data()) != nullptr);
  const auto socket = std::filesystem::path(directory) / "bus";
  ::setenv("DBUS_SYSTEM_BUS_ADDRESS", ("unix:path=" + socket.string()).c_str(), 1);

  auto daemon = std::make_unique<BusDaemon>(socket);
  auto logind = std::make_unique<FakeLogind>();
  SystemBus bus;
  int disconnects = 0;
  bus.setDisconnectedCallback([&disconnects] { ++disconnects; });
  LogindService service(bus);
  std::vector<bool> sleepEvents;
  service.setPrepareForSleepCallback([&sleepEvents](bool sleeping) { sleepEvents.push_back(sleeping); });
  const auto pumpUntil = [&bus](const std::function<bool()>& ready) {
    waitUntil([&] {
      if (bus.connected()) {
        (void)bus.getPollData();
        bus.processPendingEvents();
      }
      return ready();
    });
  };

  logind->prepareForSleep(true);
  pumpUntil([&sleepEvents] { return sleepEvents == std::vector{true}; });

  logind.reset();
  daemon.reset();
  pumpUntil([&bus] { return !bus.connected(); });
  TEST_CHECK(disconnects == 1);
  bus.processPendingEvents();
  TEST_CHECK(disconnects == 1);
  TEST_CHECK(!service.acquireSleepDelayInhibit());

  bool refused = false;
  try {
    bus.reconnect();
  } catch (const sdbus::Error&) {
    refused = true;
  }
  TEST_CHECK(refused);
  TEST_CHECK(!bus.connected());

  std::filesystem::remove(socket);
  daemon = std::make_unique<BusDaemon>(socket);
  logind = std::make_unique<FakeLogind>();
  bus.reconnect();
  service.reconnectBus();
  bus.releaseClosedConnections();
  TEST_CHECK(bus.connected());
  TEST_CHECK((sleepEvents == std::vector{true, false}));

  logind->prepareForSleep(true);
  pumpUntil([&sleepEvents] { return sleepEvents == std::vector{true, false, true}; });

  logind->prepareForSleep(false);
  pumpUntil([&sleepEvents] { return sleepEvents.size() == 4; });
  logind.reset();
  daemon.reset();
  pumpUntil([&bus] { return !bus.connected(); });
  TEST_CHECK(disconnects == 2);
  std::filesystem::remove(socket);
  daemon = std::make_unique<BusDaemon>(socket);
  logind = std::make_unique<FakeLogind>(true);
  bus.reconnect();
  service.reconnectBus();
  bus.releaseClosedConnections();
  TEST_CHECK((sleepEvents == std::vector{true, false, true, false, true}));

  logind.reset();
  daemon.reset();
  std::filesystem::remove_all(directory);
  return 0;
}
