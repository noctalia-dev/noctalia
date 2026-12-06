#include "pipewire/pipewire_service.h"

#include "config/config_service.h"
#include "core/log.h"
#include "ipc/ipc_arg_parse.h"
#include "ipc/ipc_service.h"
#include "pipewire/audio_media_class.h"
#include "pipewire/audio_route_selection.h"
#include "pipewire/pipewire_context.h"
#include "pipewire/pipewire_error.h"
#include "pipewire/privacy_capture_classification.h"
#include "pipewire/wireplumber_mixer.h"
#include "system/v4l2_camera.h"
#include "util/string_utils.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <climits>
#include <cmath>
#include <concepts>
#include <cstring>
#include <memory>
#include <optional>
#include <pipewire/device.h>
#include <pipewire/extensions/metadata.h>
#include <pipewire/keys.h>
#include <pipewire/pipewire.h>
#include <ranges>
#include <spa/param/bluetooth/type-info.h>
#include <spa/param/param.h>
#include <spa/param/profile.h>
#include <spa/param/props.h>
#include <spa/param/route.h>
#include <spa/pod/builder.h>
#include <spa/pod/iter.h>
#include <spa/pod/parser.h>
#include <spa/utils/defs.h>
#include <spa/utils/result.h>
#include <spa/utils/type.h>
#include <string>
#include <string_view>
#include <tuple>

// SPA's parse/build macros (spa_pod_parse_object, spa_pod_builder_add_object) expand to GNU
// statement expressions in this file; Clang reports them under -Wpedantic, GCC does not.
#ifdef __clang__
#pragma clang diagnostic ignored "-Wgnu-statement-expression-from-macro-expansion"
#endif

namespace {

  // Volume change thresholds.
  constexpr auto kVolumeStepDefault = 0.05F;
  constexpr auto kVolumeChangeEpsilon = 0.0001F;

  // Held-key relative adjustment: accumulate a gesture-local target so async read-back echoes
  // can't rubber-band the ramp; a gap past the window or a direction change restarts the gesture.
  constexpr auto kVolumeHoldWindow = std::chrono::milliseconds(800);
  constexpr auto kVolumeHoldMinIpcInterval = std::chrono::milliseconds(50);

  // Write guard: keep optimistic local volume briefly and ignore echoes within epsilon.
  constexpr auto kVolumeWriteGuardDuration = std::chrono::milliseconds(400);
  constexpr auto kVolumeWriteGuardEpsilon = 0.02F;
  constexpr auto kReconnectInitialDelay = std::chrono::milliseconds(250);
  constexpr auto kReconnectMaxDelay = std::chrono::seconds(5);
  // Camera node opens and closes come in bursts (browsers probe every device), and procfs may not
  // list the new descriptor yet when IN_OPEN arrives, so scans run once the burst has settled.
  constexpr auto kCameraScanDelay = std::chrono::milliseconds(500);
  constexpr auto kCameraScanCheckInterval = std::chrono::milliseconds(50);
  // Applications such as Discord briefly open every camera to query its capabilities. A direct
  // V4L2 user is reported only once it has held the device this long, so probes never show.
  constexpr auto kCameraHoldTime = std::chrono::seconds(3);

