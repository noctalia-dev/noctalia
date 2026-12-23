#include "system/gamma_service.h"

#include "core/log.h"
#include "hyprland-ctm-control-v1-client-protocol.h"
#include "ipc/ipc_arg_parse.h"
#include "ipc/ipc_service.h"
#include "shell/wayland/shell_globals.h"
#include "system/day_night_schedule.h"
#include "wayland/wayland_connection.h"
#include "wlr-gamma-control-unstable-v1-client-protocol.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <system_error>
#include <unistd.h>

namespace {

  constexpr Logger kLog("gamma");

  // Clock-anchored sunset/sunrise ramp window. The displayed temperature is a function of how far
  // into this window the wall clock is, so it does not depend on when the app started.
  constexpr auto kRampDuration = std::chrono::minutes(60);
  constexpr float kRampDurationMs = std::chrono::duration<float, std::milli>(kRampDuration).count();
  constexpr auto kScheduleRecheckInterval = std::chrono::minutes(1);

  // Each LUT upload costs the compositor a stall (~26 ms per output on niri/smithay+AMD, measured),
  // so the upload count is the budget. Steps of this size are not visible, so spend exactly enough
  // uploads to keep every step at or under it and no more.
  constexpr int kTargetStepKelvin = 50;
  constexpr auto kMinTickInterval = std::chrono::seconds(2);

  // NOCTALIA_GAMMA_PROFILE=1 times each upload against an empty roundtrip, isolating what set_gamma
  // costs the compositor. It adds two blocking roundtrips per upload, so it is diagnostics only.
  bool gammaProfiling() {
    static const bool enabled = std::getenv("NOCTALIA_GAMMA_PROFILE") != nullptr;
    return enabled;
  }

  const zwlr_gamma_control_v1_listener kGammaControlListener = {
      .gamma_size = &GammaService::onGammaSize,
      .failed = &GammaService::onGammaFailed,
  };

} // namespace

GammaService::GammaService(WaylandConnection& wayland)
    : m_wayland(wayland), m_shellGlobals(wayland.extension<ShellGlobals>()) {
  m_shellGlobals.setNightLightChangedCallback([this] {
    restoreAll();
    if (effectiveEnabled()) {
      apply();
    }
  });
}

GammaService::~GammaService() {
  m_shellGlobals.setNightLightChangedCallback({});
  restoreAll();
}

void GammaService::setChangeCallback(ChangeCallback callback) { m_changeCallback = std::move(callback); }

void GammaService::setStateFeedbackCallback(StateFeedbackCallback callback) { m_stateFeedback = std::move(callback); }

void GammaService::setStateSnapshotCallback(StateSnapshotCallback callback) { m_stateSnapshot = std::move(callback); }

void GammaService::notifyStateFeedback() {
  if (m_stateFeedback) {
    m_stateFeedback();
  }
}

void GammaService::notifyStateSnapshot() {
  if (m_stateSnapshot) {
    m_stateSnapshot();
  }
}

int GammaService::dayTemperature() const {
  return std::clamp(m_config.dayTemperature, NightLightConfig::kTemperatureMin, NightLightConfig::kTemperatureMax);
}

int GammaService::nightTemperature() const {
  return std::clamp(m_config.nightTemperature, NightLightConfig::kTemperatureMin, NightLightConfig::kTemperatureMax);
}

void GammaService::reload(const NightLightConfig& config, const LocationConfig& location) {
  if (config.enabled != m_config.enabled) {
    m_enabledOverride.reset();
  }
  if (config.force != m_config.force) {
    m_forceOverride.reset();
  }
  if (config.enabled != m_config.enabled || config.force != m_config.force) {
    retryCtm();
    m_temperatureOverride.reset();
  }
  m_config = config;
  m_location = location;
  apply();
}

void GammaService::setEnabled(bool enabled) {
  retryCtm();
  m_enabledOverride = enabled;
  m_temperatureOverride.reset();
  apply();
  notifyStateFeedback();
}

