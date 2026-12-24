#include "shell/wallpaper/wallpaper_automation_timer.h"
#include "tests/test_check.h"

#include <chrono>
#include <optional>

namespace {

  using wallpaper::AutomationTimer;
  using namespace std::chrono_literals;

  constexpr std::chrono::seconds kInterval{30};

  // A fixed origin keeps every case deterministic; the timer only ever compares points.
  constexpr AutomationTimer::TimePoint kT0{std::chrono::hours{1000}};

  bool remainingEquals(
      const AutomationTimer& timer, std::chrono::seconds interval, AutomationTimer::TimePoint now,
      AutomationTimer::Duration expected
  ) {
    const auto remaining = timer.remaining(interval, now);
    return remaining.has_value() && *remaining == expected;
  }

  void testUnarmed() {
    AutomationTimer timer;
    TEST_CHECK(!timer.armed());
    TEST_CHECK(!timer.paused());
    TEST_CHECK(remainingEquals(timer, kInterval, kT0, AutomationTimer::Duration::zero()));
    TEST_CHECK(timer.isDue(kInterval, kT0));
    TEST_CHECK(timer.elapsed(kT0 + 1h) == AutomationTimer::Duration::zero());

    timer.setPaused(true, kT0);
    TEST_CHECK(timer.paused());
    TEST_CHECK(!timer.remaining(kInterval, kT0).has_value());
    TEST_CHECK(!timer.isDue(kInterval, kT0));

    // Resuming while unarmed stays due on the next tick.
    timer.setPaused(false, kT0 + 10s);
    TEST_CHECK(timer.isDue(kInterval, kT0 + 10s));
    TEST_CHECK(remainingEquals(timer, kInterval, kT0 + 10s, AutomationTimer::Duration::zero()));
  }

  void testNormalInterval() {
    AutomationTimer timer;
    timer.markSwitched(kT0);
    TEST_CHECK(timer.armed());
    TEST_CHECK(remainingEquals(timer, kInterval, kT0, kInterval));
    TEST_CHECK(!timer.isDue(kInterval, kT0));

    TEST_CHECK(remainingEquals(timer, kInterval, kT0 + 10s, 20s));
    TEST_CHECK(!timer.isDue(kInterval, kT0 + 10s));

    TEST_CHECK(remainingEquals(timer, kInterval, kT0 + 30s, AutomationTimer::Duration::zero()));
    TEST_CHECK(timer.isDue(kInterval, kT0 + 30s));

    // Overdue clamps at zero rather than going negative.
    TEST_CHECK(remainingEquals(timer, kInterval, kT0 + 1h, AutomationTimer::Duration::zero()));

    // A time point before the cycle started counts as no time at all.
    TEST_CHECK(timer.elapsed(kT0 - 5s) == AutomationTimer::Duration::zero());
  }

  void testPauseLongerThanInterval() {
    AutomationTimer timer;
    timer.markSwitched(kT0);
    timer.setPaused(true, kT0 + 10s);
    TEST_CHECK(timer.paused());
    TEST_CHECK(!timer.isDue(kInterval, kT0 + 10s + 2h));
    TEST_CHECK(!timer.remaining(kInterval, kT0 + 10s + 2h).has_value());
    TEST_CHECK(timer.elapsed(kT0 + 10s + 2h) == 10s);

    const auto resume = kT0 + 10s + 7200s;
    timer.setPaused(false, resume);
    TEST_CHECK(!timer.paused());
    TEST_CHECK(!timer.isDue(kInterval, resume));
    TEST_CHECK(remainingEquals(timer, kInterval, resume, 20s));
    TEST_CHECK(!timer.isDue(kInterval, resume + 19s));
    TEST_CHECK(remainingEquals(timer, kInterval, resume + 19s, 1s));
    TEST_CHECK(timer.isDue(kInterval, resume + 20s));
  }

