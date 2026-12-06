#include "render/core/renderer.h"
#include "render/core/texture_manager.h"
#include "tests/test_check.h"
#include "ui/controls/box.h"
#include "ui/controls/button.h"
#include "ui/controls/flex.h"
#include "ui/controls/glyph.h"
#include "ui/controls/label.h"
#include "ui/controls/separator.h"
#include "ui/style.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <print>
#include <string_view>
#include <vector>

namespace {

  class StubRenderer final : public Renderer {
  public:
    // Fixed-advance shaping, so a wrap budget maps to an exact character count and the
    // resulting line count is predictable.
    TextMetrics measureText(
        std::string_view text, float fontSize, const TextFont&, float maxWidth, int maxLines, TextAlign, TextEllipsize,
        bool
    ) override {
      constexpr float kAdvance = 10.0F;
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
    void setRenderScale(float scale) noexcept { m_scale = scale; }
    float renderScale() const noexcept override { return m_scale; }

  private:
    float m_scale = 1.0F;
  };

} // namespace

int main() {
  StubRenderer renderer;
  Button button;
  button.setGlyph("home");
  button.setGlyphSize(21.0F);
  button.setContentAlign(ButtonContentAlign::Center);
  button.setPadding(4.0F);
  button.setSize(32.0F, 32.0F);
  button.layout(renderer);

  const Glyph* glyph = button.glyph();
  if (glyph == nullptr) {
    std::println(stderr, "button_layout_test: glyph was not created");
    return 1;
  }

  const float glyphCenterX = glyph->x() + glyph->width() * 0.5F;
  const float glyphCenterY = glyph->y() + glyph->height() * 0.5F;
  const float buttonCenterX = button.width() * 0.5F;
  const float buttonCenterY = button.height() * 0.5F;

  TEST_NEAR(glyphCenterX, buttonCenterX, 0.001F);
  TEST_NEAR(glyphCenterY, buttonCenterY, 0.001F);
  // A 21px glyph in a 32px button.
  TEST_NEAR(glyph->x(), 5.5F, 0.001F);
  TEST_NEAR(glyph->y(), 5.5F, 0.001F);

  // A button stretched narrower than its text keeps the label on one line and hands it a
  // budget derived from the assigned box, rather than wrapping inside a fixed-height row.
  Button stretched;
  stretched.setText("a segmented label");
  stretched.setPadding(6.0F);
  stretched.arrange(renderer, LayoutRect{.x = 0.0F, .y = 0.0F, .width = 90.0F, .height = 30.0F});

  const Label* stretchedLabel = stretched.label();
  if (stretchedLabel == nullptr) {
    std::println(stderr, "button_layout_test: stretched button has no label");
    return 1;
  }
  TEST_NEAR(stretchedLabel->maxWidth(), 78.0F, 0.001F);
  if (stretchedLabel->ellipsize() != TextEllipsize::End) {
    std::println(stderr, "button_layout_test: stretched label does not ellipsize");
    return 1;
  }
  if (stretchedLabel->height() > Style::fontSizeBody * 1.5F) {
    std::println(
        stderr, "button_layout_test: stretched label wrapped instead of ellipsizing (height {})",
        stretchedLabel->height()
    );
    return 1;
  }

  // An unconstrained button must not inherit a budget and must not clip its own text.
  Button intrinsic;
  intrinsic.setText("fits");
  intrinsic.setPadding(6.0F);
  intrinsic.layout(renderer);
  const Label* intrinsicLabel = intrinsic.label();
  TEST_CHECK(intrinsicLabel != nullptr);
  TEST_NEAR(intrinsicLabel->maxWidth(), 0.0F, 0.001F);

  // A glyph stacked above the label (control-center tiles) leaves the full inner width to the
  // label; only a glyph beside it takes a share.
  Button stacked;
  stacked.setGlyph("home");
  stacked.setGlyphSize(21.0F);
  stacked.setText("Bluetooth");
  stacked.setPadding(6.0F);
  stacked.setDirection(FlexDirection::Vertical);
  stacked.arrange(renderer, LayoutRect{.x = 0.0F, .y = 0.0F, .width = 90.0F, .height = 60.0F});
  TEST_CHECK(stacked.label() != nullptr);
  TEST_NEAR(stacked.label()->maxWidth(), 78.0F, 0.001F);

  Button beside;
  beside.setGlyph("home");
  beside.setGlyphSize(21.0F);
  beside.setText("Bluetooth");
  beside.setPadding(6.0F);
  beside.arrange(renderer, LayoutRect{.x = 0.0F, .y = 0.0F, .width = 90.0F, .height = 30.0F});
  if (beside.label() == nullptr || beside.glyph() == nullptr) {
    std::println(stderr, "button_layout_test: row button missing label or glyph");
    return 1;
  }
  const float besideExpected = std::ceil(78.0F - (beside.glyph()->width() + beside.gap()));
  TEST_NEAR(beside.label()->maxWidth(), besideExpected, 0.001F);

  // Fractional layout centering lands on exact 1.25x buffer pixels (10.4 * 1.25 = 13.0).
  StubRenderer fractionalRenderer;
  fractionalRenderer.setRenderScale(1.25F);

  Flex flex;
  flex.setDirection(FlexDirection::Horizontal);
  flex.setJustify(FlexJustify::Center);
  flex.setAlign(FlexAlign::Center);
  auto* child = static_cast<Box*>(flex.addChild(std::make_unique<Box>()));
  child->setSize(10.0F, 10.0F);
  flex.arrange(fractionalRenderer, LayoutRect{.x = 0.0F, .y = 0.0F, .width = 31.0F, .height = 31.0F});
  TEST_NEAR(child->x(), 10.4F, 0.001F);
  TEST_NEAR(child->y(), 10.4F, 0.001F);

  // Separator's abutting gradient halves split on an exact 1.25x buffer pixel (15.2 * 1.25 = 19.0).
  Separator separator;
  separator.setOrientation(SeparatorOrientation::HorizontalRule);
  separator.setThickness(1.0F);
  separator.setSize(31.0F, 1.0F);
  separator.layout(fractionalRenderer);
  TEST_CHECK(separator.children().size() == 2U);
  const Node* startHalf = separator.children()[0].get();
  const Node* endHalf = separator.children()[1].get();
  TEST_NEAR(startHalf->width(), 15.2F, 0.001F);
  TEST_NEAR(endHalf->x(), 15.2F, 0.001F);
  TEST_NEAR(startHalf->width() + endHalf->width(), 31.0F, 0.001F);

  // Button leaves glyph positions fractional so the glyph renderer snaps once at draw time.
  Button fractionalButton;
  fractionalButton.setGlyph("home");
  fractionalButton.setGlyphSize(21.0F);
  fractionalButton.setContentAlign(ButtonContentAlign::Center);
  fractionalButton.setPadding(4.0F);
  fractionalButton.setSize(32.0F, 32.0F);
  fractionalButton.layout(fractionalRenderer);
  TEST_CHECK(fractionalButton.glyph() != nullptr);
  TEST_NEAR(fractionalButton.glyph()->x(), 5.5F, 0.001F);
  TEST_NEAR(fractionalButton.glyph()->y(), 5.5F, 0.001F);

  return 0;
}
