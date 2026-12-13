#include "pipewire/audio_glyphs.h"
#include "system/v4l2_camera.h"
#include "tests/test_check.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <pipewire/extensions/metadata.h>
#include <pipewire/pipewire.h>
#include <spa/param/profile.h>
#include <spa/pod/builder.h>
#include <spa/pod/parser.h>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#define private public
#include "pipewire/pipewire_service.h"
#undef private

namespace {

  constexpr std::uint32_t kDeviceId = 7;
  constexpr auto kAddress = "AA:BB:CC:DD:EE:FF";
  constexpr std::int32_t kSbc = 0x20001;
  constexpr std::int32_t kSbcXq = 0x20002;
  constexpr std::int32_t kAac = 0x20004;
  constexpr std::int32_t kMsbc = 0x30101;

  std::vector<std::string> writes;

  struct DeviceProxy {
    spa_interface interface;
    int seq = 0;

    DeviceProxy() {
      static const pw_device_methods methods = {
          .version = PW_VERSION_DEVICE_METHODS,
          .enum_params = [](void* object, int, std::uint32_t, std::uint32_t, std::uint32_t,
                            const spa_pod*) { return ++static_cast<DeviceProxy*>(object)->seq; },
          .set_param =
              [](void*, std::uint32_t, std::uint32_t, const spa_pod* param) {
                std::int32_t index = -1;
                bool save = false;
                TEST_CHECK(
                    spa_pod_parse_object(
                        param, SPA_TYPE_OBJECT_ParamProfile, nullptr, SPA_PARAM_PROFILE_index, SPA_POD_Int(&index),
                        SPA_PARAM_PROFILE_save, SPA_POD_OPT_Bool(&save)
                    )
                    >= 0
                );
                writes.push_back(std::to_string(index) + (save ? " saved" : ""));
                return 0;
              },
      };
      interface = SPA_INTERFACE_INIT(PW_TYPE_INTERFACE_Device, PW_VERSION_DEVICE, &methods, this);
    }
  };

  struct MetadataProxy {
    spa_interface interface;

    MetadataProxy() {
      static const pw_metadata_methods methods = {
          .version = PW_VERSION_METADATA_METHODS,
          .set_property = [](void*, std::uint32_t, const char*, const char*, const char* value) {
            writes.emplace_back(value);
            return 0;
          },
      };
      interface = SPA_INTERFACE_INIT(PW_TYPE_INTERFACE_Metadata, PW_VERSION_METADATA, &methods, this);
    }
  };

  struct Profile {
    std::int32_t index;
    const char* name;
    std::int32_t priority;
    std::uint32_t available = SPA_PARAM_AVAILABILITY_yes;
  };

  const Profile kOffProfile{0, "off", 0};
  const Profile kSbcProfile{kSbc, "a2dp-sink-sbc", 132};
  const Profile kSbcXqProfile{kSbcXq, "a2dp-sink-sbc_xq", 131};
  const Profile kAacProfile{kAac, "a2dp-sink", 133};
  const Profile kMsbcProfile{kMsbc, "headset-head-unit", 6};

  void sendProfile(PipeWireService& service, int seq, const Profile& profile) {
    std::array<std::uint8_t, 512> buffer{};
    spa_pod_builder builder = SPA_POD_BUILDER_INIT(buffer.data(), buffer.size());
    const auto* pod = static_cast<spa_pod*>(spa_pod_builder_add_object(
        &builder, SPA_TYPE_OBJECT_ParamProfile, SPA_PARAM_Profile, SPA_PARAM_PROFILE_index, SPA_POD_Int(profile.index),
        SPA_PARAM_PROFILE_name, SPA_POD_String(profile.name), SPA_PARAM_PROFILE_priority, SPA_POD_Int(profile.priority),
        SPA_PARAM_PROFILE_available, SPA_POD_Id(profile.available)
    ));
    service.onDeviceProfile(kDeviceId, seq, pod);
  }

  void announce(PipeWireService& service) {
    spa_dict_item item{.key = "api.bluez5.address", .value = kAddress};
    spa_dict props{.flags = 0, .n_items = 1, .items = &item};
    pw_device_info info{};
    info.change_mask = PW_DEVICE_CHANGE_MASK_PARAMS | PW_DEVICE_CHANGE_MASK_PROPS;
    info.props = &props;
    service.onDeviceInfo(kDeviceId, &info);
  }

