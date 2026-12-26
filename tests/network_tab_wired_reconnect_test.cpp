#include "dbus/network/inetwork_service.h"
#include "i18n/i18n.h"
#include "i18n/i18n_service.h"
#include "render/core/renderer.h"
#include "render/core/texture_manager.h"
#include "render/scene/input_area.h"
#include "shell/control_center/tabs/network_tab.h"
#include "shell/panel/panel_manager.h"
#include "tests/test_check.h"
#include "ui/controls/button.h"
#include "ui/controls/collapsible.h"
#include "ui/controls/flex.h"
#include "ui/controls/glyph.h"
#include "ui/controls/label.h"
#include "ui/controls/select.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <linux/input-event-codes.h>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

  class StubRenderer final : public Renderer {
  public:
    TextMetrics measureText(
        std::string_view text, float fontSize, const TextFont&, float maxWidth, int maxLines, TextAlign, TextEllipsize,
        bool
    ) override {
      constexpr float kAdvance = 8.0F;
      const float natural = static_cast<float>(text.size()) * kAdvance;
      float width = natural;
      int lineCount = text.empty() ? 0 : 1;
      if (maxWidth > 0.0F && natural > maxWidth) {
        const float perLine = std::floor(maxWidth / kAdvance) * kAdvance;
        lineCount = perLine > 0.0F ? static_cast<int>(std::ceil(natural / perLine)) : 1;
        if (maxLines > 0) {
          lineCount = std::min(lineCount, maxLines);
        }
        width = maxWidth;
      }
      return TextMetrics{
          .width = width,
          .right = width,
          .bottom = fontSize * static_cast<float>(lineCount),
          .lineCount = lineCount,
      };
    }

    TextMetrics measureFont(float fontSize, const TextFont&) override { return TextMetrics{.bottom = fontSize}; }

    void measureTextCursorStops(
        std::string_view, float, const std::vector<std::size_t>&, std::vector<float>&, const TextFont&
    ) override {}

    void measureTextCursorStopsWrapped(
        std::string_view, float, const std::vector<std::size_t>&, float, std::vector<TextCursorStop>&, const TextFont&
    ) override {}

    TextMetrics measureGlyph(char32_t, float) override {
      return TextMetrics{
          .width = 18.0F,
          .left = 1.5F,
          .right = 19.5F,
          .top = -15.0F,
          .bottom = 3.0F,
          .inkTop = -15.0F,
          .inkBottom = 3.0F,
          .inkLeft = 1.5F,
          .inkRight = 19.5F,
      };
    }

    TextureManager& textureManager() override { std::abort(); }
    float renderScale() const noexcept override { return 1.0F; }
  };

  struct WiredActivateCall {
    std::string devicePath;
    std::string connectionPath;
    bool operator==(const WiredActivateCall&) const = default;
  };

  class FakeNetworkService final : public INetworkService {
  public:
    void setChangeCallback(ChangeCallback callback) override { m_changeCallback = std::move(callback); }
    void refresh() override {}
    bool available() const noexcept override { return isAvailable; }
    const NetworkState& state() const noexcept override { return currentState; }
    bool hasStateSnapshot() const noexcept override { return true; }
    const std::vector<AccessPointInfo>& accessPoints() const noexcept override { return m_aps; }
    const std::vector<VpnConnectionInfo>& vpnConnections() const noexcept override { return m_vpns; }
    const std::vector<WiredDeviceInfo>& wiredDevices() const noexcept override { return wired; }
    void requestScan() override {}
    bool activateAccessPoint(const AccessPointInfo&) override { return false; }
    bool activateAccessPoint(const AccessPointInfo&, const std::string&) override { return false; }
    bool activateVpnConnection(const VpnConnectionInfo&) override { return false; }
    bool deactivateVpnConnection(const VpnConnectionInfo&) override { return false; }
    bool canActivateWiredConnection() const noexcept override { return canActivateWired; }
    bool activateWiredConnection() override {
      ++activateWiredCalls;
      return activateWiredResult;
    }
    bool activateWiredDevice(const std::string& devicePath, const std::string& connectionPath = {}) override {
      activateWiredDeviceCalls.push_back(WiredActivateCall{devicePath, connectionPath});
      return activateWiredDeviceResult;
    }
    bool disconnectWiredDevice(const std::string& devicePath) override {
      disconnectWiredDeviceCalls.push_back(devicePath);
      return disconnectWiredDeviceResult;
    }
    void setWirelessEnabled(bool, WirelessEnabledCompletion) override {}
    void disconnect() override { ++disconnectCalls; }
    void forgetSsid(const std::string&) override {}
    bool hasSavedConnection(const std::string&) const override { return false; }

    bool isAvailable = true;
    NetworkState currentState;
    std::vector<WiredDeviceInfo> wired;
    bool canActivateWired = false;
    bool activateWiredResult = true;
    bool activateWiredDeviceResult = true;
    bool disconnectWiredDeviceResult = true;
    int activateWiredCalls = 0;
    int disconnectCalls = 0;
    std::vector<WiredActivateCall> activateWiredDeviceCalls;
    std::vector<std::string> disconnectWiredDeviceCalls;

  private:
    ChangeCallback m_changeCallback;
    std::vector<AccessPointInfo> m_aps;
    std::vector<VpnConnectionInfo> m_vpns;
  };

  std::string trChecked(std::string_view key) {
    std::string value = i18n::tr(key);
    TEST_CHECK(!value.empty());
    TEST_CHECK(value != key);
    return value;
  }

  void collectButtons(Node& node, ButtonVariant variant, bool visibleOnly, std::vector<Button*>& out) {
    if (visibleOnly && !node.visible()) {
      return;
    }
    if (auto* button = dynamic_cast<Button*>(&node); button != nullptr) {
      if (button->variant() == variant) {
        out.push_back(button);
      }
      return;
    }
    for (const auto& child : node.children()) {
      collectButtons(*child, variant, visibleOnly, out);
    }
  }

  void collectLabels(Node& node, std::vector<std::string>& out) {
    if (!node.visible()) {
      return;
    }
    if (auto* label = dynamic_cast<Label*>(&node); label != nullptr) {
      out.push_back(label->text());
    }
    for (const auto& child : node.children()) {
      collectLabels(*child, out);
    }
  }

  void collectCollapsibles(Node& node, std::vector<Collapsible*>& out) {
    if (!node.visible()) {
      return;
    }
    if (auto* col = dynamic_cast<Collapsible*>(&node); col != nullptr) {
      out.push_back(col);
    }
    for (const auto& child : node.children()) {
      collectCollapsibles(*child, out);
    }
  }

  void collectSelects(Node& node, std::vector<Select*>& out) {
    if (!node.visible()) {
      return;
    }
    if (auto* sel = dynamic_cast<Select*>(&node); sel != nullptr) {
      out.push_back(sel);
      return;
    }
    for (const auto& child : node.children()) {
      collectSelects(*child, out);
    }
  }

  void collectLabelNodes(Node& node, std::vector<Label*>& out) {
    if (!node.visible()) {
      return;
    }
    if (auto* label = dynamic_cast<Label*>(&node); label != nullptr) {
      out.push_back(label);
    }
    for (const auto& child : node.children()) {
      collectLabelNodes(*child, out);
    }
  }

  bool hasLabelContaining(Node& node, std::string_view needle) {
    std::vector<std::string> labels;
    collectLabels(node, labels);
    return std::ranges::any_of(labels, [needle](const std::string& text) { return text.contains(needle); });
  }

  bool hasExactLabel(Node& node, std::string_view expected) {
    std::vector<std::string> labels;
    collectLabels(node, labels);
    return std::ranges::any_of(labels, [expected](const std::string& text) { return text == expected; });
  }

  void assertNoHorizontalOverflow(Node& node) {
    if (!node.visible()) {
      return;
    }
    if (auto* col = dynamic_cast<Collapsible*>(&node); col != nullptr) {
      TEST_CHECK(!col->children().empty());
      assertNoHorizontalOverflow(*col->children()[0]);
      if (col->expanded() && col->children().size() > 1) {
        assertNoHorizontalOverflow(*col->children()[1]);
      }
      return;
    }
    if (dynamic_cast<Label*>(&node) != nullptr
        || dynamic_cast<Glyph*>(&node) != nullptr
        || dynamic_cast<Button*>(&node) != nullptr) {
      return;
    }
    if (auto* sel = dynamic_cast<Select*>(&node); sel != nullptr) {
      std::vector<Label*> innerLabels;
      collectLabelNodes(*sel, innerLabels);
      for (Label* label : innerLabels) {
        TEST_CHECK(label->x() >= -0.5F);
        TEST_CHECK(label->x() + label->width() <= sel->width() + 0.5F);
      }
      return;
    }
    if (auto* flex = dynamic_cast<Flex*>(&node); flex != nullptr && flex->direction() == FlexDirection::Horizontal) {
      float prevRight = -1.0F;
      for (const auto& child : flex->children()) {
        if (!child->visible() || !child->participatesInLayout()) {
          continue;
        }
        TEST_CHECK(child->width() > 0.0F);
        TEST_CHECK(child->x() >= -0.5F);
        TEST_CHECK(child->x() + child->width() <= flex->width() + 0.5F);
        if (prevRight >= 0.0F) {
          TEST_CHECK(child->x() + 0.5F >= prevRight);
        }
        prevRight = child->x() + child->width();
        assertNoHorizontalOverflow(*child);
      }
      return;
    }
    for (const auto& child : node.children()) {
      if (!child->visible() || !child->participatesInLayout()) {
        continue;
      }
      if (node.width() > 0.0F) {
        TEST_CHECK(child->x() >= -0.5F);
        TEST_CHECK(child->x() + child->width() <= node.width() + 0.5F);
      }
      assertNoHorizontalOverflow(*child);
    }
  }

  Collapsible* findCollapsibleWithLabel(Node& root, std::string_view needle) {
    std::vector<Collapsible*> cols;
    collectCollapsibles(root, cols);
    for (Collapsible* col : cols) {
      if (col->children().empty()) {
        continue;
      }
      // Check only header subtree (first child is header InputArea).
      if (hasLabelContaining(*col->children()[0], needle)) {
        return col;
      }
    }
    return nullptr;
  }

  std::vector<Button*> currentRowButtons(Flex& root, ButtonVariant variant) {
    TEST_CHECK(!root.children().empty());
    auto* currentCard = dynamic_cast<Flex*>(root.children()[0].get());
    TEST_CHECK(currentCard != nullptr);
    std::vector<Button*> buttons;
    collectButtons(*currentCard, variant, true, buttons);
    return buttons;
  }

  void clickButton(Button& button) {
    TEST_CHECK(button.visible());
    TEST_CHECK(button.enabled());
    TEST_CHECK(button.width() > 0.0F && button.height() > 0.0F);
    auto* area = button.inputArea();
    TEST_CHECK(area != nullptr);
    TEST_CHECK(area->enabled());
    TEST_CHECK(area->width() > 0.0F && area->height() > 0.0F);
    area->dispatchPress(1.0F, 1.0F, BTN_LEFT, true);
    area->dispatchPress(1.0F, 1.0F, BTN_LEFT, false);
  }

  void clickCollapsibleHeader(Collapsible& col) {
    TEST_CHECK(!col.children().empty());
    auto* area = dynamic_cast<InputArea*>(col.children()[0].get());
    TEST_CHECK(area != nullptr);
    TEST_CHECK(area->enabled());
    area->dispatchPress(1.0F, 1.0F, BTN_LEFT, true);
    area->dispatchPress(1.0F, 1.0F, BTN_LEFT, false);
  }

} // namespace

