#include "config/config_types.h"
#include "core/deferred_call.h"
#include "core/input/key_modifiers.h"
#include "core/input/keybind_matcher.h"
#include "i18n/i18n_service.h"
#include "render/core/renderer.h"
#include "render/core/texture_manager.h"
#include "render/scene/input_area.h"
#include "render/scene/input_dispatcher.h"
#include "render/scene/node.h"
#include "shell/settings/settings_modal_host.h"
#include "shell/settings/settings_registry.h"
#include "shell/settings/settings_sheet_modal.h"
#include "shell/settings/settings_sidebar.h"
#include "tests/test_check.h"
#include "ui/builders.h"
#include "ui/controls/button.h"
#include "ui/controls/flex.h"
#include "ui/controls/input.h"
#include "ui/controls/roving_list_nav.h"
#include "ui/controls/scroll_view.h"
#include "wayland/wayland_seat.h"

#include <cstdlib>
#include <memory>
#include <print>
#include <string>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace {

  class StubRenderer final : public Renderer {
  public:
    TextMetrics measureText(
        std::string_view text, float fontSize, const TextFont&, float, int, TextAlign, TextEllipsize, bool
    ) override {
      const float width = static_cast<float>(text.size()) * 8.0F;
      return TextMetrics{.width = width, .right = width, .bottom = fontSize, .lineCount = text.empty() ? 0 : 1};
    }

    TextMetrics measureFont(float fontSize, const TextFont&) override { return TextMetrics{.bottom = fontSize}; }
    void measureTextCursorStops(
        std::string_view, float, const std::vector<std::size_t>&, std::vector<float>&, const TextFont&
    ) override {}
    void measureTextCursorStopsWrapped(
        std::string_view, float, const std::vector<std::size_t>&, float, std::vector<TextCursorStop>&, const TextFont&
    ) override {}
    TextMetrics measureGlyph(char32_t, float fontSize) override {
      return TextMetrics{.width = fontSize, .right = fontSize, .bottom = fontSize};
    }
    TextureManager& textureManager() override { std::abort(); }
    float renderScale() const noexcept override { return 1.0F; }
  };

  void installNavKeyMatchers() {
    KeybindMatcher::setMatcher(KeybindAction::Up, [](std::uint32_t sym, std::uint32_t modifiers) {
      return modifiers == 0 && sym == XKB_KEY_Up;
    });
    KeybindMatcher::setMatcher(KeybindAction::Down, [](std::uint32_t sym, std::uint32_t modifiers) {
      return modifiers == 0 && sym == XKB_KEY_Down;
    });
    KeybindMatcher::setMatcher(KeybindAction::Validate, [](std::uint32_t sym, std::uint32_t modifiers) {
      return modifiers == 0 && (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter || sym == XKB_KEY_space);
    });
    KeybindMatcher::setMatcher(KeybindAction::Cancel, [](std::uint32_t sym, std::uint32_t modifiers) {
      return modifiers == 0 && sym == XKB_KEY_Escape;
    });
    KeybindMatcher::setMatcher(KeybindAction::TabNext, [](std::uint32_t sym, std::uint32_t modifiers) {
      return modifiers == 0 && sym == XKB_KEY_Tab;
    });
    KeybindMatcher::setMatcher(KeybindAction::TabPrevious, [](std::uint32_t sym, std::uint32_t modifiers) {
      return (modifiers == KeyMod::Shift && sym == XKB_KEY_Tab) || sym == XKB_KEY_ISO_Left_Tab;
    });
  }

  void sendKey(InputDispatcher& dispatcher, std::uint32_t sym, std::uint32_t modifiers = 0) {
    InputDispatcher::noteKeyPress(sym);
    dispatcher.keyEvent(sym, 0, modifiers, true, false);
    dispatcher.keyEvent(sym, 0, modifiers, false, false);
  }

  void drainDeferredCalls() {
    for (auto& fn : DeferredCall::takePending()) {
      fn();
    }
  }

} // namespace

