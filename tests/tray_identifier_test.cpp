#include "shell/tray/tray_identifier.h"
#include "tests/test_check.h"

int main() {
  TrayItemInfo item;

  item.status = "Passive";
  TEST_CHECK(tray::isPassiveStatus(item));

  item.status = "passive";
  TEST_CHECK(tray::isPassiveStatus(item));

  item.status = "Active";
  TEST_CHECK(!tray::isPassiveStatus(item));

  item.status = "NeedsAttention";
  TEST_CHECK(!tray::isPassiveStatus(item));

  item.status.clear();
  TEST_CHECK(!tray::isPassiveStatus(item));

  // Tooltip deduplication when Title contains spaces
  {
    TrayItemInfo tooltipItem;
    tooltipItem.title = "Captivate — Online · 2h 36m left";
    tooltipItem.statusNotifierTitle = "Captivate — Online · 2h 36m left";
    TEST_CHECK(tray::formatTrayItemTooltip(tooltipItem) == "Captivate — Online · 2h 36m left");
  }

  // Tooltip deduplication when ToolTip omits spaces present in Title
  {
    TrayItemInfo tooltipItem;
    tooltipItem.title = "My App";
    tooltipItem.statusNotifierDescription = "MyApp is running";
    TEST_CHECK(tray::formatTrayItemTooltip(tooltipItem) == "MyApp is running");
  }

  // Distinct Title and ToolTip still join with " - "
  {
    TrayItemInfo tooltipItem;
    tooltipItem.title = "my app";
    tooltipItem.statusNotifierDescription = "Connected";
    TEST_CHECK(tray::formatTrayItemTooltip(tooltipItem) == "My app - Connected");
  }
}