void GammaService::toggleEnabled() {
  // Toggling out of the forced state lands on scheduled-on rather than off, so the force override
  // stays reachable in both directions.
  if (effectiveForce()) {
    m_forceOverride.reset();
    setEnabled(true);
    return;
  }
  setEnabled(!enabled());
}

void GammaService::setLocationResolving(bool resolving) {
  if (m_locationResolving == resolving) {
    return;
  }
  m_locationResolving = resolving;
  apply();
}

void GammaService::setResolvedCoordinates(std::optional<double> latitude, std::optional<double> longitude) {
  if (latitude.has_value() && !std::isfinite(*latitude)) {
    latitude.reset();
  }
  if (longitude.has_value() && !std::isfinite(*longitude)) {
    longitude.reset();
  }
  if (m_resolvedLatitude == latitude && m_resolvedLongitude == longitude) {
    return;
  }
  m_resolvedLatitude = latitude;
  m_resolvedLongitude = longitude;
  apply();
}

void GammaService::setForceEnabled(bool enabled) {
  retryCtm();
  m_forceOverride = enabled;
  m_temperatureOverride.reset();
  apply();
  notifyStateFeedback();
}

void GammaService::toggleForceEnabled() { setForceEnabled(!forceEnabled()); }

void GammaService::setTemperatureOverride(std::optional<int> kelvin, std::optional<std::uint64_t> owner) {
  if (kelvin.has_value()) {
    kelvin = std::clamp(*kelvin, NightLightConfig::kTemperatureMin, NightLightConfig::kTemperatureMax);
  }
  if (m_temperatureOverride.set(kelvin, owner)) {
    apply();
  }
}

void GammaService::releaseTemperatureOverride(std::uint64_t owner) {
  if (m_temperatureOverride.release(owner)) {
    apply();
  }
}

bool GammaService::enabled() const { return effectiveConfiguredEnabled(); }

bool GammaService::forceEnabled() const { return effectiveForce(); }

bool GammaService::active() const {
  if (!effectiveEnabled()) {
    return false;
  }
  if (const auto kelvin = m_temperatureOverride.kelvin()) {
    return *kelvin != dayTemperature();
  }
  if (effectiveForce()) {
    return true;
  }
  return nightPhase();
}

void GammaService::onOutputsChanged() {
  if (!effectiveEnabled()) {
    return;
  }
  m_outputsChanged = true;
  apply();
}

void GammaService::reevaluateSchedule() { apply(); }

bool GammaService::effectiveConfiguredEnabled() const {
  if (m_enabledOverride.has_value()) {
    return *m_enabledOverride;
  }
  return m_config.enabled;
}

bool GammaService::effectiveEnabled() const { return effectiveConfiguredEnabled() || m_forceOverride.value_or(false); }

bool GammaService::effectiveForce() const {
  if (m_forceOverride.has_value()) {
    return *m_forceOverride;
  }
  return m_config.force;
}

bool GammaService::networkLocationConfigured() const { return m_location.autoLocate || !m_location.address.empty(); }

void GammaService::scheduleManualTimer() {
  const auto boundaryDelay =
      day_night_schedule::evaluate(m_location, m_resolvedLatitude, m_resolvedLongitude).untilBoundary;
  const auto delay =
      std::min(boundaryDelay, std::chrono::duration_cast<std::chrono::milliseconds>(kScheduleRecheckInterval));
  kLog.debug(
      "manual schedule: next phase boundary in {}s, recheck in {}s", boundaryDelay.count() / 1000, delay.count() / 1000
  );
  m_scheduleTimer.start(delay, [this, boundaryTimer = delay == boundaryDelay] {
    if (boundaryTimer) {
      kLog.info("manual schedule: phase boundary reached");
    }
    apply();
  });
}

