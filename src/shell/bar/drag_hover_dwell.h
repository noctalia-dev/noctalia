#pragma once

#include <cstdint>
#include <string>
#include <utility>

// Decides when a dragged item resting on a bar tile starts, keeps or abandons its dwell. Targets are identified by a
// key that survives tile rebuilds, so rebuilding the strip neither loses a running dwell nor repeats a finished one.
class DragHoverDwell {
public:
  enum class Action : std::uint8_t { Keep, Start, Stop };

  // The drag moved and now rests on `target` (empty: no tile).
  [[nodiscard]] Action moveTo(std::string target) {
    if (target == m_target) {
      return Action::Keep;
    }
    m_target = std::move(target);
    m_completed = false;
    return m_target.empty() ? Action::Stop : Action::Start;
  }

  // The tiles changed underneath the drag. A finished dwell adopts whatever tile ended up there: activating a window
  // often reshuffles the strip, and that must not activate a window the user never moved to.
  [[nodiscard]] Action relayout(std::string target) {
    if (m_completed) {
      m_target = std::move(target);
      return Action::Keep;
    }
    return moveTo(std::move(target));
  }

  void complete() noexcept { m_completed = true; }

  void reset() {
    m_target.clear();
    m_completed = false;
  }

  [[nodiscard]] const std::string& target() const noexcept { return m_target; }

private:
  std::string m_target;
  bool m_completed = false;
};
