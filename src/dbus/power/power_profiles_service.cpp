#include "dbus/power/power_profiles_service.h"

#include "core/log.h"
#include "dbus/system_bus.h"
#include "i18n/i18n.h"
#include "ipc/ipc_service.h"
#include "util/string_utils.h"

#include <algorithm>
#include <map>
#include <optional>
#include <sdbus-c++/IProxy.h>
#include <sdbus-c++/Types.h>
#include <utility>
#include <vector>

std::string profileLabel(std::string_view profile) {
  if (profile == "power-saver") {
    return i18n::tr("power.profiles.power-saver");
  }
  if (profile == "balanced") {
    return i18n::tr("power.profiles.balanced");
  }
  if (profile == "performance") {
    return i18n::tr("power.profiles.performance");
  }
  return std::string(profile);
}

namespace {

  constexpr Logger kLog("power");

  const sdbus::ServiceName kPowerProfilesBusName{"org.freedesktop.UPower.PowerProfiles"};
  const sdbus::ObjectPath kPowerProfilesObjectPath{"/org/freedesktop/UPower/PowerProfiles"};
  constexpr auto kPowerProfilesInterface = "org.freedesktop.UPower.PowerProfiles";
  constexpr auto kPropertiesInterface = "org.freedesktop.DBus.Properties";
  using VariantMap = std::map<std::string, sdbus::Variant>;

  std::vector<std::string> decodeProfiles(const sdbus::Variant& value) {
    std::vector<std::string> profiles;

    try {
      const auto profileMaps = value.get<std::vector<std::map<std::string, sdbus::Variant>>>();
      profiles.reserve(profileMaps.size());
      for (const auto& profileMap : profileMaps) {
        auto it = profileMap.find("Profile");
        if (it == profileMap.end()) {
          continue;
        }
        try {
          const auto profile = it->second.get<std::string>();
          if (!profile.empty()) {
            profiles.push_back(profile);
          }
        } catch (const sdbus::Error&) {
        }
      }
    } catch (const sdbus::Error&) {
    }

    std::ranges::sort(profiles);
    profiles.erase(std::ranges::unique(profiles).begin(), profiles.end());
    return profiles;
  }

  std::string stringProperty(const VariantMap& properties, std::string_view name) {
    const auto it = properties.find(std::string{name});
    if (it == properties.end()) {
      return {};
    }

    try {
      return it->second.get<std::string>();
    } catch (const sdbus::Error&) {
      return {};
    }
  }

  PowerProfilesState decodeState(const VariantMap& properties) {
    PowerProfilesState next;
    next.activeProfile = stringProperty(properties, "ActiveProfile");
    next.performanceInhibited = stringProperty(properties, "PerformanceInhibited");

    const auto profilesIt = properties.find("Profiles");
    if (profilesIt != properties.end()) {
      next.profiles = decodeProfiles(profilesIt->second);
    }

    return next;
  }

  constexpr auto kTunedInterface = "com.redhat.tuned.control";
  using TunedProfiles = std::vector<sdbus::Struct<std::string, std::string>>;
  using SwitchResult = sdbus::Struct<bool, std::string>;

} // namespace

std::string_view profileGlyphName(std::string_view profile) {
  if (profile == "performance") {
    return "performance";
  }
  if (profile == "power-saver") {
    return "powersaver";
  }
  return "balanced";
}

