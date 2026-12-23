#include "core/input/key_modifiers.h"
#include "core/text_clipboard.h"
#include "render/core/renderer.h"
#include "render/scene/glyph_node.h"
#include "render/scene/input_area.h"
#include "render/text/glyph_registry.h"
#include "tests/test_check.h"
#include "ui/builders.h"
#include "ui/controls/input.h"

#include <cstdlib>
#include <linux/input-event-codes.h>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace {
  class MockClipboard : public TextClipboard {
  public:
    std::optional<std::string> clipboardText() override { return m_text; }
    void setClipboardText(std::string text) override {
      m_text = std::move(text);
      m_wasSet = true;
    }

    bool wasSet() const noexcept { return m_wasSet; }
    const std::optional<std::string>& text() const noexcept { return m_text; }

  private:
    std::optional<std::string> m_text;
    bool m_wasSet = false;
  };

  void sendKey(Input& input, std::uint32_t sym, std::uint32_t utf32, std::uint32_t modifiers) {
    input.inputArea()->dispatchKey(sym, utf32, modifiers, true);
  }

  void doubleClickAtStart(Input& input) {
    input.inputArea()->dispatchPress(0.0F, 0.0F, BTN_LEFT, true);
    input.inputArea()->dispatchPress(0.0F, 0.0F, BTN_LEFT, true);
  }

  void pressBackspace(Input& input) { sendKey(input, XKB_KEY_BackSpace, 0, 0); }
  void pressHome(Input& input) { sendKey(input, XKB_KEY_Home, 0, 0); }
  void ctrlBackspace(Input& input) { sendKey(input, XKB_KEY_BackSpace, 0, KeyMod::Ctrl); }
  void ctrlDelete(Input& input) { sendKey(input, XKB_KEY_Delete, 0, KeyMod::Ctrl); }
  void ctrlShiftLeft(Input& input) { sendKey(input, XKB_KEY_Left, 0, KeyMod::Ctrl | KeyMod::Shift); }
  void ctrlShiftRight(Input& input) { sendKey(input, XKB_KEY_Right, 0, KeyMod::Ctrl | KeyMod::Shift); }
  void ctrlA(Input& input) { sendKey(input, 'a', 'a', KeyMod::Ctrl); }
  void ctrlC(Input& input) { sendKey(input, 'c', 'c', KeyMod::Ctrl); }
  void ctrlX(Input& input) { sendKey(input, 'x', 'x', KeyMod::Ctrl); }
  void ctrlZ(Input& input) { sendKey(input, 'z', 'z', KeyMod::Ctrl); }

  void setup(Input& input, std::string_view value, bool passwordMode) {
    if (passwordMode) {
      input.setPasswordMode(true);
    }
    input.setValue(value); // leaves the caret at the end of the text
  }

  class StubRenderer final : public Renderer {
  public:
    TextMetrics measureText(
        std::string_view text, float fontSize, const TextFont&, float, int, TextAlign, TextEllipsize, bool
    ) override {
      return TextMetrics{
          .width = static_cast<float>(text.size()) * fontSize * 0.6F,
          .right = static_cast<float>(text.size()) * fontSize * 0.6F,
          .bottom = fontSize,
      };
    }

    TextMetrics measureFont(float fontSize, const TextFont&) override { return TextMetrics{.bottom = fontSize}; }

    void measureTextCursorStops(
        std::string_view, float fontSize, const std::vector<std::size_t>& byteOffsets, std::vector<float>& outStops,
        const TextFont&
    ) override {
      outStops.resize(byteOffsets.size());
      for (std::size_t i = 0; i < byteOffsets.size(); ++i) {
        outStops[i] = static_cast<float>(i) * fontSize * 0.6F;
      }
    }

    void measureTextCursorStopsWrapped(
        std::string_view, float fontSize, const std::vector<std::size_t>& byteOffsets, float,
        std::vector<TextCursorStop>& outStops, const TextFont&
    ) override {
      outStops.resize(byteOffsets.size());
      for (std::size_t i = 0; i < byteOffsets.size(); ++i) {
        outStops[i] = TextCursorStop{.x = static_cast<float>(i) * fontSize * 0.6F, .y = 0.0F, .height = fontSize};
      }
    }

    void measureTextCharSpans(
        std::string_view, float, const std::vector<std::size_t>&, std::vector<TextCharSpan>& outSpans, const TextFont&
    ) override {
      outSpans.clear();
    }

    TextMetrics measureGlyph(char32_t, float fontSize) override {
      return TextMetrics{.width = fontSize, .right = fontSize, .bottom = fontSize};
    }

    TextureManager& textureManager() override { std::abort(); }
    float renderScale() const noexcept override { return 1.0F; }
  };

  InputArea* findTrailingButtonArea(Input& input) {
    for (const auto& child : input.children()) {
      auto* area = dynamic_cast<InputArea*>(child.get());
      if (area != nullptr && area != input.inputArea()) {
        return area;
      }
    }
    return nullptr;
  }

  GlyphNode* findTrailingButtonGlyph(Input& input) {
    InputArea* area = findTrailingButtonArea(input);
    if (area == nullptr) {
      return nullptr;
    }
    for (const auto& child : area->children()) {
      if (auto* glyph = dynamic_cast<GlyphNode*>(child.get())) {
        return glyph;
      }
    }
    return nullptr;
  }

  void layOut(StubRenderer& renderer, Input& input) {
    input.setSize(240.0F, 36.0F);
    input.layout(renderer);
  }

  void clickArea(InputArea& area) {
    const float x = area.width() * 0.5F;
    const float y = area.height() * 0.5F;
    area.dispatchPress(x, y, BTN_LEFT, true);
    area.dispatchPress(x, y, BTN_LEFT, false);
  }
} // namespace