void GammaService::scheduleGeoTimer() {
  const auto boundaryDelay =
      day_night_schedule::evaluate(m_location, m_resolvedLatitude, m_resolvedLongitude).untilBoundary;
  const auto delay =
      std::min(boundaryDelay, std::chrono::duration_cast<std::chrono::milliseconds>(kScheduleRecheckInterval));
  kLog.debug(
      "geo schedule: next phase boundary in {}s, recheck in {}s", boundaryDelay.count() / 1000, delay.count() / 1000
  );
  m_scheduleTimer.start(delay, [this, boundaryTimer = delay == boundaryDelay] {
    if (boundaryTimer) {
      kLog.info("geo schedule: phase boundary reached");
    }
    apply();
  });
}

bool GammaService::nightPhase() const {
  return day_night_schedule::evaluate(m_location, m_resolvedLatitude, m_resolvedLongitude).night;
}

// --- Gamma ramp math ---

night_light::RgbMultipliers night_light::kelvinToRgb(int kelvin) {
  const double temp = std::clamp(kelvin, 1000, 10000) / 100.0;
  RgbMultipliers mul;

  if (temp <= 66.0) {
    mul.r = 1.0;
    mul.g = std::clamp((99.4708025861 * std::log(temp) - 161.1195681661) / 255.0, 0.0, 1.0);
    if (temp <= 19.0) {
      mul.b = 0.0;
    } else {
      mul.b = std::clamp((138.5177312231 * std::log(temp - 10.0) - 305.0447927307) / 255.0, 0.0, 1.0);
    }
  } else {
    mul.r = std::clamp(329.698727446 * std::pow(temp - 60.0, -0.1332047592) / 255.0, 0.0, 1.0);
    mul.g = std::clamp(288.1221695283 * std::pow(temp - 60.0, -0.0755148492) / 255.0, 0.0, 1.0);
    mul.b = 1.0;
  }

  return mul;
}

void GammaService::fillGammaRamp(std::uint16_t* ramp, std::uint32_t size, const night_light::RgbMultipliers& mul) {
  const double scale = 65535.0 / static_cast<double>(size - 1);
  for (std::uint32_t i = 0; i < size; ++i) {
    const double base = i * scale;
    ramp[i] = static_cast<std::uint16_t>(std::clamp(mul.r * base, 0.0, 65535.0));
    ramp[size + i] = static_cast<std::uint16_t>(std::clamp(mul.g * base, 0.0, 65535.0));
    ramp[2 * size + i] = static_cast<std::uint16_t>(std::clamp(mul.b * base, 0.0, 65535.0));
  }
}

// --- Hyprland color transformation matrices ---

std::optional<night_light::CtmDiagonal> night_light::ctmForKelvin(int kelvin) {
  if (kelvin == 6500) {
    return std::nullopt;
  }
  const auto rgb = kelvinToRgb(kelvin);
  return CtmDiagonal{wl_fixed_from_double(rgb.r), wl_fixed_from_double(rgb.g), wl_fixed_from_double(rgb.b)};
}

void GammaService::releaseCtm() {
  if (m_ctm != nullptr) {
    hyprland_ctm_control_manager_v1_destroy(m_ctm);
    m_ctm = nullptr;
  }
  m_ctmBlocked = false;
}

void GammaService::retryCtm() {
  if (m_ctmBlocked) {
    m_ctmBlocked = false;
    m_outputsChanged = true;
  }
}

void GammaService::applyCtm(int kelvin) {
  const auto matrix = night_light::ctmForKelvin(kelvin);
  if (!matrix || m_wayland.outputs().empty()) {
    releaseCtm();
    return;
  }
  if (m_ctmBlocked) {
    return;
  }
  if (m_ctm == nullptr) {
    m_ctm = m_shellGlobals.bindCtm();
    if (m_ctm == nullptr) {
      kLog.warn("could not bind Hyprland CTM");
      return;
    }
    static const hyprland_ctm_control_manager_v1_listener listener = {
        .blocked = [](void* data, hyprland_ctm_control_manager_v1*) {
          auto& service = *static_cast<GammaService*>(data);
          service.releaseCtm();
          service.m_ctmBlocked = true;
          kLog.warn("another client owns Hyprland CTM; toggle night light off and on to retry");
        },
    };
    hyprland_ctm_control_manager_v1_add_listener(m_ctm, &listener, this);
    kLog.info("using Hyprland CTM for night light");
  }
  // A commit resets any omitted output to identity, including unchanged outputs.
  for (const auto& output : m_wayland.outputs()) {
    if (output.output != nullptr) {
      hyprland_ctm_control_manager_v1_set_ctm_for_output(
          m_ctm, output.output, matrix->red, 0, 0, 0, matrix->green, 0, 0, 0, matrix->blue
      );
    }
  }
  hyprland_ctm_control_manager_v1_commit(m_ctm);
}