  // Milliseconds until deadline, rounded up and clamped to [0, INT_MAX].
  int pollMsUntil(std::chrono::steady_clock::time_point deadline, std::chrono::steady_clock::time_point now) noexcept {
    const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - now);
    return static_cast<int>(
        std::clamp(remaining, std::chrono::milliseconds::zero(), std::chrono::milliseconds{INT_MAX}).count()
    );
  }

  bool pipeWireVersionSupportsPassiveFollow(std::string_view version) {
    const auto majorEnd = version.find('.');
    if (majorEnd == std::string_view::npos) {
      return false;
    }

    std::uint32_t major = 0;
    const auto* const begin = version.data();
    const auto* const majorEndPtr = begin + majorEnd;
    const auto [majorPtr, majorError] = std::from_chars(begin, majorEndPtr, major);
    if (majorError != std::errc{} || majorPtr != majorEndPtr) {
      return false;
    }

    std::uint32_t minor = 0;
    const auto* const minorBegin = majorEndPtr + 1;
    const auto* const end = begin + version.size();
    const auto [minorPtr, minorError] = std::from_chars(minorBegin, end, minor);
    if (minorError != std::errc{} || minorPtr == minorBegin) {
      return false;
    }

    return major > 1 || (major == 1 && minor >= 7);
  }

  void onCoreInfo(void* data, const pw_core_info* info) {
    auto* svc = static_cast<PipeWireService*>(data);
    svc->onCoreInfo(info);
  }
  void onCoreDone(void* data, std::uint32_t id, int sequence) {
    auto* svc = static_cast<PipeWireService*>(data);
    svc->onCoreDone(id, sequence);
  }
  void onCoreError(void* data, std::uint32_t id, int sequence, int result, const char* message) {
    auto* svc = static_cast<PipeWireService*>(data);
    svc->onCoreError(id, sequence, result, message);
  }

  const pw_core_events kCoreEvents = {
      .version = PW_VERSION_CORE_EVENTS,
      .info = onCoreInfo,
      .done = onCoreDone,
      .error = onCoreError,
  };

  // Registry events.
  void onRegistryGlobal(
      void* data, std::uint32_t id, std::uint32_t, const char* type, std::uint32_t version, const spa_dict* props
  ) {
    auto* svc = static_cast<PipeWireService*>(data);
    svc->onRegistryGlobal(id, type, version, props);
  }

  void onRegistryGlobalRemove(void* data, std::uint32_t id) {
    auto* svc = static_cast<PipeWireService*>(data);
    svc->onRegistryGlobalRemove(id);
  }

  const pw_registry_events kRegistryEvents = {
      .version = PW_VERSION_REGISTRY_EVENTS,
      .global = onRegistryGlobal,
      .global_remove = onRegistryGlobalRemove,
  };

  void onClientInfo(void* data, const pw_client_info* info) {
    auto* client = static_cast<PipeWireService::ClientData*>(data);
    client->service->onClientInfo(client->id, info);
  }

  const pw_client_events kClientEvents = {
      .version = PW_VERSION_CLIENT_EVENTS,
      .info = onClientInfo,
      .permissions = nullptr,
  };

  // Device events
  void onDeviceInfo(void* data, const pw_device_info* info) {
    auto* dev = static_cast<PipeWireService::DeviceData*>(data);
    dev->service->onDeviceInfo(dev->id, info);
  }

  void
  onDeviceParam(void* data, int seq, std::uint32_t id, std::uint32_t index, std::uint32_t next, const spa_pod* param) {
    auto* dev = static_cast<PipeWireService::DeviceData*>(data);
    if (id == SPA_PARAM_EnumProfile || id == SPA_PARAM_Profile) {
      dev->service->onDeviceProfile(dev->id, seq, param);
      return;
    }
    dev->service->onDeviceParam(dev->id, id, index, next, param);
  }

  const pw_device_events kDeviceEvents = {
      .version = PW_VERSION_DEVICE_EVENTS,
      .info = onDeviceInfo,
      .param = onDeviceParam,
  };

  // Node events.
  void onNodeInfo(void* data, const pw_node_info* info) {
    auto* nd = static_cast<PipeWireService::NodeData*>(data);
    nd->service->onNodeInfo(nd->id, info);
  }

  void onNodeParam(void* data, int, std::uint32_t id, std::uint32_t index, std::uint32_t next, const spa_pod* param) {
    auto* nd = static_cast<PipeWireService::NodeData*>(data);
    nd->service->onNodeParam(nd->id, id, index, next, param);
  }

  const pw_node_events kNodeEvents = {
      .version = PW_VERSION_NODE_EVENTS,
      .info = onNodeInfo,
      .param = onNodeParam,
  };

  // default.audio.{sink,source} values are often JSON {"name":"…"} but may be a plain node.name string.
  std::string extractDefaultMetadataNodeName(std::string_view val) {
    constexpr std::string_view kNameKey = "\"name\"";
    const auto namePos = val.find(kNameKey);
    if (namePos != std::string_view::npos) {
      const auto colonPos = val.find(':', namePos + kNameKey.size());
      if (colonPos != std::string_view::npos) {
        std::size_t i = colonPos + 1;
        while (i < val.size() && (val[i] == ' ' || val[i] == '\t')) {
          ++i;
        }
        if (i < val.size() && val[i] == '"') {
          const std::size_t v0 = i + 1;
          const auto v1 = val.find('"', v0);
          if (v1 != std::string_view::npos && v1 > v0) {
            return std::string(val.substr(v0, v1 - v0));
          }
        }
      }
    }

    std::string_view s = val;
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\n' || s.front() == '\r')) {
      s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\n' || s.back() == '\r')) {
      s.remove_suffix(1);
    }
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
      s = s.substr(1, s.size() - 2);
      while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1);
      }
      while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
        s.remove_suffix(1);
      }
    }
    if (!s.empty()) {
      const char c = s.front();
      if (c != '{' && c != '[') {
        return std::string(s);
      }
    }
    return {};
  }

  // Default sink/source metadata.
  struct MetadataData {
    PipeWireService* service = nullptr;
    struct pw_metadata* proxy = nullptr;
    spa_hook* listener = nullptr;
  };

  constexpr Logger kLog("pipewire");

  // Deprecated per-stream routing key in the "default" metadata; PipeWire ships no PW_KEY_* for it.
  constexpr auto kMetadataTargetNodeKey = "target.node";
  constexpr auto kBluetoothMicSetting = "bluetooth.autoswitch-to-headset-profile";

  std::string bluetoothCodecLabel(std::int32_t profile) {
    const char* name =
        spa_type_to_short_name(static_cast<std::uint32_t>(profile) & 0xffffU, spa_type_bluetooth_audio_codec, "?");
    std::string label(name);
    std::ranges::transform(label, label.begin(), [](unsigned char ch) {
      return ch == '_' ? '-' : static_cast<char>(std::toupper(ch));
    });
    return label;
  }

  int onMetadataProperty(void* data, std::uint32_t subject, const char* key, const char*, const char* value) {
    if (key == nullptr) {
      return 0;
    }
    auto* md = static_cast<MetadataData*>(data);

    if (std::strcmp(key, "default.audio.sink") == 0 || std::strcmp(key, "default.audio.source") == 0) {
      if (value == nullptr) {
        return 0;
      }
      const std::string name = extractDefaultMetadataNodeName(std::string_view(value));
      if (!name.empty()) {
        spa_dict_item items[] = {{.key = key, .value = name.c_str()}};
        spa_dict dict{.flags = 0, .n_items = 1, .items = items};
        md->service->parseDefaultNodes(&dict);
      }
      return 0;
    }

    if (std::strcmp(key, kBluetoothMicSetting) == 0) {
      md->service->onBluetoothMicSetting(md->proxy, value == nullptr || std::strcmp(value, "true") == 0);
      return 0;
    }

    if (std::strcmp(key, PW_KEY_TARGET_OBJECT) == 0) {
      // value == nullptr means the property was cleared (route reset to default).
      md->service->onTargetObjectMetadata(subject, value != nullptr ? std::string(value) : std::string{});
      return 0;
    }

    return 0;
  }

  const pw_metadata_events kMetadataEvents = {
      .version = PW_VERSION_METADATA_EVENTS,
      .property = onMetadataProperty,
  };

  std::string dictGet(const spa_dict* dict, const char* key) {
    if (dict == nullptr) {
      return {};
    }
    const char* val = spa_dict_lookup(dict, key);
    return val != nullptr ? std::string(val) : std::string{};
  }

  bool dictHas(const spa_dict* dict, const char* key) {
    return dict != nullptr && spa_dict_lookup(dict, key) != nullptr;
  }

  bool isTruthyPipeWireProp(std::string_view value) { return value == "true" || value == "1"; }

  bool applyStreamFilterPropsFromDict(PipeWireService::NodeData& nd, const spa_dict* props, bool mergeOnly) {
    if (props == nullptr) {
      return false;
    }

    bool changed = false;
    auto updateStringField = [&](std::string& field, const char* key) {
      if (mergeOnly && !dictHas(props, key)) {
        return;
      }
      std::string value = dictGet(props, key);
      if (field != value) {
        field = std::move(value);
        changed = true;
      }
    };

    updateStringField(nd.linkGroup, PW_KEY_NODE_LINK_GROUP);

    const bool hasTargetObject = dictHas(props, PW_KEY_TARGET_OBJECT);
    const bool hasNodeTarget = dictHas(props, "node.target");
    if (!mergeOnly || hasTargetObject || hasNodeTarget) {
      std::string target = dictGet(props, PW_KEY_TARGET_OBJECT);
      if (target.empty()) {
        target = dictGet(props, "node.target");
      }
      if (nd.targetObject != target) {
        nd.targetObject = std::move(target);
        changed = true;
      }
    }

    if (!mergeOnly || dictHas(props, PW_KEY_NODE_PASSIVE)) {
      const bool passive = isTruthyPipeWireProp(dictGet(props, PW_KEY_NODE_PASSIVE));
      if (nd.nodePassive != passive) {
        nd.nodePassive = passive;
        changed = true;
      }
    }

    if (!mergeOnly || dictHas(props, "stream.capture.sink")) {
      const bool captureSink = isTruthyPipeWireProp(dictGet(props, "stream.capture.sink"));
      if (nd.streamCaptureSink != captureSink) {
        nd.streamCaptureSink = captureSink;
        changed = true;
      }
    }
    return changed;
  }

  template <std::integral T> T parseIntegerOr(const std::string& value, T fallback) {
    if (value.empty()) {
      return fallback;
    }
    T out = fallback;
    const auto* begin = value.data();
    const auto* end = value.data() + value.size();
    const auto [ptr, ec] = std::from_chars(begin, end, out);
    if (ec != std::errc{} || ptr != end) {
      return fallback;
    }
    return out;
  }

  std::uint32_t parseUint32Or(const std::string& value, std::uint32_t fallback = 0) {
    return parseIntegerOr(value, fallback);
  }

  std::uint64_t parseUint64Or(const std::string& value, std::uint64_t fallback = 0) {
    return parseIntegerOr(value, fallback);
  }

  std::int32_t parseInt32Or(const std::string& value, std::int32_t fallback = kAnyProfileDevice) {
    return parseIntegerOr(value, fallback);
  }

  std::optional<float> parseFloat(const std::string& value) {
    if (value.empty()) {
      return std::nullopt;
    }
    return StringUtils::parseDotDecimal<float>(value);
  }

  std::optional<bool> parseBool(const std::string& value) {
    if (value.empty()) {
      return std::nullopt;
    }
    if (value == "1" || value == "true" || value == "yes" || value == "on") {
      return true;
    }
    if (value == "0" || value == "false" || value == "no" || value == "off") {
      return false;
    }
    return std::nullopt;
  }

  bool applyClientPropsFromDict(PipeWireService::ClientData& client, const spa_dict* props) {
    if (props == nullptr) {
      return false;
    }

    bool changed = false;
    auto assignIfBetter = [&changed](std::string& field, std::string value) {
      if (!value.empty() && field != value) {
        field = std::move(value);
        changed = true;
      }
    };

    std::string name = dictGet(props, "application.name");
    if (name.empty()) {
      name = dictGet(props, "client.name");
    }
    assignIfBetter(client.name, std::move(name));

    std::string appId = dictGet(props, "application.id");
    if (appId.ends_with(".desktop")) {
      appId.erase(appId.size() - std::string_view(".desktop").size());
    }
    assignIfBetter(client.appId, std::move(appId));

    assignIfBetter(client.binary, dictGet(props, "application.process.binary"));

    std::string iconName = dictGet(props, "application.icon-name");
    if (iconName.empty()) {
      iconName = dictGet(props, "node.icon-name");
    }
    assignIfBetter(client.iconName, std::move(iconName));

    return changed;
  }

  void parseVolumeArrayProp(const spa_pod_prop* prop, float& outVolume, std::uint32_t* outChannelCount = nullptr) {
    if (prop == nullptr) {
      return;
    }
    std::uint32_t nVals = 0;
    std::uint32_t choiceType = SPA_CHOICE_None;
    const spa_pod* inner = spa_pod_get_values(&prop->value, &nVals, &choiceType);
    (void)nVals;
    (void)choiceType;
    if (inner == nullptr) {
      return;
    }
    if (spa_pod_is_array(inner)) {
      const auto* arr = reinterpret_cast<const spa_pod_array*>(inner);
      const auto n = static_cast<std::uint32_t>(SPA_POD_ARRAY_N_VALUES(arr));
      const std::uint32_t elemSize = SPA_POD_ARRAY_VALUE_SIZE(arr);
      const std::uint32_t elemType = SPA_POD_ARRAY_VALUE_TYPE(arr);
      if (n > 0 && elemType == SPA_TYPE_Float && elemSize == sizeof(float)) {
        const auto* samples = static_cast<const float*>(SPA_POD_ARRAY_VALUES(arr));
        float maxVol = 0.0F;
        for (std::uint32_t i = 0; i < n; ++i) {
          const float cubic = samples[i];
          const float linear = std::cbrt(std::max(0.0F, cubic));
          maxVol = std::max(linear, maxVol);
        }
        outVolume = maxVol;
        if (outChannelCount != nullptr) {
          *outChannelCount = n;
        }
        return;
      }
    }
    float cubic = 0.0F;
    if (spa_pod_get_float(inner, &cubic) == 0) {
      outVolume = std::cbrt(std::max(0.0F, cubic));
      if (outChannelCount != nullptr) {
        *outChannelCount = 1;
      }
    }
  }

  struct ParsedPropsVolumes {
    float channelVol = 1.0F;
    float scalarVol = 1.0F;
    float softVol = 1.0F;
    std::uint32_t channelCount = 0;
    bool hasChannel = false;
    bool hasScalar = false;
    bool hasSoft = false;
  };

  void parsePropsObjectVolumeFields(const spa_pod* propsPod, ParsedPropsVolumes basis, ParsedPropsVolumes* out) {
    *out = basis;
    out->hasChannel = false;
    out->hasScalar = false;
    out->hasSoft = false;
    if (propsPod == nullptr) {
      return;
    }
    const auto* obj = reinterpret_cast<const spa_pod_object*>(propsPod);
    const spa_pod_prop* prop = nullptr;
    SPA_POD_OBJECT_FOREACH(obj, prop) {
      if (prop->key == SPA_PROP_channelVolumes) {
        parseVolumeArrayProp(prop, out->channelVol, &out->channelCount);
        out->hasChannel = true;
      } else if (prop->key == SPA_PROP_volume) {
        std::uint32_t nVals = 0;
        std::uint32_t choiceType = SPA_CHOICE_None;
        const spa_pod* inner = spa_pod_get_values(&prop->value, &nVals, &choiceType);
        (void)nVals;
        (void)choiceType;
        float cubic = 0.0F;
        if (inner != nullptr && spa_pod_get_float(inner, &cubic) == 0) {
          out->scalarVol = std::cbrt(std::max(0.0F, cubic));
          out->hasScalar = true;
        }
      } else if (prop->key == SPA_PROP_softVolumes) {
        parseVolumeArrayProp(prop, out->softVol);
        out->hasSoft = true;
      }
    }
  }

  void mergeParsedVolumesIntoNode(PipeWireService::NodeData& nd, const ParsedPropsVolumes& p) {
    if (p.hasChannel) {
      nd.volume = p.channelVol;
      nd.channelCount = p.channelCount;
    } else if (p.hasScalar) {
      nd.volume = p.scalarVol;
    } else if (p.hasSoft) {
      nd.volume = p.softVol;
    }
  }

  float resolvedVolume(const ParsedPropsVolumes& p) {
    if (p.hasChannel) {
      return p.channelVol;
    }
    if (p.hasScalar) {
      return p.scalarVol;
    }
    if (p.hasSoft) {
      return p.softVol;
    }
    return -1.0F;
  }

  bool shouldRejectVolumeWrite(const PipeWireService::NodeData& nd, float candidateVol) {
    if (nd.lastWrittenVolume < 0.0F) {
      return false;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= nd.volumeWriteGuardUntil) {
      return false;
    }
    return std::abs(candidateVol - nd.lastWrittenVolume) > kVolumeWriteGuardEpsilon;
  }

  void confirmVolumeWrite(PipeWireService::NodeData& nd, float candidateVol) {
    if (nd.lastWrittenVolume < 0.0F) {
      return;
    }
    if (std::abs(candidateVol - nd.lastWrittenVolume) <= kVolumeWriteGuardEpsilon) {
      nd.volumeWriteGuardUntil = {};
    }
  }

  bool mergeIncomingVolumes(PipeWireService::NodeData& nd, const ParsedPropsVolumes& p) {
    const float candidate = resolvedVolume(p);
    if (candidate >= 0.0F && shouldRejectVolumeWrite(nd, candidate)) {
      return false;
    }
    mergeParsedVolumesIntoNode(nd, p);
    if (candidate >= 0.0F) {
      confirmVolumeWrite(nd, candidate);
    }
    return true;
  }

  // Device ParamRoute updates are per-direction; applying every route's volume to all nodes on the same
  // device.id merges playback and capture on combo hardware (see activeRouteForDirection).
  bool routeVolumeDirectionMatchesNode(std::string_view mediaClass, std::uint32_t routeDirection) {
    if (mediaClass == "Audio/Sink") {
      return routeDirection == SPA_DIRECTION_OUTPUT;
    }
    if (mediaClass == "Audio/Source") {
      return routeDirection == SPA_DIRECTION_INPUT;
    }
    return true;
  }

  void upsertRoute(std::vector<PipeWireService::DeviceRouteData>& routes, PipeWireService::DeviceRouteData route) {
    const std::int32_t lookupIndex = route.index >= 0 ? route.index : -1;
    if (lookupIndex < 0) {
      return;
    }
    const auto existing = std::ranges::find(routes, lookupIndex, &PipeWireService::DeviceRouteData::index);
    if (existing == routes.end()) {
      routes.push_back(route);
      return;
    }
    *existing = route;
  }

  std::uint32_t routeDirectionForMediaClass(std::string_view mediaClass) {
    if (mediaClass == "Audio/Source") {
      return SPA_DIRECTION_INPUT;
    }
    if (mediaClass == "Audio/Sink") {
      return SPA_DIRECTION_OUTPUT;
    }
    return 0;
  }

  constexpr auto kPrivacyAudioNodeClasses = std::to_array<std::string_view>({
      "Stream/Input/Audio",
  });

  constexpr auto kMicrophoneSourceClasses = std::to_array<std::string_view>({
      "Audio/Source",
  });

  constexpr auto kCameraSourceClasses = std::to_array<std::string_view>({
      "Video/Source",
  });

  constexpr auto kVideoCaptureConsumerClasses = std::to_array<std::string_view>({
      "Stream/Input/Video",
  });

  constexpr auto kScreenShareNamePrefixes = std::to_array<std::string_view>({
      "xdpw-stream",
      "xdph-streaming",
      "gsr-default",
      "game capture",
      "screen",
      "desktop",
      "display",
      "cast",
      "webrtc",
  });

  constexpr auto kScreenShareExactNames = std::to_array<std::string_view>({
      "gsr-default_output",
  });

  constexpr auto kScreenShareWeakNamePrefixes = std::to_array<std::string_view>({
      "v4l2",
  });

  constexpr auto kScreenShareNameFragments = std::to_array<std::string_view>({
      "screen-cast",
      "screen-capture",
      "desktop-capture",
      "monitor-capture",
      "window-capture",
      "game-capture",
  });

  bool isProgramStreamClass(std::string_view mediaClass) { return mediaClass == "Stream/Output/Audio"; }

  bool isPrivacyCandidateClass(std::string_view mediaClass) {
    return std::ranges::contains(kPrivacyAudioNodeClasses, mediaClass)
        || (mediaClass.contains("Video") && !mediaClass.contains("Audio"));
  }

  std::string lowercaseAscii(std::string_view value) {
    std::string out(value);
    std::ranges::transform(out, out.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return out;
  }

  bool matchesScreenShareName(std::string_view mediaName, bool includeWeakPrefixes) {
    if (mediaName.empty()) {
      return false;
    }

    const std::string lower = lowercaseAscii(mediaName);
    return std::ranges::any_of(
               kScreenShareNamePrefixes, [&lower](std::string_view prefix) { return lower.starts_with(prefix); }
           )
        || (includeWeakPrefixes
            && std::ranges::any_of(
                kScreenShareWeakNamePrefixes, [&lower](std::string_view prefix) { return lower.starts_with(prefix); }
            ))
        || std::ranges::contains(kScreenShareExactNames, lower)
        || std::ranges::any_of(kScreenShareNameFragments, [&lower](std::string_view fragment) {
             return lower.contains(fragment);
           });
  }

  bool isMicrophoneSource(const PipeWireService::NodeData& nd) {
    return std::ranges::contains(kMicrophoneSourceClasses, nd.mediaClass);
  }

  bool isAudioCaptureConsumer(const PipeWireService::NodeData& nd) {
    return noctalia::pipewire::isPrivacyAudioCaptureConsumer({
        .mediaClass = nd.mediaClass,
        .linkGroup = nd.linkGroup,
        .nodePassive = nd.nodePassive,
        .streamCaptureSink = nd.streamCaptureSink,
    });
  }

  bool isCameraSource(const PipeWireService::NodeData& nd) {
    return std::ranges::contains(kCameraSourceClasses, nd.mediaClass);
  }

  bool isVideoCaptureConsumer(const PipeWireService::NodeData& nd) {
    return std::ranges::contains(kVideoCaptureConsumerClasses, nd.mediaClass);
  }

  bool isScreenSource(const PipeWireService::NodeData& nd) {
    if (!nd.mediaClass.contains("Video") || nd.mediaClass.contains("Audio")) {
      return false;
    }

    if (matchesScreenShareName(nd.mediaName, true) || matchesScreenShareName(nd.streamTitle, false)) {
      return true;
    }

    if (isCameraSource(nd)) {
      return matchesScreenShareName(nd.name, false);
    }
    return matchesScreenShareName(nd.name, true);
  }

  std::string privacyAppName(const PipeWireService::NodeData& nd) {
    if (!nd.applicationName.empty()) {
      return nd.applicationName;
    }
    if (!nd.streamTitle.empty()) {
      return nd.streamTitle;
    }
    if (!nd.description.empty()) {
      return nd.description;
    }
    return nd.name;
  }

  std::optional<PrivacyCaptureKind>
  classifyPrivacyCapture(const PipeWireService::NodeData& source, const PipeWireService::NodeData& consumer) {
    if (isMicrophoneSource(source) && isAudioCaptureConsumer(consumer)) {
      return PrivacyCaptureKind::Microphone;
    }

    if (isScreenSource(source) && isVideoCaptureConsumer(consumer)) {
      return PrivacyCaptureKind::Screen;
    }

    if (isCameraSource(source) && isVideoCaptureConsumer(consumer)) {
      return PrivacyCaptureKind::Camera;
    }

    return std::nullopt;
  }

  // QEMU's libvirt PipeWire backend (node.name "qemu-system-<arch>") is a program stream that needs
  // special handling: it sets target.object and never sets application.name.
  bool isQemuStreamNode(const PipeWireService::NodeData& nd) {
    return isProgramStreamClass(nd.mediaClass) && nd.name.starts_with("qemu-system-");
  }

  bool hasProgramStreamIdentity(const PipeWireService::NodeData& nd) {
    if (isQemuStreamNode(nd)) {
      return true;
    }
    return !nd.applicationName.empty() || !nd.applicationId.empty() || !nd.applicationBinary.empty();
  }

  bool isProgramOutputNode(const PipeWireService::NodeData& nd) {
    // Match the "Streams" pavucontrol shows: Stream/Output/Audio without node.link-group /
    // node.passive (loopback and filter endpoints). Streams that pin a sink via target.object
    // (Telegram/OpenAL, etc.) stay visible when they have client/app identity; anonymous
    // target.object nodes are still treated as filter plumbing.
    if (!isProgramStreamClass(nd.mediaClass) || !nd.streamClassificationReady) {
      return false;
    }
    if (!nd.linkGroup.empty() || nd.nodePassive) {
      return false;
    }
    if (!nd.targetObject.empty() && !hasProgramStreamIdentity(nd)) {
      return false;
    }
    return true;
  }

} // namespace