PowerProfilesService::PowerProfilesService(SystemBus& bus) : m_bus(bus) {
  m_owner = sdbus::createProxy(
      m_bus.connection(), sdbus::ServiceName{"org.freedesktop.DBus"}, sdbus::ObjectPath{"/org/freedesktop/DBus"}
  );
  m_owner->uponSignal("NameOwnerChanged")
      .onInterface("org.freedesktop.DBus")
      .call([this](const std::string& name, const std::string& previous, const std::string& current) {
        const bool relevant = (name == kPowerProfilesInterface && m_config.backend != "tuned")
            || (name == "com.redhat.tuned"
                && (m_config.backend == "tuned" || (m_config.backend == "auto" && m_state.backend != "ppd")));
        if (!relevant) {
          return;
        }
        if (!previous.empty()) {
          restart();
        }
        if (!current.empty() || m_config.backend == "auto") {
          refresh();
        }
      });
  m_tuned = sdbus::createProxy(m_bus.connection(), sdbus::ServiceName{"com.redhat.tuned"}, sdbus::ObjectPath{"/Tuned"});
  m_tuned->uponSignal("profile_changed")
      .onInterface(kTunedInterface)
      .call([this](const std::string&, bool success, const std::string& message) {
        if (m_state.backend == "tuned") {
          m_switchError = success ? std::string{} : message;
          refresh();
        }
      });
  m_proxy = sdbus::createProxy(m_bus.connection(), kPowerProfilesBusName, kPowerProfilesObjectPath);

  m_proxy->uponSignal("PropertiesChanged")
      .onInterface(kPropertiesInterface)
      .call([this](
                const std::string& interfaceName, const std::map<std::string, sdbus::Variant>& changedProperties,
                const std::vector<std::string>& invalidatedProperties
            ) {
        if (interfaceName != kPowerProfilesInterface || m_config.backend == "tuned") {
          return;
        }

        bool relevant = changedProperties.contains("ActiveProfile")
            || changedProperties.contains("Profiles")
            || changedProperties.contains("PerformanceInhibited");

        if (!relevant) {
          relevant = std::ranges::contains(invalidatedProperties, "ActiveProfile")
              || std::ranges::contains(invalidatedProperties, "Profiles")
              || std::ranges::contains(invalidatedProperties, "PerformanceInhibited");
        }

        if (relevant) {
          refresh();
        }
      });
}

PowerProfilesService::~PowerProfilesService() { m_lifetimeToken.reset(); }

void PowerProfilesService::setChangeCallback(ChangeCallback callback) { m_changeCallback = std::move(callback); }

void PowerProfilesService::restart() {
  m_lifetimeToken = std::make_shared<int>(0);
  m_refreshInFlight = false;
  m_refreshQueued = false;
  m_switching = false;
  m_pendingLocalActiveProfile.reset();
  m_queued.clear();
  m_switchError.clear();
  m_hasStateSnapshot = false;
  emitChangedIfNeeded({}, false);
}

void PowerProfilesService::updateLists() {
  m_visible = m_config.ordered(m_state.backend, profiles());
  m_cycle = m_config.ordered(m_state.backend, profiles(), false, true);
  ++m_revision;
}

void PowerProfilesService::configure(const PowerProfileConfig& config) {
  const bool changed = m_config.backend != config.backend;
  if (m_config == config && (m_hasStateSnapshot || m_refreshInFlight)) {
    return;
  }
  m_config = config;
  if (changed) {
    restart();
  }
  updateLists();
  if (!m_hasStateSnapshot) {
    refresh();
  } else if (m_changeCallback) {
    m_changeCallback(m_state, PowerProfilesChangeOrigin::External);
  }
}

power::Presentation PowerProfilesService::presentation(std::string_view id, bool osd) const {
  const auto it = m_state.descriptions.find(std::string(id));
  auto label = profileLabel(id);
  if (label == id && !label.empty()) {
    std::ranges::replace(label, '-', ' ');
    std::ranges::replace(label, '_', ' ');
    if (label.front() >= 'a' && label.front() <= 'z') {
      label.front() = static_cast<char>(label.front() - 'a' + 'A');
    }
  }
  return power::customize(
      {.label = label,
       .description = it == m_state.descriptions.end() ? std::string{} : it->second,
       .icon = std::string(profileGlyphName(id))},
      m_config.entry(m_state.backend, id), osd
  );
}

void PowerProfilesService::finishRefresh(PowerProfilesState next) {
  m_refreshInFlight = false;
  if (m_refreshQueued) {
    m_refreshQueued = false;
    refresh();
    return;
  }
  if (next.error.empty()) {
    next.error = m_switchError;
  }
  emitChangedIfNeeded(std::move(next), true);
}