// --- Per-output gamma management ---

void GammaService::onGammaSize(void* data, zwlr_gamma_control_v1* /*ctrl*/, std::uint32_t size) {
  auto* og = static_cast<OutputGamma*>(data);
  og->gammaSize = size;
  og->ready = true;
  if (og->owner != nullptr && og->owner->m_currentKelvin >= 0) {
    og->owner->applyGammaToOutput(*og, og->owner->m_currentKelvin);
  }
}

void GammaService::onGammaFailed(void* data, zwlr_gamma_control_v1* /*ctrl*/) {
  auto* og = static_cast<OutputGamma*>(data);
  kLog.warn("gamma control failed for an output");
  og->ready = false;
  if (og->owner != nullptr) {
    og->owner->destroyOutputGamma(*og);
  }
}

void GammaService::syncOutputs() {
  if (m_shellGlobals.gammaControlManager() == nullptr) {
    return;
  }

  const auto& wlOutputs = m_wayland.outputs();

  // Remove entries for outputs that no longer exist.
  std::erase_if(m_outputs, [&](OutputGamma& og) {
    for (const auto& wo : wlOutputs) {
      if (wo.output == og.wlOutput) {
        return false;
      }
    }
    destroyOutputGamma(og);
    return true;
  });

  // Add entries for new outputs.
  for (const auto& wo : wlOutputs) {
    if (wo.output == nullptr) {
      continue;
    }
    bool found = false;
    for (const auto& og : m_outputs) {
      if (og.wlOutput == wo.output) {
        found = true;
        break;
      }
    }
    if (found) {
      continue;
    }

    auto* ctrl = zwlr_gamma_control_manager_v1_get_gamma_control(m_shellGlobals.gammaControlManager(), wo.output);
    auto& og = m_outputs.emplace_back(
        OutputGamma{
            .wlOutput = wo.output,
            .control = ctrl,
            .gammaSize = 0,
            .ready = false,
            .owner = this,
        }
    );
    zwlr_gamma_control_v1_add_listener(ctrl, &kGammaControlListener, &og);
  }
}

void GammaService::destroyOutputGamma(OutputGamma& og) {
  if (og.control != nullptr) {
    zwlr_gamma_control_v1_destroy(og.control);
    og.control = nullptr;
  }
  og.ready = false;
  og.gammaSize = 0;
}

void GammaService::applyGammaToOutput(OutputGamma& og, int kelvin) {
  if (og.control == nullptr || og.gammaSize == 0 || !og.ready) {
    return;
  }

  const std::size_t tableBytes = 3 * og.gammaSize * sizeof(std::uint16_t);
  const int fd = memfd_create("gamma", MFD_CLOEXEC);
  if (fd < 0) {
    kLog.warn("memfd_create failed");
    return;
  }

  if (ftruncate(fd, static_cast<off_t>(tableBytes)) < 0) {
    ::close(fd);
    kLog.warn("ftruncate failed for gamma ramp");
    return;
  }

  auto* data = static_cast<std::uint16_t*>(mmap(nullptr, tableBytes, PROT_WRITE, MAP_SHARED, fd, 0));
  if (data == MAP_FAILED) {
    ::close(fd);
    kLog.warn("mmap failed for gamma ramp");
    return;
  }

  const auto mul = night_light::kelvinToRgb(kelvin);
  fillGammaRamp(data, og.gammaSize, mul);
  munmap(data, tableBytes);

  zwlr_gamma_control_v1_set_gamma(og.control, fd);
  ::close(fd);
}

