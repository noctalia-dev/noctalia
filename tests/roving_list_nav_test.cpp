#include "core/input/key_modifiers.h"
#include "core/input/keybind_matcher.h"
#include "render/scene/input_area.h"
#include "render/scene/input_dispatcher.h"
#include "render/scene/node.h"
#include "tests/test_check.h"
#include "ui/controls/button.h"
#include "ui/controls/flex.h"
#include "ui/controls/input.h"
#include "ui/controls/roving_list_nav.h"
#include "ui/split_pane_focus.h"

#include <memory>
#include <string>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace {

  void installNavKeyMatchers() {
    KeybindMatcher::setMatcher(KeybindAction::Up, [](std::uint32_t sym, std::uint32_t modifiers) {
      return modifiers == 0 && sym == XKB_KEY_Up;
    });
    KeybindMatcher::setMatcher(KeybindAction::Down, [](std::uint32_t sym, std::uint32_t modifiers) {
      return modifiers == 0 && sym == XKB_KEY_Down;
    });
    KeybindMatcher::setMatcher(KeybindAction::Left, [](std::uint32_t sym, std::uint32_t modifiers) {
      return modifiers == 0 && sym == XKB_KEY_Left;
    });
    KeybindMatcher::setMatcher(KeybindAction::Right, [](std::uint32_t sym, std::uint32_t modifiers) {
      return modifiers == 0 && sym == XKB_KEY_Right;
    });
    KeybindMatcher::setMatcher(KeybindAction::Validate, [](std::uint32_t sym, std::uint32_t modifiers) {
      return modifiers == 0 && (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter || sym == XKB_KEY_space);
    });
    KeybindMatcher::setMatcher(KeybindAction::TabNext, [](std::uint32_t sym, std::uint32_t modifiers) {
      return modifiers == 0 && sym == XKB_KEY_Tab;
    });
    KeybindMatcher::setMatcher(KeybindAction::TabPrevious, [](std::uint32_t sym, std::uint32_t modifiers) {
      return (modifiers == KeyMod::Shift && sym == XKB_KEY_Tab) || sym == XKB_KEY_ISO_Left_Tab;
    });
  }

  Button* addListItem(
      RovingListNavHost& nav, std::string_view text, bool selected, std::function<void()> onActivate,
      bool activateOnFocus = true
  ) {
    auto button = std::make_unique<Button>();
    button->setText(text);
    button->setSelected(selected);
    button->setOnClick(onActivate);
    Button* raw = button.get();
    nav.registerItem(raw, std::move(onActivate), activateOnFocus);
    nav.addChild(std::move(button));
    return raw;
  }

  void sendKey(InputDispatcher& dispatcher, std::uint32_t sym, std::uint32_t modifiers = 0) {
    InputDispatcher::noteKeyPress(sym);
    dispatcher.keyEvent(sym, 0, modifiers, true, false);
    dispatcher.keyEvent(sym, 0, modifiers, false, false);
  }

} // namespace