int main(int argc, char* argv[]) {
  TEST_CHECK(argc == 2);
  setenv("NOCTALIA_APP_ASSETS_DIR", argv[1], 1);
  i18n::Service::instance().init("en");

  const std::string wiredCardTitle = trChecked("control-center.network.wired");
  const std::string wiredConnectedText = trChecked("control-center.network.wired-connected");
  const std::string wiredNoCableText = trChecked("control-center.network.wired-no-cable");
  const std::string wiredAvailableText = trChecked("control-center.network.wired-available");
  const std::string wiredConnectingText = trChecked("control-center.network.wired-connecting");
  const std::string wiredDisconnectingText = trChecked("control-center.network.wired-disconnecting");
  const std::string wiredUnmanagedText = trChecked("control-center.network.wired-unmanaged");
  const std::string wiredNoProfileText = trChecked("control-center.network.wired-no-profile");
  const std::string wiredSummaryOneOfTwo =
      i18n::tr("control-center.network.wired-summary-connected", "connected", "1", "total", "2");
  TEST_CHECK(!wiredSummaryOneOfTwo.empty() && wiredSummaryOneOfTwo != "control-center.network.wired-summary-connected");
  const std::string wiredSpeed2500 = i18n::tr("control-center.network.wired-speed-mbps", "speed", "2500");
  TEST_CHECK(!wiredSpeed2500.empty() && wiredSpeed2500 != "control-center.network.wired-speed-mbps");

  PanelManager panels;
  StubRenderer renderer;
  FakeNetworkService network;
  network.currentState = NetworkState{
      .kind = NetworkConnectivity::Wireless,
      .connected = true,
      .wirelessEnabled = true,
      .ssid = "ExampleWiFi",
      .ipv4 = "192.0.2.50",
      .interfaceName = "wlan0",
      .signalStrength = 80,
  };
  network.canActivateWired = true;

  const std::string kEth0 = "/org/freedesktop/NetworkManager/Devices/7";
  const std::string kEth1 = "/org/freedesktop/NetworkManager/Devices/9";
  const std::string kProf1 = "/org/freedesktop/NetworkManager/Settings/8";
  const std::string kProf2 = "/org/freedesktop/NetworkManager/Settings/10";
  const std::string kEth0Mac = "00:00:5E:00:53:01";
  const std::string kEth1Mac = "00:00:5E:00:53:02";

  network.wired = {
      WiredDeviceInfo{
          .path = kEth0,
          .interfaceName = "eth0",
          .hardwareAddress = kEth0Mac,
          .driver = "r8152",
          .activeConnectionPath = "/org/freedesktop/NetworkManager/ActiveConnection/16",
          .activeProfilePath = kProf1,
          .activeProfileName = "Wired Profile 1",
          .ipv4 = "192.0.2.10",
          .speedMbps = 2500,
          .status = WiredDeviceStatus::Connected,
          .managed = true,
          .carrier = true,
          .primary = false,
          .availableProfiles = {WiredProfileInfo{.path = kProf1, .name = "Wired Profile 1", .priority = -100}},
      },
      WiredDeviceInfo{
          .path = kEth1,
          .interfaceName = "eth1",
          .hardwareAddress = kEth1Mac,
          .driver = "r8152",
          .status = WiredDeviceStatus::Unavailable,
          .managed = true,
          .carrier = false,
      },
  };

  NetworkTab tab(&network, nullptr, nullptr, nullptr);
  auto root = tab.create();
  TEST_CHECK(root != nullptr);
  tab.layout(renderer, 420.0F, 720.0F);

  // 1. Current Connection card must NOT duplicate the old generic wired-connect button.
  TEST_CHECK(currentRowButtons(*root, ButtonVariant::Default).empty());
  TEST_CHECK(currentRowButtons(*root, ButtonVariant::Destructive).size() == 1);

  // 2. Dedicated expandable Wired card appears independently of Wi-Fi with both adapters.
  Collapsible* wiredCard = findCollapsibleWithLabel(*root, wiredCardTitle);
  TEST_CHECK(wiredCard != nullptr);
  TEST_CHECK(wiredCard->expanded());
  TEST_CHECK(hasLabelContaining(*wiredCard->children()[0], wiredSummaryOneOfTwo));

  // Collapsing and re-expanding the card header works and persists across updates.
  clickCollapsibleHeader(*wiredCard);
  TEST_CHECK(!wiredCard->expanded());
  tab.update(renderer);
  wiredCard = findCollapsibleWithLabel(*root, wiredCardTitle);
  TEST_CHECK(wiredCard != nullptr && !wiredCard->expanded());
  clickCollapsibleHeader(*wiredCard);
  TEST_CHECK(wiredCard->expanded());

  // Both adapters are distinguishable with localized statuses and per-device actions.
  // Collapsed active row shows only localized Connected status; profile, IP, speed, and MAC live in expanded body.
  Collapsible* eth0Row = findCollapsibleWithLabel(*root, "eth0");
  Collapsible* eth1Row = findCollapsibleWithLabel(*root, "eth1");
  TEST_CHECK(eth0Row != nullptr && eth1Row != nullptr);
  TEST_CHECK(!eth0Row->expanded());
  TEST_CHECK(hasExactLabel(*eth0Row->children()[0], wiredConnectedText));
  TEST_CHECK(!hasLabelContaining(*eth0Row->children()[0], "Wired Profile 1"));
  TEST_CHECK(!hasLabelContaining(*eth0Row->children()[0], "192.0.2.10"));
  TEST_CHECK(!hasLabelContaining(*eth0Row->children()[0], "2500"));
  TEST_CHECK(!hasLabelContaining(*eth0Row->children()[0], kEth0Mac));
  TEST_CHECK(eth0Row->children().size() > 1 && eth0Row->children()[1]->height() <= 0.5F);
  TEST_CHECK(hasLabelContaining(*eth1Row->children()[0], wiredNoCableText));
  assertNoHorizontalOverflow(*wiredCard);

  // Expanding eth0 reveals profile, IPv4, link speed, and MAC without overflow.
  clickCollapsibleHeader(*eth0Row);
  TEST_CHECK(eth0Row->expanded());
  tab.layout(renderer, 420.0F, 720.0F);
  wiredCard = findCollapsibleWithLabel(*root, wiredCardTitle);
  eth0Row = findCollapsibleWithLabel(*root, "eth0");
  TEST_CHECK(wiredCard != nullptr && eth0Row != nullptr && eth0Row->expanded());
  TEST_CHECK(hasExactLabel(*eth0Row->children()[0], wiredConnectedText));
  TEST_CHECK(!hasLabelContaining(*eth0Row->children()[0], "Wired Profile 1"));
  TEST_CHECK(!hasLabelContaining(*eth0Row->children()[0], "192.0.2.10"));
  TEST_CHECK(eth0Row->children().size() > 1 && eth0Row->children()[1]->height() > 0.0F);
  TEST_CHECK(hasLabelContaining(*eth0Row->children()[1], "Wired Profile 1"));
  TEST_CHECK(hasLabelContaining(*eth0Row->children()[1], "192.0.2.10"));
  TEST_CHECK(hasLabelContaining(*eth0Row->children()[1], wiredSpeed2500));
  TEST_CHECK(hasLabelContaining(*eth0Row->children()[1], kEth0Mac));
  assertNoHorizontalOverflow(*wiredCard);
  clickCollapsibleHeader(*eth0Row);
  TEST_CHECK(!eth0Row->expanded());
  tab.layout(renderer, 420.0F, 720.0F);
  eth0Row = findCollapsibleWithLabel(*root, "eth0");
  eth1Row = findCollapsibleWithLabel(*root, "eth1");
  TEST_CHECK(eth0Row != nullptr && eth1Row != nullptr);

  std::vector<Button*> eth0Disconnect;
  collectButtons(*eth0Row->children()[0], ButtonVariant::Destructive, true, eth0Disconnect);
  std::vector<Button*> eth1Connect;
  collectButtons(*eth1Row->children()[0], ButtonVariant::Default, true, eth1Connect);
  std::vector<Button*> eth1Disconnect;
  collectButtons(*eth1Row->children()[0], ButtonVariant::Destructive, true, eth1Disconnect);
  TEST_CHECK(eth0Disconnect.size() == 1 && eth0Disconnect[0]->enabled());
  TEST_CHECK(eth1Connect.empty() && eth1Disconnect.empty());

  // 3. Plugging cable into eth1 with TWO compatible profiles updates UI live and allows profile choice.
  network.wired[1].status = WiredDeviceStatus::Disconnected;
  network.wired[1].carrier = true;
  network.wired[1].availableProfiles = {
      WiredProfileInfo{.path = kProf1, .name = "Wired Profile 1", .priority = -100},
      WiredProfileInfo{.path = kProf2, .name = "Office LAN", .priority = -999},
  };
  tab.update(renderer);

  eth1Row = findCollapsibleWithLabel(*root, "eth1");
  TEST_CHECK(eth1Row != nullptr);
  TEST_CHECK(hasLabelContaining(*eth1Row->children()[0], wiredAvailableText));
  eth1Connect.clear();
  collectButtons(*eth1Row->children()[0], ButtonVariant::Default, true, eth1Connect);
  TEST_CHECK(eth1Connect.size() == 1 && eth1Connect[0]->enabled());

  // Expand eth1 row -> profile selector is present; picking index 1 selects "Office LAN" without auto-connecting.
  clickCollapsibleHeader(*eth1Row);
  TEST_CHECK(eth1Row->expanded());
  tab.layout(renderer, 420.0F, 720.0F);
  eth1Row = findCollapsibleWithLabel(*root, "eth1");
  TEST_CHECK(eth1Row != nullptr && eth1Row->expanded());

  std::vector<Select*> eth1Selects;
  collectSelects(*eth1Row, eth1Selects);
  TEST_CHECK(eth1Selects.size() == 1);
  TEST_CHECK(eth1Selects[0]->selectedIndex() == 0);
  eth1Selects[0]->setSelectedIndex(1);
  TEST_CHECK(network.activateWiredDeviceCalls.empty());

  // Clicking Connect strictly on eth1 activates the chosen profile (kProf2) on kEth1 without locking eth0.
  eth1Connect.clear();
  collectButtons(*eth1Row->children()[0], ButtonVariant::Default, true, eth1Connect);
  clickButton(*eth1Connect[0]);
  TEST_CHECK(network.activateWiredDeviceCalls.size() == 1);
  TEST_CHECK(network.activateWiredDeviceCalls[0] == (WiredActivateCall{kEth1, kProf2}));
  TEST_CHECK(network.activateWiredCalls == 0);
  TEST_CHECK(network.disconnectCalls == 0);

  tab.update(renderer);
  eth0Row = findCollapsibleWithLabel(*root, "eth0");
  eth1Row = findCollapsibleWithLabel(*root, "eth1");
  eth0Disconnect.clear();
  eth1Connect.clear();
  collectButtons(*eth0Row->children()[0], ButtonVariant::Destructive, true, eth0Disconnect);
  collectButtons(*eth1Row->children()[0], ButtonVariant::Default, true, eth1Connect);
  TEST_CHECK(eth0Disconnect.size() == 1 && eth0Disconnect[0]->enabled()); // eth0 stays unlocked.
  TEST_CHECK(eth1Connect.size() == 1 && !eth1Connect[0]->enabled());      // eth1 is pending.

  // 4. eth1 transitions to Connected -> pending clears; switching profile in Select activates kProf1 on kEth1.
  network.wired[1].status = WiredDeviceStatus::Connected;
  network.wired[1].activeProfilePath = kProf2;
  network.wired[1].activeProfileName = "Office LAN";
  network.wired[1].ipv4 = "198.51.100.15";
  tab.update(renderer);
  eth1Row = findCollapsibleWithLabel(*root, "eth1");
  TEST_CHECK(eth1Row != nullptr && eth1Row->expanded());
  eth1Disconnect.clear();
  collectButtons(*eth1Row->children()[0], ButtonVariant::Destructive, true, eth1Disconnect);
  TEST_CHECK(eth1Disconnect.size() == 1 && eth1Disconnect[0]->enabled());

  eth1Selects.clear();
  collectSelects(*eth1Row, eth1Selects);
  TEST_CHECK(eth1Selects.size() == 1 && eth1Selects[0]->selectedIndex() == 1);

  // Synchronous rejection of profile switch on connected device reverts Select back to active profile (index 1).
  network.activateWiredDeviceResult = false;
  eth1Selects[0]->setSelectedIndex(0);
  TEST_CHECK(network.activateWiredDeviceCalls.size() == 2);
  TEST_CHECK(eth1Selects[0]->selectedIndex() == 1);
  network.activateWiredDeviceResult = true;

  // Accepted profile switch updates selection and calls activateWiredDevice strictly on kEth1.
  eth1Selects[0]->setSelectedIndex(0);
  TEST_CHECK(network.activateWiredDeviceCalls.size() == 3);
  TEST_CHECK(network.activateWiredDeviceCalls[2] == (WiredActivateCall{kEth1, kProf1}));

  // 5. Disconnecting strictly eth0 calls disconnectWiredDevice(kEth0) and never touches eth1 or global disconnect().
  eth0Row = findCollapsibleWithLabel(*root, "eth0");
  eth0Disconnect.clear();
  collectButtons(*eth0Row->children()[0], ButtonVariant::Destructive, true, eth0Disconnect);
  clickButton(*eth0Disconnect[0]);
  TEST_CHECK(network.disconnectWiredDeviceCalls.size() == 1);
  TEST_CHECK(network.disconnectWiredDeviceCalls[0] == kEth0);
  TEST_CHECK(network.disconnectCalls == 0);

  // Pending disconnect disables eth0 button until eth0 transitions to Disconnected.
  tab.update(renderer);
  eth0Row = findCollapsibleWithLabel(*root, "eth0");
  eth0Disconnect.clear();
  collectButtons(*eth0Row->children()[0], ButtonVariant::Destructive, true, eth0Disconnect);
  TEST_CHECK(eth0Disconnect.size() == 1 && !eth0Disconnect[0]->enabled());

  network.wired[0].status = WiredDeviceStatus::Disconnected;
  network.wired[0].activeConnectionPath.clear();
  network.wired[0].activeProfilePath.clear();
  network.wired[0].activeProfileName.clear();
  network.wired[0].ipv4.clear();
  tab.update(renderer);
  eth0Row = findCollapsibleWithLabel(*root, "eth0");
  std::vector<Button*> eth0Connect;
  collectButtons(*eth0Row->children()[0], ButtonVariant::Default, true, eth0Connect);
  TEST_CHECK(eth0Connect.size() == 1 && eth0Connect[0]->enabled());

  // 6. Immediate rejection of activateWiredDevice does not lock eth0 in pending state.
  network.activateWiredDeviceResult = false;
  clickButton(*eth0Connect[0]);
  tab.update(renderer);
  eth0Row = findCollapsibleWithLabel(*root, "eth0");
  eth0Connect.clear();
  collectButtons(*eth0Row->children()[0], ButtonVariant::Default, true, eth0Connect);
  TEST_CHECK(eth0Connect.size() == 1 && eth0Connect[0]->enabled());

  // 7. Wi-Fi OFF + Disconnected still displays the Wired card independently; Current Connection has no buttons.
  network.currentState = NetworkState{
      .kind = NetworkConnectivity::None,
      .connected = false,
      .wirelessEnabled = false,
  };
  tab.update(renderer);
  TEST_CHECK(currentRowButtons(*root, ButtonVariant::Default).empty());
  TEST_CHECK(currentRowButtons(*root, ButtonVariant::Destructive).empty());
  TEST_CHECK(findCollapsibleWithLabel(*root, wiredCardTitle) != nullptr);

  // 8. Additional statuses: Connecting, Unmanaged, Disconnected with no profile.
  network.wired[0].status = WiredDeviceStatus::Connecting;
  network.wired[1].status = WiredDeviceStatus::Unmanaged;
  network.wired[1].managed = false;
  network.wired.push_back(
      WiredDeviceInfo{
          .path = "/org/freedesktop/NetworkManager/Devices/12",
          .interfaceName = "eth2",
          .status = WiredDeviceStatus::Disconnected,
          .managed = true,
          .carrier = true,
          .availableProfiles = {},
      }
  );
  tab.update(renderer);
  TEST_CHECK(hasLabelContaining(*findCollapsibleWithLabel(*root, "eth0")->children()[0], wiredConnectingText));
  TEST_CHECK(hasLabelContaining(*findCollapsibleWithLabel(*root, "eth1")->children()[0], wiredUnmanagedText));
  TEST_CHECK(hasLabelContaining(*findCollapsibleWithLabel(*root, "eth2")->children()[0], wiredNoProfileText));

  // 8b. Disconnecting summary in wired card header.
  network.wired = {WiredDeviceInfo{
      .path = kEth0,
      .interfaceName = "eth0",
      .status = WiredDeviceStatus::Disconnecting,
      .managed = true,
      .carrier = true,
  }};
  tab.update(renderer);
  TEST_CHECK(
      hasLabelContaining(*findCollapsibleWithLabel(*root, wiredCardTitle)->children()[0], wiredDisconnectingText)
  );

  // 9. Empty wiredDevices hides the Wired card completely.
  network.wired.clear();
  tab.update(renderer);
  TEST_CHECK(findCollapsibleWithLabel(*root, wiredCardTitle) == nullptr);

  tab.onClose();

  // 10. Narrow layout + long profile names (both read-only label and multi-profile Select) must never overflow.
  const std::string kLongProfile1 =
      "Corporate Wired Ethernet Connection Profile (Primary Data Center Uplink Segment 01)";
  const std::string kLongProfile2 =
      "Backup Branch Office Wired Ethernet Connection Profile (Secondary Failover Uplink 02)";
  network.wired = {
      WiredDeviceInfo{
          .path = kEth0,
          .interfaceName = "eth0",
          .hardwareAddress = kEth0Mac,
          .activeProfilePath = kProf1,
          .activeProfileName = kLongProfile1,
          .ipv4 = "203.0.113.20",
          .speedMbps = 2500,
          .status = WiredDeviceStatus::Connected,
          .managed = true,
          .carrier = true,
          .availableProfiles = {WiredProfileInfo{.path = kProf1, .name = kLongProfile1}},
      },
      WiredDeviceInfo{
          .path = kEth1,
          .interfaceName = "eth1",
          .hardwareAddress = kEth1Mac,
          .activeProfilePath = kProf2,
          .activeProfileName = kLongProfile2,
          .ipv4 = "198.51.100.25",
          .speedMbps = 1000,
          .status = WiredDeviceStatus::Connected,
          .managed = true,
          .carrier = true,
          .availableProfiles = {
              WiredProfileInfo{.path = kProf1, .name = kLongProfile1, .priority = -100},
              WiredProfileInfo{.path = kProf2, .name = kLongProfile2, .priority = -200},
          },
      },
  };
  NetworkTab narrowTab(&network, nullptr, nullptr, nullptr);
  auto narrowRoot = narrowTab.create();
  narrowTab.layout(renderer, 300.0F, 720.0F);
  Collapsible* narrowWiredCard = findCollapsibleWithLabel(*narrowRoot, wiredCardTitle);
  Collapsible* narrowEth0 = findCollapsibleWithLabel(*narrowRoot, "eth0");
  Collapsible* narrowEth1 = findCollapsibleWithLabel(*narrowRoot, "eth1");
  TEST_CHECK(narrowWiredCard != nullptr && narrowEth0 != nullptr && narrowEth1 != nullptr);
  TEST_CHECK(hasExactLabel(*narrowEth0->children()[0], wiredConnectedText));
  TEST_CHECK(hasExactLabel(*narrowEth1->children()[0], wiredConnectedText));
  TEST_CHECK(!hasLabelContaining(*narrowEth0->children()[0], kLongProfile1));
  TEST_CHECK(!hasLabelContaining(*narrowEth1->children()[0], kLongProfile2));
  assertNoHorizontalOverflow(*narrowWiredCard);

  clickCollapsibleHeader(*narrowEth0);
  clickCollapsibleHeader(*narrowEth1);
  narrowTab.layout(renderer, 300.0F, 720.0F);
  narrowWiredCard = findCollapsibleWithLabel(*narrowRoot, wiredCardTitle);
  narrowEth0 = findCollapsibleWithLabel(*narrowRoot, "eth0");
  narrowEth1 = findCollapsibleWithLabel(*narrowRoot, "eth1");
  TEST_CHECK(narrowWiredCard != nullptr && narrowEth0 != nullptr && narrowEth1 != nullptr);
  TEST_CHECK(narrowEth0->expanded() && narrowEth1->expanded());
  TEST_CHECK(hasLabelContaining(*narrowEth0->children()[1], kLongProfile1));
  TEST_CHECK(hasLabelContaining(*narrowEth0->children()[1], "203.0.113.20"));
  std::vector<Select*> narrowEth1Selects;
  collectSelects(*narrowEth1->children()[1], narrowEth1Selects);
  TEST_CHECK(narrowEth1Selects.size() == 1 && narrowEth1Selects[0]->selectedIndex() == 1);
  assertNoHorizontalOverflow(*narrowWiredCard);

  // Verify single-line ellipsized value labels in expanded body and non-connected long-profile states.
  std::vector<Label*> narrowEth0BodyLabels;
  collectLabelNodes(*narrowEth0->children()[1], narrowEth0BodyLabels);
  TEST_CHECK(!narrowEth0BodyLabels.empty());
  for (Label* label : narrowEth0BodyLabels) {
    TEST_CHECK(label->textMaxLines() == 1);
    TEST_CHECK(label->ellipsize() == TextEllipsize::End);
  }
  network.wired[0].status = WiredDeviceStatus::Connecting;
  network.wired[1].status = WiredDeviceStatus::Disconnected;
  narrowTab.update(renderer);
  narrowWiredCard = findCollapsibleWithLabel(*narrowRoot, wiredCardTitle);
  narrowEth0 = findCollapsibleWithLabel(*narrowRoot, "eth0");
  narrowEth1 = findCollapsibleWithLabel(*narrowRoot, "eth1");
  TEST_CHECK(narrowWiredCard != nullptr && narrowEth0 != nullptr && narrowEth1 != nullptr);
  TEST_CHECK(hasLabelContaining(*narrowEth0->children()[0], wiredConnectingText));
  TEST_CHECK(hasLabelContaining(*narrowEth1->children()[0], wiredAvailableText));
  assertNoHorizontalOverflow(*narrowWiredCard);
  narrowTab.onClose();

  return 0;
}
