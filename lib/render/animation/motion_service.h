#pragma once

#include "ui/signal.h"

#include <cstdint>
#include <unordered_set>

class AnimationManager;

class MotionService {
public:
  static MotionService& instance();

  MotionService(const MotionService&) = delete;
  MotionService& operator=(const MotionService&) = delete;

  void registerManager(AnimationManager* manager);
  void unregisterManager(AnimationManager* manager);

  void setEnabled(bool enabled);
  void setSpeed(float speed);

  bool enabled() const noexcept { return m_enabled; }
  Signal<>& resumed() noexcept { return m_resumed; }
  float speed() const noexcept { return m_speed; }

  // Emitted after setEnabled changes the global motion state; lets chained
  // animations pause/resume instead of racing 1 ms reduced-motion completions.
  Signal<bool>& enabledChanged() noexcept { return m_enabledChanged; }

private:
  MotionService() = default;

  Signal<> m_resumed;
  bool m_enabled = true;
  float m_speed = 1.0F;
  std::unordered_set<AnimationManager*> m_managers;
  Signal<bool> m_enabledChanged;
};
