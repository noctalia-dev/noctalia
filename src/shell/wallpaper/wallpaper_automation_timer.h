#pragma once

#include <algorithm>
#include <chrono>
#include <optional>

namespace wallpaper {

  // Tracks how much of the rotation interval has elapsed while automation was allowed to run.
  // Pausing (lock screen, fullscreen) freezes the countdown instead of letting it age against the
  // wall clock, so resuming continues with the time that was left. Built on steady_clock, which
  // ignores wall-clock jumps and does not advance while the system is suspended.
  class AutomationTimer {
  public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    using Duration = Clock::duration;

    // Forgets the current cycle, so the next tick is due again. The pause state is kept: disabling
    // and re-enabling wallpaper while locked must not resume the countdown.
    void reset() {
      m_armed = false;
      m_elapsed = Duration::zero();
      m_runningSince.reset();
    }

    // Starts a fresh interval, as after any wallpaper change. A change made while paused starts the
    // interval frozen, so it begins counting once the pause clears.
    void markSwitched(TimePoint now) {
      m_armed = true;
      m_elapsed = Duration::zero();
      m_runningSince = m_paused ? std::nullopt : std::optional<TimePoint>{now};
    }

    void setPaused(bool paused, TimePoint now) {
      if (paused == m_paused) {
        return;
      }
      if (paused) {
        if (m_armed && m_runningSince.has_value()) {
          m_elapsed += runningSlice(now);
          m_runningSince.reset();
        }
        m_paused = true;
        return;
      }
      m_paused = false;
      if (m_armed) {
        m_runningSince = now;
      }
    }

    // Active time spent in the current interval.
    Duration elapsed(TimePoint now) const {
      if (!m_armed) {
        return Duration::zero();
      }
      return m_elapsed + runningSlice(now);
    }

    // Time left until the next switch, or nullopt while paused. Zero when the switch is due.
    std::optional<Duration> remaining(std::chrono::seconds interval, TimePoint now) const {
      if (m_paused) {
        return std::nullopt;
      }
      if (!m_armed) {
        return Duration::zero();
      }
      const Duration total = std::max<Duration>(interval, Duration::zero());
      const Duration spent = elapsed(now);
      return spent >= total ? Duration::zero() : total - spent;
    }

    bool isDue(std::chrono::seconds interval, TimePoint now) const {
      return !m_paused && (!m_armed || elapsed(now) >= std::max<Duration>(interval, Duration::zero()));
    }

    bool paused() const noexcept { return m_paused; }
    bool armed() const noexcept { return m_armed; }

  private:
    Duration runningSlice(TimePoint now) const {
      if (!m_runningSince.has_value() || now <= *m_runningSince) {
        return Duration::zero();
      }
      return now - *m_runningSince;
    }

    bool m_armed = false;
    bool m_paused = false;
    Duration m_elapsed{0};
    // Set exactly while armed and not paused.
    std::optional<TimePoint> m_runningSince;
  };

} // namespace wallpaper