PipeWireService::PipeWireService() {
  pw_init(nullptr, nullptr);

  m_loop = pw_loop_new(nullptr);
  if (m_loop == nullptr) {
    throw std::runtime_error("pipewire: failed to create loop");
  }

  m_context = pw_context_new(
      m_loop,
      pw_properties_new(noctalia::pipewire::kContextRtModuleKey, noctalia::pipewire::kContextRtModuleDisabled, nullptr),
      0
  );
  if (m_context == nullptr) {
    pw_loop_destroy(m_loop);
    throw std::runtime_error("pipewire: failed to create context");
  }

  pw_loop_enter(m_loop);
  // Applications may already hold a camera open before the shell starts.
  m_cameraScanAt = std::chrono::steady_clock::now();
  if (!connectRemote()) {
    kLog.warn("PipeWire daemon unavailable at startup; retrying in the background");
    scheduleReconnect();
  }
}

PipeWireService::~PipeWireService() {
  if (m_cameraScan.valid()) {
    m_cameraScan.wait();
  }
  disconnectRemote(false);
  if (m_context != nullptr) {
    pw_context_destroy(m_context);
  }
  if (m_loop != nullptr) {
    pw_loop_leave(m_loop);
    pw_loop_destroy(m_loop);
  }

  pw_deinit();
}

bool PipeWireService::connectRemote() {
  if (m_core != nullptr || m_context == nullptr || m_loop == nullptr) {
    return m_core != nullptr;
  }

  m_connectionLossPending = false;
  m_serverVersion.clear();
  m_serverSupportsPassiveFollow = false;
  m_initialSyncSequence = -1;
  m_reconnecting = m_hasConnected;
  m_connectionAnnouncementPending = true;

  m_core = pw_context_connect(m_context, nullptr, 0);
  if (m_core == nullptr) {
    return false;
  }

  m_coreListener = new spa_hook{};
  spa_zero(*m_coreListener);
  pw_core_add_listener(m_core, m_coreListener, &kCoreEvents, this);

  m_registry = pw_core_get_registry(m_core, PW_VERSION_REGISTRY, 0);
  if (m_registry == nullptr) {
    disconnectRemote(false);
    return false;
  }

  m_registryListener = new spa_hook{};
  spa_zero(*m_registryListener);
  pw_registry_add_listener(m_registry, m_registryListener, &kRegistryEvents, this);

  m_initialSyncSequence = pw_core_sync(m_core, PW_ID_CORE, 0);
  if (m_initialSyncSequence < 0) {
    disconnectRemote(true);
    return false;
  }

  m_reconnectAt = {};
  m_reconnectDelay = kReconnectInitialDelay;

  while (pw_loop_iterate(m_loop, 0) > 0) {
  }
  if (m_connectionLossPending) {
    disconnectRemote(true);
    return false;
  }
  rebuildState();
  return true;
}

void PipeWireService::disconnectRemote(bool notifyState) {
  m_pendingDefaultAudioDevicePropsEnum = false;
  m_initialSyncSequence = -1;

  // Destroy node proxies and their listeners.
  for (auto& [id, nd] : m_nodes) {
    (void)id;
    if (nd->listener != nullptr) {
      spa_hook_remove(nd->listener);
      delete nd->listener;
    }
    if (nd->proxy != nullptr) {
      pw_proxy_destroy(reinterpret_cast<pw_proxy*>(nd->proxy));
    }
  }
  m_nodes.clear();

  for (auto& [id, client] : m_clients) {
    (void)id;
    if (client.listener != nullptr) {
      spa_hook_remove(client.listener);
      delete client.listener;
    }
    if (client.proxy != nullptr) {
      pw_proxy_destroy(reinterpret_cast<pw_proxy*>(client.proxy));
    }
  }
  m_clients.clear();

  for (auto& [id, device] : m_devices) {
    (void)id;
    if (device.listener != nullptr) {
      spa_hook_remove(device.listener);
      delete device.listener;
    }
    if (device.proxy != nullptr) {
      pw_proxy_destroy(reinterpret_cast<pw_proxy*>(device.proxy));
    }
  }
  m_devices.clear();
  m_links.clear();
  m_metadataTargetObjects.clear();

  for (auto& cleanup : m_metadataCleanups) {
    cleanup();
  }
  m_metadataCleanups.clear();
  m_defaultMetadata = nullptr;
  m_bluetoothMicEnabled.reset();
  m_defaultSinkName.clear();
  m_defaultSourceName.clear();

  if (notifyState) {
    rebuildState();
  } else {
    m_state = {};
    m_privacyState = {};
  }

  if (m_registryListener != nullptr) {
    spa_hook_remove(m_registryListener);
    delete m_registryListener;
    m_registryListener = nullptr;
  }

  if (m_registry != nullptr) {
    pw_proxy_destroy(reinterpret_cast<pw_proxy*>(m_registry));
    m_registry = nullptr;
  }
  if (m_coreListener != nullptr) {
    spa_hook_remove(m_coreListener);
    delete m_coreListener;
    m_coreListener = nullptr;
  }
  if (m_core != nullptr) {
    pw_core_disconnect(m_core);
    m_core = nullptr;
  }

  m_serverVersion.clear();
  m_serverSupportsPassiveFollow = false;
  m_connectionLossPending = false;
  m_connectionAnnouncementPending = false;
}

void PipeWireService::onCoreInfo(const pw_core_info* info) {
  if (info == nullptr || info->version == nullptr) {
    kLog.warn("received PipeWire core info without a version");
    return;
  }
  m_serverVersion = info->version;
  m_serverSupportsPassiveFollow = pipeWireVersionSupportsPassiveFollow(m_serverVersion);
}

void PipeWireService::onCoreDone(std::uint32_t id, int sequence) {
  if (id == PW_ID_CORE && sequence == m_initialSyncSequence) {
    enumDefaultAudioDeviceParams();
    announceConnection();
  }
}

void PipeWireService::announceConnection() {
  if (!m_connectionAnnouncementPending) {
    return;
  }
  m_connectionAnnouncementPending = false;
  m_hasConnected = true;

  if (m_serverVersion.empty()) {
    kLog.warn("daemon version unavailable; using node.passive=true for the spectrum stream");
  } else if (m_reconnecting) {
    kLog.info("reconnected to daemon {}", m_serverVersion);
  } else {
    kLog.info("connected to daemon {} (client library {})", m_serverVersion, pw_get_library_version());
  }
  // hasConnected() turns true here even when no node changed.
  emitChanged();
}

void PipeWireService::onCoreError(std::uint32_t id, int sequence, int result, const char* message) {
  const char* const detail = message != nullptr ? message : "unknown";
  switch (noctalia::pipewire::classifyError(id, result)) {
  case noctalia::pipewire::ErrorDisposition::Reconnect:
    kLog.warn("core connection error seq={} result={} ({}): {}", sequence, result, spa_strerror(result), detail);
    m_connectionLossPending = true;
    return;
  case noctalia::pipewire::ErrorDisposition::StaleObject:
    kLog.debug("request target {} seq={} no longer available: {}", id, sequence, detail);
    return;
  case noctalia::pipewire::ErrorDisposition::Report:
    break;
  }

  kLog.warn("PipeWire error id={} seq={} result={} ({}): {}", id, sequence, result, spa_strerror(result), detail);
}

int PipeWireService::fd() const noexcept {
  if (m_loop == nullptr || m_core == nullptr) {
    return -1;
  }
  auto* loop = m_loop;
  return pw_loop_get_fd(loop);
}

int PipeWireService::pollTimeoutMs() const noexcept {
  const auto now = std::chrono::steady_clock::now();
  int timeout = m_cameraScanAt.has_value() ? pollMsUntil(*m_cameraScanAt, now) : -1;
  if (m_core == nullptr && m_reconnectAt.time_since_epoch().count() != 0) {
    const int reconnect = pollMsUntil(m_reconnectAt, now);
    timeout = timeout < 0 ? reconnect : std::min(timeout, reconnect);
  }
  return timeout;
}

void PipeWireService::dispatchCamera() {
  if (m_cameraWatch.drain()) {
    requestCameraScan(std::chrono::steady_clock::now());
  }
}

void PipeWireService::requestCameraScan(std::chrono::steady_clock::time_point now) {
  if (m_cameraScan.valid()) {
    m_cameraRescan = true;
    return;
  }
  // Never postpone an existing deadline, so a continuous event stream cannot delay the scan
  // forever, but pull a later hold confirmation forward so a quick close is not missed.
  const auto deadline = now + kCameraScanDelay;
  if (!m_cameraScanAt.has_value() || deadline < *m_cameraScanAt) {
    m_cameraScanAt = deadline;
  }
}

void PipeWireService::pollCameraApps() {
  const auto now = std::chrono::steady_clock::now();
  if (!m_cameraScanAt.has_value() || now < *m_cameraScanAt) {
    return;
  }

  if (!m_cameraScan.valid()) {
    try {
      m_cameraScan = std::async(std::launch::async, [] { return v4l2CameraApps(); });
      m_cameraScanAt = now + kCameraScanCheckInterval;
    } catch (const std::exception& e) {
      kLog.warn("could not start camera scan: {}", e.what());
      m_cameraScanAt.reset();
    }
    return;
  }
  if (m_cameraScan.wait_for(std::chrono::milliseconds::zero()) != std::future_status::ready) {
    m_cameraScanAt = now + kCameraScanCheckInterval;
    return;
  }

  // Schedule the follow-up before rebuildState so a change callback sees consistent scan state.
  m_cameraScanAt.reset();
  if (m_cameraRescan) {
    m_cameraRescan = false;
    m_cameraScanAt = now + kCameraScanDelay;
  }
  try {
    auto apps = m_cameraScan.get();
    std::vector<std::string> confirmed;
    std::vector<PendingCameraApp> pending;
    for (auto& app : apps) {
      if (std::ranges::binary_search(m_cameraApps, app)) {
        confirmed.push_back(std::move(app));
        continue;
      }
      // Pending users missing from this scan are dropped, so a reopen starts a new hold.
      const auto it = std::ranges::find(m_cameraPending, app, &PendingCameraApp::app);
      const auto firstSeen = it != m_cameraPending.end() ? it->firstSeen : now;
      if (now - firstSeen >= kCameraHoldTime) {
        confirmed.push_back(std::move(app));
      } else {
        const auto confirmAt = firstSeen + kCameraHoldTime;
        if (!m_cameraScanAt.has_value() || confirmAt < *m_cameraScanAt) {
          m_cameraScanAt = confirmAt;
        }
        pending.push_back({.app = std::move(app), .firstSeen = firstSeen});
      }
    }
    m_cameraPending = std::move(pending);
    if (confirmed != m_cameraApps) {
      m_cameraApps = std::move(confirmed);
      rebuildState();
    }
  } catch (const std::exception& e) {
    kLog.warn("camera scan failed: {}", e.what());
  }
}