void PowerProfilesService::refreshTuned() {
  const std::weak_ptr<int> token = m_lifetimeToken;
  try {
    m_tuned->callMethodAsync("profiles2")
        .onInterface(kTunedInterface)
        .uponReplyInvoke([this, token](
                             std::optional<sdbus::Error> error, const TunedProfiles& profiles
                         ) { // NOLINT(performance-unnecessary-value-param)
          if (token.expired()) {
            return;
          }
          if (error) {
            finishRefresh({.error = error->what()});
            return;
          }
          auto next = std::make_shared<PowerProfilesState>();
          next->backend = "tuned";
          for (const auto& profile : profiles) {
            const auto& id = profile.get<0>();
            if (!id.empty() && next->descriptions.emplace(id, profile.get<1>()).second) {
              next->profiles.push_back(id);
            }
          }
          try {
            m_tuned->callMethodAsync("active_profile")
                .onInterface(kTunedInterface)
                .uponReplyInvoke([this, token, next = std::move(next)](
                                     std::optional<sdbus::Error> err, const std::string& active
                                 ) { // NOLINT(performance-unnecessary-value-param)
                  if (token.expired()) {
                    return;
                  }
                  if (err) {
                    finishRefresh({.error = err->what()});
                    return;
                  }
                  next->activeProfile = active;
                  finishRefresh(std::move(*next));
                });
          } catch (const sdbus::Error& e) {
            finishRefresh({.error = e.what()});
          }
        });
  } catch (const sdbus::Error& e) {
    finishRefresh({.error = e.what()});
  }
}

void PowerProfilesService::refresh() {
  if (m_refreshInFlight) {
    m_refreshQueued = true;
    return;
  }
  m_refreshInFlight = true;
  if (m_config.backend == "tuned") {
    refreshTuned();
    return;
  }
  if (m_config.backend != "auto" && m_config.backend != "ppd") {
    finishRefresh({.error = i18n::tr("power.settings.invalid")});
    return;
  }
  const std::weak_ptr<int> token = m_lifetimeToken;
  try {
    m_proxy->callMethodAsync("GetAll")
        .onInterface(kPropertiesInterface)
        .withArguments(std::string{kPowerProfilesInterface})
        .uponReplyInvoke([this, token](std::optional<sdbus::Error> err, const VariantMap& properties) {
          if (token.expired()) {
            return;
          }
          if (err) {
            if (m_config.backend == "auto") {
              refreshTuned();
            } else {
              finishRefresh({.error = err->what()});
            }
            return;
          }
          auto next = decodeState(properties);
          next.backend = "ppd";
          finishRefresh(std::move(next));
        });
  } catch (const sdbus::Error& e) {
    finishRefresh({.error = e.what()});
  }
}

void PowerProfilesService::finishSwitch(std::string error) {
  m_switching = false;
  m_switchError = std::move(error);
  if (!m_switchError.empty()) {
    kLog.warn("power profile change failed: {}", m_switchError);
    m_pendingLocalActiveProfile.reset();
  }
  if (!m_queued.empty()) {
    const auto target = std::exchange(m_queued, {});
    if (setActiveProfile(target, m_queuedFeedback)) {
      return;
    }
  }
  refresh();
}

bool PowerProfilesService::setActiveProfile(std::string_view profile, bool feedback) {
  if (profile.empty() || m_state.backend.empty() || !std::ranges::contains(profiles(), profile)) {
    return false;
  }
  if (m_switching) {
    m_queuedFeedback = feedback;
    m_queued = profile;
    return true;
  }
  m_feedback = feedback;
  m_switching = true;
  const std::string requested(profile);
  m_pendingLocalActiveProfile = requested;
  const std::weak_ptr<int> token = m_lifetimeToken;
  try {
    if (m_state.backend == "tuned") {
      m_tuned->callMethodAsync("switch_profile")
          .onInterface(kTunedInterface)
          .withArguments(requested)
          .uponReplyInvoke([this, token](
                               std::optional<sdbus::Error> err, const SwitchResult& result
                           ) { // NOLINT(performance-unnecessary-value-param)
            if (!token.expired()) {
              finishSwitch(
                  err ? std::string(err->what())
                      : result.get<0>()         ? std::string{}
                      : result.get<1>().empty() ? i18n::tr("power.settings.failed")
                                                : result.get<1>()
              );
            }
          });
    } else {
      m_proxy->setPropertyAsync("ActiveProfile")
          .onInterface(kPowerProfilesInterface)
          .toValue(requested)
          .uponReplyInvoke([this, token](std::optional<sdbus::Error> err) {
            if (!token.expired()) {
              finishSwitch(err ? std::string(err->what()) : std::string{});
            }
          });
    }
  } catch (const sdbus::Error& e) {
    finishSwitch(e.what());
    return false;
  }
  return true;
}

