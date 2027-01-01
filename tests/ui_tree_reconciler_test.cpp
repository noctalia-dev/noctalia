#include "cursor-shape-v1-client-protocol.h"
#include "render/animation/animation_manager.h"
#include "render/backend/render_backend.h"
#include "render/core/renderer.h"
#include "render/core/texture_manager.h"
#include "render/scene/glyph_node.h"
#include "render/scene/input_area.h"
#include "render/scene/rect_node.h"
#include "render/scene/ring_node.h"
#include "scripting/ui/ui_tree.h"
#include "scripting/ui/ui_tree_reconciler.h"
#include "shell/render/graph_node.h"
#include "shell/visuals/graph.h"
#include "tests/test_check.h"
#include "ui/controls/box.h"
#include "ui/controls/button.h"
#include "ui/controls/drag_source.h"
#include "ui/controls/drop_zone.h"
#include "ui/controls/flex.h"
#include "ui/controls/glyph.h"
#include "ui/controls/gradient.h"
#include "ui/controls/image.h"
#include "ui/controls/input.h"
#include "ui/controls/label.h"
#include "ui/controls/progress_bar.h"
#include "ui/controls/ring.h"
#include "ui/controls/scroll_view.h"
#include "ui/controls/segmented.h"
#include "ui/controls/select.h"
#include "ui/controls/separator.h"
#include "ui/controls/slider.h"
#include "ui/controls/spacer.h"
#include "ui/controls/toggle.h"
#include "ui/drag_drop_controller.h"
#include "ui/palette.h"
#include "ui/scroll_into_view.h"
#include "ui/style.h"

#include <array>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <limits>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <wayland-client-protocol.h>

// Satisfies the AsyncTextureCache link dependency pulled in by the Image
// control; never invoked, since this test exercises no GPU path.
std::unique_ptr<TextureManager> createDefaultTextureManager() { return nullptr; }

namespace {

  // Reconciliation itself needs no real rendering; the renderer is only touched
  // by image/graph nodes, which this test does not exercise.
  class StubRenderer : public Renderer {
  public:
    TextMetrics measureText(
        std::string_view text, float fontSize, const TextFont&, float, int, TextAlign, TextEllipsize, bool
    ) override {
      return TextMetrics{.width = static_cast<float>(text.size()) * fontSize * 0.5F, .bottom = fontSize};
    }
    TextMetrics measureFont(float fontSize, const TextFont&) override { return TextMetrics{.bottom = fontSize}; }
    void measureTextCursorStops(
        std::string_view, float, const std::vector<std::size_t>&, std::vector<float>&, const TextFont&
    ) override {}
    void measureTextCursorStopsWrapped(
        std::string_view, float fontSize, const std::vector<std::size_t>& byteOffsets, float,
        std::vector<TextCursorStop>& outStops, const TextFont&
    ) override {
      outStops.assign(byteOffsets.size(), TextCursorStop{0.0F, 0.0F, fontSize});
    }
    TextMetrics measureGlyph(char32_t, float fontSize) override {
      return TextMetrics{.width = fontSize, .bottom = fontSize};
    }
    TextureManager& textureManager() override { std::abort(); }
    float renderScale() const noexcept override { return 1.0F; }
  };

  ui::UiTreeNode makeNode(std::string type) {
    ui::UiTreeNode node;
    node.type = std::move(type);
    return node;
  }

  ui::UiTreeNode makeLabel(std::string text, std::string key = {}) {
    ui::UiTreeNode node = makeNode("label");
    node.key = std::move(key);
    node.props.emplace("text", std::move(text));
    return node;
  }

  ui::UiTreeNode
  makeDragSource(std::string key = "source", std::string dragType = "keybind", std::string payload = "bind:1") {
    ui::UiTreeNode node = makeNode("drag_source");
    node.key = std::move(key);
    node.props.emplace("dragType", std::move(dragType));
    node.props.emplace("payload", std::move(payload));
    node.props.emplace("width", 30.0);
    node.props.emplace("height", 30.0);
    return node;
  }

  ui::UiTreeNode
  makeGradient(std::vector<std::string> colors = {"#ff0000", "#0000ff"}, std::vector<double> stops = {0.0, 1.0}) {
    ui::UiTreeNode node = makeNode("gradient");
    node.key = "band";
    node.props.emplace("colors", std::move(colors));
    node.props.emplace("stops", std::move(stops));
    node.props.emplace("width", 180.0);
    node.props.emplace("height", 2.0);
    return node;
  }

  // The design's Animoo wordmark, minus the parts the reconciler does not read.
  ui::UiTreeNode makeGradientLabel() {
    ui::UiTreeNode node = makeNode("label");
    node.key = "animoo-wordmark";
    node.props.emplace("text", std::string("\u30a2\u30cb\u30e0\u30fc"));
    node.props.emplace("color", std::string("on_surface"));
    node.props.emplace("colors", std::vector<std::string>{"primary/0.08", "#f4ffff", "primary/0.08"});
    node.props.emplace("stops", std::vector<double>{0.40, 0.50, 0.60});
    node.props.emplace("direction", std::string("horizontal"));
    node.props.emplace("motion", std::string("loop"));
    node.props.emplace("duration", 1800.0);
    node.props.emplace("offsetFrom", -0.60);
    node.props.emplace("offsetTo", 0.60);
    node.props.emplace("glowRadius", 3.0);
    return node;
  }

  Label*
  reconcileSingleLabel(ui::UiTreeReconciler& reconciler, Flex& host, ui::UiTreeNode node, StubRenderer& renderer) {
    ui::UiTreeNode tree = makeNode("column");
    tree.children.push_back(std::move(node));
    (void)reconciler.reconcile(host, tree, renderer);
    auto* column = host.children().empty() ? nullptr : dynamic_cast<Flex*>(host.children().front().get());
    if (column == nullptr || column->children().empty()) {
      return nullptr;
    }
    return dynamic_cast<Label*>(column->children().front().get());
  }

  Gradient*
  reconcileSingleGradient(ui::UiTreeReconciler& reconciler, Flex& host, ui::UiTreeNode node, StubRenderer& renderer) {
    ui::UiTreeNode tree = makeNode("column");
    tree.children.push_back(std::move(node));
    (void)reconciler.reconcile(host, tree, renderer);
    auto* column = host.children().empty() ? nullptr : dynamic_cast<Flex*>(host.children().front().get());
    if (column == nullptr || column->children().empty()) {
      return nullptr;
    }
    return dynamic_cast<Gradient*>(column->children().front().get());
  }

  bool stopsAre(const RoundedRectStyle& style, std::array<float, 4> positions, std::array<Color, 4> colors) {
    for (std::size_t i = 0; i < 4; ++i) {
      if (style.gradientStops[i].position != positions[i] || !(style.gradientStops[i].color == colors[i])) {
        return false;
      }
    }
    return true;
  }

  bool gradientCleared(const RoundedRectStyle& style) {
    for (const auto& stop : style.gradientStops) {
      if (stop.position != 0.0F || stop.color.a != 0.0F) {
        return false;
      }
    }
    return style.gradientOffset == 0.0F;
  }

  ui::UiTreeNode makeDropZone(
      std::string key = "zone", std::vector<std::string> accepts = {"keybind"}, std::string value = "category:2",
      std::string onDrop = "onKeybindDropped"
  ) {
    ui::UiTreeNode node = makeNode("drop_zone");
    node.key = std::move(key);
    node.props.emplace("accepts", std::move(accepts));
    node.props.emplace("value", std::move(value));
    node.props.emplace("onDrop", std::move(onDrop));
    node.props.emplace("width", 70.0);
    node.props.emplace("height", 40.0);
    return node;
  }

  void layoutDragTree(Flex& host, DragSource* source, StubRenderer& renderer) {
    host.setSize(400.0F, 120.0F);
    host.layout(renderer);
    (void)source;
  }

  void sourceLocalPointAt(
      const DragSource& source, const Node& target, float targetX, float targetY, float& localX, float& localY
  ) {
    float sceneX = 0.0F;
    float sceneY = 0.0F;
    Node::mapToScene(&target, targetX, targetY, sceneX, sceneY);
    Node::mapFromScene(source.inputArea(), sceneX, sceneY, localX, localY);
  }

  void sourceLocalPointFor(const DragSource& source, const Node& target, float& localX, float& localY) {
    sourceLocalPointAt(source, target, target.width() * 0.5F, target.height() * 0.5F, localX, localY);
  }

  template <typename T> T* findFirst(Node& node) {
    if (auto* match = dynamic_cast<T*>(&node); match != nullptr) {
      return match;
    }
    for (const auto& child : node.children()) {
      if (auto* match = findFirst<T>(*child); match != nullptr) {
        return match;
      }
    }
    return nullptr;
  }

} // namespace