void PipeWireService::dispatch() {
  pollCameraApps();
  if (m_loop == nullptr) {
    return;
  }

  if (m_core == nullptr) {
    if (m_reconnectAt.time_since_epoch().count() != 0
        && std::chrono::steady_clock::now() >= m_reconnectAt
        && !connectRemote()) {
      scheduleReconnect();
    }

    return;
  }

  int result = 0;
  do {
    result = pw_loop_iterate(m_loop, 0);
  } while (result > 0 && !m_connectionLossPending);
  if (result < 0 && result != -EINTR) {
    kLog.warn("PipeWire dispatch failed: {}", spa_strerror(result));
    m_connectionLossPending = true;
  }
  if (m_connectionLossPending) {
    handleConnectionLoss();
    return;
  }

  if (m_pendingDefaultAudioDevicePropsEnum) {
    m_pendingDefaultAudioDevicePropsEnum = false;
    enumDefaultAudioDeviceParams();
    do {
      result = pw_loop_iterate(m_loop, 0);
    } while (result > 0 && !m_connectionLossPending);
    if (result < 0 && result != -EINTR) {
      kLog.warn("PipeWire parameter dispatch failed: {}", spa_strerror(result));
      m_connectionLossPending = true;
    }
    if (m_connectionLossPending) {
      handleConnectionLoss();
    }
  }
}

void PipeWireService::scheduleReconnect() {
  m_reconnectAt = std::chrono::steady_clock::now() + m_reconnectDelay;
  kLog.info("retrying PipeWire connection in {}ms", m_reconnectDelay.count());
  m_reconnectDelay =
      std::min(m_reconnectDelay * 2, std::chrono::duration_cast<std::chrono::milliseconds>(kReconnectMaxDelay));
}

void PipeWireService::handleConnectionLoss() {
  kLog.warn("PipeWire connection lost; audio devices will be unavailable until reconnection");
  disconnectRemote(true);
  scheduleReconnect();
}

void PipeWireService::enumDefaultAudioDeviceParams() {
  for (auto& [id, nd] : m_nodes) {
    (void)id;
    if (nd == nullptr || nd->proxy == nullptr) {
      continue;
    }
    if (nd->mediaClass != "Audio/Sink" && nd->mediaClass != "Audio/Source") {
      continue;
    }
    if (nd->hasReadablePropsParam) {
      pw_node_enum_params(nd->proxy, 0, SPA_PARAM_Props, 0, UINT32_MAX, nullptr);
    }
    if (nd->hasReadableRouteParam) {
      pw_node_enum_params(nd->proxy, 0, SPA_PARAM_Route, 0, UINT32_MAX, nullptr);
    }
  }
}

const AudioNode* PipeWireService::defaultSink() const noexcept {
  for (const auto& sink : m_state.sinks) {
    if (sink.isDefault) {
      return &sink;
    }
  }
  return nullptr;
}

const AudioNode* PipeWireService::defaultSource() const noexcept {
  for (const auto& source : m_state.sources) {
    if (source.isDefault) {
      return &source;
    }
  }
  return nullptr;
}

std::string audioDeviceLabel(const AudioNode& node) { return !node.description.empty() ? node.description : node.name; }

void PipeWireService::onRegistryGlobal(std::uint32_t id, const char* type, std::uint32_t, const spa_dict* props) {
  if (std::strcmp(type, PW_TYPE_INTERFACE_Client) == 0) {
    ClientData client;
    client.service = this;
    client.id = id;
    applyClientPropsFromDict(client, props);
    auto [it, inserted] = m_clients.insert_or_assign(id, std::move(client));

    auto& stored = it->second;
    if (inserted) {
      auto* proxy = static_cast<pw_client*>(pw_registry_bind(m_registry, id, type, PW_VERSION_CLIENT, sizeof(void*)));
      if (proxy != nullptr) {
        stored.proxy = proxy;
        stored.listener = new spa_hook{};
        spa_zero(*stored.listener);
        pw_client_add_listener(proxy, stored.listener, &kClientEvents, &stored);
      }
    }

    for (auto& [_, node] : m_nodes) {
      if (node != nullptr) {
        refreshNodeIdentity(*node);
      }
    }
    // New client metadata can improve already-known stream node identity.
    rebuildState();
    return;
  }

  if (std::strcmp(type, PW_TYPE_INTERFACE_Device) == 0) {
    DeviceData device;
    device.service = this;
    device.id = id;
    auto [it, inserted] = m_devices.insert_or_assign(id, std::move(device));

    auto& stored = it->second;
    if (inserted) {
      auto* proxy = static_cast<pw_device*>(pw_registry_bind(m_registry, id, type, PW_VERSION_DEVICE, sizeof(void*)));
      if (proxy != nullptr) {
        stored.proxy = proxy;
        stored.listener = new spa_hook{};
        spa_zero(*stored.listener);
        pw_device_add_listener(proxy, stored.listener, &kDeviceEvents, &stored);
        std::uint32_t params[] = {SPA_PARAM_Route};
        pw_device_subscribe_params(proxy, params, 1);
      }
    }
    return;
  }

  if (std::strcmp(type, PW_TYPE_INTERFACE_Link) == 0) {
    LinkData link;
    link.id = id;
    link.outputNodeId = parseUint32Or(dictGet(props, PW_KEY_LINK_OUTPUT_NODE));
    link.inputNodeId = parseUint32Or(dictGet(props, PW_KEY_LINK_INPUT_NODE));
    if (link.outputNodeId != 0 && link.inputNodeId != 0) {
      m_links.insert_or_assign(id, link);
      rebuildState();
    }
    return;
  }

  // Track audio nodes and privacy-relevant stream nodes.
  if (std::strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
    std::string mediaClass = dictGet(props, PW_KEY_MEDIA_CLASS);
    normalizeAudioMediaClass(mediaClass);

    if (!isTrackedNodeClass(mediaClass)) {
      return;
    }

    auto nd = std::make_unique<NodeData>();
    nd->service = this;
    nd->id = id;
    nd->serial = parseUint64Or(dictGet(props, PW_KEY_OBJECT_SERIAL));
    nd->name = dictGet(props, PW_KEY_NODE_NAME);
    nd->description = dictGet(props, PW_KEY_NODE_DESCRIPTION);
    if (nd->description.empty()) {
      nd->description = dictGet(props, PW_KEY_NODE_NICK);
    }
    if (nd->description.empty()) {
      nd->description = nd->name;
    }
    nd->clientId = parseUint32Or(dictGet(props, "client.id"));
    nd->deviceId = parseUint32Or(dictGet(props, "device.id"));
    nd->profileDevice = parseInt32Or(dictGet(props, "card.profile.device"));
    nd->applicationName = dictGet(props, "application.name");
    if (nd->applicationName.empty()) {
      nd->applicationName = dictGet(props, "client.name");
    }
    nd->applicationId = dictGet(props, "application.id");
    if (nd->applicationId.ends_with(".desktop")) {
      nd->applicationId.erase(nd->applicationId.size() - std::string_view(".desktop").size());
    }
    nd->applicationBinary = dictGet(props, "application.process.binary");
    if (nd->applicationName.empty()) {
      nd->applicationName = nd->applicationBinary;
    }
    if (nd->applicationName.empty()) {
      nd->applicationName = nd->description;
    }

    nd->streamTitle = dictGet(props, "media.title");
    nd->mediaName = dictGet(props, "media.name");
    if (nd->streamTitle.empty()) {
      nd->streamTitle = nd->mediaName;
    }
    if (nd->streamTitle.empty()) {
      nd->streamTitle = dictGet(props, "node.nick");
    }
    if (nd->streamTitle.empty()) {
      nd->streamTitle = dictGet(props, PW_KEY_NODE_DESCRIPTION);
    }

    nd->iconName = dictGet(props, "application.icon-name");
    if (nd->iconName.empty()) {
      nd->iconName = dictGet(props, "node.icon-name");
    }
    if (nd->iconName.empty()) {
      nd->iconName = nd->applicationBinary;
    }
    nd->mediaClass = mediaClass;
    applyStreamFilterPropsFromDict(*nd, props, false);
    const bool audioDeviceNode = mediaClass == "Audio/Sink" || mediaClass == "Audio/Source";
    applyVolumePropsFromDict(*nd, props, !audioDeviceNode);
    refreshNodeIdentity(*nd);

    // Bind to the node to receive param updates
    auto* proxy = static_cast<pw_node*>(pw_registry_bind(m_registry, id, type, PW_VERSION_NODE, sizeof(void*)));
    if (proxy != nullptr) {
      nd->proxy = proxy;
      nd->listener = new spa_hook{};
      spa_zero(*nd->listener);
      pw_node_add_listener(proxy, nd->listener, &kNodeEvents, nd.get());

      // Subscribe to Props param changes
      std::uint32_t params[] = {SPA_PARAM_Props, SPA_PARAM_Route};
      pw_node_subscribe_params(proxy, params, 2);
    }

    m_nodes[id] = std::move(nd);
    NodeData& stored = *m_nodes[id];
    if (stored.mediaClass == "Audio/Sink" || stored.mediaClass == "Audio/Source") {
      m_pendingDefaultAudioDevicePropsEnum = true;
      rebuildState();
    } else if (stored.mediaClass != "Stream/Output/Audio") {
      rebuildState();
    }
    // Stream/Output/Audio nodes wait for pw_node_info before appearing in Application Volumes.
  }

  // Track metadata for default sink/source names
  if (std::strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0) {
    std::string name = dictGet(props, PW_KEY_METADATA_NAME);
    pw_metadata** slot = name == "default" ? &m_defaultMetadata
        : name == "sm-settings"            ? &m_settingsMetadata
        : name == "persistent-sm-settings" ? &m_savedSettingsMetadata
                                           : nullptr;
    if (slot != nullptr) {
      auto* proxy =
          static_cast<pw_metadata*>(pw_registry_bind(m_registry, id, type, PW_VERSION_METADATA, sizeof(void*)));
      if (proxy != nullptr) {
        *slot = proxy;
        auto* md = new MetadataData{this, proxy, new spa_hook{}};
        spa_zero(*md->listener);
        pw_metadata_add_listener(proxy, md->listener, &kMetadataEvents, md);
        pw_core_sync(md->service->coreHandle(), PW_ID_CORE, 0);
        m_metadataCleanups.emplace_back([md, slot] {
          if (md->listener != nullptr) {
            spa_hook_remove(md->listener);
            delete md->listener;
          }
          if (md->proxy != nullptr) {
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(md->proxy));
          }
          if (*slot == md->proxy) {
            *slot = nullptr;
          }
          delete md;
        });
      }
    }
  }
}

void PipeWireService::onRegistryGlobalRemove(std::uint32_t id) {
  if (auto it = m_clients.find(id); it != m_clients.end()) {
    if (it->second.listener != nullptr) {
      spa_hook_remove(it->second.listener);
      delete it->second.listener;
    }
    if (it->second.proxy != nullptr) {
      pw_proxy_destroy(reinterpret_cast<pw_proxy*>(it->second.proxy));
    }
    m_clients.erase(it);
    for (auto& [_, node] : m_nodes) {
      if (node != nullptr) {
        refreshNodeIdentity(*node);
      }
    }
    rebuildState();
    return;
  }

  if (auto it = m_devices.find(id); it != m_devices.end()) {
    if (it->second.listener != nullptr) {
      spa_hook_remove(it->second.listener);
      delete it->second.listener;
    }
    if (it->second.proxy != nullptr) {
      pw_proxy_destroy(reinterpret_cast<pw_proxy*>(it->second.proxy));
    }
    m_devices.erase(it);
    for (auto& [nid, node] : m_nodes) {
      if (node != nullptr && node->deviceId == id) {
        recomputeEffectiveMute(*node);
      }
    }
    rebuildState();
    return;
  }

  if (auto it = m_links.find(id); it != m_links.end()) {
    m_links.erase(it);
    rebuildState();
    return;
  }

  auto it = m_nodes.find(id);
  if (it == m_nodes.end()) {
    return;
  }

  auto& nd = it->second;
  if (nd->listener != nullptr) {
    spa_hook_remove(nd->listener);
    delete nd->listener;
  }
  if (nd->proxy != nullptr) {
    pw_proxy_destroy(reinterpret_cast<pw_proxy*>(nd->proxy));
  }
  m_nodes.erase(it);
  // Node ids are recycled, so a route left in the metadata must not carry over to the next node.
  m_metadataTargetObjects.erase(id);
  rebuildState();
}

