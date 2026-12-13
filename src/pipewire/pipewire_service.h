#pragma once

#include "pipewire/audio_glyphs.h"
#include "system/v4l2_camera.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <spa/param/param.h>
#include <string>
#include <unordered_map>
#include <vector>

struct pw_context;
struct pw_core;
struct pw_core_info;
struct pw_loop;
struct pw_registry;
struct spa_hook;
struct spa_dict;
class ConfigService;
class IpcService;
class WirePlumberMixer;

struct AudioNode {
  std::uint32_t id = 0;
  std::string name;
  std::string description;
  std::string applicationName;
  std::string applicationId;
  std::string applicationBinary;
  std::string streamTitle;
  std::string iconName;
  std::string mediaClass; // "Audio/Sink", "Audio/Source"
  // Explicit output route of a program stream (metadata "target.object"): routePinned is set while
  // the stream does not follow the default sink; routeSinkId is the resolved sink node id, or 0 when
  // the pinned target no longer exists.
  bool routePinned = false;
  std::uint32_t routeSinkId = 0;
  float volume = 1.0F;
  bool muted = false;
  std::uint32_t channelCount = 0;
  bool isDefault = false;
  bool available = true; // false for a device whose active route is unavailable (e.g. unplugged HDMI)

  bool operator==(const AudioNode&) const = default;
};

// User-facing label for a sink/source: PipeWire's human-readable node description, falling back to
// the node name.
std::string audioDeviceLabel(const AudioNode& node);

struct BluetoothCodec {
  std::int32_t profile = -1;
  std::int32_t priority = 0;
  std::string label;

  bool operator==(const BluetoothCodec&) const = default;
};

struct BluetoothAudioDevice {
  std::string address;
  std::vector<BluetoothCodec> codecs;
  std::int32_t activeProfile = -1;
  bool hasMic = false;
  bool micActive = false;

  bool operator==(const BluetoothAudioDevice&) const = default;
};

struct AudioState {
  std::vector<AudioNode> sinks;
  std::vector<AudioNode> sources;
  std::vector<AudioNode> programOutputs; // "Stream/Output/Audio" (application playback streams)
  std::uint32_t defaultSinkId = 0;
  std::uint32_t defaultSourceId = 0;
  std::vector<BluetoothAudioDevice> bluetoothDevices;
  std::optional<bool> bluetoothMicEnabled;

  bool operator==(const AudioState&) const = default;
};

enum class PrivacyCaptureKind : std::uint8_t {
  Microphone,
  Camera,
  Screen,
};

struct PrivacyCapture {
  PrivacyCaptureKind kind = PrivacyCaptureKind::Microphone;
  std::uint32_t nodeId = 0;
  std::string appName;

  bool operator==(const PrivacyCapture&) const = default;
};

struct PrivacyState {
  std::vector<PrivacyCapture> captures;

  bool operator==(const PrivacyState&) const = default;
};

class PipeWireService {
public:
  using ChangeCallback = std::function<void()>;
  using VolumePreviewCallback = std::function<void(bool isInput, std::uint32_t id, float volume, bool muted)>;

  PipeWireService();
  ~PipeWireService();

  PipeWireService(const PipeWireService&) = delete;
  PipeWireService& operator=(const PipeWireService&) = delete;

  void setChangeCallback(ChangeCallback callback) { m_changeCallback = std::move(callback); }
  void setVolumePreviewCallback(VolumePreviewCallback callback) { m_volumePreviewCallback = std::move(callback); }

  // WirePlumber mixer used for device volume/mute (keeps pavucontrol/pulse in sync). Writes made
  // before it finishes connecting are queued and flushed on activation.
  void setWirePlumberMixer(WirePlumberMixer* mixer) { m_wpMixer = mixer; }

  // Poll integration
  int fd() const noexcept;
  int cameraFd() const noexcept { return m_cameraWatch.fd(); }
  int pollTimeoutMs() const noexcept;
  void dispatch();
  void dispatchCamera();
  pw_core* coreHandle() const noexcept { return m_core; }
  pw_loop* loop() const noexcept { return m_loop; }
  bool serverSupportsPassiveFollow() const noexcept { return m_serverSupportsPassiveFollow; }
  // True once the first sync with the daemon has completed; stays true across reconnects.
  bool hasConnected() const noexcept { return m_hasConnected; }

  // State
  const AudioState& state() const noexcept { return m_state; }
  const PrivacyState& privacyState() const noexcept { return m_privacyState; }
  const AudioNode* defaultSink() const noexcept;
  const AudioNode* defaultSource() const noexcept;

  // Control
  void setSinkVolume(std::uint32_t id, float volume);
  void setSinkMuted(std::uint32_t id, bool muted);
  void setDefaultSink(std::uint32_t id);
  void setSourceVolume(std::uint32_t id, float volume);
  void setSourceMuted(std::uint32_t id, bool muted);
  void setDefaultSource(std::uint32_t id);
  void setBluetoothProfile(const std::string& address, std::int32_t profile, bool save);
  void setBluetoothMicEnabled(bool enabled);

