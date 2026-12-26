#pragma once

#include "config/config_service.h"
#include "core/timer_manager.h"
#include "system/night_light_backend.h"
#include "system/night_light_temperature_override.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

class IpcService;
class ShellGlobals;
class WaylandConnection;

class GammaService {
public:
  using ChangeCallback = std::function<void()>;
  using StateFeedbackCallback = std::function<void()>;
  using StateSnapshotCallback = std::function<void()>;

  explicit GammaService(WaylandConnection& wayland);
  ~GammaService();

  GammaService(const GammaService&) = delete;
  GammaService& operator=(const GammaService&) = delete;

  void reload(const NightLightConfig& config, const LocationConfig& location);
  void setLocationResolving(bool resolving);
  void setResolvedCoordinates(std::optional<double> latitude, std::optional<double> longitude);
  void setEnabled(bool enabled);
  void toggleEnabled();
  void setForceEnabled(bool enabled);
  void toggleForceEnabled();
  // Runtime-only temperature shown instead of the schedule or forced target while night light is
  // enabled. Any change to the enabled or force state clears it. `owner` is the plugin script host
  // that set it, or nullopt for the CLI; see NightLightTemperatureOverride.
  void setTemperatureOverride(std::optional<int> kelvin, std::optional<std::uint64_t> owner);
  // Clears the temperature override when the plugin script host `owner` set it and nothing has
  // taken it over since.
  void releaseTemperatureOverride(std::uint64_t owner);
  void setChangeCallback(ChangeCallback callback);
  void setStateFeedbackCallback(StateFeedbackCallback callback);
  void setStateSnapshotCallback(StateSnapshotCallback callback);
  void onOutputsChanged();
  void reevaluateSchedule();

  bool enabled() const;
  bool forceEnabled() const;
  bool active() const;
  bool nightPhase() const;
  bool transitioning() const noexcept { return m_transitioning; }
  int currentKelvin() const noexcept { return m_currentKelvin; }
  int targetKelvin() const noexcept { return m_targetKelvin; }
  int dayTemperature() const;
  int nightTemperature() const;
  std::optional<int> temperatureOverride() const noexcept { return m_temperatureOverride.kelvin(); }

  void registerIpc(IpcService& ipc);

private:
  bool effectiveConfiguredEnabled() const;
  bool effectiveEnabled() const;
  bool effectiveForce() const;
  bool networkLocationConfigured() const;

  void scheduleManualTimer();
  void scheduleGeoTimer();

  void apply();

  struct GammaTarget {
    int kelvin = -1;            // instantaneous clock-anchored target, -1 when no schedule applies
    bool transitioning = false; // true while inside the fade ramp window (target still drifting)
  };
  GammaTarget computeTarget() const;

  void restoreAll();

  void applyTarget(int kelvin);
  std::chrono::milliseconds transitionTickInterval() const;
  void ensureTick();
  void tickGamma();

  void notifyStateFeedback();
  void notifyStateSnapshot();

  WaylandConnection& m_wayland;
  ShellGlobals& m_shellGlobals;
  std::unique_ptr<NightLightBackend> m_backend;
  NightLightConfig m_config;
  LocationConfig m_location;
  std::optional<bool> m_enabledOverride;
  std::optional<bool> m_forceOverride;
  NightLightTemperatureOverride m_temperatureOverride;
  bool m_locationResolving = false;
  std::optional<double> m_resolvedLatitude;
  std::optional<double> m_resolvedLongitude;
  ChangeCallback m_changeCallback;
  StateFeedbackCallback m_stateFeedback;
  StateSnapshotCallback m_stateSnapshot;

  bool m_outputsChanged = false;

  bool m_transitioning = false;
  int m_currentKelvin = -1;
  int m_targetKelvin = -1;
  Timer m_transitionTimer;

  Timer m_scheduleTimer;
  bool m_gammaUnavailableLogged = false;
};