int main() {
  installNavKeyMatchers();

  {
    auto root = std::make_unique<Flex>();
    root->setSize(400.0F, 400.0F);

    auto navHolder = std::make_unique<RovingListNavHost>(RovingListNavController::Options{
        .axis = RovingListNavAxis::Vertical,
        .mode = RovingListNavMode::FollowFocus,
        .keepItemsInTabOrder = false,
        .wrap = false,
    });
    RovingListNavHost* nav = static_cast<RovingListNavHost*>(root->addChild(std::move(navHolder)));

    std::vector<std::string> activations;
    addListItem(*nav, "Dock", /*selected=*/true, [&] { activations.emplace_back("dock"); });
    addListItem(
        *nav, "Monitor Override", /*selected=*/false, [&] { activations.emplace_back("monitor_override"); },
        /*activateOnFocus=*/false
    );
    addListItem(*nav, "Panels", /*selected=*/false, [&] { activations.emplace_back("panels"); });
    addListItem(
        *nav, "New Bar", /*selected=*/false, [&] { activations.emplace_back("new_bar"); },
        /*activateOnFocus=*/false
    );

    InputDispatcher dispatcher;
    dispatcher.setSceneRoot(root.get());
    dispatcher.setFocus(nav->focusArea());

    // Moving down onto an action item highlights it without auto-activating it.
    sendKey(dispatcher, XKB_KEY_Down);
    TEST_CHECK(activations.empty());

    // Pressing Enter while the action item is highlighted activates it.
    sendKey(dispatcher, XKB_KEY_Return);
    TEST_CHECK(activations.size() == 1 && activations.back() == "monitor_override");

    // Moving down again moves onto the next navigation item and activates it immediately.
    sendKey(dispatcher, XKB_KEY_Down);
    TEST_CHECK(activations.size() == 2 && activations.back() == "panels");

    // Pressing Enter on a FollowFocus navigation item does not redundantly re-activate it.
    sendKey(dispatcher, XKB_KEY_Return);
    TEST_CHECK(activations.size() == 2);

    // Jumping to End highlights a trailing action item without auto-activating it.
    sendKey(dispatcher, XKB_KEY_End);
    TEST_CHECK(activations.size() == 2);
    sendKey(dispatcher, XKB_KEY_Return);
    TEST_CHECK(activations.size() == 3 && activations.back() == "new_bar");
  }

  {
    auto root = std::make_unique<Flex>();
    root->setSize(600.0F, 400.0F);

    auto sidebar = std::make_unique<Flex>();
    auto* sidebarPtr = static_cast<Flex*>(root->addChild(std::move(sidebar)));
    auto navHolder = std::make_unique<RovingListNavHost>(RovingListNavController::Options{
        .axis = RovingListNavAxis::Vertical,
        .mode = RovingListNavMode::FollowFocus,
        .keepItemsInTabOrder = false,
    });
    RovingListNavHost* nav = static_cast<RovingListNavHost*>(sidebarPtr->addChild(std::move(navHolder)));

    auto input = std::make_unique<Input>();
    Input* inputPtr = static_cast<Input*>(nav->addChild(std::move(input)));
    auto createBtn = std::make_unique<Button>();
    createBtn->setText("Create");
    createBtn->setOnClick([] {});
    Button* createPtr = static_cast<Button*>(nav->addChild(std::move(createBtn)));
    auto cancelBtn = std::make_unique<Button>();
    cancelBtn->setText("Cancel");
    cancelBtn->setOnClick([] {});
    Button* cancelPtr = static_cast<Button*>(nav->addChild(std::move(cancelBtn)));

    auto content = std::make_unique<Flex>();
    Flex* contentPtr = static_cast<Flex*>(root->addChild(std::move(content)));
    auto contentBtn = std::make_unique<Button>();
    contentBtn->setText("Toggle");
    contentBtn->setOnClick([] {});
    Button* contentBtnPtr = static_cast<Button*>(contentPtr->addChild(std::move(contentBtn)));

    InputDispatcher dispatcher;
    dispatcher.setSceneRoot(root.get());
    const SplitPaneFocusConfig panes{
        .sidebarFocus = nav->focusArea(),
        .sidebarRoot = sidebarPtr,
        .contentRoot = contentPtr,
        .headerFocus = nullptr,
    };

    // Tab from sidebarFocus jumps straight to content, skipping sidebar sub-controls.
    dispatcher.setFocus(nav->focusArea());
    TEST_CHECK(
        handleSplitPaneFocusNavigation(dispatcher, panes, XKB_KEY_Tab, 0, true, false) == SplitPaneFocusResult::Consumed
    );
    TEST_CHECK(dispatcher.focusedArea() == contentBtnPtr->inputArea());

    // When focus is inside sidebar sub-controls (inline New Bar creator), Tab steps through them first.
    dispatcher.setFocus(inputPtr->inputArea());
    TEST_CHECK(
        handleSplitPaneFocusNavigation(dispatcher, panes, XKB_KEY_Tab, 0, true, false) == SplitPaneFocusResult::Consumed
    );
    TEST_CHECK(dispatcher.focusedArea() == createPtr->inputArea());
    TEST_CHECK(
        handleSplitPaneFocusNavigation(dispatcher, panes, XKB_KEY_Tab, 0, true, false) == SplitPaneFocusResult::Consumed
    );
    TEST_CHECK(dispatcher.focusedArea() == cancelPtr->inputArea());
    TEST_CHECK(
        handleSplitPaneFocusNavigation(dispatcher, panes, XKB_KEY_Tab, 0, true, false) == SplitPaneFocusResult::Consumed
    );
    TEST_CHECK(dispatcher.focusedArea() == contentBtnPtr->inputArea());

    // Shift+Tab from a sidebar sub-control steps back cleanly toward sidebarFocus.
    dispatcher.setFocus(cancelPtr->inputArea());
    TEST_CHECK(
        handleSplitPaneFocusNavigation(dispatcher, panes, XKB_KEY_Tab, KeyMod::Shift, true, false)
        == SplitPaneFocusResult::Consumed
    );
    TEST_CHECK(dispatcher.focusedArea() == createPtr->inputArea());
    TEST_CHECK(
        handleSplitPaneFocusNavigation(dispatcher, panes, XKB_KEY_Tab, KeyMod::Shift, true, false)
        == SplitPaneFocusResult::Consumed
    );
    TEST_CHECK(dispatcher.focusedArea() == inputPtr->inputArea());
    TEST_CHECK(
        handleSplitPaneFocusNavigation(dispatcher, panes, XKB_KEY_Tab, KeyMod::Shift, true, false)
        == SplitPaneFocusResult::Consumed
    );
    TEST_CHECK(dispatcher.focusedArea() == nav->focusArea());
  }

  return 0;
}