void GammaService::applyGammaToAll(int kelvin) {
  if (!gammaProfiling()) {
    for (auto& og : m_outputs) {
      applyGammaToOutput(og, kelvin);
    }
    return;
  }

  // A roundtrip costs whatever the compositor takes to answer a client at all (often a frame,
  // since clients are dispatched once per frame). So time an empty roundtrip first (baseline), then
  // the gamma one. The marginal cost of set_gamma is the difference; the baseline alone is not it.
  const auto baselineStart = std::chrono::steady_clock::now();
  wl_display_roundtrip(m_wayland.display());
  const auto baselineEnd = std::chrono::steady_clock::now();

  for (auto& og : m_outputs) {
    applyGammaToOutput(og, kelvin);
  }
  const auto submitEnd = std::chrono::steady_clock::now();
  wl_display_roundtrip(m_wayland.display());
  const auto done = std::chrono::steady_clock::now();

  const auto ms = [](auto from, auto to) { return std::chrono::duration<double, std::milli>(to - from).count(); };
  const int deltaKelvin = m_currentKelvin < 0 ? 0 : kelvin - m_lastProfiledKelvin;
  m_lastProfiledKelvin = kelvin;
  const double baselineMs = ms(baselineStart, baselineEnd);
  const double gammaMs = ms(submitEnd, done);
  kLog.info(
      "profile: {}K (step {:+}K) outputs={} submit={:.2F}ms baseline-roundtrip={:.2F}ms gamma-roundtrip={:.2F}ms "
      "marginal={:+.2F}ms",
      kelvin, deltaKelvin, m_outputs.size(), ms(baselineEnd, submitEnd), baselineMs, gammaMs, gammaMs - baselineMs
  );
}

void GammaService::restoreAll() {
  releaseCtm();
  m_transitionTimer.stop();
  for (auto& og : m_outputs) {
    destroyOutputGamma(og);
  }
  m_outputs.clear();
  m_transitioning = false;
  m_currentKelvin = -1;
  m_targetKelvin = -1;
}

// --- Schedule following ---

// Upload the instantaneous target, pushing to the compositor only when the rounded Kelvin changed.
// The transition timer controls the maximum upload rate while following a drifting schedule ramp.
void GammaService::applyTarget(int kelvin) {
  if (m_currentKelvin == kelvin && !m_outputsChanged) {
    return;
  }
  m_currentKelvin = kelvin;
  m_outputsChanged = false;
  if (m_shellGlobals.nightLightBackend() == night_light::Backend::Ctm) {
    applyCtm(kelvin);
  } else {
    applyGammaToAll(kelvin);
  }
}

// Spread the ramp over one upload per kTargetStepKelvin of swing. The upload count follows the
// configured temperature range rather than the clock, so a small swing does not pay for uploads it
// cannot see, and a large one does not step visibly. The floor bounds the rate on huge swings; the
// ceiling keeps a tiny swing from crossing its whole range in one jump.
std::chrono::milliseconds GammaService::transitionTickInterval() const {
  const int swing = std::max(1, dayTemperature() - nightTemperature());

  const auto ramp = std::chrono::duration_cast<std::chrono::milliseconds>(kRampDuration);
  const int uploads = std::max(1, swing / kTargetStepKelvin);
  const auto tick = ramp / uploads;
  return std::clamp(tick, std::chrono::duration_cast<std::chrono::milliseconds>(kMinTickInterval), ramp / 4);
}

void GammaService::ensureTick() {
  if (!m_transitionTimer.active()) {
    const auto interval = transitionTickInterval();
    if (gammaProfiling()) {
      const float ramp = kRampDurationMs;
      kLog.info(
          "profile: ramp timer armed, ramp={}ms tick={}ms => {} uploads across the window", static_cast<long>(ramp),
          interval.count(), static_cast<long>(ramp) / std::max<long>(1, interval.count())
      );
    }
    m_transitionTimer.startRepeating(interval, [this] { tickGamma(); });
  }
}

