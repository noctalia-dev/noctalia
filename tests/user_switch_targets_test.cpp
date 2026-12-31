#include "dbus/logind/user_switcher.h"
#include "tests/test_check.h"

#include <string>
#include <utility>

namespace {

  user_switch::LogindSession session(const std::string& id, std::string sessionClass, std::string seat = "seat0") {
    return user_switch::LogindSession{
        .id = id,
        .seat = std::move(seat),
        .objectPath = "/org/freedesktop/login1/session/_3" + id,
        .sessionClass = std::move(sessionClass),
        .state = "online",
    };
  }

} // namespace

int main() {
  auto own = session("2", "user");
  own.state = "active";

  // A login screen already running on another VT is the one to switch to.
  const auto greeter = session("c1", "greeter");
  const auto found = user_switch::findLoginScreen({own, greeter}, "2", "seat0");
  TEST_CHECK(found.has_value());
  TEST_CHECK(found.has_value() && found->sessionId == "c1" && found->objectPath == greeter.objectPath);

  // The first one in logind's order.
  const auto second = session("c2", "greeter");
  TEST_CHECK(user_switch::findLoginScreen({own, greeter, second}, "2", "seat0")->sessionId == "c1");

  // Never another user's session, locked or not: that would show who else is logged in.
  TEST_CHECK(!user_switch::findLoginScreen({own, session("3", "user"), session("4", "user")}, "2", "seat0"));

  // Lock screens and background sessions, closing, remote, other-seat and seatless sessions are skipped.
  auto closing = session("c3", "greeter");
  closing.state = "closing";
  auto remote = session("c4", "greeter");
  remote.remote = true;
  TEST_CHECK(!user_switch::findLoginScreen(
      {own, session("8", "lock-screen"), session("9", "background"), closing, remote, session("c5", "greeter", "seat1"),
       session("c6", "greeter", "")},
      "2", "seat0"
  ));

  // Without a seat of our own (e.g. a nested session) there is nowhere to switch; our own session never
  // counts, whatever its class.
  TEST_CHECK(!user_switch::findLoginScreen({own, greeter}, "2", ""));
  TEST_CHECK(!user_switch::findLoginScreen({greeter}, "c1", "seat0"));

  // XDG_SEAT_PATH only names a DisplayManager seat object.
  TEST_CHECK(user_switch::normalizeDisplayManagerSeatPath("/org/freedesktop/DisplayManager/Seat0").has_value());
  TEST_CHECK(user_switch::normalizeDisplayManagerSeatPath("/org/freedesktop/DisplayManager/Seat0/Sub").has_value());
  TEST_CHECK(!user_switch::normalizeDisplayManagerSeatPath("").has_value());
  TEST_CHECK(!user_switch::normalizeDisplayManagerSeatPath("/org/freedesktop/DisplayManager/").has_value());
  TEST_CHECK(!user_switch::normalizeDisplayManagerSeatPath("/org/freedesktop/DisplayManager/Seat0/").has_value());
  TEST_CHECK(!user_switch::normalizeDisplayManagerSeatPath("/org/freedesktop/login1/seat/seat0").has_value());
  TEST_CHECK(!user_switch::normalizeDisplayManagerSeatPath("/org/freedesktop/DisplayManager//Seat0").has_value());
  TEST_CHECK(!user_switch::normalizeDisplayManagerSeatPath("/org/freedesktop/DisplayManager/Seat0//x").has_value());
  TEST_CHECK(!user_switch::normalizeDisplayManagerSeatPath("/org/freedesktop/DisplayManager/Seat-0").has_value());

  return 0;
}