  // Convenience (operates on default sink/source)
  void setVolume(float volume);
  void setMuted(bool muted);
  void setMicVolume(float volume);
  void setMicMuted(bool muted);
  void emitVolumePreview(bool isInput, std::uint32_t id, float volume) const;

  // Program/application streams (PipeWire "Stream/*/Audio")
  void setProgramOutputVolume(std::uint32_t id, float volume);
  void setProgramOutputMuted(std::uint32_t id, bool muted);
  void moveProgramOutput(std::uint32_t programStreamId, std::uint32_t targetSinkId);

  // Registers audio-related IPC commands (set/raise/lower-volume, mute, set/raise/lower-mic-volume, mute-mic).
  void registerIpc(IpcService& ipc, const ConfigService& config);

  std::uint64_t changeSerial() const noexcept { return m_changeSerial; }

  // Called from C callbacks in the .cpp - must be public
  struct DeviceRouteData {
    std::int32_t index = -1;
    std::int32_t device = -1;
    std::uint32_t direction = 0;
    std::int32_t priority = 0;
    std::uint32_t available = SPA_PARAM_AVAILABILITY_unknown;
    bool muted = false;
  };
  struct NodeData {
    PipeWireService* service = nullptr;
    std::uint32_t id = 0;
    std::uint64_t serial = 0;
    std::uint32_t clientId = 0;
    std::string name;
    std::string description;
    std::string applicationName;
    std::string applicationId;
    std::string applicationBinary;
    std::string streamTitle;
    std::string mediaName;
    std::string iconName;
    std::string mediaClass;
    std::string linkGroup;
    std::string targetObject;
    bool nodePassive = false;
    bool streamCaptureSink = false;
    bool streamClassificationReady = false;
    bool hasReadablePropsParam = false;
    bool hasReadableRouteParam = false;
    float volume = 1.0F;
    // Software / node-route mute from PipeWire props (SPA_PARAM_Props, node routes). For device nodes
    // swMute mirrors the authoritative mixer-api mute.
    bool swMute = false;
    bool nodeRouteMute = false;
    // Monitor-port mute (SPA_PROP_monitorMute). Route-less virtual sources such as EasyEffects'
    // null-audio-sink capture from monitor ports, which ignore SPA_PROP_mute unless the node sets
    // monitor.channel-volumes.
    bool monitorMute = false;
    // Effective mute for UI (includes device-route mute).
    bool muted = false;
    std::uint32_t channelCount = 0;
    std::uint32_t deviceId = 0;
    // Binds this node to the matching route.device from its card's ParamRoute table.
    std::int32_t profileDevice = -1;
    bool hasRoute = false;
    std::int32_t routeIndex = -1;
    std::int32_t routeDevice = -1;
    std::uint32_t routeDirection = 0;
    std::vector<DeviceRouteData> routes;
    float lastWrittenVolume = -1.0F;
    std::chrono::steady_clock::time_point volumeWriteGuardUntil;
    struct pw_node* proxy = nullptr;
    spa_hook* listener = nullptr;
  };
  struct ClientData {
    PipeWireService* service = nullptr;
    std::uint32_t id = 0;
    std::string name;
    std::string appId;
    std::string binary;
    std::string iconName;
    struct pw_client* proxy = nullptr;
    spa_hook* listener = nullptr;
  };
  struct DeviceData {
    PipeWireService* service = nullptr;
    std::uint32_t id = 0;
    struct pw_device* proxy = nullptr;
    spa_hook* listener = nullptr;
    std::vector<DeviceRouteData> routes;
    BluetoothAudioDevice bluetooth;
    BluetoothAudioDevice pendingBluetooth;
    int enumProfileSeq = -1;
    int profileSeq = -1;
    std::int32_t lastCodecProfile = -1;
  };
  struct LinkData {
    std::uint32_t id = 0;
    std::uint32_t outputNodeId = 0;
    std::uint32_t inputNodeId = 0;
  };
  void onCoreInfo(const struct pw_core_info* info);
  void onCoreDone(std::uint32_t id, int sequence);
  void onCoreError(std::uint32_t id, int sequence, int result, const char* message);
  void onRegistryGlobal(std::uint32_t id, const char* type, std::uint32_t version, const struct spa_dict* props);
  void onRegistryGlobalRemove(std::uint32_t id);
  void onClientInfo(std::uint32_t id, const struct pw_client_info* info);
  void onDeviceInfo(std::uint32_t id, const struct pw_device_info* info);
  void onDeviceParam(
      std::uint32_t id, std::uint32_t paramId, std::uint32_t index, std::uint32_t next, const struct spa_pod* param
  );
  void onDeviceProfile(std::uint32_t id, int seq, const struct spa_pod* param);
  void onBluetoothMicSetting(const struct pw_metadata* source, bool enabled);
  void onNodeInfo(std::uint32_t id, const struct pw_node_info* info);
  void onNodeParam(
      std::uint32_t id, std::uint32_t paramId, std::uint32_t index, std::uint32_t next, const struct spa_pod* param
  );
  void parseDefaultNodes(const struct spa_dict* props);

