#include "dbus/network/network_manager_service.h"
#include "tests/test_check.h"

int main() {
  // The row represents the strongest AP (2.4 GHz), but the saved profile requires 5 GHz.
  NetworkManagerService::SavedWifi saved{.paths = {"/Settings/1"}};
  const auto single = saved.activationTarget("/AccessPoint/24");
  TEST_CHECK(single.connectionPath == "/Settings/1");
  TEST_CHECK(single.specificObject == "/");

  // Multiple profiles for the SSID: keep NM's profile matching scoped to the selected AP.
  saved.paths.emplace_back("/Settings/2");
  const auto multiple = saved.activationTarget("/AccessPoint/24");
  TEST_CHECK(multiple.connectionPath == "/");
  TEST_CHECK(multiple.specificObject == "/AccessPoint/24");
}