bool PowerProfilesService::cycleActiveProfile(int direction, bool feedback) {
  const auto& current = !m_queued.empty() ? m_queued
      : m_pendingLocalActiveProfile       ? *m_pendingLocalActiveProfile
                                          : activeProfile();
  return setActiveProfile(power::nextProfile(m_cycle, current, direction), feedback);
}

PowerProfilesChangeOrigin PowerProfilesService::consumeActiveProfileChangeOrigin(std::string_view profile) {
  if (!m_pendingLocalActiveProfile.has_value()) {
    return PowerProfilesChangeOrigin::External;
  }
  const bool matchesLocalRequest = *m_pendingLocalActiveProfile == profile;
  m_pendingLocalActiveProfile.reset();
  return matchesLocalRequest ? PowerProfilesChangeOrigin::Noctalia : PowerProfilesChangeOrigin::External;
}

void PowerProfilesService::emitChangedIfNeeded(PowerProfilesState next, bool stateSnapshot) {
  const bool firstSnapshot = stateSnapshot && !m_hasStateSnapshot;
  const bool stateChanged = next != m_state;
  const bool activeProfileChanged = next.activeProfile != m_state.activeProfile;
  const PowerProfilesChangeOrigin origin =
      activeProfileChanged ? consumeActiveProfileChangeOrigin(next.activeProfile) : PowerProfilesChangeOrigin::External;

  const bool catalogChanged =
      next.backend != m_state.backend || next.profiles != m_state.profiles || next.descriptions != m_state.descriptions;
  m_state = std::move(next);
  if (catalogChanged) {
    updateLists();
  }
  if (!m_switching && stateSnapshot) {
    m_pendingLocalActiveProfile.reset();
  }
  if (stateSnapshot) {
    m_hasStateSnapshot = true;
  }

  if ((firstSnapshot || stateChanged) && m_changeCallback) {
    m_changeCallback(m_state, origin);
  }
}

void PowerProfilesService::registerIpc(IpcService& ipc) {
  ipc.bind(noctalia::cli::msg::powerSet, [this](const std::string& args) -> std::string {
    const std::string profile = StringUtils::trim(args);
    if (profile.empty()) {
      return "error: profile required (power-set <profile>); typical values: performance, balanced, "
             "power-saver\n";
    }
    const auto& available = profiles();
    if (!available.empty() && !std::ranges::contains(available, profile)) {
      std::string suffix = "; available:";
      for (const auto& availableProfile : available) {
        suffix.push_back(' ');
        suffix += availableProfile;
      }
      suffix.push_back('\n');
      return "error: unknown profile \"" + profile + "\"" + suffix;
    }

    if (!setActiveProfile(profile, true)) {
      return "error: failed to set power profile\n";
    }
    return "ok\n";
  });
  ipc.bindCycle(noctalia::cli::msg::powerCycle, [this](const std::string& args) -> std::string {
    const std::string direction = StringUtils::trim(args);
    int step = 1;
    if (direction == "prev") {
      step = -1;
    } else if (!direction.empty() && direction != "next") {
      return "error: power-cycle takes next or prev\n";
    }
    if (!cycleActiveProfile(step, true)) {
      if (profiles().empty() && activeProfile().empty()) {
        return "error: could not cycle power profile (profile list not loaded)\n";
      }
      return "error: could not cycle power profile (set failed)\n";
    }
    return "ok\n";
  });
}