void PipeWireService::onNodeInfo(std::uint32_t id, const pw_node_info* info) {
  if (info == nullptr) {
    return;
  }

  auto it = m_nodes.find(id);
  if (it == m_nodes.end()) {
    return;
  }

  // Update name/description from props if available
  auto& nd = *it->second;
  const bool wasProgramStream = isProgramStreamClass(nd.mediaClass);
  const bool wasPrivacyCandidate = isPrivacyCandidateClass(nd.mediaClass);
  bool filterPropsChanged = false;
  bool profileDeviceChanged = false;

  if (info->props != nullptr) {
    std::string mediaClass = dictGet(info->props, PW_KEY_MEDIA_CLASS);
    if (!mediaClass.empty()) {
      normalizeAudioMediaClass(mediaClass);
      nd.mediaClass = std::move(mediaClass);
    }
    std::string desc = dictGet(info->props, PW_KEY_NODE_DESCRIPTION);
    if (!desc.empty()) {
      nd.description = desc;
    }
    std::string name = dictGet(info->props, PW_KEY_NODE_NAME);
    if (!name.empty()) {
      nd.name = name;
    }
    std::string appName = dictGet(info->props, "application.name");
    if (appName.empty()) {
      appName = dictGet(info->props, "client.name");
    }
    if (!appName.empty()) {
      nd.applicationName = appName;
    }
    std::string appId = dictGet(info->props, "application.id");
    if (appId.ends_with(".desktop")) {
      appId.erase(appId.size() - std::string_view(".desktop").size());
    }
    if (!appId.empty()) {
      nd.applicationId = appId;
    }
    const std::uint32_t clientId = parseUint32Or(dictGet(info->props, "client.id"), nd.clientId);
    if (clientId != 0) {
      nd.clientId = clientId;
    }
    const std::uint32_t deviceId = parseUint32Or(dictGet(info->props, "device.id"), nd.deviceId);
    if (deviceId != 0) {
      nd.deviceId = deviceId;
    }
    // card.profile.device is absent from the registry-global props and only arrives here, after the
    // card already published its routes. It selects which card route drives this node, so a change
    // must re-derive the cached effective mute.
    const std::int32_t profileDevice = parseInt32Or(dictGet(info->props, "card.profile.device"), nd.profileDevice);
    profileDeviceChanged = profileDevice != nd.profileDevice;
    nd.profileDevice = profileDevice;
    std::string appBinary = dictGet(info->props, "application.process.binary");
    if (!appBinary.empty()) {
      nd.applicationBinary = appBinary;
      if (nd.applicationName.empty()) {
        nd.applicationName = appBinary;
      }
    }
    std::string mediaName = dictGet(info->props, "media.title");
    std::string rawMediaName = dictGet(info->props, "media.name");
    if (!rawMediaName.empty()) {
      nd.mediaName = rawMediaName;
    }
    if (mediaName.empty()) {
      mediaName = rawMediaName;
    }
    if (!mediaName.empty()) {
      nd.streamTitle = mediaName;
    }
    std::string iconName = dictGet(info->props, "application.icon-name");
    if (iconName.empty()) {
      iconName = dictGet(info->props, "node.icon-name");
    }
    if (!iconName.empty()) {
      nd.iconName = iconName;
    }
    filterPropsChanged = applyStreamFilterPropsFromDict(nd, info->props, true);
    const bool audioDevice = nd.mediaClass == "Audio/Sink" || nd.mediaClass == "Audio/Source";
    applyVolumePropsFromDict(nd, info->props, !audioDevice);
    refreshNodeIdentity(nd);
  }

  const bool isStream = isProgramStreamClass(nd.mediaClass);
  const bool isPrivacyCandidate = isPrivacyCandidateClass(nd.mediaClass);
  const bool wasStreamReady = nd.streamClassificationReady;
  if (isStream) {
    nd.streamClassificationReady = true;
  }
  if (profileDeviceChanged) {
    recomputeEffectiveMute(nd);
  }
  if (profileDeviceChanged
      || (isStream && (!wasStreamReady || filterPropsChanged))
      || wasProgramStream != isStream
      || wasPrivacyCandidate
      || isPrivacyCandidate) {
    rebuildState();
  }

  // Refresh readable parameters when their info changes.
  if ((info->change_mask & PW_NODE_CHANGE_MASK_PARAMS) != 0) {
    // Route parameters enumerate the current assignments, including port switches and removals.
    if (!nd.routes.empty()) {
      nd.routes.clear();
      recomputeEffectiveMute(nd);
      rebuildState();
    }
    nd.hasReadablePropsParam = false;
    nd.hasReadableRouteParam = false;
    for (std::uint32_t i = 0; i < info->n_params; ++i) {
      const bool readable = (info->params[i].flags & SPA_PARAM_INFO_READ) != 0;
      if (info->params[i].id == SPA_PARAM_Props && readable) {
        nd.hasReadablePropsParam = true;
        pw_node_enum_params(it->second->proxy, 0, SPA_PARAM_Props, 0, UINT32_MAX, nullptr);
      } else if (info->params[i].id == SPA_PARAM_Route && readable) {
        nd.hasReadableRouteParam = true;
        pw_node_enum_params(it->second->proxy, 0, SPA_PARAM_Route, 0, UINT32_MAX, nullptr);
      }
    }
  }
}

void PipeWireService::onNodeParam(
    std::uint32_t id, std::uint32_t paramId, std::uint32_t, std::uint32_t, const spa_pod* param
) {
  if ((paramId != SPA_PARAM_Props && paramId != SPA_PARAM_Route) || param == nullptr) {
    return;
  }

  auto it = m_nodes.find(id);
  if (it == m_nodes.end()) {
    return;
  }

  auto& nd = *it->second;
  // Device nodes get their volume/mute authoritatively from mixer-api (onMixerVolumeChanged); their
  // SPA_PARAM_Props volume/mute echoes are ignored. Route availability and mute are still tracked
  // for device selection and effective mute.
  const bool isDeviceNode = nd.mediaClass == "Audio/Sink" || nd.mediaClass == "Audio/Source";
  if (paramId == SPA_PARAM_Route) {
    std::int32_t routeIndex = -1;
    std::int32_t routeDevice = -1;
    std::uint32_t routeDirection = nd.routeDirection;
    std::int32_t routePriority = 0;
    const spa_pod* routeProps = nullptr;
    if (spa_pod_parse_object(
            param, SPA_TYPE_OBJECT_ParamRoute, nullptr, SPA_PARAM_ROUTE_index, SPA_POD_Int(&routeIndex),
            SPA_PARAM_ROUTE_direction, SPA_POD_Id(&routeDirection), SPA_PARAM_ROUTE_device, SPA_POD_Int(&routeDevice),
            SPA_PARAM_ROUTE_priority, SPA_POD_Int(&routePriority), SPA_PARAM_ROUTE_props, SPA_POD_Pod(&routeProps)
        )
        >= 0) {
      const spa_pod_prop* availProp = spa_pod_find_prop(param, nullptr, SPA_PARAM_ROUTE_available);
      std::uint32_t routeAvailable = SPA_PARAM_AVAILABILITY_unknown;
      if (availProp != nullptr) {
        spa_pod_get_id(&availProp->value, &routeAvailable);
      }

      DeviceRouteData route;
      route.index = routeIndex >= 0 ? routeIndex : -1;
      route.device = routeDevice;
      route.direction = routeDirection;
      route.priority = routePriority;
      route.available = routeAvailable;
      if (routeProps != nullptr) {
        const spa_pod_prop* prop = nullptr;
        const auto* propsObj = reinterpret_cast<const spa_pod_object*>(routeProps);
        SPA_POD_OBJECT_FOREACH(propsObj, prop) {
          if (prop->key == SPA_PROP_mute) {
            bool routeMuted = false;
            if (spa_pod_get_bool(&prop->value, &routeMuted) == 0) {
              route.muted = routeMuted;
            }
          }
        }
      }
      upsertRoute(nd.routes, route);

      if (!isDeviceNode
          && routeAvailable != SPA_PARAM_AVAILABILITY_no
          && routeProps != nullptr
          && routeVolumeDirectionMatchesNode(nd.mediaClass, routeDirection)) {
        ParsedPropsVolumes basis{};
        basis.channelVol = nd.volume;
        basis.scalarVol = nd.volume;
        basis.softVol = nd.volume;
        basis.channelCount = nd.channelCount;
        ParsedPropsVolumes fromRoute{};
        parsePropsObjectVolumeFields(routeProps, basis, &fromRoute);
        mergeIncomingVolumes(nd, fromRoute);
      }
      recomputeEffectiveMute(nd);
      rebuildState();
    }
    return;
  }

  // Props volume/mute is authoritative only for program streams; device nodes use mixer-api. Route-less
  // virtual sources still report their monitor-port mute here, which mixer-api does not track.
  if (isDeviceNode) {
    if (nd.mediaClass == "Audio/Source" && !nd.hasRoute) {
      if (const spa_pod_prop* prop = spa_pod_find_prop(param, nullptr, SPA_PROP_monitorMute); prop != nullptr) {
        bool monitorMuted = false;
        if (spa_pod_get_bool(&prop->value, &monitorMuted) == 0 && monitorMuted != nd.monitorMute) {
          nd.monitorMute = monitorMuted;
          recomputeEffectiveMute(nd);
          rebuildState();
        }
      }
    }
    return;
  }

  ParsedPropsVolumes basis{};
  basis.channelVol = nd.volume;
  basis.scalarVol = nd.volume;
  basis.softVol = nd.volume;
  basis.channelCount = nd.channelCount;
  ParsedPropsVolumes parsed{};
  parsePropsObjectVolumeFields(param, basis, &parsed);

  const auto* obj = reinterpret_cast<const spa_pod_object*>(param);
  const spa_pod_prop* prop = nullptr;
  SPA_POD_OBJECT_FOREACH(obj, prop) {
    if (prop->key == SPA_PROP_mute) {
      bool swMuted = false;
      if (spa_pod_get_bool(&prop->value, &swMuted) == 0) {
        nd.swMute = swMuted;
      }
    }
  }

  float candidateVol = resolvedVolume(parsed);
  if (candidateVol >= 0.0F) {
    mergeIncomingVolumes(nd, parsed);
  }

  recomputeEffectiveMute(nd);

  rebuildState();
}

void PipeWireService::onClientInfo(std::uint32_t id, const pw_client_info* info) {
  if (info == nullptr || info->props == nullptr) {
    return;
  }

  auto it = m_clients.find(id);
  if (it == m_clients.end()) {
    return;
  }

  if (!applyClientPropsFromDict(it->second, info->props)) {
    return;
  }

  for (auto& [_, node] : m_nodes) {
    if (node != nullptr) {
      refreshNodeIdentity(*node);
    }
  }
  rebuildState();
}

void PipeWireService::onDeviceInfo(std::uint32_t id, const pw_device_info* info) {
  if (info == nullptr) {
    return;
  }
  auto it = m_devices.find(id);
  if (it == m_devices.end() || it->second.proxy == nullptr) {
    return;
  }

  if ((info->change_mask & PW_DEVICE_CHANGE_MASK_PARAMS) != 0) {
    // A Route refresh replaces the active assignments; physical port indices can change.
    if (!it->second.routes.empty()) {
      it->second.routes.clear();
      for (auto& [nid, node] : m_nodes) {
        if (node != nullptr && node->deviceId == id) {
          recomputeEffectiveMute(*node);
        }
      }
      rebuildState();
    }
    for (std::uint32_t i = 0; i < info->n_params; ++i) {
      if (info->params[i].id == SPA_PARAM_Route && (info->params[i].flags & SPA_PARAM_INFO_READ) != 0) {
        pw_device_enum_params(it->second.proxy, 0, SPA_PARAM_Route, 0, UINT32_MAX, nullptr);
      }
    }
  }

  DeviceData& device = it->second;
  if (std::string address = dictGet(info->props, "api.bluez5.address"); !address.empty()) {
    device.bluetooth.address = std::move(address);
  }
  if (!device.bluetooth.address.empty() && (info->change_mask & PW_DEVICE_CHANGE_MASK_PARAMS) != 0) {
    device.pendingBluetooth = {.address = device.bluetooth.address};
    device.enumProfileSeq = pw_device_enum_params(device.proxy, 0, SPA_PARAM_EnumProfile, 0, UINT32_MAX, nullptr);
    device.profileSeq = pw_device_enum_params(device.proxy, 0, SPA_PARAM_Profile, 0, UINT32_MAX, nullptr);
  }
}

void PipeWireService::onDeviceProfile(std::uint32_t id, int seq, const spa_pod* param) {
  const auto it = m_devices.find(id);
  if (it == m_devices.end() || (seq != it->second.enumProfileSeq && seq != it->second.profileSeq)) {
    return;
  }
  DeviceData& device = it->second;

  std::int32_t index = -1;
  const char* rawName = nullptr;
  std::int32_t priority = 0;
  std::uint32_t available = SPA_PARAM_AVAILABILITY_unknown;
  if (param == nullptr
      || spa_pod_parse_object(
             param, SPA_TYPE_OBJECT_ParamProfile, nullptr, SPA_PARAM_PROFILE_index, SPA_POD_Int(&index),
             SPA_PARAM_PROFILE_name, SPA_POD_OPT_String(&rawName), SPA_PARAM_PROFILE_priority,
             SPA_POD_OPT_Int(&priority), SPA_PARAM_PROFILE_available, SPA_POD_OPT_Id(&available)
         ) < 0) {
    return;
  }
  const std::string_view name = rawName != nullptr ? rawName : "";
  const bool mic = name.starts_with("headset-head-unit");
  BluetoothAudioDevice& pending = device.pendingBluetooth;

  if (seq == device.enumProfileSeq) {
    if (available == SPA_PARAM_AVAILABILITY_no) {
      return;
    }
    pending.hasMic = pending.hasMic || mic;
    if (name.starts_with("a2dp-sink") || name.starts_with("a2dp-duplex")) {
      pending.codecs.push_back({.profile = index, .priority = priority, .label = bluetoothCodecLabel(index)});
    }
    return;
  }

  if (name.starts_with("bap-")) {
    pending = {.address = pending.address};
  }
  std::ranges::stable_sort(pending.codecs, std::ranges::greater{}, &BluetoothCodec::priority);
  pending.activeProfile = index;
  pending.micActive = mic;
  if (std::ranges::contains(pending.codecs, index, &BluetoothCodec::profile)) {
    device.lastCodecProfile = index;
  }
  device.bluetooth = std::move(pending);
  device.enumProfileSeq = -1;
  device.profileSeq = -1;
  rebuildState();
}

