#include "notification/notification_history_store.h"
#include "notification/notification_manager.h"
#include "notification_history_test_utils.h"
#include "tests/test_check.h"
#include "util/base64.h"

#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

  bool savesImageAsset(const std::filesystem::path& dir, const NotificationImageData& image) {
    std::deque<NotificationHistoryEntry> entries;
    entries.push_back({.notification = {.origin = NotificationOrigin::External, .imageData = image}});
    const auto key = notificationHistoryTestKey();
    const auto path = dir / "history.enc";
    TEST_CHECK(saveNotificationHistoryToFile(path, entries, 2, 1, key));
    const auto json = readNotificationHistoryJson(path, key);
    const auto& savedImage = json.at("entries").at(0).at("notification").at("image_data");
    if (savedImage.contains("image_file")) {
      const auto asset = dir / "notification_history_assets" / savedImage.at("image_file").get<std::string>();
      TEST_CHECK(std::filesystem::is_regular_file(asset));
      TEST_CHECK(std::filesystem::file_size(asset) > 0);
      return true;
    }
    TEST_CHECK(savedImage.at("data_b64").get<std::string>() == Base64::encode(image.data));
    TEST_CHECK(savedImage.at("width") == image.width);
    TEST_CHECK(savedImage.at("height") == image.height);
    TEST_CHECK(savedImage.at("row_stride") == image.rowStride);
    TEST_CHECK(savedImage.at("channels") == image.channels);
    TEST_CHECK(savedImage.at("bits_per_sample") == image.bitsPerSample);
    TEST_CHECK(savedImage.at("has_alpha") == image.hasAlpha);
    return false;
  }

} // namespace

int main() {
  const auto dir =
      std::filesystem::temp_directory_path() / ("noctalia-test-" + std::to_string(getpid()) + "-image-bounds");
  std::filesystem::create_directories(dir);

  // image-data comes from any D-Bus client, so its geometry must not be trusted over the buffer size.
  TEST_CHECK(!savesImageAsset(
      dir, {.width = 4096, .height = 4096, .rowStride = 4096 * 4, .data = std::vector<std::uint8_t>(16)}
  ));
  TEST_CHECK(!savesImageAsset(
      dir, {.width = 2, .height = 2, .rowStride = 4, .channels = 3, .data = std::vector<std::uint8_t>(64)}
  ));
  // Padded rows are valid as long as the last row is complete.
  TEST_CHECK(savesImageAsset(
      dir, {.width = 2, .height = 2, .rowStride = 12, .channels = 3, .data = std::vector<std::uint8_t>(12 + 6)}
  ));
  TEST_CHECK(!savesImageAsset(
      dir, {.width = 2, .height = 2, .rowStride = 12, .channels = 3, .data = std::vector<std::uint8_t>(12 + 5)}
  ));
  TEST_CHECK(savesImageAsset(dir, {.width = 2, .height = 2, .rowStride = 0, .data = std::vector<std::uint8_t>(16)}));
  constexpr auto kNotOwner = std::filesystem::perms::group_all | std::filesystem::perms::others_all;
  std::filesystem::permissions(dir / "notification_history_assets", static_cast<std::filesystem::perms>(0755));
  TEST_CHECK(savesImageAsset(dir, {.width = 2, .height = 2, .rowStride = 0, .data = std::vector<std::uint8_t>(16)}));
  TEST_CHECK(
      (std::filesystem::status(dir / "notification_history_assets").permissions() & kNotOwner)
      == std::filesystem::perms::none
  );

  std::filesystem::permissions(dir / "history.enc", static_cast<std::filesystem::perms>(0644));
  std::filesystem::permissions(dir / "notification_history_assets", static_cast<std::filesystem::perms>(0755));
  std::deque<NotificationHistoryEntry> loaded;
  std::uint32_t nextId;
  std::uint64_t serial;
  const auto key = notificationHistoryTestKey();
  TEST_CHECK(loadNotificationHistoryFromFile(dir / "history.enc", loaded, nextId, serial, key));

  // History holds message bodies, so neither the file nor its image assets may be readable by others.
  TEST_CHECK((std::filesystem::status(dir / "history.enc").permissions() & kNotOwner) == std::filesystem::perms::none);
  TEST_CHECK(
      (std::filesystem::status(dir / "notification_history_assets").permissions() & kNotOwner)
      == std::filesystem::perms::none
  );

  // Live notifications keep image-data only at display size, and drop data they could never draw.
  NotificationManager manager;
  const auto shrunk = manager.addOrReplace(
      {.appName = "App",
       .summary = "Large",
       .imageData = NotificationImageData{
           .width = 1024, .height = 512, .rowStride = 4096, .data = std::vector<std::uint8_t>(1024U * 512U * 4U, 0x80)
       }}
  );
  const auto& shrunkImage = manager.findHistoryEntry(shrunk)->notification.imageData;
  TEST_CHECK(shrunkImage.has_value());
  TEST_CHECK(shrunkImage->width == 256 && shrunkImage->height == 128);
  TEST_CHECK(shrunkImage->rowStride == 1024 && shrunkImage->channels == 4);
  TEST_CHECK(shrunkImage->data.size() == 256U * 128U * 4U);
  const auto dropped = manager.addOrReplace(
      {.appName = "App",
       .summary = "Broken",
       .imageData = NotificationImageData{
           .width = 4096, .height = 4096, .rowStride = 4096 * 4, .data = std::vector<std::uint8_t>(16)
       }}
  );
  TEST_CHECK(!manager.findHistoryEntry(dropped)->notification.imageData.has_value());

  std::filesystem::remove_all(dir);
  return 0;
}
