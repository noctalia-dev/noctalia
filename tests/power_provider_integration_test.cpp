#include "dbus/power/power_profiles_service.h"
#include "dbus/system_bus.h"
#include "tests/test_check.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <sdbus-c++/sdbus-c++.h>
#include <string>
#include <thread>
#include <vector>

namespace {
  constexpr auto kInterface = "com.redhat.tuned.control";
  using Profile = sdbus::Struct<std::string, std::string>;
  using Result = sdbus::Struct<bool, std::string>;

  class FakeTuned {
  public:
    FakeTuned() {
      m_object
          ->addVTable(
              sdbus::registerMethod("profiles2").implementedAs([] {
                return std::vector<Profile>{
                    Profile{"eco", "Quiet"}, Profile{"studio", "Low latency"}, Profile{"custom", "Custom"},
                    Profile{"denied", "Locked"}
                };
              }),
              sdbus::registerMethod("active_profile").implementedAs([this] { return m_ids[m_index.load()]; }),
              sdbus::registerMethod("switch_profile").implementedAs([this](const std::string& id) {
                if (id == "denied") {
                  return Result{false, "denied"};
                }
                m_index = id == "studio" ? 1U : id == "custom" ? 2U : 0U;
                return Result{true, ""};
              }),
              sdbus::registerSignal("profile_changed")
                  .withParameters<std::string, bool, std::string>("id", "success", "error")
          )
          .forInterface(kInterface);
      m_bus->enterEventLoopAsync();
    }

    ~FakeTuned() { m_bus->leaveEventLoop(); }

    void externalChange() {
      m_index = 1;
      m_object->emitSignal("profile_changed").onInterface(kInterface).withArguments(m_ids[1], true, std::string{});
    }

  private:
    const std::vector<std::string> m_ids{"eco", "studio", "custom"};
    std::atomic<std::size_t> m_index{0};
    std::unique_ptr<sdbus::IConnection> m_bus =
        sdbus::createSessionBusConnection(sdbus::ServiceName{"com.redhat.tuned"});
    std::unique_ptr<sdbus::IObject> m_object = sdbus::createObject(*m_bus, sdbus::ObjectPath{"/Tuned"});
  };

  template <typename Predicate> void drain(SystemBus& bus, Predicate ready) {
    for (int attempt = 0; attempt < 3000; ++attempt) {
      bus.processPendingEvents();
      if (ready()) {
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    noctalia::test::failCheck("timed out waiting for power provider state");
  }
} // namespace

int main() {
  auto fake = std::make_unique<FakeTuned>();
  SystemBus bus;
  PowerProfilesService service(bus);
  PowerProfilesChangeOrigin origin = PowerProfilesChangeOrigin::External;
  service.setChangeCallback([&](const PowerProfilesState&, PowerProfilesChangeOrigin source) { origin = source; });
  PowerProfileConfig config;
  config.backend = "auto";
  service.configure(config);
  drain(bus, [&] { return service.activeProfile() == "eco"; });
  TEST_CHECK(service.state().backend == "tuned");
  TEST_CHECK(service.presentation("studio").description == "Low latency");
  TEST_CHECK(!service.setActiveProfile("removed"));
  TEST_CHECK(service.cycleActiveProfile());
  TEST_CHECK(service.cycleActiveProfile());
  drain(bus, [&] { return service.activeProfile() == "custom"; });
  TEST_CHECK(origin == PowerProfilesChangeOrigin::Noctalia);
  fake->externalChange();
  drain(bus, [&] { return service.activeProfile() == "studio"; });
  TEST_CHECK(origin == PowerProfilesChangeOrigin::External);
  TEST_CHECK(service.setActiveProfile("denied"));
  drain(bus, [&] { return service.state().error == "denied"; });
  TEST_CHECK(service.activeProfile() == "studio");
  config.tuned.push_back({.id = "studio", .label = "Recording", .visible = false});
  service.configure(config);
  TEST_CHECK(service.presentation("studio").label == "Recording");
  TEST_CHECK(service.visibleProfiles().size() == 3);
  fake.reset();
  drain(bus, [&] { return service.profiles().empty(); });
  fake = std::make_unique<FakeTuned>();
  drain(bus, [&] { return service.activeProfile() == "eco"; });
  config.backend = "ppd";
  service.configure(config);
  drain(bus, [&] { return service.hasStateSnapshot(); });
  TEST_CHECK(service.state().backend.empty());
  TEST_CHECK(service.profiles().empty());
}