  void testMultiplePauseCycles() {
    AutomationTimer timer;
    timer.markSwitched(kT0);

    // 5s running, then a pause with redundant pause calls inside it.
    timer.setPaused(true, kT0 + 5s);
    timer.setPaused(true, kT0 + 50s);
    TEST_CHECK(timer.elapsed(kT0 + 60s) == 5s);
    timer.setPaused(false, kT0 + 100s);
    // A redundant resume must not restart the running slice.
    timer.setPaused(false, kT0 + 103s);
    TEST_CHECK(timer.elapsed(kT0 + 103s) == 8s);

    // Sub-second slices accumulate exactly.
    auto now = kT0 + 103s;
    for (int i = 0; i < 10; ++i) {
      now += 250ms;
      timer.setPaused(true, now);
      now += 1h;
      timer.setPaused(false, now);
    }
    // 8s + 10 × 250ms = 10.5s of active time.
    TEST_CHECK(timer.elapsed(now) == 10500ms);
    TEST_CHECK(remainingEquals(timer, kInterval, now, 19500ms));
    TEST_CHECK(!timer.isDue(kInterval, now + 19499ms));
    TEST_CHECK(timer.isDue(kInterval, now + 19500ms));
  }

  void testManualSwitchWhilePaused() {
    AutomationTimer timer;
    timer.markSwitched(kT0);
    timer.setPaused(true, kT0 + 25s);
    TEST_CHECK(timer.elapsed(kT0 + 25s) == 25s);

    timer.markSwitched(kT0 + 40s);
    TEST_CHECK(timer.paused());
    TEST_CHECK(timer.elapsed(kT0 + 100s) == AutomationTimer::Duration::zero());
    TEST_CHECK(!timer.remaining(kInterval, kT0 + 100s).has_value());
    TEST_CHECK(!timer.isDue(kInterval, kT0 + 100s));

    const auto resume = kT0 + 200s;
    timer.setPaused(false, resume);
    TEST_CHECK(remainingEquals(timer, kInterval, resume, kInterval));
    TEST_CHECK(!timer.isDue(kInterval, resume + 29s));
    TEST_CHECK(timer.isDue(kInterval, resume + 30s));
  }

  void testIntervalChangedWhilePaused() {
    AutomationTimer timer;
    timer.markSwitched(kT0);
    timer.setPaused(true, kT0 + 20s);

    const auto resume = kT0 + 1h;
    timer.setPaused(false, resume);
    // Lengthened: the 20s already spent still counts.
    TEST_CHECK(remainingEquals(timer, 60s, resume, 40s));
    TEST_CHECK(!timer.isDue(60s, resume));
    // Shortened below the time already spent: due immediately.
    TEST_CHECK(remainingEquals(timer, 10s, resume, AutomationTimer::Duration::zero()));
    TEST_CHECK(timer.isDue(10s, resume));
    // A negative interval is treated as zero.
    TEST_CHECK(remainingEquals(timer, -5s, resume, AutomationTimer::Duration::zero()));
    TEST_CHECK(timer.isDue(-5s, resume));
  }

  void testResetWhilePaused() {
    AutomationTimer timer;
    timer.markSwitched(kT0);
    timer.setPaused(true, kT0 + 10s);
    timer.reset();
    TEST_CHECK(!timer.armed());
    TEST_CHECK(timer.paused());
    TEST_CHECK(timer.elapsed(kT0 + 20s) == AutomationTimer::Duration::zero());
    TEST_CHECK(!timer.isDue(kInterval, kT0 + 20s));

    timer.setPaused(false, kT0 + 30s);
    TEST_CHECK(timer.isDue(kInterval, kT0 + 30s));

    // A fresh cycle after the reset counts from the switch.
    timer.markSwitched(kT0 + 31s);
    TEST_CHECK(remainingEquals(timer, kInterval, kT0 + 41s, 20s));
  }

} // namespace

int main() {
  testUnarmed();
  testNormalInterval();
  testPauseLongerThanInterval();
  testMultiplePauseCycles();
  testManualSwitchWhilePaused();
  testIntervalChangedWhilePaused();
  testResetWhilePaused();
  return 0;
}
