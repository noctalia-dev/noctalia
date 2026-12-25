#include "dbus/upower/upower_service.h"
#include "tests/test_check.h"

#include <string_view>

int main() {
  // System batteries (powerSupply == true): FullyCharged implies AC power.
  TEST_CHECK(batteryStatePlugged(BatteryState::Charging, true) == true);
  TEST_CHECK(batteryStatePlugged(BatteryState::FullyCharged, true) == true);
  TEST_CHECK(batteryStatePlugged(BatteryState::PendingCharge, true) == true);
  TEST_CHECK(batteryStatePlugged(BatteryState::Discharging, true) == false);
  TEST_CHECK(batteryStatePlugged(BatteryState::PendingDischarge, true) == false);
  TEST_CHECK(!batteryStatePlugged(BatteryState::Unknown, true).has_value());
  TEST_CHECK(!batteryStatePlugged(BatteryState::Empty, true).has_value());

  TEST_CHECK(std::string_view(batteryGlyphName(100.0, BatteryState::Charging, true)) == "battery-charging");
  TEST_CHECK(std::string_view(batteryGlyphName(100.0, BatteryState::FullyCharged, true)) == "battery-plugged");
  TEST_CHECK(std::string_view(batteryGlyphName(80.0, BatteryState::PendingCharge, true)) == "battery-plugged");
  TEST_CHECK(std::string_view(batteryGlyphName(100.0, BatteryState::Discharging, true)) == "battery-4");

  // Wireless peripherals (powerSupply == false) can report FullyCharged while unplugged.
  TEST_CHECK(batteryStatePlugged(BatteryState::Charging, false) == true);
  TEST_CHECK(!batteryStatePlugged(BatteryState::FullyCharged, false).has_value());
  TEST_CHECK(batteryStatePlugged(BatteryState::PendingCharge, false) == true);
  TEST_CHECK(batteryStatePlugged(BatteryState::Discharging, false) == false);

  TEST_CHECK(std::string_view(batteryGlyphName(100.0, BatteryState::Charging, false)) == "battery-charging");
  TEST_CHECK(std::string_view(batteryGlyphName(100.0, BatteryState::FullyCharged, false)) == "battery-4");
  TEST_CHECK(std::string_view(batteryGlyphName(60.0, BatteryState::FullyCharged, false)) == "battery-3");
  TEST_CHECK(std::string_view(batteryGlyphName(80.0, BatteryState::PendingCharge, false)) == "battery-plugged");

  return 0;
}