void PipeWireService::onBluetoothMicSetting(const pw_metadata* source, bool enabled) {
  if (source != m_settingsMetadata) {
    return;
  }
  m_bluetoothMicEnabled = enabled;
  rebuildState();
}

void PipeWireService::onDeviceParam(
    std::uint32_t id, std::uint32_t paramId, std::uint32_t index, std::uint32_t, const spa_pod* param
) {
  if (paramId != SPA_PARAM_Route || param == nullptr) {
    return;
  }

  auto it = m_devices.find(id);
  if (it == m_devices.end()) {
    return;
  }

  std::int32_t routeIndex = -1;
  std::int32_t routeDevice = -1;
  std::uint32_t routeDirection = 0;
  std::int32_t routePriority = 0;
  const spa_pod* routeProps = nullptr;
  if (spa_pod_parse_object(
          param, SPA_TYPE_OBJECT_ParamRoute, nullptr, SPA_PARAM_ROUTE_index, SPA_POD_Int(&routeIndex),
          SPA_PARAM_ROUTE_direction, SPA_POD_Id(&routeDirection), SPA_PARAM_ROUTE_device, SPA_POD_Int(&routeDevice),
          SPA_PARAM_ROUTE_priority, SPA_POD_Int(&routePriority), SPA_PARAM_ROUTE_props, SPA_POD_Pod(&routeProps)
      )
      < 0) {
    return;
  }

  const spa_pod_prop* availProp = spa_pod_find_prop(param, nullptr, SPA_PARAM_ROUTE_available);
  std::uint32_t routeAvailable = SPA_PARAM_AVAILABILITY_unknown;
  if (availProp != nullptr) {
    spa_pod_get_id(&availProp->value, &routeAvailable);
  }

  bool muted = false;
  if (routeProps != nullptr) {
    const spa_pod_prop* prop = nullptr;
    const auto* propsObj = reinterpret_cast<const spa_pod_object*>(routeProps);
    SPA_POD_OBJECT_FOREACH(propsObj, prop) {
      if (prop->key == SPA_PROP_mute) {
        bool routeMuted = false;
        if (spa_pod_get_bool(&prop->value, &routeMuted) == 0) {
          muted = routeMuted;
        }
      }
    }
  }

  DeviceRouteData route;
  route.index = routeIndex >= 0 ? routeIndex : static_cast<std::int32_t>(index);
  route.device = routeDevice;
  route.direction = routeDirection;
  route.priority = routePriority;
  route.available = routeAvailable;
  route.muted = muted;
  upsertRoute(it->second.routes, route);

  // Device volume is authoritative through mixer-api; only route mute feeds effective mute here.
  for (auto& [nid, node] : m_nodes) {
    if (node != nullptr && node->deviceId == id) {
      recomputeEffectiveMute(*node);
    }
  }
  rebuildState();
}

void PipeWireService::parseDefaultNodes(const spa_dict* props) {
  std::string sinkName = dictGet(props, "default.audio.sink");
  std::string sourceName = dictGet(props, "default.audio.source");

  bool changed = false;
  if (!sinkName.empty() && sinkName != m_defaultSinkName) {
    m_defaultSinkName = sinkName;
    changed = true;
  }
  if (!sourceName.empty() && sourceName != m_defaultSourceName) {
    m_defaultSourceName = sourceName;
    changed = true;
  }

  if (changed) {
    m_pendingDefaultAudioDevicePropsEnum = true;
    rebuildState();
  }
}

void PipeWireService::onMixerVolumeChanged(std::uint32_t id, float volume, bool muted) {
  const auto it = m_nodes.find(id);
  if (it == m_nodes.end()) {
    return;
  }
  auto& nd = *it->second;
  if (nd.mediaClass != "Audio/Sink" && nd.mediaClass != "Audio/Source") {
    return;
  }

  const float clamped = std::clamp(volume, 0.0F, 1.5F);
  bool changed = false;
  if (std::abs(nd.volume - clamped) >= kVolumeChangeEpsilon) {
    nd.volume = clamped;
    changed = true;
  }
  if (nd.swMute != muted) {
    nd.swMute = muted;
    changed = true;
  }
  const bool before = nd.muted;
  recomputeEffectiveMute(nd);
  if (changed || before != nd.muted) {
    rebuildState();
  }
}

void PipeWireService::onTargetObjectMetadata(std::uint32_t subject, const std::string& target) {
  if (target.empty()) {
    if (m_metadataTargetObjects.erase(subject) == 0) {
      return;
    }
  } else {
    const auto it = m_metadataTargetObjects.find(subject);
    if (it != m_metadataTargetObjects.end() && it->second == target) {
      return;
    }
    m_metadataTargetObjects.insert_or_assign(subject, target);
  }
  rebuildState();
}

