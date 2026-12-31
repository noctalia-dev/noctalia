#include "shell/tray/tray_identifier.h"
#include "shell/tray/tray_order.h"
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

  std::vector<std::string> pins{"Chat_Client", "offline", "music", "chat"};
  std::vector<TrayItemInfo> items(5);
  items[0].busName = ":1.91";
  items[1].itemName = "music";
  items[2].itemName = "chat-client";
  items[2].iconName = "music";
  items[3].itemName = "electron";
  items[4].itemName = "Chat_Client";

  const auto ordered = tray::orderedItems(items, pins);
  TEST_CHECK(ordered.size() == 5);
  TEST_CHECK(ordered[0].item == &items[2] && ordered[0].pin == 0);
  TEST_CHECK(ordered[1].item == &items[4] && ordered[1].pin == 0);
  TEST_CHECK(ordered[2].item == &items[1] && ordered[2].pin == 2);
  TEST_CHECK(ordered[3].item == items.data() && ordered[3].pin == pins.size());
  TEST_CHECK(ordered[4].item == &items[3] && ordered[4].pin == pins.size());
  const auto unchanged = tray::orderedItems(items, {":1.91", "electron"});
  const auto empty = tray::orderedItems(items, {});
  for (std::size_t i = 0; i < items.size(); ++i) {
    TEST_CHECK(unchanged[i].item == &items[i] && unchanged[i].pin == 2);
    TEST_CHECK(empty[i].item == &items[i]);
  }

  const auto original = pins;
  tray::movePin(pins, 2, 0);
  TEST_CHECK((pins == std::vector<std::string>{"music", "Chat_Client", "offline", "chat"}));
  items[1].busName = ":1.100";
  TEST_CHECK(tray::orderedItems(items, pins).front().item == &items[1]);
  tray::movePin(pins, 0, 2);
  TEST_CHECK(pins == original);
  tray::movePin(pins, 0, pins.size());
  TEST_CHECK(pins == original);
}