  // Authoritative device volume/mute from WirePlumber's mixer-api (see setWirePlumberMixer).
  void onMixerVolumeChanged(std::uint32_t id, float volume, bool muted);
  void onTargetObjectMetadata(std::uint32_t subject, const std::string& target);

private:
  [[nodiscard]] bool connectRemote();
  void disconnectRemote(bool notifyState);
  void scheduleReconnect();
  void handleConnectionLoss();
  void announceConnection();

  bool m_pendingDefaultAudioDevicePropsEnum = false;
  void enumDefaultAudioDeviceParams();

  void rebuildState();
  void requestCameraScan(std::chrono::steady_clock::time_point now);
  void pollCameraApps();
  // Resolves a metadata "target.object" value to a sink node id, or 0 when no sink matches.
  std::uint32_t resolveTargetObjectSink(const std::string& target) const;
  void refreshNodeIdentity(NodeData& nd);
  void applyVolumePropsFromDict(NodeData& nd, const spa_dict* props, bool applyMixerFieldsFromDict = true);
  void recomputeEffectiveMute(NodeData& nd);
  void setNodeVolume(std::uint32_t id, float volume);
  void setNodeMuted(std::uint32_t id, bool muted);

  // Target volume for one relative-adjust event: current + base step for a tap, or a
  // repeat-rate-independent velocity ramp accumulated on a gesture-local target while held.
  // `gesture` identifies the control and direction (e.g. sink-up vs mic-down) so switching gesture
  // restarts the ramp from `current`.
  float relativeAdjustTarget(int gesture, float baseStep, float direction, float current, float maxVolume);
  struct RelativeAdjust {
    std::chrono::steady_clock::time_point lastAt;
    float target = 0.0F;
    int gesture = 0;
  };
  RelativeAdjust m_relativeAdjust;
  void setDefaultNode(std::uint32_t id, const char* key);

  // Writes a node's volume directly (device nodes via mixer-api, program streams via SPA props) and
  // optimistically updates local state. Returns true if the local volume changed.
  bool applyNodeVolume(std::uint32_t id, float volume);
  // Records a program-stream write so stale SPA_PARAM_Props echoes can be rejected until the daemon
  // confirms it. Device nodes are authoritative through mixer-api and skip this.
  void noteVolumeWritten(NodeData& nd, float volume);

  std::unordered_map<std::string, float> m_userAppVolumes;

  pw_loop* m_loop = nullptr;
  pw_context* m_context = nullptr;
  pw_core* m_core = nullptr;
  pw_registry* m_registry = nullptr;
  struct pw_metadata* m_defaultMetadata = nullptr;
  struct pw_metadata* m_settingsMetadata = nullptr;
  struct pw_metadata* m_savedSettingsMetadata = nullptr;
  std::optional<bool> m_bluetoothMicEnabled;

  // Listener hooks (must outlive the objects they listen to)
  spa_hook* m_coreListener = nullptr;
  spa_hook* m_registryListener = nullptr;

  std::string m_serverVersion;
  bool m_serverSupportsPassiveFollow = false;
  int m_initialSyncSequence = -1;
  bool m_connectionLossPending = false;
  bool m_connectionAnnouncementPending = false;
  bool m_reconnecting = false;
  bool m_hasConnected = false;
  std::chrono::steady_clock::time_point m_reconnectAt;
  std::chrono::milliseconds m_reconnectDelay{250};

  std::unordered_map<std::uint32_t, std::unique_ptr<NodeData>> m_nodes;
  std::unordered_map<std::uint32_t, ClientData> m_clients;
  std::unordered_map<std::uint32_t, DeviceData> m_devices;
  std::unordered_map<std::uint32_t, LinkData> m_links;
  // Explicit stream routes from the "default" metadata, keyed by subject node id. Held here rather
  // than on NodeData: the metadata is authoritative and independent of node registration order,
  // while NodeData::targetObject is the node's own creation-time target property.
  std::unordered_map<std::uint32_t, std::string> m_metadataTargetObjects;
  std::vector<std::function<void()>> m_metadataCleanups;
  std::string m_defaultSinkName;
  std::string m_defaultSourceName;
  AudioState m_state;
  PrivacyState m_privacyState;
  // Direct V4L2 camera users, sorted. Only users that held a device for the hold time are listed.
  std::vector<std::string> m_cameraApps;
  struct PendingCameraApp {
    std::string app;
    std::chrono::steady_clock::time_point firstSeen;
  };
  // Users seen by a scan but not yet held long enough to be reported.
  std::vector<PendingCameraApp> m_cameraPending;
  V4l2CameraWatch m_cameraWatch;
  std::future<std::vector<std::string>> m_cameraScan;
  // Next scan start or completion check; empty while idle so the camera never wakes the loop.
  std::optional<std::chrono::steady_clock::time_point> m_cameraScanAt;
  // Set when the camera nodes changed during an in-flight scan, whose result may be stale.
  bool m_cameraRescan = false;
  ChangeCallback m_changeCallback;
  VolumePreviewCallback m_volumePreviewCallback;
  WirePlumberMixer* m_wpMixer = nullptr;
  std::uint64_t m_changeSerial = 0;

  void emitChanged();
};