  void update(
      PipeWireService& service, const DeviceProxy& card, const std::vector<Profile>& profiles, const Profile& active
  ) {
    announce(service);
    for (const auto& profile : profiles) {
      sendProfile(service, card.seq - 1, profile);
    }
    sendProfile(service, card.seq, active);
  }

  std::vector<std::string> labels(const PipeWireService& service) {
    std::vector<std::string> result;
    for (const auto& codec : service.state().bluetoothDevices.at(0).codecs) {
      result.push_back(codec.label);
    }
    return result;
  }

} // namespace

int main() {
  TEST_CHECK(setenv("PIPEWIRE_REMOTE", "/nonexistent/noctalia-bluetooth-codec-test", 1) == 0);
  DeviceProxy card;
  MetadataProxy settings;
  MetadataProxy saved;
  PipeWireService service;
  PipeWireService::DeviceData data;
  data.service = &service;
  data.id = kDeviceId;
  data.proxy = reinterpret_cast<pw_device*>(&card.interface);
  service.m_devices.emplace(kDeviceId, std::move(data));
  service.m_settingsMetadata = reinterpret_cast<pw_metadata*>(&settings.interface);
  service.m_savedSettingsMetadata = reinterpret_cast<pw_metadata*>(&saved.interface);

  const std::vector<Profile> all{kOffProfile, kSbcProfile, kSbcXqProfile, kAacProfile, kMsbcProfile};
  using Strings = std::vector<std::string>;

  update(service, card, all, kAacProfile);
  {
    const BluetoothAudioDevice& device = service.state().bluetoothDevices.at(0);
    TEST_CHECK(device.address == kAddress && device.activeProfile == kAac);
    TEST_CHECK(device.hasMic && !device.micActive);
  }
  TEST_CHECK(labels(service) == Strings({"AAC", "SBC", "SBC-XQ"}));

  announce(service);
  const int staleSeq = card.seq - 1;
  announce(service);
  sendProfile(service, staleSeq, kAacProfile);
  sendProfile(service, card.seq - 1, kSbcProfile);
  TEST_CHECK(labels(service) == Strings({"AAC", "SBC", "SBC-XQ"}));
  sendProfile(service, card.seq, kSbcProfile);
  TEST_CHECK(labels(service) == Strings({"SBC"}));

  update(service, card, {kSbcProfile, {kAac, "a2dp-sink", 133, SPA_PARAM_AVAILABILITY_no}}, kSbcProfile);
  TEST_CHECK(labels(service) == Strings({"SBC"}));

  service.onBluetoothMicSetting(service.m_savedSettingsMetadata, false);
  TEST_CHECK(!service.state().bluetoothMicEnabled.has_value());
  service.onBluetoothMicSetting(service.m_settingsMetadata, true);
  TEST_CHECK(service.state().bluetoothMicEnabled == true);

  update(service, card, all, kSbcXqProfile);
  update(service, card, all, kMsbcProfile);
  TEST_CHECK(service.state().bluetoothDevices.at(0).micActive);
  service.setBluetoothMicEnabled(false);
  TEST_CHECK(writes == Strings({std::to_string(kSbcXq), "false", "false"}));

  writes.clear();
  update(service, card, all, kAacProfile);
  service.setBluetoothMicEnabled(false);
  TEST_CHECK(writes == Strings({"false", "false"}));

  const Profile bapDuplex{0x40200, "bap-duplex", 513};
  update(service, card, {kOffProfile, bapDuplex, {0x50200, "bap-sink", 513}}, bapDuplex);
  TEST_CHECK(labels(service).empty() && !service.state().bluetoothDevices.at(0).hasMic);

  update(service, card, {kOffProfile, kSbcProfile, kSbcXqProfile, kAacProfile, kMsbcProfile, bapDuplex}, bapDuplex);
  TEST_CHECK(labels(service).empty() && !service.state().bluetoothDevices.at(0).hasMic);

  for (const char* name : {"a2dp-sink-sbc", "a2dp-duplex"}) {
    writes.clear();
    update(service, card, {kOffProfile, {kSbc, name, 132}, kMsbcProfile}, kMsbcProfile);
    service.setBluetoothMicEnabled(false);
    TEST_CHECK(writes == Strings({std::to_string(kSbc), "false", "false"}));
  }

  service.m_devices.at(kDeviceId).proxy = nullptr;
  service.m_settingsMetadata = nullptr;
  service.m_savedSettingsMetadata = nullptr;
}