int main() {
  // Ctrl+Backspace: delete previous word (whole field in password mode).
  {
    Input input;
    setup(input, "foo bar", false);
    ctrlBackspace(input);
    TEST_CHECK(input.value() == "foo ");
  }
  {
    Input input;
    setup(input, "foo bar", true);
    ctrlBackspace(input);
    TEST_CHECK(input.value().empty());
  }

  // Ctrl+Delete: delete next word (whole field in password mode).
  {
    Input input;
    setup(input, "foo bar", false);
    pressHome(input);
    ctrlDelete(input);
    TEST_CHECK(input.value() == " bar");
  }
  {
    Input input;
    setup(input, "foo bar", true);
    pressHome(input);
    ctrlDelete(input);
    TEST_CHECK(input.value().empty());
  }

  // Ctrl+Shift+Left: select to previous word start (whole field in password mode).
  {
    Input input;
    setup(input, "foo bar", false);
    ctrlShiftLeft(input);
    pressBackspace(input);
    TEST_CHECK(input.value() == "foo ");
  }
  {
    Input input;
    setup(input, "foo bar", true);
    ctrlShiftLeft(input);
    pressBackspace(input);
    TEST_CHECK(input.value().empty());
  }

  // Ctrl+Shift+Right: select to next word start (whole field in password mode).
  {
    Input input;
    setup(input, "foo bar", false);
    pressHome(input);
    ctrlShiftRight(input);
    pressBackspace(input);
    TEST_CHECK(input.value() == "bar");
  }
  {
    Input input;
    setup(input, "foo bar", true);
    pressHome(input);
    ctrlShiftRight(input);
    pressBackspace(input);
    TEST_CHECK(input.value().empty());
  }

  // Double-click: select word (whole field in password mode).
  {
    Input input;
    setup(input, "foo bar baz", false);
    doubleClickAtStart(input);
    pressBackspace(input);
    TEST_CHECK(input.value() == " bar baz");
  }
  {
    Input input;
    setup(input, "foo bar baz", true);
    doubleClickAtStart(input);
    pressBackspace(input);
    TEST_CHECK(input.value().empty());
  }

  // Ctrl+C: copy the selection, but never in password mode.
  {
    MockClipboard clipboard;
    Input::setTextClipboard(&clipboard);
    Input input;
    setup(input, "foo bar", false);
    ctrlA(input);
    ctrlC(input);
    TEST_CHECK(clipboard.wasSet() && clipboard.text() == "foo bar");
  }
  {
    MockClipboard clipboard;
    Input::setTextClipboard(&clipboard);
    Input input;
    setup(input, "foo bar", true);
    ctrlA(input);
    ctrlC(input);
    TEST_CHECK(!clipboard.wasSet());
  }

  // Ctrl+X: delete the selection; only copies when not in password mode.
  {
    MockClipboard clipboard;
    Input::setTextClipboard(&clipboard);
    Input input;
    setup(input, "foo bar", false);
    ctrlA(input);
    ctrlX(input);
    TEST_CHECK(input.value().empty());
    TEST_CHECK(clipboard.wasSet() && clipboard.text() == "foo bar");
  }
  {
    MockClipboard clipboard;
    Input::setTextClipboard(&clipboard);
    Input input;
    setup(input, "foo bar", true);
    ctrlA(input);
    ctrlX(input);
    TEST_CHECK(input.value().empty());
    TEST_CHECK(!clipboard.wasSet());
  }

  // Ctrl+Z: undo works normally, but keeps no history to restore in password mode.
  {
    MockClipboard clipboard;
    Input::setTextClipboard(&clipboard);
    Input input;
    setup(input, "secret", false);
    ctrlA(input);
    ctrlX(input);
    ctrlZ(input);
    TEST_CHECK(input.value() == "secret");
  }
  {
    MockClipboard clipboard;
    Input::setTextClipboard(&clipboard);
    Input input;
    setup(input, "secret", true);
    ctrlA(input);
    ctrlX(input);
    ctrlZ(input);
    TEST_CHECK(input.value().empty());
  }

  // Revealing is display-only: copy, cut, undo and text-input hints keep password semantics.
  {
    MockClipboard clipboard;
    Input::setTextClipboard(&clipboard);
    Input input;
    setup(input, "secret", true);
    input.setPasswordRevealed(true);
    TEST_CHECK(input.passwordRevealed());
    ctrlA(input);
    ctrlC(input);
    TEST_CHECK(!clipboard.wasSet());
    ctrlX(input);
    TEST_CHECK(input.value().empty());
    TEST_CHECK(!clipboard.wasSet());
    ctrlZ(input);
    TEST_CHECK(input.value().empty());
    input.setValue("secret");
    const TextInputState state = input.textInputState();
    TEST_CHECK(state.purpose == TextInputPurpose::Password);
    TEST_CHECK(state.sensitiveData);
    TEST_CHECK(!state.sendSurroundingText && state.surroundingText.empty());
  }

  // Reveal state never outlives password mode, and plain fields cannot be "revealed".
  {
    Input input;
    setup(input, "secret", true);
    input.setPasswordRevealed(true);
    input.setPasswordMode(false);
    input.setPasswordMode(true);
    TEST_CHECK(!input.passwordRevealed());
    input.setPasswordMode(false);
    input.setPasswordRevealed(true);
    TEST_CHECK(!input.passwordRevealed());
  }

  // Reveal button toggles visibility, swaps eye/eye-off glyphs, fires onRevealToggled, and keeps the value.
  {
    StubRenderer renderer;
    std::vector<bool> toggles;
    auto input = ui::input({
        .value = std::string("secret"),
        .passwordMode = true,
        .revealButtonEnabled = true,
        .onRevealToggled = [&toggles](bool revealed) { toggles.push_back(revealed); },
    });
    layOut(renderer, *input);
    InputArea* button = findTrailingButtonArea(*input);
    GlyphNode* glyph = findTrailingButtonGlyph(*input);
    TEST_CHECK(button != nullptr && glyph != nullptr);
    TEST_CHECK(button->visible());
    TEST_CHECK(glyph->codepoint() == GlyphRegistry::lookup("eye"));

    clickArea(*button);
    layOut(renderer, *input);
    TEST_CHECK(input->passwordRevealed());
    TEST_CHECK(input->value() == "secret");
    TEST_CHECK(glyph->codepoint() == GlyphRegistry::lookup("eye-off"));
    TEST_CHECK(toggles.size() == 1 && toggles[0]);

    clickArea(*button);
    layOut(renderer, *input);
    TEST_CHECK(!input->passwordRevealed());
    TEST_CHECK(input->value() == "secret");
    TEST_CHECK(glyph->codepoint() == GlyphRegistry::lookup("eye"));
    TEST_CHECK(toggles.size() == 2 && !toggles[1]);

    // Disabled fields ignore clicks on the eye.
    input->setEnabled(false);
    clickArea(*button);
    TEST_CHECK(!input->passwordRevealed());
    TEST_CHECK(toggles.size() == 2);
  }

  // Reveal button replaces the clear button in password mode, and hands the slot back outside password mode.
  {
    StubRenderer renderer;
    Input input;
    input.setClearButtonEnabled(true);
    input.setPasswordMode(true);
    input.setRevealButtonEnabled(true);
    input.setValue("secret");
    layOut(renderer, input);
    InputArea* button = findTrailingButtonArea(input);
    GlyphNode* glyph = findTrailingButtonGlyph(input);
    TEST_CHECK(button != nullptr && glyph != nullptr);
    TEST_CHECK(button->visible());
    TEST_CHECK(glyph->codepoint() == GlyphRegistry::lookup("eye"));

    clickArea(*button);
    TEST_CHECK(input.passwordRevealed());
    TEST_CHECK(input.value() == "secret");

    input.setPasswordMode(false);
    layOut(renderer, input);
    TEST_CHECK(button->visible());
    TEST_CHECK(glyph->codepoint() == GlyphRegistry::lookup("close"));

    clickArea(*button);
    TEST_CHECK(input.value().empty());
    TEST_CHECK(!button->visible());
  }

  // Leaving password mode or disabling the reveal button hides the area right away and never clears the value.
  {
    StubRenderer renderer;
    Input input;
    input.setPasswordMode(true);
    input.setRevealButtonEnabled(true);
    input.setValue("keep-me");
    int changes = 0;
    input.setOnChange([&changes](const std::string&) { ++changes; });
    layOut(renderer, input);
    InputArea* button = findTrailingButtonArea(input);
    TEST_CHECK(button != nullptr && button->visible());

    // Simulate a late release captured on the button right after switching to plain text, before relayout.
    input.setPasswordMode(false);
    TEST_CHECK(!button->visible());
    clickArea(*button);
    TEST_CHECK(input.value() == "keep-me");
    TEST_CHECK(changes == 0);

    // Same when disabling the reveal button directly.
    input.setPasswordMode(true);
    layOut(renderer, input);
    TEST_CHECK(button->visible());
    input.setRevealButtonEnabled(false);
    TEST_CHECK(!button->visible());
    clickArea(*button);
    TEST_CHECK(input.value() == "keep-me");
    TEST_CHECK(changes == 0);

    // Same when switching to multiline.
    input.setRevealButtonEnabled(true);
    layOut(renderer, input);
    TEST_CHECK(button->visible());
    input.setMultiline(true);
    TEST_CHECK(!button->visible());
    clickArea(*button);
    TEST_CHECK(input.value() == "keep-me");
    TEST_CHECK(changes == 0);
  }

  // Rebinding onRevealToggled from inside itself stays safe.
  {
    StubRenderer renderer;
    Input input;
    input.setPasswordMode(true);
    input.setRevealButtonEnabled(true);
    int calls = 0;
    input.setOnRevealToggled([&](bool) {
      ++calls;
      input.setOnRevealToggled(nullptr);
    });
    layOut(renderer, input);
    InputArea* button = findTrailingButtonArea(input);
    TEST_CHECK(button != nullptr);
    clickArea(*button);
    clickArea(*button);
    TEST_CHECK(calls == 1);
  }

  Input::setTextClipboard(nullptr);
  return 0;
}
