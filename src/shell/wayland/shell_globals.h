#pragma once

#include "system/night_light_backend.h"
#include "wayland/wayland_extension.h"

#include <functional>

class WaylandConnection;
struct ext_idle_notification_v1;
struct ext_idle_notifier_v1;
struct ext_session_lock_manager_v1;
struct hyprland_ctm_control_manager_v1;
struct zwlr_gamma_control_manager_v1;
struct zwp_idle_inhibit_manager_v1;

// Managers for shell services: session lock, idle notify and inhibit, and night light.
class ShellGlobals final : public WaylandExtension {
public:
  using ChangeCallback = std::function<void()>;

  explicit ShellGlobals(WaylandConnection& connection);

  void onGlobal(wl_registry* registry, std::uint32_t name, std::string_view interface, std::uint32_t version) override;
  void onGlobalRemove(std::uint32_t name) override;
  void releaseGlobals() override;

  ext_session_lock_manager_v1* sessionLockManager() const noexcept { return m_sessionLockManager; }
  zwlr_gamma_control_manager_v1* gammaControlManager() const noexcept { return m_gammaControlManager; }
  zwp_idle_inhibit_manager_v1* idleInhibitManager() const noexcept { return m_idleInhibitManager; }
  night_light::Backend nightLightBackend() const noexcept {
    return night_light::backend(m_ctmVersion, m_gammaControlManager != nullptr);
  }
  bool hasNightLight() const noexcept { return nightLightBackend() != night_light::Backend::None; }
  hyprland_ctm_control_manager_v1* bindCtm() const;
  void setNightLightChangedCallback(ChangeCallback callback);
  bool hasIdleNotifier() const noexcept { return m_idleNotifier != nullptr; }

  /// Fired when both `ext_idle_notifier_v1` and `wl_seat` are bound (including late registry globals).
  void setIdleCapabilitiesReadyCallback(ChangeCallback callback);
  /// Inhibitor-aware idle notification (`get_idle_notification`); honors `zwp_idle_inhibitor_v1`.
  ext_idle_notification_v1* createIdleNotification(std::uint32_t timeoutMs) const;
  /// Input-only idle notification (`get_input_idle_notification`, notifier v2); ignores idle inhibitors.
  /// Returns null when the compositor's notifier is older than v2.
  ext_idle_notification_v1* createInputIdleNotification(std::uint32_t timeoutMs) const;

private:
  void notifyIdleCapabilitiesReady();

  WaylandConnection& m_connection;
  ext_session_lock_manager_v1* m_sessionLockManager = nullptr;
  ext_idle_notifier_v1* m_idleNotifier = nullptr;
  zwp_idle_inhibit_manager_v1* m_idleInhibitManager = nullptr;
  zwlr_gamma_control_manager_v1* m_gammaControlManager = nullptr;
  wl_registry* m_registry = nullptr;
  std::uint32_t m_ctmName = 0;
  std::uint32_t m_ctmVersion = 0;
  std::uint32_t m_gammaName = 0;
  ChangeCallback m_nightLightChanged;
  ChangeCallback m_idleCapabilitiesReadyCallback;
};
