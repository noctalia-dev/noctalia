#include "dbus/notification/notification_service.h"
#include "notification/notification_manager.h"
#include "pipewire/sound_player.h"
#include "tests/test_check.h"

#include <cstdint>
#include <map>
#include <string>
#include <string_view>

int main() {
  using notification_dbus::ingestNotify;
  using notification_dbus::notifySuppressSoundFromHints;

  TEST_CHECK(!notifySuppressSoundFromHints({}));
  TEST_CHECK(notifySuppressSoundFromHints({{"suppress-sound", sdbus::Variant(true)}}));
  TEST_CHECK(!notifySuppressSoundFromHints({{"suppress-sound", sdbus::Variant(false)}}));
  TEST_CHECK(!notifySuppressSoundFromHints({{"suppress-sound", sdbus::Variant(std::string("true"))}}));
  TEST_CHECK(!notifySuppressSoundFromHints({{"suppress-sound", sdbus::Variant(std::int32_t{1})}}));

  NotificationManager manager;
  int addedEvents = 0;
  int soundsPlayed = 0;
  std::string lastSoundEvent;

  manager.addEventCallback([&addedEvents](const Notification&, NotificationEvent event) {
    if (event == NotificationEvent::Added) {
      ++addedEvents;
    }
  });
  manager.setSoundCallback([&soundsPlayed, &lastSoundEvent](std::string_view event) {
    ++soundsPlayed;
    lastSoundEvent = std::string(event);
  });

  // Default notification plays the notification sound.
  const uint32_t loudId = ingestNotify(manager, "Script", 0, "", "Loud", "body", {}, {}, 0);
  TEST_CHECK(addedEvents == 1);
  TEST_CHECK(manager.findHistoryEntry(loudId) != nullptr);
  TEST_CHECK(soundsPlayed == 1);
  TEST_CHECK(lastSoundEvent == SoundPlayer::kEventNotification);

  // suppress-sound = true shows the toast and saves history without playing sound.
  const std::map<std::string, sdbus::Variant> suppressTrue{{"suppress-sound", sdbus::Variant(true)}};
  const uint32_t silentId = ingestNotify(manager, "Script", 0, "", "Silent", "body", {}, suppressTrue, 0);
  TEST_CHECK(addedEvents == 2);
  TEST_CHECK(manager.findHistoryEntry(silentId) != nullptr);
  TEST_CHECK(soundsPlayed == 1);

  // suppress-sound = false still plays sound.
  const std::map<std::string, sdbus::Variant> suppressFalse{{"suppress-sound", sdbus::Variant(false)}};
  const uint32_t explicitLoudId = ingestNotify(manager, "Script", 0, "", "Explicit loud", "body", {}, suppressFalse, 0);
  TEST_CHECK(addedEvents == 3);
  TEST_CHECK(manager.findHistoryEntry(explicitLoudId) != nullptr);
  TEST_CHECK(soundsPlayed == 2);

  // suppress-sound still silences a notification even when a filter allows sound and bypasses DND.
  manager.setDoNotDisturb(true);
  manager.setFilters({NotificationFilterConfig{
      .name = "alert",
      .enabled = true,
      .match = "AlertApp",
      .showToast = true,
      .saveHistory = true,
      .playSound = true,
      .bypassDnd = true,
  }});
  const uint32_t silentBypassId =
      ingestNotify(manager, "AlertApp", 0, "", "Silent bypass", "body", {}, suppressTrue, 0);
  TEST_CHECK(addedEvents == 4);
  TEST_CHECK(manager.findHistoryEntry(silentBypassId) != nullptr);
  TEST_CHECK(soundsPlayed == 2);

  const uint32_t loudBypassId = ingestNotify(manager, "AlertApp", 0, "", "Loud bypass", "body", {}, {}, 0);
  TEST_CHECK(addedEvents == 5);
  TEST_CHECK(manager.findHistoryEntry(loudBypassId) != nullptr);
  TEST_CHECK(soundsPlayed == 3);

  // External adoption (e.g. KDE notification watcher) also honors suppressSound.
  manager.setDoNotDisturb(false);
  const uint32_t adoptedId = manager.adoptExternal(
      42,
      NotificationRequest{
          .appName = "WatcherApp",
          .summary = "Adopted silent",
          .suppressSound = true,
      }
  );
  TEST_CHECK(adoptedId == 42);
  TEST_CHECK(addedEvents == 6);
  TEST_CHECK(manager.findHistoryEntry(adoptedId) != nullptr);
  TEST_CHECK(soundsPlayed == 3);

  return 0;
}