void GammaService::tickGamma() {
  const GammaTarget t = computeTarget();
  if (t.kelvin < 0) {
    restoreAll();
    notifyStateSnapshot();
    return;
  }
  m_targetKelvin = t.kelvin;
  m_transitioning = t.transitioning;
  applyTarget(t.kelvin);
  if (!t.transitioning) {
    m_transitionTimer.stop();
  }
  notifyStateSnapshot();
}

// --- Core state machine ---

// Instantaneous, clock-anchored target. The schedule fades day<->night across a fixed ramp window
// centered on the boundary (half before, half after), so the named time is the midpoint of the
// transition. The position is derived from wall-clock time, so the result is identical whether the
// app started before or after the boundary.
GammaService::GammaTarget GammaService::computeTarget() const {
  if (const auto kelvin = m_temperatureOverride.kelvin()) {
    return {.kelvin = *kelvin, .transitioning = false};
  }

  const int dayTemp = dayTemperature();
  const int nightTemp = nightTemperature();

  if (dayTemp <= nightTemp) {
    return {};
  }

  if (effectiveForce()) {
    return {.kelvin = nightTemp, .transitioning = false};
  }

  const bool manualMode = day_night_schedule::isManualMode(m_location);
  if (!manualMode) {
    const bool customTimesUsable = day_night_schedule::hasUsableCustomTimes(m_location);
    if (m_location.customSchedule && !customTimesUsable) {
      // Custom scheduling was asked for but cannot run: the times are missing or not HH:MM.
      kLog.warn("custom schedule is on but sunset/sunrise are not both set to an HH:MM time");
    }

    const auto coords = day_night_schedule::resolveCoordinates(m_location, m_resolvedLatitude, m_resolvedLongitude);
    if (!coords.latitude.has_value() || !coords.longitude.has_value()) {
      if (m_locationResolving || networkLocationConfigured()) {
        kLog.debug("night light schedule waiting for location resolution");
      } else if (m_location.latitude.has_value() != m_location.longitude.has_value()) {
        kLog.warn("need both latitude and longitude for manual location");
      } else if (!m_location.customSchedule && customTimesUsable) {
        kLog.warn("sunrise/sunset times are set but the custom schedule is off; enable it in Location settings");
      } else if (!m_location.customSchedule) {
        kLog.warn(
            "no schedule: enable auto-locate, set an address, set latitude/longitude, or enable the custom schedule in "
            "location settings"
        );
      }
      return {};
    }
  }

  const auto eval = day_night_schedule::evaluate(m_location, m_resolvedLatitude, m_resolvedLongitude);
  const int currentPhaseTemp = eval.night ? nightTemp : dayTemp;
  const int otherPhaseTemp = eval.night ? dayTemp : nightTemp;
  const float fade = kRampDurationMs;
  const float half = fade / 2.0F;
  const auto since = static_cast<float>(eval.sinceBoundary.count());
  const auto until = static_cast<float>(eval.untilBoundary.count());

  int from = currentPhaseTemp;
  int to = currentPhaseTemp;
  float progress = 0.0F;
  bool transitioning = false;
  if (since < half) {
    // Second half of the transition into the current phase: previous phase -> current, progress 0.5->1.
    from = otherPhaseTemp;
    to = currentPhaseTemp;
    progress = 0.5F + since / fade;
    transitioning = true;
  } else if (until < half) {
    // First half of the transition out of the current phase: current -> next phase, progress 0->0.5.
    from = currentPhaseTemp;
    to = otherPhaseTemp;
    progress = 0.5F - until / fade;
    transitioning = true;
  }

  const int kelvin =
      static_cast<int>(std::lround(std::lerp(static_cast<float>(from), static_cast<float>(to), progress)));
  return {.kelvin = kelvin, .transitioning = transitioning};
}

