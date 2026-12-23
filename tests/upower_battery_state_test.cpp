#include "dbus/upower/upower_service.h"
#include "tests/test_check.h"

#include <string_view>

namespace {

  std::string_view glyph(double percentage, BatteryState state, bool powerSupply, bool onBattery = false) {
    return batteryGlyphName({
        .percentage = percentage,
        .state = state,
        .onBattery = onBattery,
        .powerSupply = powerSupply,
    });
  }

} // namespace

int main() {
  // System batteries (powerSupply == true): FullyCharged implies AC power.
  TEST_CHECK(batteryStatePlugged(BatteryState::Charging, true) == true);
  TEST_CHECK(batteryStatePlugged(BatteryState::FullyCharged, true) == true);
  TEST_CHECK(batteryStatePlugged(BatteryState::PendingCharge, true) == true);
  TEST_CHECK(batteryStatePlugged(BatteryState::Discharging, true) == false);
  TEST_CHECK(batteryStatePlugged(BatteryState::PendingDischarge, true) == false);
  TEST_CHECK(!batteryStatePlugged(BatteryState::Unknown, true).has_value());
  TEST_CHECK(!batteryStatePlugged(BatteryState::Empty, true).has_value());

  TEST_CHECK(glyph(100.0, BatteryState::Charging, true) == "battery-charging");
  TEST_CHECK(glyph(100.0, BatteryState::FullyCharged, true) == "battery-plugged");
  TEST_CHECK(glyph(80.0, BatteryState::PendingCharge, true) == "battery-plugged");
  TEST_CHECK(glyph(100.0, BatteryState::Discharging, true, true) == "battery-4");

  // A battery held at its charge limit can report Discharging while AC stays connected.
  TEST_CHECK(glyph(80.0, BatteryState::Discharging, true, false) == "battery-plugged");
  TEST_CHECK(glyph(80.0, BatteryState::PendingDischarge, true, false) == "battery-plugged");

  // Wireless peripherals (powerSupply == false) can report FullyCharged while unplugged.
  TEST_CHECK(batteryStatePlugged(BatteryState::Charging, false) == true);
  TEST_CHECK(!batteryStatePlugged(BatteryState::FullyCharged, false).has_value());
  TEST_CHECK(batteryStatePlugged(BatteryState::PendingCharge, false) == true);
  TEST_CHECK(batteryStatePlugged(BatteryState::Discharging, false) == false);

  TEST_CHECK(glyph(100.0, BatteryState::Charging, false) == "battery-charging");
  TEST_CHECK(glyph(100.0, BatteryState::FullyCharged, false) == "battery-4");
  TEST_CHECK(glyph(60.0, BatteryState::FullyCharged, false) == "battery-3");
  TEST_CHECK(glyph(80.0, BatteryState::PendingCharge, false) == "battery-plugged");
  // OnBattery describes the computer, not the peripheral.
  TEST_CHECK(glyph(80.0, BatteryState::Discharging, false, false) == "battery-3");

  return 0;
}