int main() {
  StubRenderer renderer;
  bool ok = true;
  const auto expect = [](bool condition, std::string_view message) {
    if (!condition) {
      std::println(stderr, "ui_tree_reconciler_test: FAIL: {}", message);
    }
    TEST_CHECK(condition);
    return condition;
  };

  // Build: column{ label, box, spacer } reconciled as the host's single child.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;

    ui::UiTreeNode tree = makeNode("column");
    tree.props.emplace("gap", 8.0);
    tree.children.push_back(makeLabel("Hello"));
    ui::UiTreeNode box = makeNode("box");
    box.props.emplace("width", 10.0);
    box.props.emplace("height", 4.0);
    tree.children.push_back(box);
    tree.children.push_back(makeNode("spacer"));

    TEST_CHECK(reconciler.reconcile(host, tree, renderer));
    TEST_CHECK(host.children().size() == 1);
    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    TEST_CHECK(column != nullptr);
    TEST_CHECK(column->gap() == 8.0F);
    TEST_CHECK(column->align() == FlexAlign::Stretch);
    TEST_CHECK(column->children().size() == 3);
    auto* label = dynamic_cast<Label*>(column->children()[0].get());
    TEST_CHECK(label != nullptr && label->text() == "Hello");
    TEST_CHECK(dynamic_cast<Box*>(column->children()[1].get()) != nullptr);
    TEST_CHECK(dynamic_cast<Spacer*>(column->children()[2].get()) != nullptr);

    // In-place update: same structure, changed props -> same control instances.
    Node* labelBefore = column != nullptr ? column->children()[0].get() : nullptr;
    tree.props["gap"] = 4.0;
    tree.children[0].props["text"] = std::string("World");
    TEST_CHECK(!reconciler.reconcile(host, tree, renderer));
    TEST_CHECK(column->gap() == 4.0F);
    TEST_CHECK(column->children()[0].get() == labelBefore);
    label = dynamic_cast<Label*>(column->children()[0].get());
    TEST_CHECK(label != nullptr && label->text() == "World");

    // Removal: drop to a single child.
    tree.children.resize(1);
    TEST_CHECK(reconciler.reconcile(host, tree, renderer));
    TEST_CHECK(column->children().size() == 1);
    TEST_CHECK(column->children()[0].get() == labelBefore);
  }

  // Host label/glyph colors apply only while the tree leaves color unset.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;
    const Color labelDefault = rgbHex(0x112233);
    const Color glyphDefault = rgbHex(0x445566);
    reconciler.setColorDefaults(fixedColorSpec(labelDefault), fixedColorSpec(glyphDefault));

    ui::UiTreeNode tree = makeNode("row");
    tree.children.push_back(makeLabel("Default"));
    ui::UiTreeNode glyphNode = makeNode("glyph");
    glyphNode.props.emplace("name", std::string("cpu"));
    tree.children.push_back(std::move(glyphNode));
    reconciler.reconcile(host, tree, renderer);

    auto* row = dynamic_cast<Flex*>(host.children().front().get());
    auto* label = row != nullptr ? dynamic_cast<Label*>(row->children()[0].get()) : nullptr;
    auto* glyph = row != nullptr ? dynamic_cast<Glyph*>(row->children()[1].get()) : nullptr;
    auto* renderedGlyph = glyph != nullptr ? findFirst<GlyphNode>(*glyph) : nullptr;
    TEST_CHECK(label != nullptr && label->color() == labelDefault);
    TEST_CHECK(renderedGlyph != nullptr && renderedGlyph->color() == glyphDefault);

    const Color explicitLabel = rgbHex(0x778899);
    const Color explicitGlyph = rgbHex(0xAABBCC);
    tree.children[0].props["color"] = std::string("#778899");
    tree.children[1].props["color"] = std::string("#aabbcc");
    reconciler.reconcile(host, tree, renderer);
    TEST_CHECK(label != nullptr && label->color() == explicitLabel);
    TEST_CHECK(renderedGlyph != nullptr && renderedGlyph->color() == explicitGlyph);

    const Color nextLabelDefault = rgbHex(0x102030);
    const Color nextGlyphDefault = rgbHex(0x405060);
    reconciler.setColorDefaults(fixedColorSpec(nextLabelDefault), fixedColorSpec(nextGlyphDefault));
    tree.children[0].props.erase("color");
    tree.children[1].props.erase("color");
    reconciler.reconcile(host, tree, renderer);
    TEST_CHECK(label != nullptr && label->color() == nextLabelDefault);
    TEST_CHECK(renderedGlyph != nullptr && renderedGlyph->color() == nextGlyphDefault);
  }

  // Keyed reorder reuses control instances.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;

    ui::UiTreeNode tree = makeNode("row");
    tree.children.push_back(makeLabel("A", "a"));
    tree.children.push_back(makeLabel("B", "b"));
    reconciler.reconcile(host, tree, renderer);

    auto* row = dynamic_cast<Flex*>(host.children().front().get());
    TEST_CHECK(row != nullptr && row->children().size() == 2);
    Node* first = row != nullptr ? row->children()[0].get() : nullptr;
    Node* second = row != nullptr ? row->children()[1].get() : nullptr;

    std::swap(tree.children[0], tree.children[1]);
    TEST_CHECK(reconciler.reconcile(host, tree, renderer));
    TEST_CHECK(row->children()[0].get() == second && row->children()[1].get() == first);
  }

  // Type change replaces the control; unknown types are skipped without crashing.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;

    ui::UiTreeNode tree = makeNode("column");
    tree.children.push_back(makeLabel("X"));
    reconciler.reconcile(host, tree, renderer);
    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    Node* labelNode = column != nullptr ? column->children()[0].get() : nullptr;

    tree.children[0] = makeNode("box");
    TEST_CHECK(reconciler.reconcile(host, tree, renderer));
    if (column != nullptr) {
      TEST_CHECK(column->children().size() == 1);
      TEST_CHECK(column->children()[0].get() != labelNode);
      TEST_CHECK(dynamic_cast<Box*>(column->children()[0].get()) != nullptr);
    }

    tree.children.clear();
    tree.children.push_back(makeNode("definitely-not-a-control"));
    tree.children.push_back(makeLabel("Y"));
    reconciler.reconcile(host, tree, renderer);
    if (column != nullptr) {
      TEST_CHECK(column->children().size() == 1);
      auto* label = dynamic_cast<Label*>(column->children()[0].get());
      TEST_CHECK(label != nullptr && label->text() == "Y");
    }
  }

  // Content scale affects every size-like prop; font scale affects text only.
  {
    ui::UiTreeReconciler reconciler;
    reconciler.setScale(2.0F);
    reconciler.setFontScale(1.5F);
    Flex host;

    ui::UiTreeNode tree = makeNode("column");
    tree.props.emplace("gap", 4.0);
    ui::UiTreeNode label = makeLabel("S");
    label.props.emplace("fontSize", 10.0);
    tree.children.push_back(label);
    reconciler.reconcile(host, tree, renderer);

    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    auto* scaled = column != nullptr ? dynamic_cast<Label*>(column->children()[0].get()) : nullptr;
    TEST_CHECK(scaled != nullptr && scaled->fontSize() == 30.0F);
    TEST_CHECK(column != nullptr && column->gap() == 8.0F);
  }

  // Button onClick routes through the callback sink.
  {
    ui::UiTreeReconciler reconciler;
    std::string fired;
    reconciler.setCallbackSink([&fired](const ui::UiTreeReconciler::ControlCallback& cb) { fired = cb.fn; });
    Flex host;

    ui::UiTreeNode tree = makeNode("column");
    ui::UiTreeNode button = makeNode("button");
    button.props.emplace("text", std::string("Go"));
    button.props.emplace("onClick", std::string("openDetails"));
    tree.children.push_back(button);
    reconciler.reconcile(host, tree, renderer);

    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    auto* control = column != nullptr ? dynamic_cast<Button*>(column->children()[0].get()) : nullptr;
    TEST_CHECK(control != nullptr);
    // The sink wiring is exercised via the reconciler-installed callback.
    TEST_CHECK(fired.empty());
  }

  // A declarative button's right-click callback carries host-only pointer
  // metadata so a native popup can use the exact originating event.
  {
    ui::UiTreeReconciler reconciler;
    std::optional<ui::UiTreeReconciler::ControlCallback> fired;
    reconciler.setCallbackSink([&fired](const ui::UiTreeReconciler::ControlCallback& callback) { fired = callback; });
    Flex host;

    ui::UiTreeNode tree = makeNode("column");
    ui::UiTreeNode button = makeNode("button");
    button.props.emplace("text", std::string("Menu"));
    button.props.emplace("onRightClick", std::string("openMenu"));
    tree.children.push_back(button);
    reconciler.reconcile(host, tree, renderer);

    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    auto* control = column != nullptr ? dynamic_cast<Button*>(column->children()[0].get()) : nullptr;
    TEST_CHECK(control != nullptr && control->inputArea() != nullptr);
    control->setSize(100.0F, 40.0F);
    control->layout(renderer);
    control->inputArea()->dispatchPress(5.0F, 6.0F, BTN_RIGHT, true, 25.0F, 30.0F, 77, 90);
    control->inputArea()->dispatchPress(5.0F, 6.0F, BTN_RIGHT, false, 25.0F, 30.0F, 78, 91);
    TEST_CHECK(fired.has_value() && fired->fn == "openMenu");
    TEST_CHECK(
        fired.has_value()
        && fired->pointerContext.has_value()
        && fired->pointerContext->x == 25.0F
        && fired->pointerContext->y == 30.0F
        && fired->pointerContext->serial == 77
        && fired->pointerContext->time == 90
    );
  }

  // The global button-border style updates existing buttons and preserves custom widths.
  {
    Style::setButtonBordersEnabled(true);
    Button button;
    auto backgroundBorderWidth = [&button] {
      for (const auto& child : button.children()) {
        if (const auto* background = dynamic_cast<const RectNode*>(child.get())) {
          return background->style().borderWidth;
        }
      }
      return -1.0F;
    };

    TEST_CHECK(backgroundBorderWidth() == Style::borderWidth);

    Button::ButtonPalette custom = Button::defaultPalette(ButtonVariant::Default);
    custom.borderWidth = 4.0F;
    button.setCustomPalette(custom);
    TEST_CHECK(backgroundBorderWidth() == 4.0F);

    Style::setButtonBordersEnabled(false);
    TEST_CHECK(backgroundBorderWidth() == 0.0F);

    Style::setButtonBordersEnabled(true);
    TEST_CHECK(backgroundBorderWidth() == 4.0F);
  }

  // Toggling a box's onClick across reconciles rebuilds it: a clickable box is
  // wrapped in an InputArea (so it is not directly a Box), a bare box is not.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;

    ui::UiTreeNode tree = makeNode("column");
    tree.children.push_back(makeNode("box"));
    reconciler.reconcile(host, tree, renderer);
    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    Node* bareBox = column != nullptr ? column->children()[0].get() : nullptr;
    TEST_CHECK(dynamic_cast<Box*>(bareBox) != nullptr);

    tree.children[0].props.emplace("onClick", std::string("openDetails"));
    reconciler.reconcile(host, tree, renderer);
    Node* clickableBox = column != nullptr ? column->children()[0].get() : nullptr;
    TEST_CHECK(clickableBox != bareBox);
    TEST_CHECK(dynamic_cast<Box*>(clickableBox) == nullptr);

    tree.children[0].props.erase("onClick");
    reconciler.reconcile(host, tree, renderer);
    Node* unwrapped = column != nullptr ? column->children()[0].get() : nullptr;
    TEST_CHECK(unwrapped != clickableBox);
    TEST_CHECK(dynamic_cast<Box*>(unwrapped) != nullptr);
  }

  // Clickable row and column containers preserve the Flex as the wrapped child,
  // forward its content measurement, and route pointer callbacks.
  for (const char* type : {"row", "column"}) {
    {
      ui::UiTreeReconciler reconciler;
      Flex host;

      ui::UiTreeNode tree = makeNode(type);
      tree.props.emplace("onClick", std::string("activate"));
      tree.children.push_back(makeLabel("First"));
      tree.children.push_back(makeLabel("Second"));
      reconciler.reconcile(host, tree, renderer);

      Node* root = host.children().empty() ? nullptr : host.children().front().get();
      auto* area = dynamic_cast<InputArea*>(root);
      auto* inner =
          area != nullptr && !area->children().empty() ? dynamic_cast<Flex*>(area->children().front().get()) : nullptr;
      TEST_CHECK(dynamic_cast<Flex*>(root) == nullptr);
      TEST_CHECK(area != nullptr);
      TEST_CHECK(inner != nullptr && inner->children().size() == 2);

      LayoutSize innerSize{};
      LayoutSize wrappedSize{};
      innerSize = inner->measure(renderer, LayoutConstraints::unconstrained());
      wrappedSize = area->measure(renderer, LayoutConstraints::unconstrained());
      TEST_CHECK(
          innerSize.width == wrappedSize.width
          && innerSize.height == wrappedSize.height
          && innerSize.width > 0.0F
          && innerSize.height > 0.0F
      );
    }

    {
      ui::UiTreeReconciler reconciler;
      Flex host;

      ui::UiTreeNode tree = makeNode(type);
      tree.props.emplace("onClick", std::string("activate"));
      tree.props.emplace("width", 120.0);
      tree.props.emplace("height", 36.0);
      tree.children.push_back(makeLabel("Sized"));
      reconciler.reconcile(host, tree, renderer);

      auto* area = dynamic_cast<InputArea*>(host.children().front().get());
      auto* inner =
          area != nullptr && !area->children().empty() ? dynamic_cast<Flex*>(area->children().front().get()) : nullptr;
      LayoutSize measured{};
      measured = area->measure(renderer, LayoutConstraints::unconstrained());
      TEST_CHECK(
          inner != nullptr
          && inner->minWidth() == 120.0F
          && inner->maxWidth() == 120.0F
          && inner->minHeight() == 36.0F
          && inner->maxHeight() == 36.0F
          && measured.width == 120.0F
          && measured.height == 36.0F
      );
    }

    {
      ui::UiTreeReconciler reconciler;
      Flex host;

      ui::UiTreeNode tree = makeNode(type);
      tree.props.emplace("onClick", std::string("activate"));
      reconciler.reconcile(host, tree, renderer);
      auto* clickable = dynamic_cast<InputArea*>(host.children().front().get());
      TEST_CHECK(
          clickable != nullptr
          && clickable->acceptedButtons() == InputArea::buttonMask(BTN_LEFT)
          && clickable->focusable()
      );

      // Validate matching uses the application's global keybind matcher, which this test does not configure.
    }

    // Hover-only wrappers start with an empty button mask and never take
    // focus. (The retained-node route to the same state, onClick removed
    // while onHover stays, is covered by the clearing test above.)
    {
      ui::UiTreeReconciler reconciler;
      Flex host;

      ui::UiTreeNode tree = makeNode(type);
      tree.props.emplace("onHover", std::string("hover"));
      reconciler.reconcile(host, tree, renderer);
      auto* hoverOnly = dynamic_cast<InputArea*>(host.children().front().get());
      TEST_CHECK(hoverOnly != nullptr && hoverOnly->acceptedButtons() == 0 && !hoverOnly->focusable());
    }

    {
      ui::UiTreeReconciler reconciler;
      std::string fired;
      reconciler.setCallbackSink([&fired](const ui::UiTreeReconciler::ControlCallback& cb) { fired = cb.fn; });
      Flex host;

      // Explicit size: dispatchPress hit-tests the point against the wrapper's
      // bounds, and an empty content-sized container measures 0x0.
      ui::UiTreeNode tree = makeNode(type);
      tree.props.emplace("onClick", std::string("first"));
      tree.props.emplace("width", 40.0);
      tree.props.emplace("height", 20.0);
      reconciler.reconcile(host, tree, renderer);
      auto* area = dynamic_cast<InputArea*>(host.children().front().get());
      if (area != nullptr) {
        area->measure(renderer, LayoutConstraints::unconstrained());
        area->dispatchPress(5.0F, 5.0F, BTN_LEFT, true);
        area->dispatchPress(5.0F, 5.0F, BTN_LEFT, false);
      }
      TEST_CHECK(fired == "first");

      tree.props["onClick"] = std::string("second");
      reconciler.reconcile(host, tree, renderer);
      fired.clear();
      if (area != nullptr) {
        area->dispatchPress(5.0F, 5.0F, BTN_LEFT, true);
        area->dispatchPress(5.0F, 5.0F, BTN_LEFT, false);
      }
      TEST_CHECK(fired == "second");

      // onClick emptied while onHover keeps the wrapper alive: wrapper input
      // handlers clear on removal (deviating from the retain-absent-props
      // default): a retained one would leave an invisible click-swallowing,
      // keyboard-activatable node. The wrapper drops mask, focus, and handler.
      tree.props["onClick"] = std::string();
      tree.props.emplace("onHover", std::string("h"));
      reconciler.reconcile(host, tree, renderer);
      fired.clear();
      if (area != nullptr) {
        area->dispatchPress(5.0F, 5.0F, BTN_LEFT, true);
        area->dispatchPress(5.0F, 5.0F, BTN_LEFT, false);
      }
      TEST_CHECK(
          fired.empty()
          && area != nullptr
          && area->acceptedButtons() == 0
          && !area->focusable()
          && area->cursorShape() == 0
      );
    }

    // An empty callback name is "unset": wiring is change-detected against the
    // slot's empty default, so it could never fire; wrapping anyway would
    // swallow ancestor clicks/hover and add a dead tab stop.
    {
      ui::UiTreeReconciler reconciler;
      Flex host;

      ui::UiTreeNode tree = makeNode(type);
      tree.props.emplace("onClick", std::string());
      tree.props.emplace("onHover", std::string());
      reconciler.reconcile(host, tree, renderer);
      Node* node = host.children().empty() ? nullptr : host.children().front().get();
      TEST_CHECK(dynamic_cast<Flex*>(node) != nullptr);
    }

    {
      ui::UiTreeReconciler reconciler;
      std::string callbackName;
      std::string callbackArg;
      std::string callbackKey;
      reconciler.setCallbackSink([&](const ui::UiTreeReconciler::ControlCallback& cb) {
        callbackName = cb.fn;
        callbackArg = cb.arg1;
        callbackKey = cb.arg2;
      });
      Flex host;

      // The node's key rides along as arg2, so one handler can serve a list.
      ui::UiTreeNode tree = makeNode(type);
      tree.key = "chip-3";
      tree.props.emplace("onHover", std::string("hover"));
      reconciler.reconcile(host, tree, renderer);
      auto* area = dynamic_cast<InputArea*>(host.children().front().get());
      area->dispatchEnter(0.0F, 0.0F);
      TEST_CHECK(callbackName == "hover" && callbackArg == "true" && callbackKey == "chip-3");
      area->dispatchLeave();
      TEST_CHECK(callbackName == "hover" && callbackArg == "false" && callbackKey == "chip-3");
    }

    {
      ui::UiTreeReconciler reconciler;
      Flex host;

      ui::UiTreeNode tree = makeNode(type);
      reconciler.reconcile(host, tree, renderer);
      Node* bare = host.children().empty() ? nullptr : host.children().front().get();
      TEST_CHECK(dynamic_cast<Flex*>(bare) != nullptr);

      tree.props.emplace("onClick", std::string("activate"));
      reconciler.reconcile(host, tree, renderer);
      Node* wrapped = host.children().empty() ? nullptr : host.children().front().get();
      TEST_CHECK(wrapped != bare && dynamic_cast<InputArea*>(wrapped) != nullptr);

      tree.props.erase("onClick");
      reconciler.reconcile(host, tree, renderer);
      Node* unwrapped = host.children().empty() ? nullptr : host.children().front().get();
      TEST_CHECK(unwrapped != wrapped && dynamic_cast<Flex*>(unwrapped) != nullptr);
    }
  }

  // Hover state a plugin mirrors must stay balanced: a hovered node dropped by a
  // reconcile is destroyed without the dispatcher ever sending leave, so the
  // reconciler emits the closing "false" itself.
  {
    ui::UiTreeReconciler reconciler;
    std::vector<std::pair<std::string, std::string>> fired;
    reconciler.setCallbackSink([&fired](const ui::UiTreeReconciler::ControlCallback& cb) {
      fired.emplace_back(cb.fn, cb.arg1);
    });
    Flex host;

    ui::UiTreeNode tree = makeNode("column");
    ui::UiTreeNode chip = makeNode("box");
    chip.key = "a";
    chip.props.emplace("onHover", std::string("chipHover"));
    tree.children.push_back(chip);
    reconciler.reconcile(host, tree, renderer);

    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    auto* chipArea = column != nullptr && !column->children().empty()
        ? dynamic_cast<InputArea*>(column->children()[0].get())
        : nullptr;
    TEST_CHECK(chipArea != nullptr);
    chipArea->dispatchEnter(0.0F, 0.0F);
    TEST_CHECK(fired.size() == 1 && fired.front().second == "true");

    // A retained hovered node is not a drop, so nothing more fires.
    fired.clear();
    reconciler.reconcile(host, tree, renderer);
    TEST_CHECK(fired.empty());

    tree.children.clear();
    reconciler.reconcile(host, tree, renderer);
    TEST_CHECK(fired.size() == 1 && fired.front().first == "chipHover" && fired.front().second == "false");
  }

  // The same balance holds for the other two ways a hover ends without the
  // dispatcher: the callback is rewired or dropped, and the whole host tree is
  // torn down and reset out from under the reconciler.
  {
    ui::UiTreeReconciler reconciler;
    std::vector<std::pair<std::string, std::string>> fired;
    reconciler.setCallbackSink([&fired](const ui::UiTreeReconciler::ControlCallback& cb) {
      fired.emplace_back(cb.fn, cb.arg1);
    });
    Flex host;

    ui::UiTreeNode tree = makeNode("box");
    tree.props.emplace("onHover", std::string("first"));
    reconciler.reconcile(host, tree, renderer);
    auto* area = dynamic_cast<InputArea*>(host.children().front().get());
    TEST_CHECK(area != nullptr);
    area->dispatchEnter(0.0F, 0.0F);
    fired.clear();

    // Rewiring while hovered closes the old callback; the new one opens on the
    // next enter, which the dispatcher will deliver against the retained node.
    tree.props["onHover"] = std::string("second");
    reconciler.reconcile(host, tree, renderer);
    TEST_CHECK(fired.size() == 1 && fired.front().first == "first" && fired.front().second == "false");

    fired.clear();
    area->dispatchEnter(0.0F, 0.0F);
    TEST_CHECK(fired.size() == 1 && fired.front().first == "second");

    // A host tree torn down and reset away leaves slots naming a hover whose
    // Nodes are already freed, so reset() must still close it.
    fired.clear();
    reconciler.reset();
    TEST_CHECK(fired.size() == 1 && fired.front().first == "second" && fired.front().second == "false");

    fired.clear();
    reconciler.reset();
    TEST_CHECK(fired.empty());
  }

  // Siblings sharing one onHover handler are told apart by node, not by callback
  // name: dropping the unhovered sibling must not close the hovered one.
  {
    ui::UiTreeReconciler reconciler;
    std::vector<std::pair<std::string, std::string>> fired;
    reconciler.setCallbackSink([&fired](const ui::UiTreeReconciler::ControlCallback& cb) {
      fired.emplace_back(cb.arg1, cb.arg2);
    });
    Flex host;

    ui::UiTreeNode tree = makeNode("column");
    for (const char* key : {"a", "b"}) {
      ui::UiTreeNode chip = makeNode("box");
      chip.key = key;
      chip.props.emplace("onHover", std::string("chipHover"));
      tree.children.push_back(chip);
    }
    reconciler.reconcile(host, tree, renderer);

    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    auto* first = column != nullptr && column->children().size() == 2
        ? dynamic_cast<InputArea*>(column->children()[0].get())
        : nullptr;
    TEST_CHECK(first != nullptr);
    first->dispatchEnter(0.0F, 0.0F);
    TEST_CHECK(fired.size() == 1 && fired.front().second == "a");

    // Drop the sibling that is not hovered.
    fired.clear();
    tree.children.pop_back();
    reconciler.reconcile(host, tree, renderer);
    TEST_CHECK(fired.empty());

    // Now drop the hovered one; it closes with its own key.
    tree.children.clear();
    reconciler.reconcile(host, tree, renderer);
    TEST_CHECK(fired.size() == 1 && fired.front().first == "false" && fired.front().second == "a");
  }

  // Button hover callbacks clear on removal rather than being retained, and an
  // empty callback name counts as unset.
  {
    ui::UiTreeReconciler reconciler;
    std::string fired;
    reconciler.setCallbackSink([&fired](const ui::UiTreeReconciler::ControlCallback& cb) {
      fired = cb.fn + "/" + cb.arg1;
    });
    Flex host;

    ui::UiTreeNode tree = makeNode("column");
    ui::UiTreeNode button = makeNode("button");
    button.props.emplace("text", std::string("Go"));
    button.props.emplace("onHover", std::string("hover"));
    tree.children.push_back(button);
    reconciler.reconcile(host, tree, renderer);

    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    auto* control = column != nullptr ? dynamic_cast<Button*>(column->children()[0].get()) : nullptr;
    auto* area = control != nullptr ? control->inputArea() : nullptr;
    TEST_CHECK(area != nullptr);
    area->dispatchEnter(0.0F, 0.0F);
    TEST_CHECK(fired == "hover/true");
    area->dispatchLeave();
    TEST_CHECK(fired == "hover/false");

    tree.children[0].props.erase("onHover");
    reconciler.reconcile(host, tree, renderer);
    fired.clear();
    area->dispatchEnter(0.0F, 0.0F);
    area->dispatchLeave();
    TEST_CHECK(fired.empty());

    tree.children[0].props.emplace("onHover", std::string());
    reconciler.reconcile(host, tree, renderer);
    area->dispatchEnter(0.0F, 0.0F);
    area->dispatchLeave();
    TEST_CHECK(fired.empty());
  }

  // Interactive controls build and apply their value props.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;

    ui::UiTreeNode tree = makeNode("column");

    ui::UiTreeNode toggle = makeNode("toggle");
    toggle.props.emplace("checked", true);
    tree.children.push_back(toggle);

    ui::UiTreeNode slider = makeNode("slider");
    slider.props.emplace("min", 0.0);
    slider.props.emplace("max", 10.0);
    slider.props.emplace("value", 3.0);
    tree.children.push_back(slider);

    ui::UiTreeNode select = makeNode("select");
    select.props.emplace("options", std::vector<std::string>{"red", "green", "blue"});
    select.props.emplace("selectedIndex", 2.0);
    tree.children.push_back(select);

    reconciler.reconcile(host, tree, renderer);
    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    TEST_CHECK(column != nullptr && column->children().size() == 3);
    auto* tog = dynamic_cast<Toggle*>(column->children()[0].get());
    TEST_CHECK(tog != nullptr && tog->checked());
    auto* sld = dynamic_cast<Slider*>(column->children()[1].get());
    TEST_CHECK(sld != nullptr && sld->value() == 3.0 && sld->maxValue() == 10.0);
    auto* sel = dynamic_cast<Select*>(column->children()[2].get());
    TEST_CHECK(sel != nullptr && sel->selectedIndex() == 2 && sel->selectedText() == "blue");
  }

  // Select callbacks report the host's 0-based option index and selected text.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;
    std::string callbackName;
    std::string callbackIndex;
    std::string callbackText;
    reconciler.setCallbackSink([&](const ui::UiTreeReconciler::ControlCallback& cb) {
      callbackName = cb.fn;
      callbackIndex = cb.arg1;
      callbackText = cb.arg2;
    });

    ui::UiTreeNode tree = makeNode("column");
    ui::UiTreeNode select = makeNode("select");
    select.key = "target";
    select.props.emplace("options", std::vector<std::string>{"All outputs", "DP-1", "DP-2"});
    select.props.emplace("selectedIndex", 0.0);
    select.props.emplace("onChange", std::string("onOutputChange"));
    tree.children.push_back(select);

    reconciler.reconcile(host, tree, renderer);
    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    auto* sel = column != nullptr ? dynamic_cast<Select*>(column->children()[0].get()) : nullptr;
    TEST_CHECK(sel != nullptr);
    sel->setSelectedIndex(1);
    TEST_CHECK(callbackName == "onOutputChange");
    TEST_CHECK(callbackIndex == "1");
    TEST_CHECK(callbackText == "DP-1");

    callbackName.clear();
    callbackIndex.clear();
    callbackText.clear();
    tree.children[0].props["selectedIndex"] = 0.0;
    reconciler.reconcile(host, tree, renderer);
    TEST_CHECK(sel->selectedIndex() == 0 && sel->selectedText() == "All outputs");
    TEST_CHECK(callbackName.empty() && callbackIndex.empty() && callbackText.empty());
  }

  // Segmented: options are strings or { label, value?, glyph? } tables; selectedIndex
  // is applied silently (a render must never fire the callback for its own value);
  // onChange reports the 0-based index and the option's value (a bare string's
  // value is the string itself); a changed option set rebuilds the retained
  // control's segments in place and re-wires the callback against the new values.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;
    std::string callbackName;
    std::string callbackIndex;
    std::string callbackText;
    reconciler.setCallbackSink([&](const ui::UiTreeReconciler::ControlCallback& cb) {
      callbackName = cb.fn;
      callbackIndex = cb.arg1;
      callbackText = cb.arg2;
    });

    ui::UiTreeNode tree = makeNode("segmented");
    tree.key = "mode";
    tree.props.emplace(
        "options",
        std::vector<ui::UiOption>{
            {.label = "Thunderbolt", .glyph = {}, .value = "thunderbolt"},
            {.label = "HDMI", .glyph = "hdmi", .value = "hdmi"},
            {.label = "DP", .glyph = {}, .value = "DP"},
        }
    );
    tree.props.emplace("selectedIndex", 1.0);
    tree.props.emplace("onChange", std::string("onMode"));
    TEST_CHECK(reconciler.reconcile(host, tree, renderer));
    auto* seg = dynamic_cast<Segmented*>(host.children().front().get());
    TEST_CHECK(seg != nullptr && seg->selectedIndex() == 1);
    TEST_CHECK(callbackName.empty() && callbackIndex.empty() && callbackText.empty());

    // A glyph option renders its glyph in the segment button; others do not.
    Button* buttons[2] = {nullptr, nullptr};
    if (seg != nullptr) {
      std::size_t found = 0;
      for (const auto& child : seg->children()) {
        if (auto* button = dynamic_cast<Button*>(child.get()); button != nullptr && found < 2) {
          buttons[found++] = button;
        }
      }
    }
    TEST_CHECK(buttons[0] != nullptr && buttons[1] != nullptr);
    TEST_CHECK(buttons[0] != nullptr && buttons[0]->glyph() == nullptr);
    TEST_CHECK(buttons[1] != nullptr && buttons[1]->glyph() != nullptr);

    // A user click fires onChange with the index and the option's value.
    seg->setSelectedIndex(2);
    TEST_CHECK(callbackName == "onMode");
    TEST_CHECK(callbackIndex == "2");
    TEST_CHECK(callbackText == "DP");

    // A declared selection re-applies silently.
    callbackName.clear();
    callbackIndex.clear();
    callbackText.clear();
    tree.props["selectedIndex"] = 0.0;
    TEST_CHECK(!reconciler.reconcile(host, tree, renderer));
    TEST_CHECK(seg->selectedIndex() == 0);
    TEST_CHECK(callbackName.empty() && callbackIndex.empty() && callbackText.empty());

    // A changed option set (bare strings included) rebuilds the segments in
    // place; an unchanged re-render keeps them, and the callback reports the
    // new option's value.
    tree.props["options"] = std::vector<ui::UiOption>{
        {.label = "dark", .glyph = {}, .value = "dark"},
        {.label = "auto", .glyph = {}, .value = "auto"},
    };
    TEST_CHECK(!reconciler.reconcile(host, tree, renderer));
    TEST_CHECK(host.children().front().get() == seg);
    TEST_CHECK(seg->selectedIndex() == 0);
    Button* rebuilt = seg != nullptr ? findFirst<Button>(*seg) : nullptr;
    TEST_CHECK(rebuilt != nullptr && rebuilt != buttons[0]);
    TEST_CHECK(!reconciler.reconcile(host, tree, renderer));
    TEST_CHECK(findFirst<Button>(*seg) == rebuilt);
    seg->setSelectedIndex(1);
    TEST_CHECK(callbackText == "auto");

    // A glyph-only option (no label) stays glyph-only: its tooltip lands on
    // the segment button and onChange reports its explicit value.
    tree.props["options"] = std::vector<ui::UiOption>{
        {.label = "auto", .glyph = {}, .value = "auto"},
        {.label = {}, .glyph = "moon", .value = "night", .tooltip = "Night mode"},
    };
    TEST_CHECK(!reconciler.reconcile(host, tree, renderer));
    TEST_CHECK(seg->selectedIndex() == 0);
    Button* glyphOnly = nullptr;
    if (seg != nullptr) {
      for (const auto& child : seg->children()) {
        if (auto* button = dynamic_cast<Button*>(child.get()); button != nullptr && button->glyph() != nullptr) {
          glyphOnly = button;
        }
      }
    }
    TEST_CHECK(glyphOnly != nullptr && glyphOnly->inputArea() != nullptr && glyphOnly->inputArea()->hasTooltip());
    seg->setSelectedIndex(1);
    TEST_CHECK(callbackText == "night");

    // An explicit opacity wins over the enabled dim: Segmented::setEnabled
    // re-dims the whole control and, without the re-application below it, an
    // enabled toggle would clobber the declared opacity (re-enable reset it to 1).
    tree.props["opacity"] = 0.2;
    tree.props["enabled"] = false;
    TEST_CHECK(!reconciler.reconcile(host, tree, renderer));
    TEST_CHECK(seg->opacity() == 0.2F);
    tree.props["enabled"] = true;
    TEST_CHECK(!reconciler.reconcile(host, tree, renderer));
    TEST_CHECK(seg->opacity() == 0.2F);
  }

  // Object-form button glyphs: a ui.glyph or ui.image node in the `glyph` prop.
  // The glyph node rotates its icon in place (the button stays upright); the
  // image node takes over the slot, and switching occupants across renders
  // never leaves both children behind.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;

    ui::UiTreeNode glyphNode = makeNode("glyph");
    glyphNode.props.emplace("name", std::string("picture-in-picture"));
    glyphNode.props.emplace("rotation", 90.0);
    ui::UiTreeNode tree = makeNode("button");
    tree.key = "pip";
    tree.props.emplace("glyph", std::move(glyphNode));
    TEST_CHECK(reconciler.reconcile(host, tree, renderer));
    auto* button = dynamic_cast<Button*>(host.children().front().get());
    TEST_CHECK(button != nullptr && button->glyph() != nullptr);
    TEST_CHECK(button->glyphImage() == nullptr);
    TEST_CHECK(button->rotation() == 0.0F);
    TEST_CHECK(button->glyph() != nullptr && std::fabs(button->glyph()->rotation() - 1.5708F) < 0.001F);

    // An image node takes over the slot and clears the font glyph.
    ui::UiTreeNode imageNode = makeNode("image");
    imageNode.props.emplace("path", std::string("corner.svg"));
    imageNode.props.emplace("rotation", 45.0);
    tree.props["glyph"] = std::move(imageNode);
    TEST_CHECK(!reconciler.reconcile(host, tree, renderer));
    TEST_CHECK(button != nullptr && host.children().front().get() == static_cast<Node*>(button));
    TEST_CHECK(button->glyph() == nullptr);
    TEST_CHECK(button->glyphImage() != nullptr && std::fabs(button->glyphImage()->rotation() - 0.7854F) < 0.001F);

    // A bare name takes the slot back, dropping the image and the rotation.
    tree.props["glyph"] = std::string("close");
    TEST_CHECK(!reconciler.reconcile(host, tree, renderer));
    TEST_CHECK(button->glyph() != nullptr && button->glyphImage() == nullptr);
    TEST_CHECK(button->glyph()->rotation() == 0.0F);

    // A nested node of another type is a loud skip that clears the slot,
    // so the previous glyph does not survive the re-render.
    tree.props["glyph"] = makeNode("label");
    TEST_CHECK(!reconciler.reconcile(host, tree, renderer));
    TEST_CHECK(button->glyph() == nullptr && button->glyphImage() == nullptr);

    // A non-finite slot rotation is warned about and dropped, like the generic
    // compositing pass, instead of reaching the child's transform.
    ui::UiTreeNode nanNode = makeNode("glyph");
    nanNode.props.emplace("name", std::string("close"));
    nanNode.props.emplace("rotation", std::numeric_limits<double>::quiet_NaN());
    tree.props["glyph"] = std::move(nanNode);
    TEST_CHECK(!reconciler.reconcile(host, tree, renderer));
    TEST_CHECK(button->glyph() != nullptr && button->glyph()->rotation() == 0.0F);
  }

  // Segmented object-form option glyphs: a ui.glyph node rotates the segment's
  // icon (the segment button stays upright) and a ui.image node takes the
  // segment's glyph slot; a changed option set rebuilds the segments with the
  // new occupants.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;

    ui::UiOption glyphOption;
    glyphOption.label = "up";
    glyphOption.value = "up";
    glyphOption.glyphNode = makeNode("glyph");
    glyphOption.glyphNode->props.emplace("name", std::string("arrow-up"));
    glyphOption.glyphNode->props.emplace("rotation", 90.0);
    glyphOption.glyphNode->props.emplace("size", 20.0);
    ui::UiOption imageOption;
    imageOption.label = "pic";
    imageOption.value = "pic";
    imageOption.glyphNode = makeNode("image");
    imageOption.glyphNode->props.emplace("path", std::string("icon.svg"));
    ui::UiTreeNode tree = makeNode("segmented");
    tree.key = "mode";
    tree.props.emplace("options", std::vector<ui::UiOption>{glyphOption, imageOption});
    TEST_CHECK(reconciler.reconcile(host, tree, renderer));
    auto* seg = dynamic_cast<Segmented*>(host.children().front().get());
    TEST_CHECK(seg != nullptr);
    Button* upButton = seg != nullptr ? seg->segmentButton(0) : nullptr;
    Button* picButton = seg != nullptr ? seg->segmentButton(1) : nullptr;
    TEST_CHECK(
        upButton != nullptr
        && upButton->glyph() != nullptr
        && std::fabs(upButton->glyph()->rotation() - 1.5708F) < 0.001F
    );
    TEST_CHECK(upButton != nullptr && upButton->rotation() == 0.0F);
    TEST_CHECK(picButton != nullptr && picButton->glyphImage() != nullptr && picButton->glyph() == nullptr);

    // An unchanged re-render resets segment metrics; the node's glyph size
    // survives it and the image segment does not grow a font glyph.
    TEST_CHECK(!reconciler.reconcile(host, tree, renderer));
    host.layout(renderer);
    TEST_CHECK(upButton != nullptr && upButton->glyph() != nullptr && upButton->glyph()->width() == 20.0F);
    TEST_CHECK(picButton != nullptr && picButton->glyph() == nullptr);

    // A changed option set rebuilds the segments, dropping the old occupants.
    ui::UiOption stringOption;
    stringOption.label = "a";
    stringOption.glyph = "moon";
    stringOption.value = "a";
    tree.props["options"] = std::vector<ui::UiOption>{stringOption};
    TEST_CHECK(!reconciler.reconcile(host, tree, renderer));
    TEST_CHECK(seg != nullptr && host.children().front().get() == static_cast<Node*>(seg));
    Button* rebuilt = seg != nullptr ? seg->segmentButton(0) : nullptr;
    TEST_CHECK(
        rebuilt != nullptr
        && rebuilt != upButton
        && rebuilt->glyph() != nullptr
        && rebuilt->glyphImage() == nullptr
        && rebuilt->glyph()->rotation() == 0.0F
    );
  }

  // Input is uncontrolled: `value` seeds once and later renders never overwrite it.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;

    ui::UiTreeNode tree = makeNode("column");
    ui::UiTreeNode input = makeNode("input");
    input.key = "field";
    input.props.emplace("value", std::string("seed"));
    tree.children.push_back(input);
    reconciler.reconcile(host, tree, renderer);

    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    auto* in = column != nullptr ? dynamic_cast<Input*>(column->children()[0].get()) : nullptr;
    TEST_CHECK(in != nullptr && in->value() == "seed");
    Node* inputBefore = in;

    // Re-render with a different declared value; the host-owned buffer is kept.
    tree.children[0].props["value"] = std::string("changed");
    reconciler.reconcile(host, tree, renderer);
    if (column != nullptr) {
      TEST_CHECK(column->children()[0].get() == inputBefore);
      TEST_CHECK(in != nullptr && in->value() == "seed");
    }
  }

  // Multiline input: the props apply, seed a multi-line value, and the keyed
  // instance survives re-renders like any other input. A frame-free field keeps
  // the editor interactions while allowing its parent surface to show through.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;

    ui::UiTreeNode tree = makeNode("column");
    ui::UiTreeNode input = makeNode("input");
    input.key = "editor";
    input.props.emplace("value", std::string("line one\nline two"));
    input.props.emplace("multiline", true);
    input.props.emplace("frameVisible", false);
    tree.children.push_back(input);
    reconciler.reconcile(host, tree, renderer);

    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    auto* in = column != nullptr ? dynamic_cast<Input*>(column->children()[0].get()) : nullptr;
    TEST_CHECK(in != nullptr && in->value() == "line one\nline two");
    const auto& inputChildren = in->children();
    TEST_CHECK(!inputChildren.empty() && !inputChildren.front()->visible());
    Node* inputBefore = in;

    reconciler.reconcile(host, tree, renderer);
    if (column != nullptr) {
      TEST_CHECK(column->children()[0].get() == inputBefore);
    }
  }

  // reset() discards retained slots so a reconciler survives its host tree being
  // destroyed and rebuilt (a panel reopened after close), with no use-after-free.
  {
    ui::UiTreeReconciler reconciler;
    ui::UiTreeNode tree = makeNode("column");
    tree.children.push_back(makeLabel("A"));
    {
      Flex host1;
      reconciler.reconcile(host1, tree, renderer);
    } // host1 (and the controls the reconciler created in it) destroyed here
    reconciler.reset();
    Flex host2;
    reconciler.reconcile(host2, tree, renderer);
    TEST_CHECK(host2.children().size() == 1);
    auto* column = dynamic_cast<Flex*>(host2.children().front().get());
    TEST_CHECK(column != nullptr && column->children().size() == 1);
  }

  // ScrollView hosts declared children in its inner content Flex.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;

    ui::UiTreeNode tree = makeNode("column");
    ui::UiTreeNode scroll = makeNode("scroll");
    scroll.children.push_back(makeLabel("one"));
    scroll.children.push_back(makeLabel("two"));
    tree.children.push_back(scroll);
    reconciler.reconcile(host, tree, renderer);

    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    auto* sv = column != nullptr ? dynamic_cast<ScrollView*>(column->children()[0].get()) : nullptr;
    TEST_CHECK(sv != nullptr);
    TEST_CHECK(sv->content()->children().size() == 2);
    auto* label = dynamic_cast<Label*>(sv->content()->children()[0].get());
    TEST_CHECK(label != nullptr && label->text() == "one");
  }

  // revealKey scrolls the keyed child into view by the minimum distance and
  // re-applies only when the key changes or the child reappears.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;

    // Rows sit in a column inside the scroll, so the key lookup has to recurse.
    const auto makeTree = [](int rowCount, const std::string& revealKey) {
      ui::UiTreeNode rows = makeNode("column");
      rows.key = "rows";
      for (int i = 1; i <= rowCount; ++i) {
        ui::UiTreeNode row = makeNode("box");
        row.key = "row-" + std::to_string(i);
        row.props.emplace("height", 40.0);
        rows.children.push_back(std::move(row));
      }
      ui::UiTreeNode scroll = makeNode("scroll");
      scroll.key = "list";
      if (!revealKey.empty()) {
        scroll.props.emplace("revealKey", revealKey);
      }
      scroll.children.push_back(std::move(rows));
      ui::UiTreeNode tree = makeNode("column");
      tree.children.push_back(std::move(scroll));
      return tree;
    };

    reconciler.reconcile(host, makeTree(10, "row-1"), renderer);
    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    auto* sv = column != nullptr ? dynamic_cast<ScrollView*>(column->children()[0].get()) : nullptr;
    TEST_CHECK(sv != nullptr);
    const auto render = [&](int rowCount, const std::string& revealKey) {
      reconciler.reconcile(host, makeTree(rowCount, revealKey), renderer);
      sv->setSize(200.0F, 100.0F);
      sv->layout(renderer);
    };
    const float viewport = 100.0F - sv->viewportPaddingV() * 2.0F;

    render(10, "row-1");
    TEST_CHECK(sv->maxScrollOffset() == 400.0F - viewport);
    TEST_CHECK(sv->scrollOffset() == 0.0F);

    render(10, "row-5");
    TEST_CHECK(sv->scrollOffset() == 200.0F - viewport);

    render(10, "row-4");
    TEST_CHECK(sv->scrollOffset() == 200.0F - viewport);

    render(10, "row-2");
    TEST_CHECK(sv->scrollOffset() == 40.0F);

    sv->setScrollOffset(300.0F);
    render(10, "row-2");
    TEST_CHECK(sv->scrollOffset() == 300.0F);

    render(10, "row-12");
    TEST_CHECK(sv->scrollOffset() == 300.0F);
    render(12, "row-12");
    TEST_CHECK(sv->scrollOffset() == 480.0F - viewport);

    render(1, "row-12");
    render(12, "row-12");
    TEST_CHECK(sv->scrollOffset() == 480.0F - viewport);
  }

  // A button tooltip reaches the InputArea, and dropping the prop clears it on
  // the retained control.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;

    ui::UiTreeNode tree = makeNode("column");
    ui::UiTreeNode button = makeNode("button");
    button.props.emplace("text", std::string("Go"));
    button.props.emplace("tooltip", std::string("Run the thing"));
    tree.children.push_back(button);
    reconciler.reconcile(host, tree, renderer);

    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    auto* control = column != nullptr ? dynamic_cast<Button*>(column->children()[0].get()) : nullptr;
    TEST_CHECK(control != nullptr && control->inputArea() != nullptr);
    TEST_CHECK(control->inputArea()->hasTooltip());

    tree.children[0].props.erase("tooltip");
    reconciler.reconcile(host, tree, renderer);
    TEST_CHECK(!control->inputArea()->hasTooltip());
  }

  // A tooltip on a plain container wraps it in a hover-only InputArea; dropping
  // the only wrapper-requiring prop unwraps it. Alongside onClick, dropping just
  // the tooltip keeps the wrapper and clears the tooltip on the retained node.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;

    ui::UiTreeNode tree = makeNode("column");
    ui::UiTreeNode box = makeNode("box");
    box.props.emplace("tooltip", std::string("More info"));
    tree.children.push_back(box);
    reconciler.reconcile(host, tree, renderer);

    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    auto* area = column != nullptr && !column->children().empty()
        ? dynamic_cast<InputArea*>(column->children()[0].get())
        : nullptr;
    TEST_CHECK(area != nullptr);
    TEST_CHECK(area->hasTooltip());
    TEST_CHECK(area->acceptedButtons() == 0 && !area->focusable());

    tree.children[0].props.erase("tooltip");
    reconciler.reconcile(host, tree, renderer);
    Node* unwrapped = column != nullptr && !column->children().empty() ? column->children()[0].get() : nullptr;
    TEST_CHECK(dynamic_cast<Box*>(unwrapped) != nullptr);

    tree.children[0].props.emplace("onClick", std::string("activate"));
    tree.children[0].props.emplace("tooltip", std::string("More info"));
    reconciler.reconcile(host, tree, renderer);
    auto* clickable = column != nullptr && !column->children().empty()
        ? dynamic_cast<InputArea*>(column->children()[0].get())
        : nullptr;
    TEST_CHECK(clickable != nullptr && clickable->hasTooltip());
    tree.children[0].props.erase("tooltip");
    reconciler.reconcile(host, tree, renderer);
    TEST_CHECK(dynamic_cast<InputArea*>(column->children()[0].get()) == clickable && !clickable->hasTooltip());
  }

  // The `size` tier pins the control height, scaled by the content scale.
  {
    ui::UiTreeReconciler reconciler;
    reconciler.setScale(2.0F);
    Flex host;

    ui::UiTreeNode tree = makeNode("column");
    ui::UiTreeNode button = makeNode("button");
    button.props.emplace("text", std::string("Go"));
    button.props.emplace("controlSize", std::string("sm"));
    tree.children.push_back(button);
    reconciler.reconcile(host, tree, renderer);

    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    auto* control = column != nullptr ? dynamic_cast<Button*>(column->children()[0].get()) : nullptr;
    const float expected = Style::controlHeightSm * 2.0F;
    TEST_CHECK(control != nullptr && control->minHeight() == expected && control->maxHeight() == expected);
  }

  // The controlSize tier drives input, select and slider through setControlHeight().
  {
    ui::UiTreeReconciler reconciler;
    Flex host;

    ui::UiTreeNode tree = makeNode("column");
    for (const char* type : {"input", "select", "slider"}) {
      ui::UiTreeNode control = makeNode(type);
      control.props.emplace("controlSize", std::string("sm"));
      tree.children.push_back(control);
    }
    reconciler.reconcile(host, tree, renderer);

    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    TEST_CHECK(column != nullptr && column->children().size() == 3);
    if (column != nullptr && column->children().size() == 3) {
      for (const auto& child : column->children()) {
        const LayoutSize size = child->measure(renderer, LayoutConstraints::unconstrained());
        TEST_CHECK(size.height == Style::controlHeightSm);
      }
    }
  }

  // An explicit numeric height wins over the controlSize tier; an unknown tier is a
  // warn-and-ignore that leaves the default height.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;

    ui::UiTreeNode tree = makeNode("column");
    ui::UiTreeNode pinned = makeNode("button");
    pinned.key = "pinned";
    pinned.props.emplace("text", std::string("Go"));
    pinned.props.emplace("controlSize", std::string("sm"));
    pinned.props.emplace("height", 50.0);
    tree.children.push_back(pinned);

    ui::UiTreeNode bogus = makeNode("button");
    bogus.key = "bogus";
    bogus.props.emplace("text", std::string("Go"));
    bogus.props.emplace("controlSize", std::string("tiny"));
    tree.children.push_back(bogus);

    // A numeric controlSize is a warn-and-ignore, not a silent no-op: the tier
    // is a string, and `height` is the prop for exact pixels.
    ui::UiTreeNode numeric = makeNode("button");
    numeric.key = "numeric";
    numeric.props.emplace("text", std::string("Go"));
    numeric.props.emplace("controlSize", 32.0);
    tree.children.push_back(numeric);

    ui::UiTreeNode plain = makeNode("button");
    plain.key = "plain";
    plain.props.emplace("text", std::string("Go"));
    tree.children.push_back(plain);
    reconciler.reconcile(host, tree, renderer);

    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    TEST_CHECK(column != nullptr && column->children().size() == 4);
    if (column != nullptr && column->children().size() == 4) {
      auto* pinnedButton = dynamic_cast<Button*>(column->children()[0].get());
      auto* bogusButton = dynamic_cast<Button*>(column->children()[1].get());
      auto* numericButton = dynamic_cast<Button*>(column->children()[2].get());
      auto* plainButton = dynamic_cast<Button*>(column->children()[3].get());
      TEST_CHECK(pinnedButton != nullptr && pinnedButton->minHeight() == 50.0F && pinnedButton->maxHeight() == 50.0F);
      TEST_CHECK(
          bogusButton != nullptr && plainButton != nullptr && bogusButton->minHeight() == plainButton->minHeight()
      );
      TEST_CHECK(
          numericButton != nullptr && plainButton != nullptr && numericButton->minHeight() == plainButton->minHeight()
      );
    }
  }

  // Drag-and-drop controls are panel-only. With the capability disabled both
  // wrappers (and their subtrees) are skipped; enabling it builds the same tree.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;

    ui::UiTreeNode tree = makeNode("column");
    ui::UiTreeNode source = makeDragSource();
    source.children.push_back(makeLabel("grip"));
    ui::UiTreeNode zone = makeDropZone();
    zone.children.push_back(makeLabel("target"));
    tree.children.push_back(std::move(source));
    tree.children.push_back(std::move(zone));

    reconciler.reconcile(host, tree, renderer);
    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    TEST_CHECK(column != nullptr);
    TEST_CHECK(column != nullptr && column->children().empty());

    reconciler.setDragDropEnabled(true);
    reconciler.reconcile(host, tree, renderer);
    TEST_CHECK(column != nullptr && column->children().size() == 2);
    if (column != nullptr && column->children().size() == 2) {
      TEST_CHECK(dynamic_cast<DragSource*>(column->children()[0].get()) != nullptr);
      TEST_CHECK(dynamic_cast<DropZone*>(column->children()[1].get()) != nullptr);
    }
  }

  // Required DnD props are strict on every reconciliation. Invalid props disable
  // and clear a retained keyed control rather than preserving its previous data.
  // An explicitly empty string-array accepts list remains valid and accepts nothing.
  {
    ui::UiTreeReconciler reconciler;
    reconciler.setDragDropEnabled(true);
    Flex host;

    ui::UiTreeNode validSource = makeDragSource("source", "keybind", "bind:original");
    validSource.props.emplace("tooltip", std::string("Drag keybind"));
    ui::UiTreeNode validZone = makeDropZone("zone", {"keybind", "todo"}, "category:work", "onDropItem");
    validZone.props.emplace("direction", std::string("row"));
    validZone.props.emplace("radius", 8.0);

    ui::UiTreeNode tree = makeNode("row");
    tree.children.push_back(validSource);
    tree.children.push_back(validZone);
    reconciler.reconcile(host, tree, renderer);

    auto* row = dynamic_cast<Flex*>(host.children().front().get());
    auto* source = row != nullptr ? dynamic_cast<DragSource*>(row->children()[0].get()) : nullptr;
    auto* zone = row != nullptr ? dynamic_cast<DropZone*>(row->children()[1].get()) : nullptr;
    TEST_CHECK(source != nullptr && source->enabled());
    TEST_CHECK(source != nullptr && source->dragType() == "keybind" && source->payload() == "bind:original");
    TEST_CHECK(source != nullptr && source->inputArea() != nullptr && source->inputArea()->hasTooltip());
    TEST_CHECK(zone != nullptr && zone->enabled() && zone->accepts("keybind") && zone->accepts("todo"));
    TEST_CHECK(
        zone != nullptr
        && zone->value() == "category:work"
        && zone->onDrop() == "onDropItem"
        && zone->direction() == FlexDirection::Horizontal
    );
    const float previousCornerScale = Style::cornerRadiusScale();
    Style::setCornerRadiusScale(1.5F);
    reconciler.reconcile(host, tree, renderer);
    zone->setDragOver(true);
    const auto background = std::ranges::find_if(zone->children(), [](const auto& child) {
      return dynamic_cast<const RectNode*>(child.get()) != nullptr;
    });
    const auto* rect =
        background != zone->children().end() ? dynamic_cast<const RectNode*>(background->get()) : nullptr;
    TEST_CHECK(rect != nullptr && rect->style().radius == Style::scaledRadius(8.0F));
    zone->setDragOver(false);
    Style::setCornerRadiusScale(previousCornerScale);
    reconciler.reconcile(host, tree, renderer);

    Node* sourceBefore = source;
    Node* zoneBefore = zone;

    const auto assertInvalidSource = [&](ui::UiTreeNode invalid, const char* message) {
      tree.children[0] = std::move(invalid);
      reconciler.reconcile(host, tree, renderer);
      auto* current = row != nullptr ? dynamic_cast<DragSource*>(row->children()[0].get()) : nullptr;
      const bool invalidated = current == sourceBefore
          && current != nullptr
          && !current->enabled()
          && current->dragType().empty()
          && current->payload().empty();
      TEST_CHECK(invalidated);
      tree.children[0] = validSource;
      reconciler.reconcile(host, tree, renderer);
    };

    ui::UiTreeNode invalid = validSource;
    invalid.props.erase("dragType");
    assertInvalidSource(std::move(invalid), "missing source dragType clears retained contract");
    invalid = validSource;
    invalid.props["dragType"] = true;
    assertInvalidSource(std::move(invalid), "mistyped source dragType clears retained contract");
    invalid = validSource;
    invalid.props["dragType"] = std::string{};
    assertInvalidSource(std::move(invalid), "empty source dragType clears retained contract");
    invalid = validSource;
    invalid.props["dragType"] = std::string(257, 't');
    assertInvalidSource(std::move(invalid), "over-limit source dragType clears retained contract");
    invalid = validSource;
    invalid.props.erase("payload");
    assertInvalidSource(std::move(invalid), "missing source payload clears retained contract");
    invalid = validSource;
    invalid.props["payload"] = 1.0;
    assertInvalidSource(std::move(invalid), "mistyped source payload clears retained contract");
    invalid = validSource;
    invalid.props["payload"] = std::string{};
    assertInvalidSource(std::move(invalid), "empty source payload clears retained contract");
    invalid = validSource;
    invalid.props["payload"] = std::string(16 * 1024 + 1, 'p');
    assertInvalidSource(std::move(invalid), "over-limit source payload clears retained contract");
    invalid = validSource;
    invalid.props["enabled"] = std::string("yes");
    assertInvalidSource(std::move(invalid), "mistyped source enabled clears retained contract");

    const auto assertInvalidZone = [&](ui::UiTreeNode invalidZone, const char* message) {
      tree.children[1] = std::move(invalidZone);
      reconciler.reconcile(host, tree, renderer);
      auto* current = row != nullptr ? dynamic_cast<DropZone*>(row->children()[1].get()) : nullptr;
      const bool invalidated = current == zoneBefore
          && current != nullptr
          && !current->enabled()
          && !current->accepts("keybind")
          && current->value().empty()
          && current->onDrop().empty();
      TEST_CHECK(invalidated);
      tree.children[1] = validZone;
      reconciler.reconcile(host, tree, renderer);
    };

    invalid = validZone;
    invalid.props.erase("value");
    assertInvalidZone(std::move(invalid), "missing zone value clears retained contract");
    invalid = validZone;
    invalid.props["value"] = false;
    assertInvalidZone(std::move(invalid), "mistyped zone value clears retained contract");
    invalid = validZone;
    invalid.props["value"] = std::string{};
    assertInvalidZone(std::move(invalid), "empty zone value clears retained contract");
    invalid = validZone;
    invalid.props["value"] = std::string(257, 'v');
    assertInvalidZone(std::move(invalid), "over-limit zone value clears retained contract");
    invalid = validZone;
    invalid.props.erase("onDrop");
    assertInvalidZone(std::move(invalid), "missing zone onDrop clears retained contract");
    invalid = validZone;
    invalid.props["onDrop"] = 2.0;
    assertInvalidZone(std::move(invalid), "mistyped zone onDrop clears retained contract");
    invalid = validZone;
    invalid.props["onDrop"] = std::string{};
    assertInvalidZone(std::move(invalid), "empty zone onDrop clears retained contract");
    invalid = validZone;
    invalid.props["onDrop"] = std::string(257, 'c');
    assertInvalidZone(std::move(invalid), "over-limit zone onDrop clears retained contract");
    invalid = validZone;
    invalid.props.erase("accepts");
    assertInvalidZone(std::move(invalid), "missing zone accepts clears retained contract");
    invalid = validZone;
    invalid.props["accepts"] = std::vector<double>{};
    assertInvalidZone(std::move(invalid), "mistyped zone accepts clears retained contract");
    invalid = validZone;
    invalid.props["accepts"] = std::vector<std::string>(17, "keybind");
    assertInvalidZone(std::move(invalid), "oversized zone accepts clears retained contract");
    invalid = validZone;
    invalid.props["accepts"] = std::vector<std::string>{"keybind", ""};
    assertInvalidZone(std::move(invalid), "empty zone accepts entry clears retained contract");
    invalid = validZone;
    invalid.props["accepts"] = std::vector<std::string>{std::string(257, 'a')};
    assertInvalidZone(std::move(invalid), "over-limit zone accepts entry clears retained contract");
    invalid = validZone;
    invalid.props["enabled"] = std::string("yes");
    assertInvalidZone(std::move(invalid), "mistyped zone enabled clears retained contract");

    ui::UiTreeNode emptyAccepts = validZone;
    emptyAccepts.props["accepts"] = std::vector<std::string>{};
    tree.children[1] = std::move(emptyAccepts);
    reconciler.reconcile(host, tree, renderer);
    zone = row != nullptr ? dynamic_cast<DropZone*>(row->children()[1].get()) : nullptr;
    TEST_CHECK(zone == zoneBefore && zone != nullptr && zone->enabled());
    TEST_CHECK(zone != nullptr && !zone->accepts("keybind"));

    tree.children[0] = validSource;
    tree.children[0].props["payload"] = std::string("bind:updated");
    tree.children[1] = validZone;
    tree.children[1].props["value"] = std::string("category:updated");
    reconciler.reconcile(host, tree, renderer);
    source = row != nullptr ? dynamic_cast<DragSource*>(row->children()[0].get()) : nullptr;
    zone = row != nullptr ? dynamic_cast<DropZone*>(row->children()[1].get()) : nullptr;
    TEST_CHECK(source == sourceBefore && zone == zoneBefore);
    TEST_CHECK(
        source != nullptr
        && source->payload() == "bind:updated"
        && zone != nullptr
        && zone->value() == "category:updated"
    );
  }

  // The retained controls drive the full drag lifecycle: threshold arming,
  // accepted/rejected hit testing, callback payloads, and pre-callback cleanup.
  {
    ui::UiTreeReconciler reconciler;
    reconciler.setDragDropEnabled(true);
    Flex host;
    std::vector<ui::UiTreeReconciler::ControlCallback> callbacks;
    bool callbackSawCleanState = false;
    DragSource* source = nullptr;
    DropZone* accepted = nullptr;
    DropZone* rejected = nullptr;
    DragDropController* controller = nullptr;
    reconciler.setCallbackSink([&](const ui::UiTreeReconciler::ControlCallback& callback) {
      callbackSawCleanState = controller != nullptr
          && controller->state() == DragDropController::State::Idle
          && controller->activeSource() == nullptr
          && controller->currentTarget() == nullptr
          && source != nullptr
          && !source->dragging()
          && accepted != nullptr
          && !accepted->dragOver()
          && rejected != nullptr
          && !rejected->dragOver();
      callbacks.push_back(callback);
    });

    ui::UiTreeNode tree = makeNode("row");
    tree.props.emplace("gap", 20.0);
    tree.props.emplace("align", std::string("start"));
    tree.children.push_back(makeDragSource("source", "keybind", "bind:42"));
    tree.children.back().props.emplace("tooltip", std::string("Move keybind"));
    tree.children.push_back(makeDropZone("accepted", {"keybind"}, "category:media", "onDropKeybind"));
    tree.children.push_back(makeDropZone("rejected", {"todo"}, "category:todo", "onDropTodo"));
    reconciler.reconcile(host, tree, renderer);

    auto* row = dynamic_cast<Flex*>(host.children().front().get());
    source = row != nullptr ? dynamic_cast<DragSource*>(row->children()[0].get()) : nullptr;
    accepted = row != nullptr ? dynamic_cast<DropZone*>(row->children()[1].get()) : nullptr;
    rejected = row != nullptr ? dynamic_cast<DropZone*>(row->children()[2].get()) : nullptr;
    controller = source != nullptr ? source->controller() : nullptr;
    layoutDragTree(host, source, renderer);
    TEST_CHECK(source != nullptr && accepted != nullptr && rejected != nullptr && controller != nullptr);

    if (source != nullptr && source->inputArea() != nullptr && controller != nullptr) {
      InputArea* area = source->inputArea();
      TEST_CHECK(
          area->width() == source->width()
          && area->height() == source->height()
          && area->width() > 0.0F
          && area->height() > 0.0F
      );

      area->dispatchPress(2.0F, 2.0F, BTN_LEFT, true);
      TEST_CHECK(controller->state() == DragDropController::State::Armed);
      area->dispatchMotion(2.0F + Style::dragStartThreshold - 0.5F, 2.0F);
      TEST_CHECK(controller->state() == DragDropController::State::Armed);
      TEST_CHECK(!source->dragging() && callbacks.empty());
      area->dispatchPress(2.0F + Style::dragStartThreshold - 0.5F, 2.0F, BTN_LEFT, false);
      TEST_CHECK(controller->state() == DragDropController::State::Idle);
      TEST_CHECK(callbacks.empty());

      float acceptedX = 0.0F;
      float acceptedY = 0.0F;
      sourceLocalPointFor(*source, *accepted, acceptedX, acceptedY);
      area->dispatchPress(2.0F, 2.0F, BTN_LEFT, true);
      area->dispatchMotion(acceptedX, acceptedY);
      TEST_CHECK(controller->state() == DragDropController::State::Dragging);
      TEST_CHECK(source->dragging());
      TEST_CHECK(!area->hasTooltip());
      TEST_CHECK(controller->currentTarget() == accepted && accepted->dragOver());
      area->dispatchPress(acceptedX, acceptedY, BTN_LEFT, false);
      TEST_CHECK(area->hasTooltip());
      TEST_CHECK(callbacks.size() == 1);
      if (callbacks.size() == 1) {
        TEST_CHECK(callbacks[0].fn == "onDropKeybind");
        TEST_CHECK(callbacks[0].arg1 == "bind:42");
        TEST_CHECK(callbacks[0].arg2 == "category:media");
        TEST_CHECK(!callbacks[0].coalesce);
      }
      TEST_CHECK(callbackSawCleanState);

      callbacks.clear();
      callbackSawCleanState = false;
      float rejectedX = 0.0F;
      float rejectedY = 0.0F;
      sourceLocalPointFor(*source, *rejected, rejectedX, rejectedY);
      area->dispatchPress(2.0F, 2.0F, BTN_LEFT, true);
      area->dispatchMotion(rejectedX, rejectedY);
      TEST_CHECK(controller->state() == DragDropController::State::Dragging);
      TEST_CHECK(controller->currentTarget() == nullptr && !rejected->dragOver());
      area->dispatchPress(rejectedX, rejectedY, BTN_LEFT, false);
      TEST_CHECK(callbacks.empty());
      TEST_CHECK(controller->state() == DragDropController::State::Idle && !source->dragging());
    }
  }

  // hitSlop expands only drag targeting, not layout. A pointer can therefore
  // select a 3px insertion marker from the adjacent row without adding visible
  // whitespace or changing ordinary input hit testing.
  {
    ui::UiTreeReconciler reconciler;
    reconciler.setDragDropEnabled(true);
    Flex host;
    int callbackCount = 0;
    reconciler.setCallbackSink([&](const ui::UiTreeReconciler::ControlCallback&) { ++callbackCount; });

    ui::UiTreeNode insertion = makeDropZone("insertion", {"keybind"}, "before:2", "onInsert");
    insertion.props["height"] = 3.0;
    insertion.props["hitSlop"] = 14.0;
    insertion.props["radius"] = 9.0;
    ui::UiTreeNode followingRow = makeNode("row");
    followingRow.props.emplace("width", 70.0);
    followingRow.props.emplace("height", 30.0);

    ui::UiTreeNode tree = makeDropZone("category", {"keybind"}, "category", "onCategory");
    tree.props["direction"] = std::string("column");
    tree.props["width"] = 100.0;
    tree.props["height"] = 100.0;
    tree.props.emplace("align", std::string("start"));
    tree.children.push_back(makeDragSource());
    tree.children.push_back(std::move(insertion));
    tree.children.push_back(std::move(followingRow));
    reconciler.reconcile(host, tree, renderer);
    host.setSize(100.0F, 100.0F);
    host.layout(renderer);

    auto* column = dynamic_cast<DropZone*>(host.children().front().get());
    auto* source = column != nullptr ? dynamic_cast<DragSource*>(column->children()[0].get()) : nullptr;
    auto* zone = column != nullptr ? dynamic_cast<DropZone*>(column->children()[1].get()) : nullptr;
    auto* controller = source != nullptr ? source->controller() : nullptr;
    const RectNode* zoneBackground = nullptr;
    if (zone != nullptr) {
      for (const auto& child : zone->children()) {
        if (auto* rect = dynamic_cast<RectNode*>(child.get())) {
          zoneBackground = rect;
          break;
        }
      }
    }
    const float expectedRadius = Style::scaledRadius(9.0F, 1.0F);
    TEST_CHECK(
        source != nullptr
        && zone != nullptr
        && controller != nullptr
        && zone->height() == 3.0F
        && zone->hitSlop() == 14.0F
    );
    TEST_CHECK(zoneBackground != nullptr && zoneBackground->style().radius == Radii(expectedRadius));

    if (source != nullptr && zone != nullptr && controller != nullptr && source->inputArea() != nullptr) {
      float localX = 0.0F;
      float localY = 0.0F;
      sourceLocalPointAt(*source, *zone, zone->width() - 2.0F, -10.0F, localX, localY);
      source->inputArea()->dispatchPress(2.0F, 2.0F, BTN_LEFT, true);
      source->inputArea()->dispatchMotion(localX, localY);
      TEST_CHECK(controller->currentTarget() == zone && zone->dragOver());
      source->inputArea()->dispatchPress(localX, localY, BTN_LEFT, false);
      TEST_CHECK(callbackCount == 1);
      TEST_CHECK(zoneBackground != nullptr && zoneBackground->style().radius == Radii(expectedRadius));
    }
  }

  // Overlapping proximity zones turn a vertical list into a continuous
  // insertion surface. Crossing the physical midpoint of a row transfers the
  // single full-height placeholder to the next boundary; there is never a
  // frame where both boundaries are collapsed.
  {
    ui::UiTreeReconciler reconciler;
    reconciler.setDragDropEnabled(true);
    Node overlay;
    overlay.setSize(200.0F, 200.0F);
    overlay.setHitTestVisible(false);
    reconciler.setDragDropOverlayRoot(&overlay);
    Flex host;

    ui::UiTreeNode sourceRow = makeNode("row");
    sourceRow.key = "lifted-row";
    sourceRow.props.emplace("width", 70.0);
    sourceRow.props.emplace("height", 30.0);
    ui::UiTreeNode sourceNode = makeDragSource("continuous-source", "keybind", "bind:continuous");
    sourceNode.props.emplace("previewAncestor", 1.0);
    sourceNode.props.emplace("liftFromLayout", true);
    sourceRow.children.push_back(std::move(sourceNode));

    auto insertionNode = [](std::string key, std::string value) {
      ui::UiTreeNode zone = makeDropZone(std::move(key), {"keybind"}, std::move(value), "onContinuousDrop");
      zone.props["height"] = 3.0;
      zone.props["expandOnDrag"] = true;
      zone.props["hitSlop"] = 64.0;
      return zone;
    };
    ui::UiTreeNode middleRow = makeNode("row");
    middleRow.props.emplace("width", 70.0);
    middleRow.props.emplace("height", 30.0);
    ui::UiTreeNode lastRow = middleRow;

    ui::UiTreeNode tree = makeDropZone("continuous-category", {"keybind"}, "category", "onCategory");
    tree.props["direction"] = std::string("column");
    tree.props["width"] = 100.0;
    tree.props["height"] = 160.0;
    tree.props.emplace("align", std::string("start"));
    tree.children.push_back(std::move(sourceRow));
    tree.children.push_back(insertionNode("gap-before", "before:middle"));
    tree.children.push_back(std::move(middleRow));
    tree.children.push_back(insertionNode("gap-after", "after:middle"));
    tree.children.push_back(std::move(lastRow));
    reconciler.reconcile(host, tree, renderer);
    host.setSize(160.0F, 200.0F);
    host.layout(renderer);

    auto* category = dynamic_cast<DropZone*>(host.children().front().get());
    auto* liftedRow = category != nullptr ? dynamic_cast<Flex*>(category->children()[0].get()) : nullptr;
    auto* source = liftedRow != nullptr ? dynamic_cast<DragSource*>(liftedRow->children()[0].get()) : nullptr;
    auto* before = category != nullptr ? dynamic_cast<DropZone*>(category->children()[1].get()) : nullptr;
    auto* middle = category != nullptr ? dynamic_cast<Flex*>(category->children()[2].get()) : nullptr;
    auto* after = category != nullptr ? dynamic_cast<DropZone*>(category->children()[3].get()) : nullptr;
    auto* controller = source != nullptr ? source->controller() : nullptr;
    TEST_CHECK(
        source != nullptr && before != nullptr && middle != nullptr && after != nullptr && controller != nullptr
    );

    if (source != nullptr
        && before != nullptr
        && middle != nullptr
        && after != nullptr
        && controller != nullptr
        && source->inputArea() != nullptr) {
      float localX = 0.0F;
      float localY = 0.0F;
      sourceLocalPointAt(*source, *middle, middle->width() * 0.5F, middle->height() * 0.25F, localX, localY);
      source->inputArea()->dispatchPress(2.0F, 2.0F, BTN_LEFT, true);
      source->inputArea()->dispatchMotion(localX, localY);
      host.layout(renderer);
      TEST_CHECK(
          controller->currentTarget() == before
          && before->minHeight() == liftedRow->height()
          && after->minHeight() == 3.0F
      );

      sourceLocalPointAt(*source, *middle, middle->width() * 0.5F, middle->height() * 0.75F, localX, localY);
      source->inputArea()->dispatchMotion(localX, localY);
      TEST_CHECK(
          controller->currentTarget() == after
          && before->minHeight() == 3.0F
          && after->minHeight() == liftedRow->height()
      );
      source->inputArea()->dispatchPress(localX, localY, BTN_LEFT, false);
    }
  }

  // A bounded previewAncestor paints the selected ancestor into the dedicated
  // overlay only after the drag threshold. liftFromLayout removes the retained
  // row from layout while preserving it as the proxy source, then restores it
  // before the drop callback returns.
  {
    ui::UiTreeReconciler reconciler;
    reconciler.setDragDropEnabled(true);
    Node overlay;
    overlay.setSize(400.0F, 160.0F);
    overlay.setHitTestVisible(false);
    reconciler.setDragDropOverlayRoot(&overlay);
    Flex host;

    ui::UiTreeNode previewRow = makeNode("row");
    previewRow.key = "preview-row";
    previewRow.props.emplace("width", 140.0);
    previewRow.props.emplace("height", 30.0);
    ui::UiTreeNode sourceNode = makeDragSource("preview-source", "keybind", "bind:preview");
    sourceNode.props.emplace("previewAncestor", 1.0);
    sourceNode.props.emplace("liftFromLayout", true);
    previewRow.children.push_back(std::move(sourceNode));
    previewRow.children.push_back(makeLabel("shortcut row"));

    ui::UiTreeNode tree = makeNode("row");
    tree.props.emplace("gap", 30.0);
    tree.children.push_back(std::move(previewRow));
    ui::UiTreeNode previewZone = makeDropZone("preview-zone", {"keybind"}, "target", "onPreviewDrop");
    previewZone.props["height"] = 3.0;
    previewZone.props.emplace("expandOnDrag", true);
    tree.children.push_back(std::move(previewZone));
    reconciler.reconcile(host, tree, renderer);
    host.setSize(400.0F, 160.0F);
    host.layout(renderer);

    auto* rootRow = dynamic_cast<Flex*>(host.children().front().get());
    auto* row = rootRow != nullptr ? dynamic_cast<Flex*>(rootRow->children()[0].get()) : nullptr;
    auto* source = row != nullptr ? dynamic_cast<DragSource*>(row->children()[0].get()) : nullptr;
    auto* zone = rootRow != nullptr ? dynamic_cast<DropZone*>(rootRow->children()[1].get()) : nullptr;
    auto* controller = source != nullptr ? source->controller() : nullptr;
    TEST_CHECK(row != nullptr && source != nullptr && zone != nullptr && controller != nullptr);

    if (row != nullptr
        && source != nullptr
        && zone != nullptr
        && controller != nullptr
        && source->inputArea() != nullptr) {
      float localX = 0.0F;
      float localY = 0.0F;
      sourceLocalPointFor(*source, *zone, localX, localY);
      const float originalOpacity = row->opacity();
      source->inputArea()->dispatchPress(2.0F, 2.0F, BTN_LEFT, true);
      source->inputArea()->dispatchMotion(2.0F + Style::dragStartThreshold - 0.5F, 2.0F);
      TEST_CHECK(overlay.children().empty());

      source->inputArea()->dispatchMotion(localX, localY);
      auto* proxy =
          overlay.children().empty() ? nullptr : dynamic_cast<RenderProxyNode*>(overlay.children().front().get());
      TEST_CHECK(
          proxy != nullptr && proxy->source() == row && controller->state() == DragDropController::State::Dragging
      );
      TEST_CHECK(row->opacity() == 0.0F && !row->participatesInLayout());
      TEST_CHECK(zone->minHeight() == row->height() && zone->maxHeight() == row->height());
      TEST_CHECK(
          Node::hitTest(&overlay, proxy != nullptr ? proxy->x() : 0.0F, proxy != nullptr ? proxy->y() : 0.0F) == nullptr
      );

      const auto previewBounds = [proxy] {
        float left = 0.0F;
        float top = 0.0F;
        float right = 0.0F;
        float bottom = 0.0F;
        Node::transformedBounds(proxy, left, top, right, bottom);
        return LayoutRect{.x = left, .y = top, .width = right - left, .height = bottom - top};
      };

      source->inputArea()->dispatchMotion(-100.0F, -100.0F);
      auto bounds = previewBounds();
      TEST_CHECK(bounds.x >= -0.001F && bounds.y >= -0.001F);

      const float leftEdgeX = proxy->x();
      const float topEdgeY = proxy->y();
      source->inputArea()->dispatchMotion(-100.0F, 80.0F);
      TEST_CHECK(proxy->x() == leftEdgeX && proxy->y() > topEdgeY);

      source->inputArea()->dispatchMotion(overlay.width() + 100.0F, overlay.height() + 100.0F);
      bounds = previewBounds();
      TEST_CHECK(
          bounds.x + bounds.width <= overlay.width() + 0.001F && bounds.y + bounds.height <= overlay.height() + 0.001F
      );

      const float rightEdgeX = proxy->x();
      const float bottomEdgeY = proxy->y();
      source->inputArea()->dispatchMotion(80.0F, overlay.height() + 100.0F);
      TEST_CHECK(proxy->x() < rightEdgeX && proxy->y() == bottomEdgeY);

      // A preview larger than the overlay cannot fit inside it. It covers the
      // overlay instead, and keeps tracking the pointer within that range.
      overlay.setSize(60.0F, 20.0F);
      source->inputArea()->dispatchMotion(0.0F, 0.0F);
      bounds = previewBounds();
      const float coveringX = proxy->x();
      TEST_CHECK(
          bounds.x <= 0.001F
          && bounds.y <= 0.001F
          && bounds.x + bounds.width >= overlay.width() - 0.001F
          && bounds.y + bounds.height >= overlay.height() - 0.001F
      );

      source->inputArea()->dispatchMotion(-30.0F, 0.0F);
      bounds = previewBounds();
      TEST_CHECK(proxy->x() < coveringX && bounds.x + bounds.width >= overlay.width() - 0.001F);
      overlay.setSize(400.0F, 160.0F);

      source->inputArea()->dispatchPress(localX, localY, BTN_LEFT, false);
      TEST_CHECK(overlay.children().empty());
      TEST_CHECK(row->opacity() == originalOpacity && row->participatesInLayout());
      TEST_CHECK(zone->minHeight() == 3.0F && zone->maxHeight() == 3.0F);
    }
  }

  // previewAncestor may request more levels than exist on the content branch.
  // Clamp before the common panel root because that root also owns the overlay;
  // using it as a proxy source would make the renderer encounter the proxy
  // recursively while painting its own source.
  {
    ui::UiTreeReconciler reconciler;
    reconciler.setDragDropEnabled(true);

    Node panelRoot;
    panelRoot.setSize(400.0F, 160.0F);
    auto content = std::make_unique<Flex>();
    auto* contentHost = static_cast<Flex*>(panelRoot.addChild(std::move(content)));
    contentHost->setSize(400.0F, 160.0F);
    auto overlay = std::make_unique<Node>();
    overlay->setSize(400.0F, 160.0F);
    overlay->setHitTestVisible(false);
    auto* overlayRoot = panelRoot.addChild(std::move(overlay));
    reconciler.setDragDropOverlayRoot(overlayRoot);

    ui::UiTreeNode sourceNode = makeDragSource("bounded-source", "keybind", "bind:bounded");
    sourceNode.props["previewAncestor"] = 8.0;
    ui::UiTreeNode tree = makeNode("row");
    tree.children.push_back(std::move(sourceNode));
    reconciler.reconcile(*contentHost, tree, renderer);
    contentHost->layout(renderer);

    auto* row = contentHost->children().empty() ? nullptr : dynamic_cast<Flex*>(contentHost->children().front().get());
    auto* source =
        row == nullptr || row->children().empty() ? nullptr : dynamic_cast<DragSource*>(row->children().front().get());
    auto* controller = source != nullptr ? source->controller() : nullptr;
    TEST_CHECK(source != nullptr && controller != nullptr);

    if (source != nullptr && controller != nullptr && source->inputArea() != nullptr) {
      source->inputArea()->dispatchPress(2.0F, 2.0F, BTN_LEFT, true);
      source->inputArea()->dispatchMotion(2.0F + Style::dragStartThreshold + 1.0F, 2.0F);
      auto* proxy = overlayRoot->children().empty()
          ? nullptr
          : dynamic_cast<RenderProxyNode*>(overlayRoot->children().front().get());
      TEST_CHECK(proxy != nullptr && proxy->source() == contentHost && proxy->source() != &panelRoot);
      bool proxySourceContainsOverlay = false;
      for (const Node* current = overlayRoot; current != nullptr; current = current->parent()) {
        if (current == proxy->source()) {
          proxySourceContainsOverlay = true;
          break;
        }
      }
      TEST_CHECK(!proxySourceContainsOverlay);
      controller->cancel();
      TEST_CHECK(overlayRoot->children().empty());
    }
  }

  // Ancestor walking selects the deepest accepting nested zone. Empty space
  // between nested zones belongs to the accepting outer container instead.
  {
    ui::UiTreeReconciler reconciler;
    reconciler.setDragDropEnabled(true);
    Flex host;
    std::vector<std::string> targets;
    reconciler.setCallbackSink([&](const ui::UiTreeReconciler::ControlCallback& callback) {
      targets.push_back(callback.arg2);
    });

    ui::UiTreeNode outer = makeDropZone("outer", {"keybind"}, "outer", "onNestedDrop");
    outer.props["width"] = 160.0;
    outer.props["height"] = 140.0;
    outer.props.emplace("padding", 10.0);
    outer.props.emplace("gap", 20.0);
    outer.children.push_back(makeDropZone("inner-a", {"keybind"}, "inner-a", "onNestedDrop"));
    outer.children.back().props["height"] = 30.0;
    outer.children.push_back(makeDropZone("inner-b", {"keybind"}, "inner-b", "onNestedDrop"));
    outer.children.back().props["height"] = 30.0;

    ui::UiTreeNode tree = makeNode("row");
    tree.props.emplace("gap", 20.0);
    tree.props.emplace("align", std::string("start"));
    tree.children.push_back(makeDragSource());
    tree.children.push_back(std::move(outer));
    reconciler.reconcile(host, tree, renderer);

    auto* row = dynamic_cast<Flex*>(host.children().front().get());
    auto* source = row != nullptr ? dynamic_cast<DragSource*>(row->children()[0].get()) : nullptr;
    auto* outerZone = row != nullptr ? dynamic_cast<DropZone*>(row->children()[1].get()) : nullptr;
    auto* innerA = outerZone != nullptr ? dynamic_cast<DropZone*>(outerZone->children()[0].get()) : nullptr;
    auto* innerB = outerZone != nullptr ? dynamic_cast<DropZone*>(outerZone->children()[1].get()) : nullptr;
    auto* controller = source != nullptr ? source->controller() : nullptr;
    layoutDragTree(host, source, renderer);
    TEST_CHECK(
        source != nullptr && outerZone != nullptr && innerA != nullptr && innerB != nullptr && controller != nullptr
    );

    if (source != nullptr
        && outerZone != nullptr
        && innerA != nullptr
        && innerB != nullptr
        && controller != nullptr
        && source->inputArea() != nullptr) {
      InputArea* area = source->inputArea();
      float localX = 0.0F;
      float localY = 0.0F;
      sourceLocalPointFor(*source, *innerA, localX, localY);
      area->dispatchPress(2.0F, 2.0F, BTN_LEFT, true);
      area->dispatchMotion(localX, localY);
      TEST_CHECK(controller->currentTarget() == innerA && innerA->dragOver() && !outerZone->dragOver());
      area->dispatchPress(localX, localY, BTN_LEFT, false);
      TEST_CHECK(targets.size() == 1 && targets.back() == "inner-a");

      const float gapTop = innerA->y() + innerA->height();
      const float gapBottom = innerB->y();
      TEST_CHECK(gapBottom > gapTop);
      sourceLocalPointAt(*source, *outerZone, outerZone->width() * 0.5F, (gapTop + gapBottom) * 0.5F, localX, localY);
      area->dispatchPress(2.0F, 2.0F, BTN_LEFT, true);
      area->dispatchMotion(localX, localY);
      TEST_CHECK(
          controller->currentTarget() == outerZone
          && outerZone->dragOver()
          && !innerA->dragOver()
          && !innerB->dragOver()
      );
      area->dispatchPress(localX, localY, BTN_LEFT, false);
      TEST_CHECK(targets.size() == 2 && targets.back() == "outer");
    }
  }

  // Releases outside every zone or over a disabled zone cancel cleanly and do
  // not dispatch callbacks.
  {
    ui::UiTreeReconciler reconciler;
    reconciler.setDragDropEnabled(true);
    Flex host;
    int callbackCount = 0;
    reconciler.setCallbackSink([&](const ui::UiTreeReconciler::ControlCallback&) { ++callbackCount; });

    ui::UiTreeNode disabled = makeDropZone("disabled", {"keybind"}, "disabled", "onDisabledDrop");
    disabled.props.emplace("enabled", false);
    ui::UiTreeNode tree = makeNode("row");
    tree.props.emplace("gap", 20.0);
    tree.children.push_back(makeDragSource());
    tree.children.push_back(std::move(disabled));
    reconciler.reconcile(host, tree, renderer);

    auto* row = dynamic_cast<Flex*>(host.children().front().get());
    auto* source = row != nullptr ? dynamic_cast<DragSource*>(row->children()[0].get()) : nullptr;
    auto* disabledZone = row != nullptr ? dynamic_cast<DropZone*>(row->children()[1].get()) : nullptr;
    auto* controller = source != nullptr ? source->controller() : nullptr;
    layoutDragTree(host, source, renderer);

    if (source != nullptr && disabledZone != nullptr && controller != nullptr && source->inputArea() != nullptr) {
      InputArea* area = source->inputArea();
      float localX = 0.0F;
      float localY = 0.0F;
      sourceLocalPointFor(*source, *disabledZone, localX, localY);
      area->dispatchPress(2.0F, 2.0F, BTN_LEFT, true);
      area->dispatchMotion(localX, localY);
      TEST_CHECK(
          controller->state() == DragDropController::State::Dragging
          && controller->currentTarget() == nullptr
          && !disabledZone->dragOver()
      );
      area->dispatchPress(localX, localY, BTN_LEFT, false);
      TEST_CHECK(callbackCount == 0);

      sourceLocalPointAt(*source, host, host.width() - 2.0F, host.height() - 2.0F, localX, localY);
      area->dispatchPress(2.0F, 2.0F, BTN_LEFT, true);
      area->dispatchMotion(localX, localY);
      TEST_CHECK(controller->state() == DragDropController::State::Dragging && controller->currentTarget() == nullptr);
      area->dispatchPress(localX, localY, BTN_LEFT, false);
      TEST_CHECK(callbackCount == 0);
      TEST_CHECK(controller->state() == DragDropController::State::Idle && !source->dragging());
    }
  }

  // Scene hit testing ignores hidden zones and descendants outside a clipped
  // scroll viewport, while the visible portion of the same zone remains valid.
  {
    ui::UiTreeReconciler reconciler;
    reconciler.setDragDropEnabled(true);
    Flex host;
    int callbackCount = 0;
    reconciler.setCallbackSink([&](const ui::UiTreeReconciler::ControlCallback&) { ++callbackCount; });

    ui::UiTreeNode clippedZone = makeDropZone("clipped-zone", {"keybind"}, "clipped", "onClippedDrop");
    clippedZone.props["width"] = 80.0;
    clippedZone.props["height"] = 100.0;
    clippedZone.props["hitSlop"] = 12.0;
    ui::UiTreeNode scroll = makeNode("scroll");
    scroll.key = "viewport";
    scroll.props.emplace("width", 100.0);
    scroll.props.emplace("height", 40.0);
    scroll.children.push_back(clippedZone);

    ui::UiTreeNode tree = makeNode("row");
    tree.props.emplace("gap", 20.0);
    tree.props.emplace("align", std::string("start"));
    tree.children.push_back(makeDragSource());
    tree.children.push_back(std::move(scroll));
    reconciler.reconcile(host, tree, renderer);

    auto* row = dynamic_cast<Flex*>(host.children().front().get());
    auto* source = row != nullptr ? dynamic_cast<DragSource*>(row->children()[0].get()) : nullptr;
    auto* scrollView = row != nullptr ? dynamic_cast<ScrollView*>(row->children()[1].get()) : nullptr;
    auto* zone = scrollView != nullptr && !scrollView->content()->children().empty()
        ? dynamic_cast<DropZone*>(scrollView->content()->children()[0].get())
        : nullptr;
    auto* controller = source != nullptr ? source->controller() : nullptr;
    layoutDragTree(host, source, renderer);
    if (scrollView != nullptr) {
      scrollView->setSize(100.0F, 40.0F);
      scrollView->layout(renderer);
    }

    if (source != nullptr && zone != nullptr && controller != nullptr && source->inputArea() != nullptr) {
      InputArea* area = source->inputArea();
      float localX = 0.0F;
      float localY = 0.0F;
      sourceLocalPointAt(*source, *zone, 10.0F, 10.0F, localX, localY);
      area->dispatchPress(2.0F, 2.0F, BTN_LEFT, true);
      area->dispatchMotion(localX, localY);
      TEST_CHECK(controller->currentTarget() == zone);
      area->dispatchPress(localX, localY, BTN_LEFT, false);
      TEST_CHECK(callbackCount == 1);

      sourceLocalPointAt(*source, *zone, 10.0F, 80.0F, localX, localY);
      area->dispatchPress(2.0F, 2.0F, BTN_LEFT, true);
      area->dispatchMotion(localX, localY);
      TEST_CHECK(controller->currentTarget() == nullptr);
      area->dispatchPress(localX, localY, BTN_LEFT, false);
      TEST_CHECK(callbackCount == 1);

      tree.children[1].children[0].props.emplace("visible", false);
      reconciler.reconcile(host, tree, renderer);
      layoutDragTree(host, source, renderer);
      scrollView->setSize(100.0F, 40.0F);
      scrollView->layout(renderer);
      sourceLocalPointAt(*source, *zone, 10.0F, 10.0F, localX, localY);
      area->dispatchPress(2.0F, 2.0F, BTN_LEFT, true);
      area->dispatchMotion(localX, localY);
      TEST_CHECK(controller->currentTarget() == nullptr);
      area->dispatchPress(localX, localY, BTN_LEFT, false);
      TEST_CHECK(callbackCount == 1);
    }
  }

  // The drop state is cleared before the sink runs, so a sink may synchronously
  // replace and destroy the source subtree without a second callback or UAF.
  {
    ui::UiTreeReconciler reconciler;
    reconciler.setDragDropEnabled(true);
    Flex host;
    int callbackCount = 0;
    bool callbackSawIdle = false;
    bool rerenderChangedStructure = false;
    DragDropController* controller = nullptr;

    ui::UiTreeNode tree = makeNode("row");
    tree.props.emplace("gap", 20.0);
    tree.children.push_back(makeDragSource("source", "keybind", "sync:payload"));
    tree.children.push_back(makeDropZone("zone", {"keybind"}, "sync:target", "onSyncDrop"));
    reconciler.reconcile(host, tree, renderer);
    auto* row = dynamic_cast<Flex*>(host.children().front().get());
    auto* source = row != nullptr ? dynamic_cast<DragSource*>(row->children()[0].get()) : nullptr;
    auto* zone = row != nullptr ? dynamic_cast<DropZone*>(row->children()[1].get()) : nullptr;
    controller = source != nullptr ? source->controller() : nullptr;
    layoutDragTree(host, source, renderer);

    ui::UiTreeNode replacement = makeNode("column");
    replacement.key = "replacement";
    replacement.children.push_back(makeLabel("rerendered"));
    reconciler.setCallbackSink([&](const ui::UiTreeReconciler::ControlCallback& callback) {
      ++callbackCount;
      callbackSawIdle = callback.fn == "onSyncDrop"
          && callback.arg1 == "sync:payload"
          && callback.arg2 == "sync:target"
          && controller != nullptr
          && controller->state() == DragDropController::State::Idle
          && controller->activeSource() == nullptr
          && controller->currentTarget() == nullptr;
      rerenderChangedStructure = reconciler.reconcile(host, replacement, renderer);
    });

    if (source != nullptr && zone != nullptr && controller != nullptr && source->inputArea() != nullptr) {
      float localX = 0.0F;
      float localY = 0.0F;
      sourceLocalPointFor(*source, *zone, localX, localY);
      InputArea* area = source->inputArea();
      area->dispatchPress(2.0F, 2.0F, BTN_LEFT, true);
      area->dispatchMotion(localX, localY);
      area->dispatchPress(localX, localY, BTN_LEFT, false);

      TEST_CHECK(callbackCount == 1);
      TEST_CHECK(callbackSawIdle);
      TEST_CHECK(rerenderChangedStructure);
      auto* replacementColumn = host.children().empty() ? nullptr : dynamic_cast<Flex*>(host.children().front().get());
      TEST_CHECK(
          replacementColumn != nullptr
          && replacementColumn->children().size() == 1
          && dynamic_cast<Label*>(replacementColumn->children()[0].get()) != nullptr
      );
      TEST_CHECK(controller->state() == DragDropController::State::Idle);
    }
  }

  // Structural removal of a current target and reset() both cancel an active
  // drag, restore transient visuals, and never dispatch a drop callback.
  {
    ui::UiTreeReconciler reconciler;
    reconciler.setDragDropEnabled(true);
    Flex host;
    int callbackCount = 0;
    reconciler.setCallbackSink([&](const ui::UiTreeReconciler::ControlCallback&) { ++callbackCount; });

    ui::UiTreeNode tree = makeNode("row");
    tree.props.emplace("gap", 20.0);
    tree.children.push_back(makeDragSource());
    tree.children.push_back(makeDropZone());
    reconciler.reconcile(host, tree, renderer);
    auto* row = dynamic_cast<Flex*>(host.children().front().get());
    auto* source = row != nullptr ? dynamic_cast<DragSource*>(row->children()[0].get()) : nullptr;
    auto* zone = row != nullptr ? dynamic_cast<DropZone*>(row->children()[1].get()) : nullptr;
    auto* controller = source != nullptr ? source->controller() : nullptr;
    layoutDragTree(host, source, renderer);

    if (source != nullptr && zone != nullptr && controller != nullptr && source->inputArea() != nullptr) {
      float targetX = 0.0F;
      float targetY = 0.0F;
      sourceLocalPointFor(*source, *zone, targetX, targetY);
      source->inputArea()->dispatchPress(2.0F, 2.0F, BTN_LEFT, true);
      source->inputArea()->dispatchMotion(targetX, targetY);
      TEST_CHECK(controller->currentTarget() == zone && zone->dragOver());

      DragSource* sourceBefore = source;
      DropZone* zoneBefore = zone;

      tree.children[1].props["accepts"] = std::vector<double>{};
      reconciler.reconcile(host, tree, renderer);
      TEST_CHECK(
          controller->state() == DragDropController::State::Idle
          && !source->dragging()
          && !zone->dragOver()
          && !zone->enabled()
      );
      source->inputArea()->dispatchPress(targetX, targetY, BTN_LEFT, false);
      TEST_CHECK(callbackCount == 0);

      tree.children[1] = makeDropZone();
      reconciler.reconcile(host, tree, renderer);
      zone = row != nullptr ? dynamic_cast<DropZone*>(row->children()[1].get()) : nullptr;
      TEST_CHECK(zone == zoneBefore && zone != nullptr && zone->enabled());
      layoutDragTree(host, source, renderer);
      sourceLocalPointFor(*source, *zone, targetX, targetY);
      source->inputArea()->dispatchPress(2.0F, 2.0F, BTN_LEFT, true);
      source->inputArea()->dispatchMotion(targetX, targetY);

      tree.children[0].props.erase("payload");
      reconciler.reconcile(host, tree, renderer);
      TEST_CHECK(
          controller->state() == DragDropController::State::Idle
          && !source->dragging()
          && !zone->dragOver()
          && !source->enabled()
          && source->payload().empty()
      );
      source->inputArea()->dispatchPress(targetX, targetY, BTN_LEFT, false);
      TEST_CHECK(callbackCount == 0);

      tree.children[0] = makeDragSource();
      reconciler.reconcile(host, tree, renderer);
      source = row != nullptr ? dynamic_cast<DragSource*>(row->children()[0].get()) : nullptr;
      TEST_CHECK(source == sourceBefore && source != nullptr && source->enabled());
      layoutDragTree(host, source, renderer);
      sourceLocalPointFor(*source, *zone, targetX, targetY);
      source->inputArea()->dispatchPress(2.0F, 2.0F, BTN_LEFT, true);
      source->inputArea()->dispatchMotion(targetX, targetY);
      TEST_CHECK(controller->currentTarget() == zone && zone->dragOver());

      tree.children.erase(tree.children.begin() + 1);
      reconciler.reconcile(host, tree, renderer);
      source = row != nullptr ? dynamic_cast<DragSource*>(row->children()[0].get()) : nullptr;
      TEST_CHECK(source == sourceBefore);
      TEST_CHECK(
          controller->state() == DragDropController::State::Idle
          && controller->currentTarget() == nullptr
          && source != nullptr
          && !source->dragging()
      );
      if (source != nullptr && source->inputArea() != nullptr) {
        source->inputArea()->dispatchPress(targetX, targetY, BTN_LEFT, false);
      }
      TEST_CHECK(callbackCount == 0);
    }
  }

  {
    ui::UiTreeReconciler reconciler;
    reconciler.setDragDropEnabled(true);
    Flex host;
    int callbackCount = 0;
    reconciler.setCallbackSink([&](const ui::UiTreeReconciler::ControlCallback&) { ++callbackCount; });

    ui::UiTreeNode tree = makeNode("row");
    tree.props.emplace("gap", 20.0);
    tree.children.push_back(makeDragSource());
    tree.children.push_back(makeDropZone());
    reconciler.reconcile(host, tree, renderer);
    auto* row = dynamic_cast<Flex*>(host.children().front().get());
    auto* source = row != nullptr ? dynamic_cast<DragSource*>(row->children()[0].get()) : nullptr;
    auto* zone = row != nullptr ? dynamic_cast<DropZone*>(row->children()[1].get()) : nullptr;
    auto* controller = source != nullptr ? source->controller() : nullptr;
    layoutDragTree(host, source, renderer);

    if (source != nullptr && zone != nullptr && controller != nullptr && source->inputArea() != nullptr) {
      float targetX = 0.0F;
      float targetY = 0.0F;
      sourceLocalPointFor(*source, *zone, targetX, targetY);
      source->inputArea()->dispatchPress(2.0F, 2.0F, BTN_LEFT, true);
      source->inputArea()->dispatchMotion(targetX, targetY);
      TEST_CHECK(controller->state() == DragDropController::State::Dragging && zone->dragOver());
      reconciler.reset();
      TEST_CHECK(
          controller->state() == DragDropController::State::Idle
          && controller->activeSource() == nullptr
          && controller->currentTarget() == nullptr
          && !source->dragging()
          && !zone->dragOver()
      );
      source->inputArea()->dispatchPress(targetX, targetY, BTN_LEFT, false);
      TEST_CHECK(callbackCount == 0);
    }
  }

  // content() hangs off the viewport clip node, not the ScrollView itself.
  {
    ScrollView scrollView;
    Node* row = scrollView.content()->addChild(std::make_unique<Box>());
    TEST_CHECK(findEnclosingScrollView(row) == &scrollView);
  }

  {
    ScrollView scrollView;
    scrollView.setOrientation(ScrollOrientation::Horizontal);
    scrollView.setViewportPaddingH(0.0F);
    scrollView.setViewportPaddingV(0.0F);
    scrollView.setSize(200.0F, 60.0F);
    scrollView.content()->setMinWidth(420.0F);
    scrollView.layout(renderer);

    TEST_CHECK(scrollView.maxScrollOffset() == 220.0F);
    TEST_CHECK(scrollView.contentViewportHeight() < scrollView.height());

    auto* viewport = findFirst<InputArea>(scrollView);
    const bool verticalAxisConsumed = viewport != nullptr
        && viewport->dispatchAxis(
            20.0F, 20.0F, WL_POINTER_AXIS_VERTICAL_SCROLL, WL_POINTER_AXIS_SOURCE_WHEEL, 15.0, 1, 120, 3.0F
        );
    TEST_CHECK(!verticalAxisConsumed);

    scrollView.scrollBy(45.0F);
    TEST_CHECK(scrollView.scrollOffset() == 45.0F);
    TEST_CHECK(scrollView.content()->x() == -45.0F);
    TEST_CHECK(scrollView.content()->y() == 0.0F);
  }

  {
    ScrollView scrollView;
    scrollView.setOrientation(ScrollOrientation::Horizontal);
    scrollView.setViewportPaddingH(0.0F);
    scrollView.setViewportPaddingV(0.0F);
    scrollView.setSize(200.0F, 60.0F);
    scrollView.content()->setMinWidth(100.0F);
    scrollView.layout(renderer);

    auto* viewport = findFirst<InputArea>(scrollView);
    const bool horizontalAxisConsumed = viewport != nullptr
        && viewport->dispatchAxis(
            20.0F, 20.0F, WL_POINTER_AXIS_HORIZONTAL_SCROLL, WL_POINTER_AXIS_SOURCE_WHEEL, 15.0, 1, 120, 3.0F
        );
    TEST_CHECK(!horizontalAxisConsumed);
  }

  // Graph: no pointer callback declared -> plain Graph, no InputArea wrapper
  // (existing values/size behavior is unaffected by the new capability).
  {
    ui::UiTreeReconciler reconciler;
    Flex host;

    ui::UiTreeNode tree = makeNode("graph");
    tree.props.emplace("values", std::vector<double>{0.0, 0.5, 1.0, 0.5});
    tree.props.emplace("width", 100.0);
    tree.props.emplace("height", 50.0);
    reconciler.reconcile(host, tree, renderer);

    auto* graph = dynamic_cast<Graph*>(host.children().front().get());
    TEST_CHECK(graph != nullptr);
    TEST_CHECK(dynamic_cast<InputArea*>(host.children().front().get()) == nullptr);
    TEST_CHECK(graph != nullptr && graph->width() == 100.0F && graph->height() == 50.0F);
  }

  // Graph: onPointerMove wraps the control in a hover-only InputArea (no
  // clicks accepted, not focusable) that forwards its size to the graph.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;

    ui::UiTreeNode tree = makeNode("graph");
    tree.props.emplace("values", std::vector<double>{0.0, 1.0});
    tree.props.emplace("width", 100.0);
    tree.props.emplace("height", 50.0);
    tree.props.emplace("onPointerMove", std::string("track"));
    reconciler.reconcile(host, tree, renderer);

    auto* area = dynamic_cast<InputArea*>(host.children().front().get());
    TEST_CHECK(area != nullptr && area->acceptedButtons() == 0 && !area->focusable());
    auto* graph =
        area != nullptr && !area->children().empty() ? dynamic_cast<Graph*>(area->children().front().get()) : nullptr;
    TEST_CHECK(graph != nullptr);
    TEST_CHECK(area != nullptr && area->width() == 100.0F && area->height() == 50.0F);
  }

  // Graph: pointer motion reports coordinates normalized to the graph's own
  // content area [0,1], coalesced so a fast pointer never floods the plugin
  // queue; onEnter reports the same way as onMotion for the first position.
  {
    ui::UiTreeReconciler reconciler;
    std::vector<ui::UiTreeReconciler::ControlCallback> fired;
    reconciler.setCallbackSink([&fired](const ui::UiTreeReconciler::ControlCallback& cb) { fired.push_back(cb); });
    Flex host;

    ui::UiTreeNode tree = makeNode("graph");
    tree.props.emplace("width", 100.0);
    tree.props.emplace("height", 50.0);
    tree.props.emplace("onPointerMove", std::string("track"));
    reconciler.reconcile(host, tree, renderer);
    auto* area = dynamic_cast<InputArea*>(host.children().front().get());

    area->dispatchEnter(25.0F, 10.0F);
    TEST_CHECK(
        fired.size() == 1
        && fired[0].fn == "track"
        && fired[0].arg1 == "0.2500"
        && fired[0].arg2 == "0.2000"
        && fired[0].coalesce
    );

    fired.clear();
    area->dispatchMotion(90.0F, 45.0F);
    TEST_CHECK(fired.size() == 1 && fired[0].fn == "track" && fired[0].arg1 == "0.9000" && fired[0].arg2 == "0.9000");

    // Coordinates outside the control clamp to [0,1] instead of going
    // negative or past 1 (the dispatcher only delivers points inside the
    // hit area in practice, but the callback must never leak raw pixels).
    fired.clear();
    area->dispatchMotion(-5.0F, 200.0F);
    TEST_CHECK(fired.size() == 1 && fired[0].arg1 == "0.0000" && fired[0].arg2 == "1.0000");
  }

  // Graph: onPointerLeave is wired independently of onPointerMove and fires
  // with no arguments.
  {
    ui::UiTreeReconciler reconciler;
    std::vector<ui::UiTreeReconciler::ControlCallback> fired;
    reconciler.setCallbackSink([&fired](const ui::UiTreeReconciler::ControlCallback& cb) { fired.push_back(cb); });
    Flex host;

    ui::UiTreeNode tree = makeNode("graph");
    tree.props.emplace("width", 100.0);
    tree.props.emplace("height", 50.0);
    tree.props.emplace("onPointerMove", std::string("track"));
    tree.props.emplace("onPointerLeave", std::string("gone"));
    reconciler.reconcile(host, tree, renderer);
    auto* area = dynamic_cast<InputArea*>(host.children().front().get());

    area->dispatchEnter(10.0F, 10.0F);
    fired.clear();
    area->dispatchLeave();
    TEST_CHECK(fired.size() == 1 && fired[0].fn == "gone" && fired[0].arg1.empty());
  }

  // Graph: resizing changes the normalization basis for the same raw pixel.
  {
    ui::UiTreeReconciler reconciler;
    std::vector<ui::UiTreeReconciler::ControlCallback> fired;
    reconciler.setCallbackSink([&fired](const ui::UiTreeReconciler::ControlCallback& cb) { fired.push_back(cb); });
    Flex host;

    ui::UiTreeNode tree = makeNode("graph");
    tree.props.emplace("width", 100.0);
    tree.props.emplace("height", 50.0);
    tree.props.emplace("onPointerMove", std::string("track"));
    reconciler.reconcile(host, tree, renderer);
    auto* area = dynamic_cast<InputArea*>(host.children().front().get());
    if (area != nullptr) {
      area->dispatchMotion(50.0F, 25.0F);
    }
    TEST_CHECK(fired.size() == 1 && fired[0].arg1 == "0.5000");

    fired.clear();
    tree.props["width"] = 200.0;
    reconciler.reconcile(host, tree, renderer);
    if (area != nullptr) {
      area->dispatchMotion(50.0F, 25.0F);
    }
    TEST_CHECK(fired.size() == 1 && fired[0].arg1 == "0.2500");
  }

  // Graph: removing the callback prop tears down wiring on the retained
  // wrapper instead of leaving a stale handler.
  {
    ui::UiTreeReconciler reconciler;
    std::vector<ui::UiTreeReconciler::ControlCallback> fired;
    reconciler.setCallbackSink([&fired](const ui::UiTreeReconciler::ControlCallback& cb) { fired.push_back(cb); });
    Flex host;

    ui::UiTreeNode tree = makeNode("graph");
    tree.props.emplace("width", 100.0);
    tree.props.emplace("height", 50.0);
    tree.props.emplace("onPointerMove", std::string("track"));
    reconciler.reconcile(host, tree, renderer);
    Node* wrapperBefore = host.children().front().get();

    tree.props.erase("onPointerMove");
    reconciler.reconcile(host, tree, renderer);
    TEST_CHECK(dynamic_cast<InputArea*>(host.children().front().get()) == nullptr);
    TEST_CHECK(host.children().front().get() != wrapperBefore);
  }

  // Graph: onPointerLeave alone still wraps the graph and reports the exit.
  {
    ui::UiTreeReconciler reconciler;
    std::vector<ui::UiTreeReconciler::ControlCallback> fired;
    reconciler.setCallbackSink([&fired](const ui::UiTreeReconciler::ControlCallback& cb) { fired.push_back(cb); });
    Flex host;

    ui::UiTreeNode tree = makeNode("graph");
    tree.props.emplace("width", 100.0);
    tree.props.emplace("height", 50.0);
    tree.props.emplace("onPointerLeave", std::string("gone"));
    reconciler.reconcile(host, tree, renderer);
    auto* area = dynamic_cast<InputArea*>(host.children().front().get());
    TEST_CHECK(area != nullptr);

    area->dispatchEnter(10.0F, 10.0F);
    TEST_CHECK(fired.empty());
    area->dispatchLeave();
    TEST_CHECK(fired.size() == 1 && fired[0].fn == "gone");
  }

  // Graph: a pointer session the plugin is mirroring is closed by the
  // reconciler when the graph leaves the tree, is rebuilt unwrapped, or is
  // reset away. The dispatcher never delivers leave for a node it no longer
  // sees, so without this the plugin's hover state would stick on.
  {
    const auto enteredGraphTree = [] {
      ui::UiTreeNode tree = makeNode("graph");
      tree.props.emplace("width", 100.0);
      tree.props.emplace("height", 50.0);
      tree.props.emplace("onPointerMove", std::string("track"));
      tree.props.emplace("onPointerLeave", std::string("gone"));
      return tree;
    };

    {
      ui::UiTreeReconciler reconciler;
      std::vector<ui::UiTreeReconciler::ControlCallback> fired;
      reconciler.setCallbackSink([&fired](const ui::UiTreeReconciler::ControlCallback& cb) { fired.push_back(cb); });
      Flex host;
      ui::UiTreeNode tree = enteredGraphTree();
      reconciler.reconcile(host, tree, renderer);
      if (auto* area = dynamic_cast<InputArea*>(host.children().front().get())) {
        area->dispatchEnter(10.0F, 10.0F);
      }
      fired.clear();
      ui::UiTreeNode replacement = makeNode("label");
      reconciler.reconcile(host, replacement, renderer);
      TEST_CHECK(fired.size() == 1 && fired[0].fn == "gone");
    }

    {
      ui::UiTreeReconciler reconciler;
      std::vector<ui::UiTreeReconciler::ControlCallback> fired;
      reconciler.setCallbackSink([&fired](const ui::UiTreeReconciler::ControlCallback& cb) { fired.push_back(cb); });
      Flex host;
      ui::UiTreeNode tree = enteredGraphTree();
      reconciler.reconcile(host, tree, renderer);
      if (auto* area = dynamic_cast<InputArea*>(host.children().front().get())) {
        area->dispatchEnter(10.0F, 10.0F);
      }
      fired.clear();
      tree.props.erase("onPointerMove");
      tree.props.erase("onPointerLeave");
      reconciler.reconcile(host, tree, renderer);
      TEST_CHECK(fired.size() == 1 && fired[0].fn == "gone");
    }

    {
      ui::UiTreeReconciler reconciler;
      std::vector<ui::UiTreeReconciler::ControlCallback> fired;
      reconciler.setCallbackSink([&fired](const ui::UiTreeReconciler::ControlCallback& cb) { fired.push_back(cb); });
      Flex host;
      ui::UiTreeNode tree = enteredGraphTree();
      reconciler.reconcile(host, tree, renderer);
      if (auto* area = dynamic_cast<InputArea*>(host.children().front().get())) {
        area->dispatchEnter(10.0F, 10.0F);
      }
      fired.clear();
      tree.props["onPointerLeave"] = std::string("goneRenamed");
      reconciler.reconcile(host, tree, renderer);
      TEST_CHECK(fired.size() == 1 && fired[0].fn == "gone");
    }

    {
      ui::UiTreeReconciler reconciler;
      std::vector<ui::UiTreeReconciler::ControlCallback> fired;
      reconciler.setCallbackSink([&fired](const ui::UiTreeReconciler::ControlCallback& cb) { fired.push_back(cb); });
      Flex host;
      ui::UiTreeNode tree = enteredGraphTree();
      reconciler.reconcile(host, tree, renderer);
      if (auto* area = dynamic_cast<InputArea*>(host.children().front().get())) {
        area->dispatchEnter(10.0F, 10.0F);
      }
      fired.clear();
      reconciler.reset();
      TEST_CHECK(fired.size() == 1 && fired[0].fn == "gone");
    }
  }

  // Graph: a graph's position and leave share one coalescing stream, so the
  // newest of the two always wins in the script queue, and two graphs never
  // supersede each other even when they name the same handler.
  {
    ui::UiTreeReconciler reconciler;
    std::vector<ui::UiTreeReconciler::ControlCallback> fired;
    reconciler.setCallbackSink([&fired](const ui::UiTreeReconciler::ControlCallback& cb) { fired.push_back(cb); });
    Flex host;

    ui::UiTreeNode first = makeNode("graph");
    first.key = "a";
    first.props.emplace("width", 100.0);
    first.props.emplace("height", 50.0);
    first.props.emplace("onPointerMove", std::string("track"));
    first.props.emplace("onPointerLeave", std::string("gone"));
    ui::UiTreeNode second = first;
    second.key = "b";
    ui::UiTreeNode row = makeNode("row");
    row.children.push_back(first);
    row.children.push_back(second);
    reconciler.reconcile(host, row, renderer);

    auto* rowNode = dynamic_cast<Flex*>(host.children().front().get());
    auto* areaA = rowNode != nullptr ? dynamic_cast<InputArea*>(rowNode->children()[0].get()) : nullptr;
    auto* areaB = rowNode != nullptr ? dynamic_cast<InputArea*>(rowNode->children()[1].get()) : nullptr;
    if (areaA != nullptr && areaB != nullptr) {
      areaA->dispatchEnter(50.0F, 25.0F);
      areaA->dispatchLeave();
      areaB->dispatchEnter(50.0F, 25.0F);
    }
    TEST_CHECK(fired.size() == 3);
    if (fired.size() == 3) {
      TEST_CHECK(!fired[0].coalesceKey.empty() && fired[0].coalesceKey == fired[1].coalesceKey);
      TEST_CHECK(fired[2].coalesceKey != fired[0].coalesceKey);
      TEST_CHECK(fired[1].fn == "gone" && fired[1].coalesce);
    }

    // A re-render that leaves the callback names alone keeps the stream, so a
    // pending position is not stranded behind a fresh key every frame.
    const std::string streamBefore = fired.empty() ? std::string{} : fired[0].coalesceKey;
    fired.clear();
    reconciler.reconcile(host, row, renderer);
    if (areaA != nullptr) {
      areaA->dispatchMotion(50.0F, 25.0F);
    }
    TEST_CHECK(fired.size() == 1 && fired[0].coalesceKey == streamBefore);
  }

  // Sideways sortable list: inside a row, an expandOnDrag zone with a width
  // opens a horizontal gap sized to the dragged item (a bar's pills); a
  // whole-item source with grabCursor = false keeps the plain pointer until
  // the drag starts, and a tap on it is a click, not a drag.
  {
    ui::UiTreeReconciler reconciler;
    reconciler.setDragDropEnabled(true);
    std::vector<std::string> fired;
    reconciler.setCallbackSink([&fired](const ui::UiTreeReconciler::ControlCallback& cb) { fired.push_back(cb.fn); });
    Node overlay;
    overlay.setSize(400.0F, 40.0F);
    overlay.setHitTestVisible(false);
    reconciler.setDragDropOverlayRoot(&overlay);
    Flex host;

    ui::UiTreeNode pillSource = makeDragSource("pill-a", "pill", "ws:1");
    pillSource.props["width"] = 90.0;
    pillSource.props["height"] = 24.0;
    pillSource.props.emplace("liftFromLayout", true);
    pillSource.props.emplace("grabCursor", false);
    pillSource.props.emplace("onClick", std::string("onPillClicked"));
    pillSource.children.push_back(makeLabel("1 - alpha"));

    ui::UiTreeNode gap = makeDropZone("gap-2", {"pill"}, "2", "onPillDropped");
    gap.props["width"] = 4.0;
    gap.props["height"] = 22.0;
    gap.props.emplace("expandOnDrag", true);
    gap.props.emplace("hitSlop", 14.0);

    ui::UiTreeNode other = makeNode("row");
    other.key = "pill-b";
    other.props.emplace("width", 70.0);
    other.props.emplace("height", 24.0);
    other.children.push_back(makeLabel("2 - beta"));

    ui::UiTreeNode tree = makeNode("row");
    tree.props.emplace("gap", 2.0);
    tree.children.push_back(std::move(pillSource));
    tree.children.push_back(std::move(gap));
    tree.children.push_back(std::move(other));
    reconciler.reconcile(host, tree, renderer);
    host.setSize(400.0F, 40.0F);
    host.layout(renderer);

    auto* rootRow = dynamic_cast<Flex*>(host.children().front().get());
    auto* source = rootRow != nullptr ? dynamic_cast<DragSource*>(rootRow->children()[0].get()) : nullptr;
    auto* zone = rootRow != nullptr ? dynamic_cast<DropZone*>(rootRow->children()[1].get()) : nullptr;
    TEST_CHECK(source != nullptr && zone != nullptr && source->inputArea() != nullptr);
    TEST_CHECK(source->inputArea()->cursorShape() == WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER);
    TEST_CHECK(zone->width() == 4.0F);

    source->inputArea()->dispatchPress(2.0F, 2.0F, BTN_LEFT, true);
    source->inputArea()->dispatchPress(2.0F, 2.0F, BTN_LEFT, false);
    TEST_CHECK(fired.size() == 1 && fired.front() == "onPillClicked");
    fired.clear();

    source->inputArea()->dispatchPress(2.0F, 2.0F, BTN_LEFT, true);
    source->inputArea()->dispatchMotion(-1.0F, 2.0F);
    source->inputArea()->dispatchPress(-1.0F, 2.0F, BTN_LEFT, false);
    TEST_CHECK(fired.empty());

    float localX = 0.0F;
    float localY = 0.0F;
    sourceLocalPointFor(*source, *zone, localX, localY);
    const float sourceWidth = source->width();
    source->inputArea()->dispatchPress(2.0F, 2.0F, BTN_LEFT, true);
    source->inputArea()->dispatchMotion(localX, localY);
    TEST_CHECK(source->dragging() && source->inputArea()->cursorShape() == WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING);
    TEST_CHECK(zone->minWidth() == sourceWidth && zone->maxWidth() == sourceWidth && zone->minHeight() == 22.0F);
    // A re-render mid-drag must not snap the open gap shut: the zone keeps
    // the dragged item's width until the drag ends.
    reconciler.reconcile(host, tree, renderer);
    TEST_CHECK(zone->minWidth() == sourceWidth && zone->maxWidth() == sourceWidth);
    source->inputArea()->dispatchPress(localX, localY, BTN_LEFT, false);
    TEST_CHECK(zone->minWidth() == 4.0F && zone->maxWidth() == 4.0F);
    TEST_CHECK(fired.size() == 1 && fired.front() == "onPillDropped");
    fired.clear();

    // A host that discards its tree mid-drag (script reload) cancels the
    // gesture: preview gone, source restored, and the later release is inert.
    source->inputArea()->dispatchPress(2.0F, 2.0F, BTN_LEFT, true);
    source->inputArea()->dispatchMotion(localX, localY);
    TEST_CHECK(source->dragging() && !overlay.children().empty());
    reconciler.cancelDragDrop();
    TEST_CHECK(!source->dragging() && overlay.children().empty() && zone->minWidth() == 4.0F);
    source->inputArea()->dispatchPress(localX, localY, BTN_LEFT, false);
    TEST_CHECK(fired.empty());
  }

  // Ring: progress clamps at both endpoints, props scale with the surface, and a retained ring
  // updates in place, with dropped props returning to their defaults.
  {
    ui::UiTreeReconciler reconciler;
    reconciler.setScale(1.5F);
    Flex host;

    ui::UiTreeNode tree = makeNode("ring");
    tree.props.emplace("progress", 0.4);
    tree.props.emplace("fill", std::string("#ff0000"));
    tree.props.emplace("track", std::string("#00ff00"));
    tree.props.emplace("thickness", 2.0);
    tree.props.emplace("width", 14.0);
    tree.props.emplace("height", 10.0);
    TEST_CHECK(reconciler.reconcile(host, tree, renderer));
    auto* ring = dynamic_cast<Ring*>(host.children().front().get());
    auto* ringNode = ring != nullptr ? findFirst<RingNode>(*ring) : nullptr;
    TEST_CHECK(ring != nullptr && ringNode != nullptr);
    TEST_CHECK(ring->width() == 21.0F && ring->height() == 15.0F);
    TEST_CHECK(ringNode->width() == 21.0F && ringNode->height() == 15.0F);
    TEST_CHECK(ringNode->style().progress == 0.4F);
    TEST_CHECK(ringNode->style().thickness == 3.0F);
    TEST_CHECK(ringNode->style().fill == rgbHex(0xff0000));
    TEST_CHECK(ringNode->style().track == rgbHex(0x00ff00));

    tree.props["progress"] = 1.7;
    TEST_CHECK(!reconciler.reconcile(host, tree, renderer));
    TEST_CHECK(host.children().front().get() == ring);
    TEST_CHECK(ringNode->style().progress == 1.0F);

    tree.props["progress"] = -0.2;
    reconciler.reconcile(host, tree, renderer);
    TEST_CHECK(ringNode->style().progress == 0.0F);

    tree.props["progress"] = std::numeric_limits<double>::quiet_NaN();
    reconciler.reconcile(host, tree, renderer);
    TEST_CHECK(ringNode->style().progress == 0.0F);

    tree.props["progress"] = 1.0;
    tree.props.erase("fill");
    tree.props.erase("track");
    tree.props.erase("thickness");
    reconciler.reconcile(host, tree, renderer);
    TEST_CHECK(host.children().front().get() == ring);
    TEST_CHECK(ringNode->style().progress == 1.0F);
    TEST_CHECK(ringNode->style().fill == resolveColorSpec(Ring::kDefaultFill));
    TEST_CHECK(ringNode->style().track == resolveColorSpec(Ring::kDefaultTrack));
    TEST_CHECK(ringNode->style().thickness == Ring::kDefaultThickness * 1.5F);

    tree.props.erase("progress");
    reconciler.reconcile(host, tree, renderer);
    TEST_CHECK(ringNode->style().progress == 0.0F);
  }

  // Dropping a style prop on a later render resets it to the ui.* default
  // instead of keeping the previous section's styling on the retained node
  // (noctalia-dev/noctalia#5100): an error box disappears and the next
  // section of the same kind takes its place, unstyled.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;

    ui::UiTreeNode tree = makeNode("column");
    ui::UiTreeNode section = makeNode("row");
    section.props.emplace("fill", std::string("#ff0000"));
    section.props.emplace("radius", 8.0);
    section.props.emplace("border", std::string("#00ff00"));
    section.props.emplace("borderWidth", 2.0);
    section.props.emplace("gap", 12.0);
    section.props.emplace("padding", 10.0);
    section.props.emplace("align", std::string("center"));
    section.props.emplace("justify", std::string("end"));
    section.props.emplace("width", 200.0);
    section.props.emplace("height", 60.0);
    section.children.push_back(makeLabel("Styled"));
    tree.children.push_back(std::move(section));
    reconciler.reconcile(host, tree, renderer);

    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    auto* row = column != nullptr && !column->children().empty() ? dynamic_cast<Flex*>(column->children().front().get())
                                                                 : nullptr;
    TEST_CHECK(row != nullptr);
    if (row != nullptr) {
      const auto background = std::ranges::find_if(row->children(), [](const auto& child) {
        return dynamic_cast<const RectNode*>(child.get()) != nullptr;
      });
      const auto* rect =
          background != row->children().end() ? dynamic_cast<const RectNode*>(background->get()) : nullptr;
      TEST_CHECK(rect != nullptr && rect->style().fill == rgbHex(0xff0000));
      TEST_CHECK(rect != nullptr && rect->style().radius == Radii(8.0F));
      TEST_CHECK(rect != nullptr && rect->style().border == rgbHex(0x00ff00));
      TEST_CHECK(
          row->gap() == 12.0F
          && row->paddingTop() == 10.0F
          && row->align() == FlexAlign::Center
          && row->justify() == FlexJustify::End
          && row->minWidth() == 200.0F
          && row->maxWidth() == 200.0F
          && row->minHeight() == 60.0F
          && row->maxHeight() == 60.0F
      );

      // The section is replaced by an unstyled one of the same kind (no key):
      // the retained node must lose every style the new section does not set.
      tree.children[0].props.erase("fill");
      tree.children[0].props.erase("radius");
      tree.children[0].props.erase("border");
      tree.children[0].props.erase("borderWidth");
      tree.children[0].props.erase("gap");
      tree.children[0].props.erase("padding");
      tree.children[0].props.erase("align");
      tree.children[0].props.erase("justify");
      tree.children[0].props.erase("width");
      tree.children[0].props.erase("height");
      reconciler.reconcile(host, tree, renderer);

      auto* keptColumn = dynamic_cast<Flex*>(host.children().front().get());
      auto* kept = keptColumn != nullptr && !keptColumn->children().empty()
          ? dynamic_cast<Flex*>(keptColumn->children().front().get())
          : nullptr;
      TEST_CHECK(kept == row); // the node really was retained, not recreated
      const RectNode* clearedRect = nullptr;
      if (kept != nullptr) {
        const auto cleared = std::ranges::find_if(kept->children(), [](const auto& child) {
          return dynamic_cast<const RectNode*>(child.get()) != nullptr;
        });
        if (cleared != kept->children().end()) {
          clearedRect = dynamic_cast<const RectNode*>(cleared->get());
        }
      }
      TEST_CHECK(clearedRect != nullptr && clearedRect->style().fill == rgba(0, 0, 0, 0));
      TEST_CHECK(clearedRect != nullptr && clearedRect->style().radius == Radii(0.0F));
      TEST_CHECK(clearedRect != nullptr && clearedRect->style().border == rgba(0, 0, 0, 0));
      TEST_CHECK(
          kept != nullptr
          && kept->gap() == 0.0F
          && kept->paddingTop() == 0.0F
          && kept->align() == FlexAlign::Stretch
          && kept->justify() == FlexJustify::Start
          && kept->minWidth() == 0.0F
          && kept->maxWidth() == 0.0F
          && kept->minHeight() == 0.0F
          && kept->maxHeight() == 0.0F
      );
    }
  }

  // Same reset for a box: fill, radius, border, and softness.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;

    ui::UiTreeNode tree = makeNode("column");
    ui::UiTreeNode section = makeNode("box");
    section.props.emplace("fill", std::string("#0000ff"));
    section.props.emplace("radius", 6.0);
    section.props.emplace("border", std::string("#ffff00"));
    section.props.emplace("borderWidth", 3.0);
    section.props.emplace("softness", 2.0);
    tree.children.push_back(std::move(section));
    reconciler.reconcile(host, tree, renderer);

    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    auto* box = column != nullptr && !column->children().empty() ? dynamic_cast<Box*>(column->children().front().get())
                                                                 : nullptr;
    TEST_CHECK(box != nullptr);
    if (box != nullptr) {
      TEST_CHECK(box->style().fill == rgbHex(0x0000ff));
      TEST_CHECK(box->style().radius == Radii(6.0F));
      TEST_CHECK(box->style().border == rgbHex(0xffff00));
      TEST_CHECK(box->style().softness == 2.0F);

      tree.children[0].props.erase("fill");
      tree.children[0].props.erase("radius");
      tree.children[0].props.erase("border");
      tree.children[0].props.erase("borderWidth");
      tree.children[0].props.erase("softness");
      reconciler.reconcile(host, tree, renderer);

      auto* keptColumn = dynamic_cast<Flex*>(host.children().front().get());
      auto* kept = keptColumn != nullptr && !keptColumn->children().empty()
          ? dynamic_cast<Box*>(keptColumn->children().front().get())
          : nullptr;
      TEST_CHECK(kept == box);
      TEST_CHECK(kept != nullptr && kept->style().fill == rgba(0, 0, 0, 0));
      TEST_CHECK(kept != nullptr && kept->style().radius == Radii(0.0F));
      TEST_CHECK(kept != nullptr && kept->style().border == rgba(0, 0, 0, 0));
      TEST_CHECK(kept != nullptr && kept->style().borderWidth == 0.0F);
      TEST_CHECK(kept != nullptr && kept->style().softness == 1.0F);
    }
  }

  // Dropped style props on separator, progress, and graph reset to their
  // constructor defaults, and a scroll with no radius keeps its rounded
  // corners instead of squaring off.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;

    ui::UiTreeNode tree = makeNode("column");

    ui::UiTreeNode separator = makeNode("separator");
    separator.props.emplace("color", std::string("#ff0000"));
    tree.children.push_back(std::move(separator));

    ui::UiTreeNode progress = makeNode("progress");
    progress.props.emplace("fill", std::string("#00ff00"));
    progress.props.emplace("track", std::string("#0000ff"));
    progress.props.emplace("radius", 3.0);
    progress.props.emplace("progress", 0.5);
    tree.children.push_back(std::move(progress));

    ui::UiTreeNode graph = makeNode("graph");
    graph.props.emplace("values", std::vector<double>{1.0, 2.0, 3.0});
    graph.props.emplace("color", std::string("#ff0000"));
    graph.props.emplace("color2", std::string("#00ff00"));
    tree.children.push_back(std::move(graph));

    ui::UiTreeNode scroll = makeNode("scroll");
    scroll.props.emplace("fill", std::string("#ff0000"));
    scroll.children.push_back(makeLabel("in scroll"));
    tree.children.push_back(std::move(scroll));

    reconciler.reconcile(host, tree, renderer);

    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    TEST_CHECK(column != nullptr && column->children().size() == 4);
    auto* sep = column != nullptr ? dynamic_cast<Separator*>(column->children()[0].get()) : nullptr;
    auto* prog = column != nullptr ? dynamic_cast<ProgressBar*>(column->children()[1].get()) : nullptr;
    auto* gr = column != nullptr ? dynamic_cast<Graph*>(column->children()[2].get()) : nullptr;
    auto* scr = column != nullptr ? dynamic_cast<ScrollView*>(column->children()[3].get()) : nullptr;
    TEST_CHECK(sep != nullptr && prog != nullptr && gr != nullptr && scr != nullptr);

    // Separator: the end rect's fill is the resolved color.
    const RectNode* sepEnd = nullptr;
    if (sep != nullptr && sep->children().size() == 2) {
      sepEnd = dynamic_cast<const RectNode*>(sep->children()[1].get());
    }
    TEST_CHECK(sepEnd != nullptr && sepEnd->style().fill == rgbHex(0xff0000));

    // Progress: track is the first child, fill lives inside the clip node.
    const RectNode* track = nullptr;
    const RectNode* fillRect = nullptr;
    if (prog != nullptr && prog->children().size() >= 2) {
      track = dynamic_cast<const RectNode*>(prog->children()[0].get());
      const auto* clip = prog->children()[1].get();
      if (clip != nullptr && !clip->children().empty()) {
        fillRect = dynamic_cast<const RectNode*>(clip->children()[0].get());
      }
    }
    TEST_CHECK(track != nullptr && track->style().fill == rgbHex(0x0000ff));
    TEST_CHECK(track != nullptr && track->style().radius == Radii(3.0F));
    TEST_CHECK(fillRect != nullptr && fillRect->style().fill == rgbHex(0x00ff00));

    // Graph: the line colors live on the render node.
    const GraphNode* graphNode = gr != nullptr ? findFirst<GraphNode>(*gr) : nullptr;
    TEST_CHECK(graphNode != nullptr && graphNode->style().lineColor1 == rgbHex(0xff0000));
    TEST_CHECK(graphNode != nullptr && graphNode->style().lineColor2 == rgbHex(0x00ff00));

    // Scroll with a fill but no radius keeps the default rounded corners.
    const RectNode* scrollBg = nullptr;
    if (scr != nullptr) {
      const auto bg = std::ranges::find_if(scr->children(), [](const auto& child) {
        return dynamic_cast<const RectNode*>(child.get()) != nullptr;
      });
      if (bg != scr->children().end()) {
        scrollBg = dynamic_cast<const RectNode*>(bg->get());
      }
    }
    TEST_CHECK(scrollBg != nullptr && scrollBg->style().radius == Radii(Style::scaledRadiusMd()));

    // Drop every style prop: each control goes back to its constructor default.
    tree.children[0].props.erase("color");
    tree.children[1].props.erase("fill");
    tree.children[1].props.erase("track");
    tree.children[1].props.erase("radius");
    tree.children[2].props.erase("color");
    tree.children[2].props.erase("color2");
    reconciler.reconcile(host, tree, renderer);

    TEST_CHECK(
        sepEnd != nullptr && sepEnd->style().fill == resolveColorSpec(colorSpecFromRole(ColorRole::OutlineVariant))
    );
    TEST_CHECK(
        track != nullptr && track->style().fill == resolveColorSpec(colorSpecFromRole(ColorRole::SurfaceContainer))
    );
    TEST_CHECK(track != nullptr && track->style().radius == Radii(Style::scaledRadiusSm()));
    TEST_CHECK(
        fillRect != nullptr && fillRect->style().fill == resolveColorSpec(colorSpecFromRole(ColorRole::Primary))
    );
    TEST_CHECK(
        graphNode != nullptr && graphNode->style().lineColor1 == resolveColorSpec(colorSpecFromRole(ColorRole::Primary))
    );
    TEST_CHECK(
        graphNode != nullptr
        && graphNode->style().lineColor2 == resolveColorSpec(colorSpecFromRole(ColorRole::Secondary))
    );
    TEST_CHECK(scrollBg != nullptr && scrollBg->style().radius == Radii(Style::scaledRadiusMd()));
  }

  // ui.gradient: two colours pad their stops onto both endpoints.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;
    Gradient* gradient = reconcileSingleGradient(reconciler, host, makeGradient(), renderer);
    ok = expect(gradient != nullptr, "gradient control created") && ok;
    if (gradient != nullptr) {
      const auto& style = gradient->style();
      ok = expect(style.fillMode == FillMode::LinearGradient, "gradient fills linearly") && ok;
      ok = expect(
               stopsAre(
                   style, {0.0F, 0.0F, 1.0F, 1.0F},
                   {Color{1, 0, 0, 1}, Color{1, 0, 0, 1}, Color{0, 0, 1, 1}, Color{0, 0, 1, 1}}
               ),
               "two colours normalize to duplicated endpoint stops"
           )
          && ok;
      ok = expect(gradient->children().size() == 1, "gradient owns exactly its rect") && ok;
    }
  }

  // ui.gradient: three colours get even spacing, the last stop duplicated.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;
    ui::UiTreeNode node = makeGradient({"#ff0000", "#00ff00", "#0000ff"}, {});
    node.props.erase("stops");
    Gradient* gradient = reconcileSingleGradient(reconciler, host, std::move(node), renderer);
    ok = expect(gradient != nullptr, "three-colour gradient created") && ok;
    if (gradient != nullptr) {
      ok = expect(
               stopsAre(
                   gradient->style(), {0.0F, 0.5F, 1.0F, 1.0F},
                   {Color{1, 0, 0, 1}, Color{0, 1, 0, 1}, Color{0, 0, 1, 1}, Color{0, 0, 1, 1}}
               ),
               "three colours space evenly and pad the final stop"
           )
          && ok;
    }
  }

  // ui.gradient: four colours with explicit stops pass through unchanged.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;
    Gradient* gradient = reconcileSingleGradient(
        reconciler, host, makeGradient({"#ff0000", "#00ff00", "#0000ff", "#ffffff"}, {0.0, 0.25, 0.75, 1.0}), renderer
    );
    ok = expect(gradient != nullptr, "four-colour gradient created") && ok;
    if (gradient != nullptr) {
      ok = expect(
               stopsAre(
                   gradient->style(), {0.0F, 0.25F, 0.75F, 1.0F},
                   {Color{1, 0, 0, 1}, Color{0, 1, 0, 1}, Color{0, 0, 1, 1}, Color{1, 1, 1, 1}}
               ),
               "four colours and explicit stops pass through"
           )
          && ok;
    }
  }

  // ui.gradient: direction presets, angleDeg override, radius/softness/offset.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;

    ui::UiTreeNode horizontal = makeGradient();
    horizontal.props.emplace("direction", std::string("horizontal"));
    Gradient* gradient = reconcileSingleGradient(reconciler, host, std::move(horizontal), renderer);
    ok =
        expect(gradient != nullptr && gradient->style().gradientAngleDeg == 0.0F, "horizontal maps to 0 degrees") && ok;

    ui::UiTreeReconciler reconciler2;
    Flex host2;
    ui::UiTreeNode vertical = makeGradient();
    vertical.props.emplace("direction", std::string("vertical"));
    gradient = reconcileSingleGradient(reconciler2, host2, std::move(vertical), renderer);
    ok =
        expect(gradient != nullptr && gradient->style().gradientAngleDeg == 90.0F, "vertical maps to 90 degrees") && ok;

    ui::UiTreeReconciler reconciler3;
    Flex host3;
    reconciler3.setScale(2.0F);
    ui::UiTreeNode angled = makeGradient();
    angled.props.emplace("direction", std::string("vertical"));
    angled.props.emplace("angleDeg", 45.0);
    angled.props.emplace("radius", 4.0);
    angled.props.emplace("softness", 2.0);
    angled.props.emplace("offset", 0.25);
    gradient = reconcileSingleGradient(reconciler3, host3, std::move(angled), renderer);
    ok = expect(gradient != nullptr, "angled gradient created") && ok;
    if (gradient != nullptr) {
      const auto& style = gradient->style();
      ok = expect(style.gradientAngleDeg == 45.0F, "angleDeg overrides the direction preset") && ok;
      ok = expect(style.radius == 8.0F, "radius reaches the control scaled") && ok;
      ok = expect(style.softness == 2.0F, "softness reaches the control") && ok;
      ok = expect(style.gradientOffset == 0.25F, "static offset reaches the control") && ok;
    }

    ui::UiTreeReconciler reconciler4;
    Flex host4;
    ui::UiTreeNode obtuse = makeGradient();
    obtuse.props.emplace("angleDeg", 135.0);
    gradient = reconcileSingleGradient(reconciler4, host4, std::move(obtuse), renderer);
    ok =
        expect(gradient != nullptr && gradient->style().gradientAngleDeg == 135.0F, "135 degrees passes through") && ok;
  }

  // ui.gradient: omitted radius, softness, offset and motion return to their
  // defaults on a later render, matching a freshly built control.
  {
    AnimationManager manager;
    ui::UiTreeReconciler reconciler;
    Flex host;
    host.setAnimationManager(&manager);
    ui::UiTreeNode tree = makeNode("column");
    ui::UiTreeNode node = makeGradient();
    node.props.emplace("radius", 4.0);
    node.props.emplace("softness", 2.0);
    node.props.emplace("offset", 0.25);
    node.props.emplace("motion", std::string("loop"));
    node.props.emplace("duration", 100.0);
    node.props.emplace("offsetFrom", -0.2);
    node.props.emplace("offsetTo", 0.2);
    tree.children.push_back(std::move(node));
    (void)reconciler.reconcile(host, tree, renderer);
    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    auto* gradient = column != nullptr ? dynamic_cast<Gradient*>(column->children().front().get()) : nullptr;
    ok = expect(gradient != nullptr && manager.hasActive(), "animated styled gradient built") && ok;

    tree.children[0].props.erase("radius");
    tree.children[0].props.erase("softness");
    tree.children[0].props.erase("offset");
    tree.children[0].props.erase("motion");
    tree.children[0].props.erase("duration");
    tree.children[0].props.erase("offsetFrom");
    tree.children[0].props.erase("offsetTo");
    (void)reconciler.reconcile(host, tree, renderer);
    ok = expect(!manager.hasActive(), "dropping motion stops the gradient trip") && ok;
    if (gradient != nullptr) {
      const auto& style = gradient->style();
      ok = expect(style.radius == 0.0F, "omitted radius returns to the default") && ok;
      ok = expect(style.softness == 1.0F, "omitted softness returns to the default") && ok;
      ok = expect(style.gradientOffset == 0.0F, "omitted offset returns to the default") && ok;
    }
  }

  // ui.gradient: a keyed node survives a prop-only reconcile.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;
    ui::UiTreeNode tree = makeNode("column");
    tree.children.push_back(makeGradient());
    ok = expect(reconciler.reconcile(host, tree, renderer), "initial gradient reconcile builds") && ok;
    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    auto* gradient = column != nullptr ? dynamic_cast<Gradient*>(column->children().front().get()) : nullptr;
    ok = expect(gradient != nullptr, "gradient built under column") && ok;

    tree.children[0].props["colors"] = std::vector<std::string>{"#00ff00", "#0000ff"};
    ok = expect(!reconciler.reconcile(host, tree, renderer), "gradient prop-only reconcile stays in place") && ok;
    if (column != nullptr) {
      ok = expect(column->children().front().get() == gradient, "gradient instance reused on prop change") && ok;
      if (gradient != nullptr) {
        ok = expect(gradient->style().gradientStops[0].color == Color{0, 1, 0, 1}, "gradient colors updated in place")
            && ok;
      }
    }
  }

  // ui.gradient is a leaf: children are dropped.
  {
    ui::UiTreeReconciler reconciler;
    Flex host;
    ui::UiTreeNode node = makeGradient();
    node.children.push_back(makeLabel("orphan"));
    Gradient* gradient = reconcileSingleGradient(reconciler, host, std::move(node), renderer);
    ok = expect(gradient != nullptr, "gradient with children still builds") && ok;
    if (gradient != nullptr) {
      ok = expect(gradient->children().size() == 1, "gradient children dropped, only its rect remains") && ok;
    }
  }

  // ui.gradient: invalid props clear the control, never retain stale style.
  {
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();

    struct InvalidCase {
      const char* name;
      std::function<void(ui::UiTreeNode&)> mutate;
    };
    const std::vector<InvalidCase> cases = {
        {.name = "missing colors", .mutate = [](ui::UiTreeNode& n) { n.props.erase("colors"); }},
        {.name = "one colour",
         .mutate = [](ui::UiTreeNode& n) { n.props["colors"] = std::vector<std::string>{"#ff0000"}; }},
        {.name = "five colours",
         .mutate =
             [](ui::UiTreeNode& n) {
               n.props["colors"] = std::vector<std::string>{"#ff0000", "#00ff00", "#0000ff", "#ffffff", "#000000"};
             }},
        {.name = "mismatched stop count",
         .mutate =
             [](ui::UiTreeNode& n) {
               n.props["colors"] = std::vector<std::string>{"#ff0000", "#00ff00", "#0000ff"};
               n.props["stops"] = std::vector<double>{0.0, 1.0};
             }},
        {.name = "unordered stops",
         .mutate = [](ui::UiTreeNode& n) { n.props["stops"] = std::vector<double>{1.0, 0.0}; }},
        {.name = "out-of-range stop",
         .mutate = [](ui::UiTreeNode& n) { n.props["stops"] = std::vector<double>{0.0, 1.5}; }},
        {.name = "NaN stop", .mutate = [nan](ui::UiTreeNode& n) { n.props["stops"] = std::vector<double>{0.0, nan}; }},
        {.name = "infinite angleDeg", .mutate = [inf](ui::UiTreeNode& n) { n.props["angleDeg"] = inf; }},
        {.name = "NaN offset", .mutate = [nan](ui::UiTreeNode& n) { n.props["offset"] = nan; }},
        {.name = "infinite radius", .mutate = [inf](ui::UiTreeNode& n) { n.props["radius"] = inf; }},
        {.name = "NaN softness", .mutate = [nan](ui::UiTreeNode& n) { n.props["softness"] = nan; }},
        {.name = "unknown colour token",
         .mutate = [](ui::UiTreeNode& n) { n.props["colors"] = std::vector<std::string>{"not-a-color", "#0000ff"}; }},
        {.name = "unknown direction",
         .mutate = [](ui::UiTreeNode& n) { n.props["direction"] = std::string("diagonal"); }},
    };
    for (const auto& invalid : cases) {
      ui::UiTreeReconciler reconciler;
      Flex host;
      ui::UiTreeNode tree = makeNode("column");
      tree.children.push_back(makeGradient());
      (void)reconciler.reconcile(host, tree, renderer);
      auto* column = dynamic_cast<Flex*>(host.children().front().get());
      auto* gradient = column != nullptr ? dynamic_cast<Gradient*>(column->children().front().get()) : nullptr;
      ok = expect(gradient != nullptr, invalid.name) && ok;
      if (gradient == nullptr) {
        continue;
      }
      const RoundedRectStyle validStyle = gradient->style();

      invalid.mutate(tree.children[0]);
      (void)reconciler.reconcile(host, tree, renderer);
      std::string clearedMsg = std::string(invalid.name) + " clears prior valid style";
      ok = expect(gradientCleared(gradient->style()), clearedMsg.c_str()) && ok;
      std::string changedMsg = std::string(invalid.name) + " does not retain prior stops";
      ok = expect(!(gradient->style() == validStyle), changedMsg.c_str()) && ok;
    }
  }

  // ui.gradient motion: a visible animated gradient registers a trip with the
  // host's animation manager; hiding stops it and showing restarts it. The
  // visible handoff goes through setMotionVisible because Node::setVisible is
  // non-virtual.
  {
    AnimationManager manager;
    ui::UiTreeReconciler reconciler;
    Flex host;
    host.setAnimationManager(&manager);

    const auto animatedBand = [] {
      ui::UiTreeNode node = makeGradient();
      node.props.emplace("motion", std::string("ping-pong"));
      node.props.emplace("duration", 30.0);
      node.props.emplace("offsetFrom", -0.45);
      node.props.emplace("offsetTo", 0.45);
      return node;
    };

    Gradient* gradient = reconcileSingleGradient(reconciler, host, animatedBand(), renderer);
    ok = expect(gradient != nullptr, "animated gradient control created") && ok;
    ok = expect(manager.hasActive(), "visible animated gradient registers a trip") && ok;

    ui::UiTreeNode hiddenBand = animatedBand();
    hiddenBand.props.emplace("visible", false);
    gradient = reconcileSingleGradient(reconciler, host, std::move(hiddenBand), renderer);
    ok = expect(gradient != nullptr, "hidden gradient node reused") && ok;
    ok = expect(!manager.hasActive(), "hiding a gradient stops its motion") && ok;
    manager.tick(0.0F);
    ok = expect(!manager.hasActive(), "a hidden gradient stays stopped after a tick") && ok;
    ok = expect(gradient != nullptr && !gradient->visible(), "the gradient itself is hidden") && ok;

    // Omitted props keep their values, so visibility comes back explicitly.
    ui::UiTreeNode shownBand = animatedBand();
    shownBand.props.emplace("visible", true);
    gradient = reconcileSingleGradient(reconciler, host, std::move(shownBand), renderer);
    ok = expect(gradient != nullptr, "re-shown gradient node reused") && ok;
    ok = expect(gradient != nullptr && gradient->visible(), "the gradient is visible again") && ok;
    ok = expect(manager.hasActive(), "restoring visibility restarts motion") && ok;
  }

  // ui.gradient motion validation: unknown motion tokens and bad numbers fall
  // back to a static gradient instead of a runaway animation.
  {
    AnimationManager manager;
    const auto staticBand = [](std::function<void(ui::UiTreeNode&)> mutate) {
      ui::UiTreeNode node = makeGradient();
      node.props.emplace("motion", std::string("ping-pong"));
      node.props.emplace("duration", 30.0);
      node.props.emplace("offsetFrom", -0.45);
      node.props.emplace("offsetTo", 0.45);
      mutate(node);
      return node;
    };
    struct MotionCase {
      const char* name;
      std::function<void(ui::UiTreeNode&)> mutate;
    };
    const MotionCase cases[] = {
        {.name = "unknown motion token",
         .mutate = [](ui::UiTreeNode& n) { n.props["motion"] = std::string("wobble"); }},
        {.name = "missing duration", .mutate = [](ui::UiTreeNode& n) { n.props.erase("duration"); }},
        {.name = "zero duration", .mutate = [](ui::UiTreeNode& n) { n.props["duration"] = 0.0; }},
        {.name = "negative duration", .mutate = [](ui::UiTreeNode& n) { n.props["duration"] = -30.0; }},
        {.name = "NaN duration",
         .mutate = [](ui::UiTreeNode& n) { n.props["duration"] = std::numeric_limits<double>::quiet_NaN(); }},
        {.name = "infinite offsetFrom",
         .mutate = [](ui::UiTreeNode& n) { n.props["offsetFrom"] = std::numeric_limits<double>::infinity(); }},
    };
    for (const auto& bad : cases) {
      ui::UiTreeReconciler reconciler;
      Flex host;
      host.setAnimationManager(&manager);
      Gradient* gradient = reconcileSingleGradient(reconciler, host, staticBand(bad.mutate), renderer);
      std::string createdMsg = std::string(bad.name) + " still creates the gradient";
      ok = expect(gradient != nullptr, createdMsg.c_str()) && ok;
      std::string staticMsg = std::string(bad.name) + " falls back to a static gradient";
      ok = expect(!manager.hasActive(), staticMsg.c_str()) && ok;
    }

    // Equal endpoints are treated as no motion.
    ui::UiTreeReconciler reconciler;
    Flex host;
    host.setAnimationManager(&manager);
    Gradient* gradient = reconcileSingleGradient(
        reconciler, host, staticBand([](ui::UiTreeNode& n) {
          n.props["offsetFrom"] = 0.2;
          n.props["offsetTo"] = 0.2;
        }),
        renderer
    );
    ok = expect(gradient != nullptr, "equal endpoint gradient created") && ok;
    ok = expect(!manager.hasActive(), "equal endpoints need no trip") && ok;
    if (gradient != nullptr) {
      ok = expect(std::fabs(gradient->style().gradientOffset - 0.2F) <= 1e-4F, "equal endpoints pin the static offset")
          && ok;
    }
  }

  // ui.gradient motion follows effective visibility, including hidden ancestors.
  {
    AnimationManager manager;
    ui::UiTreeReconciler reconciler;
    Flex host;
    host.setAnimationManager(&manager);

    ui::UiTreeNode band = makeGradient();
    band.props.emplace("motion", std::string("ping-pong"));
    band.props.emplace("duration", 30.0);
    ui::UiTreeNode tree = makeNode("column");
    tree.children.push_back(std::move(band));

    (void)reconciler.reconcile(host, tree, renderer);
    ok = expect(manager.hasActive(), "a gradient under a visible ancestor animates") && ok;

    tree.props["visible"] = false;
    (void)reconciler.reconcile(host, tree, renderer);
    ok = expect(!manager.hasActive(), "a gradient under a hidden ancestor stops") && ok;

    tree.props["visible"] = true;
    (void)reconciler.reconcile(host, tree, renderer);
    ok = expect(manager.hasActive(), "a gradient under a shown ancestor restarts") && ok;
  }

  // ui.label gradient: the paint props ui.gradient already understands reach the
  // label, resolve against the palette, and register one native trip. The label
  // keeps its solid color as the fallback the whole time.
  {
    AnimationManager manager;
    ui::UiTreeReconciler reconciler;
    Flex host;
    host.setAnimationManager(&manager);
    reconciler.setScale(2.0F);

    Label* label = reconcileSingleLabel(reconciler, host, makeGradientLabel(), renderer);
    ok = expect(label != nullptr, "gradient label control created") && ok;
    if (label != nullptr) {
      const auto& style = label->gradientStyle();
      ok = expect(style.enabled, "colors enable the label gradient") && ok;
      ok = expect(style.angleDeg == 0.0F, "horizontal maps to 0 degrees on a label") && ok;

      // Three logical colours pad to four physical stops by repeating the last.
      ok = expect(
               style.stops[0].position == 0.40F
                   && style.stops[1].position == 0.50F
                   && style.stops[2].position == 0.60F
                   && style.stops[3].position == 0.60F,
               "three label stops pad onto four physical stops"
           )
          && ok;
      ok = expect(
               style.stops[2].color == style.stops[3].color && style.stops[0].color == style.stops[2].color,
               "the third logical colour is the one duplicated"
           )
          && ok;
      ok = expect(style.stops[1].color == rgbHex(0xF4FFFFU), "the crest colour resolves to #f4ffff") && ok;

      // glowRadius is logical pixels; the reconciler scales it like every other length.
      ok = expect(style.glowRadius == 6.0F, "glow radius reaches the label scaled") && ok;
      ok = expect(manager.hasActive(), "a visible animated gradient label registers a trip") && ok;
      ok = expect(label->color().a > 0.0F, "the solid fallback colour survives alongside the gradient") && ok;
    }
  }

  // ui.label gradient: dropped offset and motion return to their defaults while
  // the paint stays.
  {
    AnimationManager manager;
    ui::UiTreeReconciler reconciler;
    Flex host;
    host.setAnimationManager(&manager);
    ui::UiTreeNode tree = makeNode("column");
    tree.children.push_back(makeGradientLabel());
    (void)reconciler.reconcile(host, tree, renderer);
    auto* column = dynamic_cast<Flex*>(host.children().front().get());
    auto* label = column != nullptr ? dynamic_cast<Label*>(column->children().front().get()) : nullptr;
    ok = expect(label != nullptr && manager.hasActive(), "animated gradient label built") && ok;

    tree.children[0].props.erase("motion");
    tree.children[0].props.erase("duration");
    tree.children[0].props.erase("offsetFrom");
    tree.children[0].props.erase("offsetTo");
    tree.children[0].props.emplace("offset", 0.4);
    (void)reconciler.reconcile(host, tree, renderer);
    ok = expect(!manager.hasActive(), "dropping label motion stops its trip") && ok;
    ok = expect(label != nullptr && label->gradientStyle().offset == 0.4F, "static label offset applies") && ok;

    tree.children[0].props.erase("offset");
    (void)reconciler.reconcile(host, tree, renderer);
    ok = expect(
             label != nullptr && label->gradientStyle().enabled && label->gradientStyle().offset == 0.0F,
             "dropping label offset returns to the default"
         )
        && ok;
  }

  // ui.label gradient: a label with no colors is byte-for-byte the old solid path.
  {
    AnimationManager manager;
    ui::UiTreeReconciler reconciler;
    Flex host;
    host.setAnimationManager(&manager);
    Label* label = reconcileSingleLabel(reconciler, host, makeLabel("plain", "plain"), renderer);
    ok = expect(label != nullptr, "plain label still builds") && ok;
    ok = expect(label != nullptr && !label->gradientStyle().enabled, "a label without colors has no gradient") && ok;
    ok = expect(!manager.hasActive(), "a plain label registers no trip") && ok;
  }

  // ui.label gradient: every invalid shape falls back to the solid color and
  // leaves no animation running. Invisible text is the one outcome not allowed.
  {
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    struct InvalidCase {
      const char* name;
      std::function<void(ui::UiTreeNode&)> mutate;
    };
    const std::vector<InvalidCase> cases = {
        {.name = "label one colour",
         .mutate = [](ui::UiTreeNode& n) { n.props["colors"] = std::vector<std::string>{"#ff0000"}; }},
        {.name = "label mismatched stops",
         .mutate = [](ui::UiTreeNode& n) { n.props["stops"] = std::vector<double>{0.0, 1.0}; }},
        {.name = "label NaN stop",
         .mutate = [nan](ui::UiTreeNode& n) { n.props["stops"] = std::vector<double>{0.0, nan, 1.0}; }},
        {.name = "label infinite angleDeg", .mutate = [inf](ui::UiTreeNode& n) { n.props["angleDeg"] = inf; }},
        {.name = "label unknown colour",
         .mutate = [](ui::UiTreeNode& n) { n.props["colors"] = std::vector<std::string>{"nope", "#f4ffff", "nope"}; }},
        {.name = "label negative glow", .mutate = [](ui::UiTreeNode& n) { n.props["glowRadius"] = -1.0; }},
        {.name = "label oversized glow", .mutate = [](ui::UiTreeNode& n) { n.props["glowRadius"] = 9.0; }},
        {.name = "label NaN glow", .mutate = [nan](ui::UiTreeNode& n) { n.props["glowRadius"] = nan; }},
    };
    for (const auto& invalid : cases) {
      AnimationManager manager;
      ui::UiTreeReconciler reconciler;
      Flex host;
      host.setAnimationManager(&manager);
      ui::UiTreeNode node = makeGradientLabel();
      invalid.mutate(node);
      Label* label = reconcileSingleLabel(reconciler, host, std::move(node), renderer);

      std::string createdMsg = std::string(invalid.name) + " still creates the label";
      ok = expect(label != nullptr, createdMsg.c_str()) && ok;
      if (label == nullptr) {
        continue;
      }
      std::string clearedMsg = std::string(invalid.name) + " clears the gradient";
      ok = expect(!label->gradientStyle().enabled, clearedMsg.c_str()) && ok;
      std::string readableMsg = std::string(invalid.name) + " leaves the text readable";
      ok = expect(label->color().a > 0.0F, readableMsg.c_str()) && ok;
      std::string stoppedMsg = std::string(invalid.name) + " leaves no animation running";
      ok = expect(!manager.hasActive(), stoppedMsg.c_str()) && ok;
    }
  }

  // ui.label gradient: an unknown motion token keeps the paint and drops only
  // the trip, matching ui.gradient's rule.
  {
    AnimationManager manager;
    ui::UiTreeReconciler reconciler;
    Flex host;
    host.setAnimationManager(&manager);
    ui::UiTreeNode node = makeGradientLabel();
    node.props["motion"] = std::string("wobble");
    node.props["offset"] = 0.25;
    Label* label = reconcileSingleLabel(reconciler, host, std::move(node), renderer);
    ok = expect(label != nullptr, "unknown label motion still creates the label") && ok;
    if (label != nullptr) {
      ok = expect(label->gradientStyle().enabled, "unknown motion keeps the static gradient") && ok;
      ok = expect(label->gradientStyle().offset == 0.25F, "unknown motion parks at the static offset") && ok;
    }
    ok = expect(!manager.hasActive(), "unknown label motion registers no trip") && ok;
  }

  // ui.label gradient: hiding a label stops its trip, showing restarts it.
  {
    AnimationManager manager;
    ui::UiTreeReconciler reconciler;
    Flex host;
    host.setAnimationManager(&manager);

    Label* label = reconcileSingleLabel(reconciler, host, makeGradientLabel(), renderer);
    ok = expect(label != nullptr && manager.hasActive(), "visible gradient label animates") && ok;

    ui::UiTreeNode hidden = makeGradientLabel();
    hidden.props.emplace("visible", false);
    label = reconcileSingleLabel(reconciler, host, std::move(hidden), renderer);
    ok = expect(label != nullptr && !label->visible(), "the gradient label is hidden") && ok;
    ok = expect(!manager.hasActive(), "hiding a gradient label stops its motion") && ok;
    manager.tick(0.0F);
    ok = expect(!manager.hasActive(), "a hidden gradient label stays stopped after a tick") && ok;

    ui::UiTreeNode shown = makeGradientLabel();
    shown.props.emplace("visible", true);
    label = reconcileSingleLabel(reconciler, host, std::move(shown), renderer);
    ok = expect(label != nullptr && label->visible(), "the gradient label is visible again") && ok;
    ok = expect(manager.hasActive(), "restoring visibility restarts label motion") && ok;
  }

  // ui.label gradient motion follows effective visibility too.
  {
    AnimationManager manager;
    ui::UiTreeReconciler reconciler;
    Flex host;
    host.setAnimationManager(&manager);

    ui::UiTreeNode tree = makeNode("column");
    tree.children.push_back(makeGradientLabel());
    (void)reconciler.reconcile(host, tree, renderer);
    ok = expect(manager.hasActive(), "a gradient label under a visible ancestor animates") && ok;

    tree.props["visible"] = false;
    (void)reconciler.reconcile(host, tree, renderer);
    ok = expect(!manager.hasActive(), "a gradient label under a hidden ancestor stops") && ok;

    tree.props["visible"] = true;
    (void)reconciler.reconcile(host, tree, renderer);
    ok = expect(manager.hasActive(), "a gradient label under a shown ancestor restarts") && ok;
  }

  return ok ? 0 : 1;
}