int main(int argc, char* argv[]) {
  if (argc != 2) {
    std::println(stderr, "settings_sidebar_nav_test: expected assets directory");
    return 1;
  }
  setenv("NOCTALIA_APP_ASSETS_DIR", argv[1], 1);
  i18n::Service::instance().init("en");
  installNavKeyMatchers();

  Config cfg{};
  cfg.bars.push_back(BarConfig{.name = "default"});
  const std::vector<settings::SettingsSection> sections{
      settings::SettingsSection::Dock,
      settings::SettingsSection::Panels,
  };
  const std::vector<std::string> bars{"default"};

  {
    ScrollViewState sidebarScroll{};
    ScrollViewState contentScroll{};
    std::string selectedSection = "dock";
    std::string selectedBarName = "default";
    std::string selectedMonitorOverride;
    std::string creatingBarName;
    int dockModalOpens = 0;
    int barModalOpens = 0;
    int createBarFocusRequests = 0;
    int rebuilds = 0;
    RovingListNavHost* nav = nullptr;
    Input* createBarInput = nullptr;

    auto buildSidebar = [&] {
      return settings::buildSettingsSidebar(
          settings::SettingsSidebarContext{
              .config = cfg,
              .sections = sections,
              .availableBars = bars,
              .sidebarScrollState = sidebarScroll,
              .contentScrollState = contentScroll,
              .selectedSection = selectedSection,
              .selectedBarName = selectedBarName,
              .selectedMonitorOverride = selectedMonitorOverride,
              .creatingBarName = creatingBarName,
              .clearTransientState = [] {},
              .clearSearchQuery = [] {},
              .requestRebuild = [&] { ++rebuilds; },
              .createBar = [](const std::string&) {},
              .openMonitorOverrideCreate = [&](const std::string&) { ++barModalOpens; },
              .openDockMonitorOverrideCreate = [&] { ++dockModalOpens; },
              .requestCreateBarFocus = [&] { ++createBarFocusRequests; },
              .scrollSidebarNodeIntoView = [](const Node*) {},
              .outNav = &nav,
              .outCreateBarInput = &createBarInput,
          }
      );
    };

    InputDispatcher dispatcher;
    auto dockSidebar = buildSidebar();
    dispatcher.setSceneRoot(dockSidebar.get());
    dispatcher.setFocus(nav->focusArea());

    // Down from Dock highlights + Monitor Override without opening the modal.
    sendKey(dispatcher, XKB_KEY_Down);
    TEST_CHECK(dockModalOpens == 0);
    TEST_CHECK(selectedSection == "dock");

    // Down again moves cleanly to Panels and selects it.
    sendKey(dispatcher, XKB_KEY_Down);
    TEST_CHECK(dockModalOpens == 0);
    TEST_CHECK(selectedSection == "panels");

    // Rebuilding with Dock selected and pressing Down then Enter on + Monitor Override opens the modal.
    selectedSection = "dock";
    dockSidebar = buildSidebar();
    dispatcher.setSceneRoot(dockSidebar.get());
    dispatcher.setFocus(nav->focusArea());
    sendKey(dispatcher, XKB_KEY_Down);
    TEST_CHECK(dockModalOpens == 0);
    sendKey(dispatcher, XKB_KEY_Return);
    TEST_CHECK(dockModalOpens == 1);

    // Jumping to End highlights + New Bar without opening the inline creator until Enter is pressed.
    sendKey(dispatcher, XKB_KEY_End);
    TEST_CHECK(creatingBarName.empty());
    TEST_CHECK(createBarFocusRequests == 0);
    sendKey(dispatcher, XKB_KEY_Return);
    TEST_CHECK(!creatingBarName.empty());
    TEST_CHECK(createBarFocusRequests == 1);

    // Selecting a Bar shows its + Monitor Override row; Down passes it without opening the modal.
    selectedSection = "bar";
    selectedBarName = "default";
    creatingBarName.clear();
    auto barSidebar = buildSidebar();
    dispatcher.setSceneRoot(barSidebar.get());
    dispatcher.setFocus(nav->focusArea());
    sendKey(dispatcher, XKB_KEY_Down);
    TEST_CHECK(barModalOpens == 0);
    sendKey(dispatcher, XKB_KEY_Return);
    TEST_CHECK(barModalOpens == 1);
    sendKey(dispatcher, XKB_KEY_Down);
    TEST_CHECK(creatingBarName.empty());
  }

  {
    StubRenderer renderer;
    InputDispatcher dispatcher;
    settings::SettingsModalHost modalHost;
    modalHost.initialize(dispatcher, [] {}, [] {});

    auto root = ui::node({});
    root->setSize(800.0F, 600.0F);
    auto* content = root->addChild(ui::node({}));
    auto sidebarBtn = ui::button({.text = "Sidebar", .onClick = [] {}});
    Button* sidebarBtnPtr = static_cast<Button*>(content->addChild(std::move(sidebarBtn)));
    sidebarBtnPtr->inputArea()->setTabFocusKey("settings.sidebar");
    modalHost.attach(*root, content, renderer, 800.0F, 600.0F);
    dispatcher.setSceneRoot(root.get());
    dispatcher.setFocus(sidebarBtnPtr->inputArea());

    settings::SettingsSheetModal modal;
    modal.initialize(modalHost, [] {});

    Button* pillPtr = nullptr;
    Button* customBtnPtr = nullptr;
    Input* customInputPtr = nullptr;
    bool showCustomInput = false;

    modal.open(
        settings::SettingsSheetRequest{
            .sheetTitle = "New Monitor Override",
            .populateSheetBody =
                [&](Flex& body) {
                  pillPtr = nullptr;
                  customBtnPtr = nullptr;
                  customInputPtr = nullptr;
                  body.addChild(ui::button({.out = &pillPtr, .text = "eDP-1", .onClick = [] {}}));
                  body.addChild(
                      ui::button({
                          .out = &customBtnPtr,
                          .text = "Custom",
                          .onClick = [&] {
                            showCustomInput = true;
                            modal.rebuildBody([&] {
                              return customInputPtr != nullptr ? customInputPtr->inputArea() : nullptr;
                            });
                          },
                      })
                  );
                  body.addChild(
                      ui::input({
                          .out = &customInputPtr,
                          .visible = showCustomInput,
                          .participatesInLayout = showCustomInput,
                      })
                  );
                },
            .initialFocusArea = [&] { return pillPtr != nullptr ? pillPtr->inputArea() : nullptr; },
        }
    );

    // Opening the modal transfers keyboard focus directly onto the initial modal control.
    TEST_CHECK(modal.isOpen());
    TEST_CHECK(pillPtr != nullptr);
    TEST_CHECK(dispatcher.focusedArea() == pillPtr->inputArea());

    // Switching to Custom reveals the custom input and moves focus into it after rebuild.
    modalHost.onKeyboardEvent(KeyboardEvent{.sym = XKB_KEY_Tab, .pressed = true});
    TEST_CHECK(dispatcher.focusedArea() == customBtnPtr->inputArea());
    modalHost.onKeyboardEvent(KeyboardEvent{.sym = XKB_KEY_Return, .pressed = true});
    drainDeferredCalls();
    TEST_CHECK(showCustomInput);
    TEST_CHECK(customInputPtr != nullptr);
    TEST_CHECK(dispatcher.focusedArea() == customInputPtr->inputArea());

    // Escape closes the modal and restores focus back to the sidebar.
    modalHost.onKeyboardEvent(KeyboardEvent{.sym = XKB_KEY_Escape, .pressed = true});
    TEST_CHECK(!modal.isOpen());
    TEST_CHECK(dispatcher.focusedArea() == sidebarBtnPtr->inputArea());
  }

  return 0;
}