void GammaService::apply() {
  if (!m_shellGlobals.hasNightLight()) {
    if (!m_gammaUnavailableLogged) {
      kLog.warn("night light requires Hyprland CTM v2 or wlr-gamma-control");
      m_gammaUnavailableLogged = true;
    }
    notifyStateSnapshot();
    if (m_changeCallback) {
      m_changeCallback();
    }
    return;
  }

  const bool manualMode = day_night_schedule::isManualMode(m_location);
  if (effectiveEnabled() && manualMode) {
    scheduleManualTimer();
  } else if (effectiveEnabled() && !effectiveForce()) {
    const auto coords = day_night_schedule::resolveCoordinates(m_location, m_resolvedLatitude, m_resolvedLongitude);
    if (coords.latitude.has_value() && coords.longitude.has_value()) {
      scheduleGeoTimer();
    } else {
      m_scheduleTimer.stop();
    }
  } else {
    m_scheduleTimer.stop();
  }

  if (!effectiveEnabled()) {
    m_scheduleTimer.stop();
    restoreAll();
    notifyStateSnapshot();
    if (m_changeCallback) {
      m_changeCallback();
    }
    return;
  }

  if (m_shellGlobals.nightLightBackend() == night_light::Backend::Gamma) {
    if (m_outputs.empty()) {
      kLog.info("using wlr-gamma-control for night light");
    }
    syncOutputs();
  }

  const GammaTarget t = computeTarget();
  if (t.kelvin < 0) {
    restoreAll();
    notifyStateSnapshot();
    if (m_changeCallback) {
      m_changeCallback();
    }
    return;
  }

  if (t.kelvin != m_targetKelvin && m_temperatureOverride.kelvin().has_value()) {
    // A plugin may step the override every few seconds, so it stays out of the info log.
    kLog.debug("target {}K (override)", t.kelvin);
  } else if (t.kelvin != m_targetKelvin) {
    kLog.info(
        "target {}K (day={}K night={}K force={} ramping={})", t.kelvin, dayTemperature(), nightTemperature(),
        effectiveForce(), t.transitioning
    );
  }
  if (t.transitioning && !m_transitioning) {
    retryCtm();
  }
  m_targetKelvin = t.kelvin;
  m_transitioning = t.transitioning;
  applyTarget(t.kelvin); // discrete toggles (enable/force/reload) snap in a single upload
  if (t.transitioning) {
    ensureTick(); // follow the drifting clock-anchored target while inside the ramp window
  } else {
    m_transitionTimer.stop();
  }

  notifyStateSnapshot();
  if (m_changeCallback) {
    m_changeCallback();
  }
}

void GammaService::registerIpc(IpcService& ipc) {
  ipc.bind(noctalia::cli::msg::nightlightEnable, [this](const std::string&) -> std::string {
    setEnabled(true);
    return "ok\n";
  });

  ipc.bind(noctalia::cli::msg::nightlightDisable, [this](const std::string&) -> std::string {
    setEnabled(false);
    return "ok\n";
  });

  ipc.bind(noctalia::cli::msg::nightlightToggle, [this](const std::string&) -> std::string {
    toggleEnabled();
    return "ok\n";
  });

  ipc.bind(noctalia::cli::msg::nightlightForceToggle, [this](const std::string&) -> std::string {
    toggleForceEnabled();
    return "ok\n";
  });

  ipc.bind(noctalia::cli::msg::nightlightTemperatureSet, [this](const std::string& args) -> std::string {
    constexpr std::string_view kUsage = "error: nightlight-temperature-set requires <kelvin> between 1000 and 10000\n";
    const auto parts = noctalia::ipc::splitWords(args);
    if (parts.size() != 1) {
      return std::string(kUsage);
    }
    const char* begin = parts[0].data();
    const char* end = begin + parts[0].size();
    int kelvin = 0;
    const auto [ptr, ec] = std::from_chars(begin, end, kelvin);
    if (ec != std::errc{}
        || ptr != end
        || kelvin < NightLightConfig::kTemperatureMin
        || kelvin > NightLightConfig::kTemperatureMax) {
      return std::string(kUsage);
    }
    setTemperatureOverride(kelvin, std::nullopt);
    return "ok\n";
  });

  ipc.bind(noctalia::cli::msg::nightlightTemperatureClear, [this](const std::string&) -> std::string {
    setTemperatureOverride(std::nullopt, std::nullopt);
    return "ok\n";
  });
}
