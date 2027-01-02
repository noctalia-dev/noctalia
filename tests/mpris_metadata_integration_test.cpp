#include "dbus/mpris/mpris_service.h"
#include "dbus/session_bus.h"
#include "tests/test_check.h"

#include <chrono>
#include <map>
#include <sdbus-c++/sdbus-c++.h>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace {
  const sdbus::ServiceName kPlayerBusName{"org.mpris.MediaPlayer2.test"};
  const sdbus::ObjectPath kPlayerPath{"/org/mpris/MediaPlayer2"};
} // namespace

int main() {
  SessionBus bus;
  MprisService service(bus);

  auto player = sdbus::createSessionBusConnection();
  auto object = sdbus::createObject(*player, kPlayerPath);
  object->addVTable(
            sdbus::registerProperty("Identity").withGetter([] { return std::string{"Test player"}; })
  ).forInterface("org.mpris.MediaPlayer2");
  object
      ->addVTable(
          sdbus::registerProperty("PlaybackStatus").withGetter([] { return std::string{"Playing"}; }),
          sdbus::registerProperty("Metadata").withGetter([] {
            return std::map<std::string, sdbus::Variant>{
                {"xesam:title", sdbus::Variant{std::string{"First line\n\n\"Third line\"\r\n"}}},
                {"xesam:artist", sdbus::Variant{std::vector<std::string>{"Some\nartist", "\n", "Other"}}},
                {"xesam:album", sdbus::Variant{std::string{"Some\r\nalbum"}}},
            };
          })
      )
      .forInterface("org.mpris.MediaPlayer2.Player");
  player->enterEventLoopAsync();
  player->requestName(kPlayerBusName);

  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (service.players().empty() && std::chrono::steady_clock::now() < deadline) {
    bus.processPendingEvents();
    std::this_thread::sleep_for(1ms);
  }

  const auto active = service.activePlayer();
  TEST_CHECK(active.has_value());
  TEST_CHECK(active->title == "First line \"Third line\"");
  TEST_CHECK(active->artists == std::vector<std::string>{"Some artist", "Other"});
  TEST_CHECK(active->album == "Some album");

  return 0;
}