void PipeWireService::refreshNodeIdentity(NodeData& nd) {
  const auto it = m_clients.find(nd.clientId);
  if (it == m_clients.end()) {
    return;
  }
  const ClientData& client = it->second;
  if ((nd.applicationName.empty()
       || nd.applicationName == "audio-src"
       || nd.applicationName == "audio-sink"
       || nd.applicationName == "audio-source")
      && !client.name.empty()) {
    nd.applicationName = client.name;
  }
  if ((nd.applicationId.empty() || nd.applicationId == "audio-src") && !client.appId.empty()) {
    nd.applicationId = client.appId;
  }
  if ((nd.applicationBinary.empty() || nd.applicationBinary == "audio-src") && !client.binary.empty()) {
    nd.applicationBinary = client.binary;
  }
  if (nd.iconName.empty() && !client.iconName.empty()) {
    nd.iconName = client.iconName;
  }

  // QEMU sets target.object (the libvirt VM name) but never application.name. Surface that name as
  // the identity. Runs unconditionally, not gated on applicationName: onClientInfo fires before
  // target.object is populated and would otherwise pin applicationName to "QEMU" for the stream's
  // lifetime; onNodeInfo fills target.object in later.
  if (isQemuStreamNode(nd)) {
    const std::string renameTo = nd.targetObject.empty() ? std::string{"QEMU"} : nd.targetObject;
    nd.applicationName = renameTo;
    // Slugify the free-form VM name into a lowercase-hyphenated reverse-DNS suffix.
    std::string idSuffix;
    idSuffix.reserve(renameTo.size());
    bool prevDash = false;
    for (const char ch : renameTo) {
      const auto u = static_cast<unsigned char>(ch);
      const bool alphanumeric = (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9');
      if (alphanumeric) {
        idSuffix.push_back(static_cast<char>(std::tolower(u)));
        prevDash = false;
      } else if (!prevDash) {
        idSuffix.push_back('-');
        prevDash = true;
      }
    }
    while (!idSuffix.empty() && idSuffix.back() == '-') {
      idSuffix.pop_back();
    }
    if (idSuffix.empty()) {
      idSuffix = "qemu";
    }
    nd.applicationId = "org.qemu.vm." + idSuffix;
  }
}

void PipeWireService::rebuildState() {
  AudioState next;
  PrivacyState nextPrivacy;

  auto findNode = [this](std::uint32_t nodeId) -> const NodeData* {
    const auto it = m_nodes.find(nodeId);
    if (it == m_nodes.end() || it->second == nullptr) {
      return nullptr;
    }
    return it->second.get();
  };

  auto addCapture = [&nextPrivacy](PrivacyCaptureKind kind, std::uint32_t nodeId, std::string appName) {
    if (appName.empty()) {
      return false;
    }
    const auto duplicate = std::ranges::find_if(nextPrivacy.captures, [&](const PrivacyCapture& capture) {
      return capture.kind == kind && capture.appName == appName;
    });
    if (duplicate != nextPrivacy.captures.end()) {
      return false;
    }
    nextPrivacy.captures.push_back(
        PrivacyCapture{
            .kind = kind,
            .nodeId = nodeId,
            .appName = std::move(appName),
        }
    );
    return true;
  };

  auto addLinkedAudioCapture = [&addCapture](const NodeData* node) {
    if (node == nullptr || !isAudioCaptureConsumer(*node)) {
      return false;
    }
    return addCapture(PrivacyCaptureKind::Microphone, node->id, privacyAppName(*node));
  };

  for (const auto& [id, nd] : m_nodes) {
    AudioNode node;
    node.id = id;
    node.name = nd->name;
    node.description = nd->description;
    node.applicationName = nd->applicationName;
    node.applicationId = nd->applicationId;
    node.applicationBinary = nd->applicationBinary;
    node.streamTitle = nd->streamTitle;
    node.iconName = nd->iconName;
    node.mediaClass = nd->mediaClass;
    node.volume = nd->volume;
    node.muted = nd->muted;
    node.channelCount = nd->channelCount;

    // Availability from the active output/input route: a device with a matching route that is
    // explicitly unavailable and no available alternative is hidden. Cards that report "unknown"
    // (many HDA/HiFi setups) stay visible.
    const std::uint32_t wantDir = routeDirectionForMediaClass(nd->mediaClass);
    // SPA_DIRECTION_INPUT == 0, so `wantDir != 0` would wrongly exclude every Audio/Source; guard on the
    // media class being a device node instead (matches the isDeviceNode check used during route parsing).
    const bool isDeviceNode = nd->mediaClass == "Audio/Sink" || nd->mediaClass == "Audio/Source";
    const DeviceData* device = nullptr;
    if (nd->deviceId != 0) {
      if (const auto devIt = m_devices.find(nd->deviceId); devIt != m_devices.end()) {
        device = &devIt->second;
      }
    }
    const AudioDeviceRoutes deviceRoutes = device != nullptr ? AudioDeviceRoutes{device->routes} : AudioDeviceRoutes{};
    node.available = !isDeviceNode || audioNodeRouteAvailable(nd->routes, deviceRoutes, wantDir, nd->profileDevice);

    if (nd->mediaClass == "Audio/Sink") {
      node.isDefault = (nd->name == m_defaultSinkName);
      if (node.isDefault) {
        next.defaultSinkId = id;
      }
      next.sinks.push_back(std::move(node));
    } else if (nd->mediaClass == "Audio/Source") {
      node.isDefault = (nd->name == m_defaultSourceName);
      if (node.isDefault) {
        next.defaultSourceId = id;
      }
      next.sources.push_back(std::move(node));
    } else if (isProgramOutputNode(*nd)) {
      next.programOutputs.push_back(std::move(node));
    }
  }

  // A stream whose target.object metadata is set does not follow the default sink. The value is
  // either an object.serial (what we write) or a node.name, per PipeWire's target.object contract;
  // "-1" is its "no target" sentinel.
  for (AudioNode& stream : next.programOutputs) {
    const auto targetIt = m_metadataTargetObjects.find(stream.id);
    if (targetIt == m_metadataTargetObjects.end() || targetIt->second == "-1") {
      continue;
    }
    stream.routePinned = true;
    stream.routeSinkId = resolveTargetObjectSink(targetIt->second);
  }

  for (const LinkData& link : std::views::values(m_links)) {
    const NodeData* source = findNode(link.outputNodeId);
    const NodeData* consumer = findNode(link.inputNodeId);
    addLinkedAudioCapture(source);
    addLinkedAudioCapture(consumer);

    if (source == nullptr || consumer == nullptr) {
      continue;
    }

    const std::optional<PrivacyCaptureKind> kind = classifyPrivacyCapture(*source, *consumer);
    if (!kind.has_value()) {
      continue;
    }

    addCapture(*kind, consumer->id, privacyAppName(*consumer));
  }

  for (const auto& app : m_cameraApps) {
    // Keep PipeWire's richer application label when it already reports this camera client.
    const bool reported = std::ranges::any_of(nextPrivacy.captures, [&](const PrivacyCapture& capture) {
      if (capture.kind != PrivacyCaptureKind::Camera) {
        return false;
      }
      if (v4l2CameraSameApp(capture.appName, app)) {
        return true;
      }
      const auto* node = findNode(capture.nodeId);
      return node != nullptr
          && (v4l2CameraSameApp(node->applicationBinary, app) || v4l2CameraSameApp(node->applicationName, app));
    });
    if (!reported) {
      addCapture(PrivacyCaptureKind::Camera, 0, app);
    }
  }

  // Sort by id for stable ordering
  std::ranges::sort(next.sinks, {}, &AudioNode::id);
  std::ranges::sort(next.sources, {}, &AudioNode::id);
  std::ranges::sort(next.programOutputs, {}, &AudioNode::id);

  for (const auto& [id, device] : m_devices) {
    if (!device.bluetooth.address.empty()) {
      next.bluetoothDevices.push_back(device.bluetooth);
    }
  }
  std::ranges::sort(next.bluetoothDevices, {}, &BluetoothAudioDevice::address);
  next.bluetoothMicEnabled = m_bluetoothMicEnabled;

  std::ranges::sort(nextPrivacy.captures, {}, [](const PrivacyCapture& capture) {
    return std::tie(capture.kind, capture.appName, capture.nodeId);
  });

  if (next == m_state && nextPrivacy == m_privacyState) {
    return;
  }

  m_state = std::move(next);
  m_privacyState = std::move(nextPrivacy);
  ++m_changeSerial;
  emitChanged();
}

std::uint32_t PipeWireService::resolveTargetObjectSink(const std::string& target) const {
  // Numeric values are object.serial, anything else is a node.name.
  const std::uint64_t serial = parseUint64Or(target);
  for (const auto& [id, nd] : m_nodes) {
    if (nd->mediaClass != "Audio/Sink") {
      continue;
    }
    if (serial != 0 ? nd->serial == serial : nd->name == target) {
      return id;
    }
  }
  return 0;
}

void PipeWireService::recomputeEffectiveMute(NodeData& nd) {
  const std::uint32_t wantDir = routeDirectionForMediaClass(nd.mediaClass);
  // SPA_DIRECTION_INPUT == 0, so guard on the media class rather than `wantDir != 0` (which would skip sources).
  const bool isDeviceNode = nd.mediaClass == "Audio/Sink" || nd.mediaClass == "Audio/Source";
  const DeviceRouteData* nodeRoute =
      isDeviceNode ? activeAudioDeviceRoute(nd.routes, wantDir, kAnyProfileDevice) : nullptr;
  const DeviceRouteData* deviceRoute = nullptr;
  if (nd.deviceId != 0 && isDeviceNode) {
    const auto it = m_devices.find(nd.deviceId);
    if (it != m_devices.end()) {
      deviceRoute = activeAudioDeviceRoute(it->second.routes, wantDir, nd.profileDevice);
    }
  }

  bool routeMuted = false;
  if (nodeRoute != nullptr) {
    nd.hasRoute = true;
    nd.routeIndex = nodeRoute->index;
    nd.routeDevice = nodeRoute->device;
    nd.routeDirection = nodeRoute->direction;
    nd.nodeRouteMute = nodeRoute->muted;
    routeMuted = nodeRoute->muted;
  } else {
    nd.hasRoute = false;
    nd.routeIndex = -1;
    nd.routeDevice = -1;
    nd.nodeRouteMute = false;
  }

  const bool deviceRouteMuted = deviceRoute != nullptr && deviceRoute->muted;
  const bool monitorMuted = nd.mediaClass == "Audio/Source" && nodeRoute == nullptr && nd.monitorMute;
  nd.muted = nd.swMute || routeMuted || deviceRouteMuted || monitorMuted;
}

void PipeWireService::applyVolumePropsFromDict(NodeData& nd, const spa_dict* props, bool applyMixerFieldsFromDict) {
  if (props == nullptr) {
    return;
  }

  if (applyMixerFieldsFromDict) {
    float candidate = -1.0F;
    if (const auto maybeChannelmixVolume = parseFloat(dictGet(props, "channelmix.volume"));
        maybeChannelmixVolume.has_value()) {
      candidate = std::clamp(*maybeChannelmixVolume, 0.0F, 1.5F);
    } else if (const auto maybeVolume = parseFloat(dictGet(props, "volume")); maybeVolume.has_value()) {
      candidate = std::clamp(*maybeVolume, 0.0F, 1.5F);
    }

    if (candidate >= 0.0F && !shouldRejectVolumeWrite(nd, candidate)) {
      nd.volume = candidate;
      confirmVolumeWrite(nd, candidate);
    }

    if (const auto maybeChannelmixMuted = parseBool(dictGet(props, "channelmix.mute"));
        maybeChannelmixMuted.has_value()) {
      nd.swMute = *maybeChannelmixMuted;
    } else if (const auto maybeMuted = parseBool(dictGet(props, "mute")); maybeMuted.has_value()) {
      nd.swMute = *maybeMuted;
    }
  }

  recomputeEffectiveMute(nd);
}

void PipeWireService::noteVolumeWritten(NodeData& nd, float volume) {
  nd.lastWrittenVolume = volume;
  nd.volumeWriteGuardUntil = std::chrono::steady_clock::now() + kVolumeWriteGuardDuration;
}

bool PipeWireService::applyNodeVolume(std::uint32_t id, float volume) {
  auto it = m_nodes.find(id);
  if (it == m_nodes.end()) {
    return false;
  }

  auto& nd = *it->second;
  if (nd.proxy == nullptr) {
    return false;
  }

  volume = std::clamp(volume, 0.0F, 1.5F);

  // Device nodes go through WirePlumber's mixer-api so the change lands where pipewire-pulse /
  // pavucontrol read it. A raw node/route write bypasses that and desyncs pavucontrol; see
  // project_volume_wireplumber_authority. The mixer queues writes until it is ready, then echoes the
  // committed value back through onMixerVolumeChanged.
  const bool isDeviceNode = nd.mediaClass == "Audio/Sink" || nd.mediaClass == "Audio/Source";
  if (isDeviceNode) {
    if (std::abs(nd.volume - volume) >= kVolumeChangeEpsilon) {
      if (m_wpMixer != nullptr) {
        m_wpMixer->setVolume(id, volume);
      }
      nd.volume = volume;
      return true;
    }
    return false;
  }

  // Program streams write SPA props directly; note the write so stale echoes are rejected until the
  // daemon confirms.
  noteVolumeWritten(nd, volume);

  // Convert linear volume to cubic (PipeWire native)
  float cubic = volume * volume * volume;

  std::uint32_t nChannels = nd.channelCount > 0 ? nd.channelCount : 2;
  std::vector<float> volumes(nChannels, cubic);

  std::uint8_t buffer[1024];
  spa_pod_builder builder;
  spa_pod_builder_init(&builder, buffer, sizeof(buffer));

  spa_pod_frame frame;
  spa_pod_builder_push_object(&builder, &frame, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
  spa_pod_builder_prop(&builder, SPA_PROP_channelVolumes, 0);
  spa_pod_builder_array(&builder, sizeof(float), SPA_TYPE_Float, nChannels, volumes.data());
  auto* pod = static_cast<spa_pod*>(spa_pod_builder_pop(&builder, &frame));

  pw_node_set_param(nd.proxy, SPA_PARAM_Props, 0, pod);

  // Apply optimistic local state while PipeWire publishes props.
  if (std::abs(nd.volume - volume) >= kVolumeChangeEpsilon) {
    nd.volume = volume;
    return true;
  }
  return false;
}

float PipeWireService::relativeAdjustTarget(
    int gesture, float baseStep, float direction, float current, float maxVolume
) {
  const auto now = std::chrono::steady_clock::now();
  const bool held = m_relativeAdjust.gesture == gesture && (now - m_relativeAdjust.lastAt) <= kVolumeHoldWindow;

  if (held && (now - m_relativeAdjust.lastAt) < kVolumeHoldMinIpcInterval) {
    return m_relativeAdjust.target;
  }

  m_relativeAdjust.gesture = gesture;
  m_relativeAdjust.lastAt = now;

  if (!held) {
    // Isolated tap or new gesture: a fixed, granular step from the live volume.
    m_relativeAdjust.target = std::clamp(current + direction * baseStep, 0.0F, maxVolume);
    return m_relativeAdjust.target;
  }

  // Held: advance the gesture-local target by a flat baseStep on every event, relying on
  // the gesture-local target accumulator to bypass asynchronous read-back echoes.
  m_relativeAdjust.target = std::clamp(m_relativeAdjust.target + direction * baseStep, 0.0F, maxVolume);
  return m_relativeAdjust.target;
}

void PipeWireService::setNodeVolume(std::uint32_t id, float volume) {
  auto it = m_nodes.find(id);
  if (it == m_nodes.end()) {
    return;
  }

  if (it->second->proxy == nullptr) {
    return;
  }

  const float clamped = std::clamp(volume, 0.0F, 1.5F);

  const std::string& appBinary = it->second->applicationBinary;
  if (!appBinary.empty()) {
    m_userAppVolumes[appBinary] = clamped;
  }

  if (applyNodeVolume(id, clamped)) {
    rebuildState();
  }
}

void PipeWireService::setNodeMuted(std::uint32_t id, bool muted) {
  auto it = m_nodes.find(id);
  if (it == m_nodes.end()) {
    return;
  }

  auto& nd = *it->second;
  if (nd.proxy == nullptr) {
    return;
  }

  // Device nodes go through WirePlumber's mixer-api to keep pipewire-pulse / pavucontrol in sync.
  // Route-less virtual sources (e.g. EasyEffects) are captured from monitor ports, which ignore the
  // SPA_PROP_mute that mixer-api writes, so they also need SPA_PROP_monitorMute to stop capture.
  const bool isDeviceNode = nd.mediaClass == "Audio/Sink" || nd.mediaClass == "Audio/Source";
  const bool isRoutelessSource = nd.mediaClass == "Audio/Source" && !nd.hasRoute;
  if (isDeviceNode && m_wpMixer != nullptr) {
    m_wpMixer->setMuted(id, muted);
    if (isRoutelessSource) {
      std::uint8_t monitorBuffer[128];
      spa_pod_builder monitorBuilder;
      spa_pod_builder_init(&monitorBuilder, monitorBuffer, sizeof(monitorBuffer));
      auto* monitorPod = static_cast<spa_pod*>(spa_pod_builder_add_object(
          &monitorBuilder, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props, SPA_PROP_monitorMute, SPA_POD_Bool(muted)
      ));
      pw_node_set_param(nd.proxy, SPA_PARAM_Props, 0, monitorPod);
      nd.monitorMute = muted;
    }
    const bool before = nd.muted;
    nd.swMute = muted;
    recomputeEffectiveMute(nd);
    if (before != nd.muted) {
      if (id == m_state.defaultSinkId && m_state.defaultSinkId != 0) {
        emitVolumePreview(false, id, nd.volume);
      } else if (id == m_state.defaultSourceId && m_state.defaultSourceId != 0) {
        emitVolumePreview(true, id, nd.volume);
      }
      rebuildState();
    }
    return;
  }

  // Program streams, and device nodes for immediate local/UI consistency.
  if (nd.hasRoute && nd.routeIndex >= 0) {
    std::uint8_t routeBuffer[512];
    spa_pod_builder routeBuilder;
    spa_pod_builder_init(&routeBuilder, routeBuffer, sizeof(routeBuffer));

    spa_pod_frame routeFrame;
    spa_pod_builder_push_object(&routeBuilder, &routeFrame, SPA_TYPE_OBJECT_ParamRoute, SPA_PARAM_Route);
    spa_pod_builder_prop(&routeBuilder, SPA_PARAM_ROUTE_index, 0);
    spa_pod_builder_int(&routeBuilder, nd.routeIndex);
    spa_pod_builder_prop(&routeBuilder, SPA_PARAM_ROUTE_direction, 0);
    spa_pod_builder_id(&routeBuilder, nd.routeDirection);
    spa_pod_builder_prop(&routeBuilder, SPA_PARAM_ROUTE_device, 0);
    spa_pod_builder_int(&routeBuilder, nd.routeDevice);
    spa_pod_builder_prop(&routeBuilder, SPA_PARAM_ROUTE_props, 0);
    spa_pod_frame routePropsFrame;
    spa_pod_builder_push_object(&routeBuilder, &routePropsFrame, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
    spa_pod_builder_prop(&routeBuilder, SPA_PROP_mute, 0);
    spa_pod_builder_bool(&routeBuilder, muted);
    spa_pod_builder_pop(&routeBuilder, &routePropsFrame);
    spa_pod_builder_prop(&routeBuilder, SPA_PARAM_ROUTE_save, 0);
    spa_pod_builder_bool(&routeBuilder, true);
    auto* routePod = static_cast<spa_pod*>(spa_pod_builder_pop(&routeBuilder, &routeFrame));
    pw_node_set_param(nd.proxy, SPA_PARAM_Route, 0, routePod);
  }

  std::uint8_t buffer[256];
  spa_pod_builder builder;
  spa_pod_builder_init(&builder, buffer, sizeof(buffer));

  spa_pod_frame frame;
  spa_pod_builder_push_object(&builder, &frame, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
  spa_pod_builder_prop(&builder, SPA_PROP_mute, 0);
  spa_pod_builder_bool(&builder, muted);
  if (isRoutelessSource) {
    spa_pod_builder_prop(&builder, SPA_PROP_monitorMute, 0);
    spa_pod_builder_bool(&builder, muted);
  }
  auto* pod = static_cast<spa_pod*>(spa_pod_builder_pop(&builder, &frame));

  pw_node_set_param(nd.proxy, SPA_PARAM_Props, 0, pod);

  const bool before = nd.muted;
  nd.swMute = muted;
  if (isRoutelessSource) {
    nd.monitorMute = muted;
  }
  if (nd.hasRoute && nd.routeIndex >= 0) {
    nd.nodeRouteMute = muted;
  }
  recomputeEffectiveMute(nd);
  if (before != nd.muted) {
    if (id == m_state.defaultSinkId && m_state.defaultSinkId != 0) {
      emitVolumePreview(false, id, nd.volume);
    } else if (id == m_state.defaultSourceId && m_state.defaultSourceId != 0) {
      emitVolumePreview(true, id, nd.volume);
    }
    rebuildState();
  }
}

void PipeWireService::setSinkVolume(std::uint32_t id, float volume) {
  setNodeVolume(id, volume);
  if (id == m_state.defaultSinkId && m_state.defaultSinkId != 0) {
    emitVolumePreview(false, id, volume);
  }
}
void PipeWireService::setSinkMuted(std::uint32_t id, bool muted) { setNodeMuted(id, muted); }
void PipeWireService::setDefaultSink(std::uint32_t id) { setDefaultNode(id, "default.audio.sink"); }
void PipeWireService::setSourceVolume(std::uint32_t id, float volume) {
  setNodeVolume(id, volume);
  if (id == m_state.defaultSourceId && m_state.defaultSourceId != 0) {
    emitVolumePreview(true, id, volume);
  }
}
void PipeWireService::setSourceMuted(std::uint32_t id, bool muted) { setNodeMuted(id, muted); }
void PipeWireService::setDefaultSource(std::uint32_t id) { setDefaultNode(id, "default.audio.source"); }

void PipeWireService::setBluetoothProfile(const std::string& address, std::int32_t profile, bool save) {
  for (auto& [id, device] : m_devices) {
    if (device.proxy == nullptr || device.bluetooth.address != address) {
      continue;
    }
    std::array<std::uint8_t, 256> buffer{};
    spa_pod_builder builder{};
    spa_pod_builder_init(&builder, buffer.data(), static_cast<std::uint32_t>(buffer.size()));
    const auto* pod = static_cast<const spa_pod*>(spa_pod_builder_add_object(
        &builder, SPA_TYPE_OBJECT_ParamProfile, SPA_PARAM_Profile, SPA_PARAM_PROFILE_index, SPA_POD_Int(profile),
        SPA_PARAM_PROFILE_save, SPA_POD_Bool(save)
    ));
    pw_device_set_param(device.proxy, SPA_PARAM_Profile, 0, pod);
  }
}

void PipeWireService::setBluetoothMicEnabled(bool enabled) {
  if (!enabled) {
    for (const auto& [id, device] : m_devices) {
      const auto& codecs = device.bluetooth.codecs;
      if (!device.bluetooth.micActive || codecs.empty()) {
        continue;
      }
      const bool lastStillOffered = std::ranges::contains(codecs, device.lastCodecProfile, &BluetoothCodec::profile);
      setBluetoothProfile(
          device.bluetooth.address, lastStillOffered ? device.lastCodecProfile : codecs.front().profile, false
      );
    }
  }

  for (pw_metadata* metadata : {m_settingsMetadata, m_savedSettingsMetadata}) {
    if (metadata != nullptr) {
      pw_metadata_set_property(metadata, 0, kBluetoothMicSetting, "Spa:String:JSON", enabled ? "true" : "false");
    }
  }
}

void PipeWireService::setProgramOutputVolume(std::uint32_t id, float volume) { setNodeVolume(id, volume); }
void PipeWireService::setProgramOutputMuted(std::uint32_t id, bool muted) { setNodeMuted(id, muted); }

void PipeWireService::setDefaultNode(std::uint32_t id, const char* key) {
  const auto it = m_nodes.find(id);
  if (it == m_nodes.end() || key == nullptr) {
    return;
  }

  if (m_wpMixer == nullptr) {
    kLog.warn("unable to set {} - WirePlumber unavailable", key);
    return;
  }

  // Selects the configured default through default-nodes-api (what `wpctl set-default` does): applied
  // live and persisted across reboots, with no subprocess. The mixer resolves media.class/node.name.
  if (std::strcmp(key, "default.audio.sink") == 0) {
    m_defaultSinkName = it->second->name;
  } else if (std::strcmp(key, "default.audio.source") == 0) {
    m_defaultSourceName = it->second->name;
  } else {
    kLog.warn("unable to set unknown default key {}", key);
    return;
  }

  m_wpMixer->setDefaultNode(id);
  rebuildState();
}

void PipeWireService::setVolume(float volume) {
  const auto* sink = defaultSink();
  if (sink == nullptr) {
    return;
  }
  const std::uint32_t sinkId = sink->id;
  volume = std::clamp(volume, 0.0F, 1.5F);
  setNodeVolume(sinkId, volume);
  emitVolumePreview(false, sinkId, volume);
}

void PipeWireService::setMuted(bool muted) {
  const auto* sink = defaultSink();
  if (sink == nullptr) {
    return;
  }
  const std::uint32_t sinkId = sink->id;
  const float previewVolume = sink->volume;
  setNodeMuted(sinkId, muted);
  emitVolumePreview(false, sinkId, previewVolume);
}

void PipeWireService::setMicVolume(float volume) {
  const auto* source = defaultSource();
  if (source == nullptr) {
    return;
  }
  const std::uint32_t sourceId = source->id;
  volume = std::clamp(volume, 0.0F, 1.5F);
  setNodeVolume(sourceId, volume);
  emitVolumePreview(true, sourceId, volume);
}

void PipeWireService::setMicMuted(bool muted) {
  const auto* source = defaultSource();
  if (source == nullptr) {
    return;
  }
  const std::uint32_t sourceId = source->id;
  const float previewVolume = source->volume;
  setNodeMuted(sourceId, muted);
  emitVolumePreview(true, sourceId, previewVolume);
}

void PipeWireService::emitVolumePreview(bool isInput, std::uint32_t id, float volume) const {
  if (!m_volumePreviewCallback) {
    return;
  }
  const auto it = m_nodes.find(id);
  const bool muted = (it != m_nodes.end()) ? it->second->muted : false;
  m_volumePreviewCallback(isInput, id, std::clamp(volume, 0.0F, 1.5F), muted);
}

void PipeWireService::emitChanged() {
  if (m_changeCallback) {
    m_changeCallback();
  }
}

void PipeWireService::moveProgramOutput(std::uint32_t programStreamId, std::uint32_t targetSinkId) {
  if (m_defaultMetadata == nullptr) {
    kLog.warn("moveProgramOutput: default metadata not available");
    return;
  }

  if (!m_nodes.contains(programStreamId)) {
    kLog.warn("moveProgramOutput: unknown program stream id {}", programStreamId);
    return;
  }

  // pipewire-pulse writes the deprecated target.node (an object.id) next to target.object whenever a
  // Pulse client moves a stream. target.object wins while it is set, so a leftover target.node would
  // silently re-pin the stream the moment the route is cleared: drop it either way.
  const auto clearProperty = [this, programStreamId](const char* key) {
    const int ret = pw_metadata_set_property(m_defaultMetadata, programStreamId, key, nullptr, nullptr);
    if (ret < 0) {
      kLog.warn("moveProgramOutput: failed to clear {} for stream {} ({})", key, programStreamId, ret);
    }
  };

  if (targetSinkId == 0) {
    clearProperty(PW_KEY_TARGET_OBJECT);
    clearProperty(kMetadataTargetNodeKey);
    return;
  }

  const auto sinkIt = m_nodes.find(targetSinkId);
  if (sinkIt == m_nodes.end()) {
    kLog.warn("moveProgramOutput: unknown target sink id {}", targetSinkId);
    return;
  }
  if (sinkIt->second->serial == 0) {
    kLog.warn("moveProgramOutput: sink {} has no object.serial", targetSinkId);
    return;
  }

  const std::string serial = std::to_string(sinkIt->second->serial);
  const int ret =
      pw_metadata_set_property(m_defaultMetadata, programStreamId, PW_KEY_TARGET_OBJECT, "Spa:Id", serial.c_str());
  if (ret < 0) {
    kLog.warn("moveProgramOutput: failed to move stream {} to sink {} ({})", programStreamId, targetSinkId, ret);
    return;
  }
  clearProperty(kMetadataTargetNodeKey);
}

void PipeWireService::registerIpc(IpcService& ipc, const ConfigService& config) {
  const auto maxVolume = [&config] { return maxAudioVolume(config.config().audio); };
  const auto* parseVolumeValueError =
      "error: invalid volume value (use percent like 65 or 65%, or normalized like 0.65)\n";
  const auto* parseVolumeStepError = "error: invalid volume step (use percent like 5 or 5%, or normalized like 0.05)\n";

  ipc.bind(
      noctalia::cli::msg::volumeSet, [this, maxVolume, parseVolumeValueError](const std::string& args) -> std::string {
        const auto parts = noctalia::ipc::splitWords(args);
        if (parts.size() != 1) {
          return "error: volume-set requires <value>\n";
        }
        const auto* sink = defaultSink();
        if (!sink) {
          return "error: no default output\n";
        }

        const auto amount = noctalia::ipc::parseNormalizedOrPercent(parts[0], maxVolume() * 100.0F);
        if (!amount.has_value()) {
          return parseVolumeValueError;
        }

        setVolume(std::clamp(*amount, 0.0F, maxVolume()));
        return "ok\n";
      }
  );

  ipc.bind(
      noctalia::cli::msg::volumeUp, [this, maxVolume, parseVolumeStepError](const std::string& args) -> std::string {
        const auto parts = noctalia::ipc::splitWords(args);
        if (parts.size() > 1) {
          return "error: volume-up accepts at most one optional [step]\n";
        }
        const auto* sink = defaultSink();
        if (!sink) {
          return "error: no default output\n";
        }

        const auto step = parts.empty() ? std::optional<float>(kVolumeStepDefault)
                                        : noctalia::ipc::parseNormalizedOrPercent(parts[0], maxVolume() * 100.0F);
        if (!step.has_value()) {
          return parseVolumeStepError;
        }

        setVolume(relativeAdjustTarget(1, *step, 1.0F, sink->volume, maxVolume()));
        return "ok\n";
      }
  );

  ipc.bind(
      noctalia::cli::msg::volumeDown, [this, maxVolume, parseVolumeStepError](const std::string& args) -> std::string {
        const auto parts = noctalia::ipc::splitWords(args);
        if (parts.size() > 1) {
          return "error: volume-down accepts at most one optional [step]\n";
        }
        const auto* sink = defaultSink();
        if (!sink) {
          return "error: no default output\n";
        }

        const auto step = parts.empty() ? std::optional<float>(kVolumeStepDefault)
                                        : noctalia::ipc::parseNormalizedOrPercent(parts[0], maxVolume() * 100.0F);
        if (!step.has_value()) {
          return parseVolumeStepError;
        }

        setVolume(relativeAdjustTarget(2, *step, -1.0F, sink->volume, maxVolume()));
        return "ok\n";
      }
  );

  ipc.bind(noctalia::cli::msg::volumeMute, [this](const std::string&) -> std::string {
    const auto* sink = defaultSink();
    if (!sink) {
      return "error: no default output\n";
    }
    setMuted(!sink->muted);
    return "ok\n";
  });

  ipc.bind(
      noctalia::cli::msg::micVolumeSet,
      [this, maxVolume, parseVolumeValueError](const std::string& args) -> std::string {
        const auto parts = noctalia::ipc::splitWords(args);
        if (parts.size() != 1) {
          return "error: mic-volume-set requires <value>\n";
        }
        const auto* source = defaultSource();
        if (!source) {
          return "error: no default input\n";
        }

        const auto amount = noctalia::ipc::parseNormalizedOrPercent(parts[0], maxVolume() * 100.0F);
        if (!amount.has_value()) {
          return parseVolumeValueError;
        }

        setMicVolume(std::clamp(*amount, 0.0F, maxVolume()));
        return "ok\n";
      }
  );

  ipc.bind(
      noctalia::cli::msg::micVolumeUp, [this, maxVolume, parseVolumeStepError](const std::string& args) -> std::string {
        const auto parts = noctalia::ipc::splitWords(args);
        if (parts.size() > 1) {
          return "error: mic-volume-up accepts at most one optional [step]\n";
        }
        const auto* source = defaultSource();
        if (!source) {
          return "error: no default input\n";
        }

        const auto step = parts.empty() ? std::optional<float>(kVolumeStepDefault)
                                        : noctalia::ipc::parseNormalizedOrPercent(parts[0], maxVolume() * 100.0F);
        if (!step.has_value()) {
          return parseVolumeStepError;
        }

        setMicVolume(relativeAdjustTarget(3, *step, 1.0F, source->volume, maxVolume()));
        return "ok\n";
      }
  );

  ipc.bind(
      noctalia::cli::msg::micVolumeDown,
      [this, maxVolume, parseVolumeStepError](const std::string& args) -> std::string {
        const auto parts = noctalia::ipc::splitWords(args);
        if (parts.size() > 1) {
          return "error: mic-volume-down accepts at most one optional [step]\n";
        }
        const auto* source = defaultSource();
        if (!source) {
          return "error: no default input\n";
        }

        const auto step = parts.empty() ? std::optional<float>(kVolumeStepDefault)
                                        : noctalia::ipc::parseNormalizedOrPercent(parts[0], maxVolume() * 100.0F);
        if (!step.has_value()) {
          return parseVolumeStepError;
        }

        setMicVolume(relativeAdjustTarget(4, *step, -1.0F, source->volume, maxVolume()));
        return "ok\n";
      }
  );

  ipc.bind(noctalia::cli::msg::micMute, [this](const std::string&) -> std::string {
    const auto* source = defaultSource();
    if (!source) {
      return "error: no default input\n";
    }
    setMicMuted(!source->muted);
    return "ok\n";
  });
}
