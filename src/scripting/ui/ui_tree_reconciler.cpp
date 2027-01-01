#include "scripting/ui/ui_tree_reconciler.h"

#include "core/input/key_chord.h"
#include "core/input/key_modifiers.h"
#include "core/input/keybind_matcher.h"
#include "core/log.h"
#include "render/core/color.h"
#include "render/core/renderer.h"
#include "render/scene/input_area.h"
#include "scripting/ui/pixel_stream_view.h"
#include "scripting/ui/ui_tree.h"
#include "shell/controls/color_picker.h"
#include "shell/controls/markdown_view.h"
#include "shell/visuals/graph.h"
#include "ui/controls/box.h"
#include "ui/controls/button.h"
#include "ui/controls/drag_source.h"
#include "ui/controls/drop_zone.h"
#include "ui/controls/fill_label.h"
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
#include "ui/style.h"
#include "util/string_utils.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <format>
#include <functional>
#include <limits>
#include <linux/input-event-codes.h>
#include <numbers>
#include <optional>
#include <unordered_set>
#include <utility>

namespace ui {
  namespace {

    constexpr Logger kLog("ui-tree");

    const double* numProp(const UiTreeNode& node, const char* key) {
      const auto it = node.props.find(key);
      return it != node.props.end() ? std::get_if<double>(&it->second) : nullptr;
    }

    const std::string* strProp(const UiTreeNode& node, const char* key) {
      const auto it = node.props.find(key);
      return it != node.props.end() ? std::get_if<std::string>(&it->second) : nullptr;
    }

    const bool* boolProp(const UiTreeNode& node, const char* key) {
      const auto it = node.props.find(key);
      return it != node.props.end() ? std::get_if<bool>(&it->second) : nullptr;
    }

    const std::vector<double>* arrayProp(const UiTreeNode& node, const char* key) {
      const auto it = node.props.find(key);
      return it != node.props.end() ? std::get_if<std::vector<double>>(&it->second) : nullptr;
    }

    const std::vector<std::string>* strArrayProp(const UiTreeNode& node, const char* key) {
      const auto it = node.props.find(key);
      return it != node.props.end() ? std::get_if<std::vector<std::string>>(&it->second) : nullptr;
    }

    const std::vector<UiOption>* optionProp(const UiTreeNode& node, const char* key) {
      const auto it = node.props.find(key);
      return it != node.props.end() ? std::get_if<std::vector<UiOption>>(&it->second) : nullptr;
    }

    // An inline sub-control node (a button's object form of `glyph`).
    const UiTreeNode* nodeProp(const UiTreeNode& node, const char* key) {
      const auto it = node.props.find(key);
      return it != node.props.end() ? std::get_if<UiTreeNode>(&it->second) : nullptr;
    }

    constexpr float kDegreesToRadians = std::numbers::pi_v<float> / 180.0F;

    // The glyph slot's `rotation` prop, validated the same way as the generic
    // compositing pass: non-finite values (NaN/inf from a plugin) are warned
    // about and dropped instead of reaching the child's transform.
    std::optional<float> validatedRotationProp(const UiTreeNode& node) {
      if (const double* rotation = numProp(node, "rotation")) {
        if (std::isfinite(*rotation)) {
          return static_cast<float>(*rotation) * kDegreesToRadians;
        }
        kLog.warn("ui tree: '{}' node prop 'rotation' expects a number of degrees; ignored", node.type);
      }
      return std::nullopt;
    }

    constexpr std::size_t kDragPayloadMaxBytes = 16 * 1024;
    constexpr std::size_t kDragIdentifierMaxBytes = 256;
    constexpr std::size_t kDropAcceptsMaxEntries = 16;

    // ui.pixelStream callback props, indexed by PixelStreamCallback.
    enum PixelStreamCallback : std::uint8_t {
      StreamMove,
      StreamDown,
      StreamUp,
      StreamCancel,
      StreamRightClick,
      StreamMiddleClick,
      StreamScroll,
      StreamTextInput,
      StreamKeyEvent,
      StreamCallbackCount,
    };
    constexpr std::array<const char*, StreamCallbackCount> kPixelStreamCallbackProps = {
        "onPointerMove", "onPointerDown", "onPointerUp", "onPointerCancel", "onRightClick",
        "onMiddleClick", "onScroll",      "onTextInput", "onKeyEvent",
    };

    bool isDragDropType(std::string_view type) { return type == "drag_source" || type == "drop_zone"; }

    bool isEffectivelyVisible(const Node* node) {
      for (const Node* current = node; current != nullptr; current = current->parent()) {
        if (!current->visible()) {
          return false;
        }
      }
      return true;
    }

    struct DragDropPropError {
      std::string prop;
      std::string reason;
    };

    std::optional<DragDropPropError>
    validateRequiredString(const UiTreeNode& node, const char* key, std::size_t maxBytes) {
      const auto it = node.props.find(key);
      if (it == node.props.end()) {
        return DragDropPropError{.prop = key, .reason = "missing"};
      }
      const auto* value = std::get_if<std::string>(&it->second);
      if (value == nullptr) {
        return DragDropPropError{.prop = key, .reason = "must be a string"};
      }
      if (value->empty()) {
        return DragDropPropError{.prop = key, .reason = "must not be empty"};
      }
      if (value->size() > maxBytes) {
        return DragDropPropError{.prop = key, .reason = "exceeds the size limit"};
      }
      return std::nullopt;
    }

    std::optional<DragDropPropError> validateDragDropProps(const UiTreeNode& node) {
      if (node.type == "drag_source") {
        if (auto error = validateRequiredString(node, "dragType", kDragIdentifierMaxBytes)) {
          return error;
        }
        if (auto error = validateRequiredString(node, "payload", kDragPayloadMaxBytes)) {
          return error;
        }
      } else if (node.type == "drop_zone") {
        if (auto error = validateRequiredString(node, "value", kDragIdentifierMaxBytes)) {
          return error;
        }
        if (auto error = validateRequiredString(node, "onDrop", kDragIdentifierMaxBytes)) {
          return error;
        }
        const auto acceptsIt = node.props.find("accepts");
        if (acceptsIt == node.props.end()) {
          return DragDropPropError{.prop = "accepts", .reason = "missing"};
        }
        const auto* accepts = std::get_if<std::vector<std::string>>(&acceptsIt->second);
        if (accepts == nullptr) {
          return DragDropPropError{.prop = "accepts", .reason = "must be a string array"};
        }
        if (accepts->size() > kDropAcceptsMaxEntries) {
          return DragDropPropError{.prop = "accepts", .reason = "has too many entries"};
        }
        for (const auto& accepted : *accepts) {
          if (accepted.empty()) {
            return DragDropPropError{.prop = "accepts", .reason = "contains an empty entry"};
          }
          if (accepted.size() > kDragIdentifierMaxBytes) {
            return DragDropPropError{.prop = "accepts", .reason = "contains an over-limit entry"};
          }
        }
      }
      if (node.props.contains("enabled") && boolProp(node, "enabled") == nullptr) {
        return DragDropPropError{.prop = "enabled", .reason = "must be a boolean"};
      }
      return std::nullopt;
    }

    // Optional-prop counterpart to validateDragDropProps: a present-but-mistyped
    // optional prop falls back to its default, but never silently.
    void warnMistypedOptionalProp(const UiTreeNode& node, const char* key, const char* expected) {
      if (node.props.contains(key)) {
        kLog.warn(
            "ui tree: '{}' key '{}': prop '{}' expects {}; default used", node.type,
            node.key.empty() ? "<unkeyed>" : node.key, key, expected
        );
      }
    }

    // Role token ("primary", "on_surface", …) with an optional alpha suffix
    // ("primary/0.6" → the role at 60% alpha, resolved live against the palette),
    // or hex ("#rrggbb[aa]"). Alpha is 0.0–1.0; hex carries its own alpha byte.
    // Per-token so scalar "color" props and the gradient "colors" array share
    // one grammar.
    std::optional<ColorSpec> parseColorToken(std::string_view token) {
      std::string_view base = token;
      float alpha = 1.0F;
      if (const auto slash = base.find('/'); slash != std::string_view::npos) {
        const std::string_view alphaText = base.substr(slash + 1);
        base = base.substr(0, slash);
        const auto* end = alphaText.data() + alphaText.size();
        if (const auto res = std::from_chars(alphaText.data(), end, alpha);
            res.ec != std::errc{} || res.ptr != end || alpha < 0.0F || alpha > 1.0F) {
          return std::nullopt;
        }
      }
      if (auto role = colorRoleFromPluginToken(base); role.has_value()) {
        return colorSpecFromRole(*role, alpha);
      }
      if (base.size() != token.size()) {
        return std::nullopt;
      }
      Color fixed;
      if (tryParseHexColor(token, fixed)) {
        return fixedColorSpec(fixed);
      }
      return std::nullopt;
    }

    std::optional<ColorSpec> parseColor(const UiTreeNode& node, const char* key) {
      const std::string* token = strProp(node, key);
      if (token == nullptr) {
        return std::nullopt;
      }
      if (auto spec = parseColorToken(*token)) {
        return spec;
      }
      kLog.warn("ui node '{}': invalid color '{}' for prop '{}'", node.type, *token, key);
      return std::nullopt;
    }

    struct ParsedGradient {
      float angleDeg = 0.0F;
      std::array<GradientColorStop, 4> stops{};
    };

    // Validates and normalizes a ui.gradient node's paint props. Two to four
    // logical stops pad into four physical stops by repeating the endpoints
    // (spreading the padding from the back when odd); a missing "stops" prop
    // spaces the colours evenly. Any invalid piece rejects the whole parse —
    // a half-parsed gradient reads as a bug, not a fallback.
    std::optional<ParsedGradient> parseGradientPaint(const UiTreeNode& node) {
      const auto* colors = strArrayProp(node, "colors");
      if (colors == nullptr) {
        kLog.warn("ui node '{}': missing 'colors' array", node.type);
        return std::nullopt;
      }
      if (colors->size() < 2 || colors->size() > 4) {
        kLog.warn("ui node '{}': 'colors' needs 2 to 4 entries, got {}", node.type, colors->size());
        return std::nullopt;
      }

      std::array<float, 4> logicalStops{};
      const auto* stops = arrayProp(node, "stops");
      if (stops != nullptr) {
        if (stops->size() != colors->size()) {
          kLog.warn("ui node '{}': 'stops' has {} entries for {} colors", node.type, stops->size(), colors->size());
          return std::nullopt;
        }
        for (std::size_t i = 0; i < stops->size(); ++i) {
          const double stop = (*stops)[i];
          if (!std::isfinite(stop) || stop < 0.0 || stop > 1.0) {
            kLog.warn("ui node '{}': stop {} out of range [0, 1] ({})", node.type, i, stop);
            return std::nullopt;
          }
          if (i > 0 && stop < (*stops)[i - 1]) {
            kLog.warn("ui node '{}': 'stops' must be non-decreasing", node.type);
            return std::nullopt;
          }
          logicalStops[i] = static_cast<float>(stop);
        }
      } else {
        const auto divisor = static_cast<float>(colors->size() - 1);
        for (std::size_t i = 0; i < colors->size(); ++i) {
          logicalStops[i] = static_cast<float>(i) / divisor;
        }
      }

      float angleDeg = 0.0F;
      if (const std::string* direction = strProp(node, "direction")) {
        if (*direction == "vertical") {
          angleDeg = 90.0F;
        } else if (*direction != "horizontal") {
          kLog.warn("ui node '{}': unknown direction '{}'", node.type, *direction);
          return std::nullopt;
        }
      }
      if (const double* angle = numProp(node, "angleDeg")) {
        if (!std::isfinite(*angle)) {
          kLog.warn("ui node '{}': angleDeg must be finite", node.type);
          return std::nullopt;
        }
        angleDeg = static_cast<float>(*angle);
      }

      ParsedGradient parsed;
      parsed.angleDeg = angleDeg;
      const std::size_t beginPad = (4 - colors->size()) / 2;
      for (std::size_t i = 0; i < parsed.stops.size(); ++i) {
        const std::size_t logical = std::clamp<std::size_t>(i >= beginPad ? i - beginPad : 0, 0, colors->size() - 1);
        auto spec = parseColorToken((*colors)[logical]);
        if (!spec) {
          kLog.warn("ui node '{}': unknown color '{}'", node.type, (*colors)[logical]);
          return std::nullopt;
        }
        parsed.stops[i] = GradientColorStop{.position = logicalStops[logical], .color = *spec};
      }
      return parsed;
    }

    struct ParsedMotion {
      GradientMotion motion = GradientMotion::None;
      float durationMs = 0.0F;
      float from = 0.0F;
      float to = 0.0F;
    };

    // Motion is separable from paint: a bad token or number falls back to a
    // static gradient rather than a half-configured animation. Shared by
    // ui.gradient and ui.label so the two cannot drift apart.
    ParsedMotion parseGradientMotion(const UiTreeNode& node) {
      ParsedMotion parsed;
      const std::string* token = strProp(node, "motion");
      if (token == nullptr || *token == "none") {
        return parsed;
      }
      GradientMotion motion = GradientMotion::None;
      bool valid = true;
      if (*token == "loop") {
        motion = GradientMotion::Loop;
      } else if (*token == "ping-pong") {
        motion = GradientMotion::PingPong;
      } else {
        kLog.warn("ui node '{}': unknown motion '{}'", node.type, *token);
        valid = false;
      }
      const double* duration = numProp(node, "duration");
      const double* offsetFrom = numProp(node, "offsetFrom");
      const double* offsetTo = numProp(node, "offsetTo");
      if (valid && (duration == nullptr || !std::isfinite(*duration) || *duration <= 0.0)) {
        kLog.warn("ui node '{}': motion needs a finite positive 'duration'", node.type);
        valid = false;
      }
      if (valid
          && ((offsetFrom != nullptr && !std::isfinite(*offsetFrom))
              || (offsetTo != nullptr && !std::isfinite(*offsetTo)))) {
        kLog.warn("ui node '{}': motion offsets must be finite", node.type);
        valid = false;
      }
      if (!valid) {
        return parsed;
      }
      parsed.motion = motion;
      parsed.durationMs = static_cast<float>(*duration);
      parsed.from = offsetFrom != nullptr ? static_cast<float>(*offsetFrom) : 0.0F;
      parsed.to = offsetTo != nullptr ? static_cast<float>(*offsetTo) : 1.0F;
      return parsed;
    }

    std::optional<FontWeight> parseFontWeight(const UiTreeNode& node) {
      const std::string* token = strProp(node, "fontWeight");
      if (token == nullptr) {
        return std::nullopt;
      }
      if (*token == "thin") {
        return FontWeight::Thin;
      }
      if (*token == "light") {
        return FontWeight::Light;
      }
      if (*token == "normal") {
        return FontWeight::Normal;
      }
      if (*token == "medium") {
        return FontWeight::Medium;
      }
      if (*token == "semibold") {
        return FontWeight::SemiBold;
      }
      if (*token == "bold") {
        return FontWeight::Bold;
      }
      if (*token == "heavy") {
        return FontWeight::Heavy;
      }
      kLog.warn("ui node '{}': unknown fontWeight '{}'", node.type, *token);
      return std::nullopt;
    }

    std::optional<FlexAlign> parseAlign(const UiTreeNode& node) {
      const std::string* token = strProp(node, "align");
      if (token == nullptr) {
        return std::nullopt;
      }
      if (*token == "start") {
        return FlexAlign::Start;
      }
      if (*token == "center") {
        return FlexAlign::Center;
      }
      if (*token == "end") {
        return FlexAlign::End;
      }
      if (*token == "stretch") {
        return FlexAlign::Stretch;
      }
      kLog.warn("ui node '{}': unknown align '{}'", node.type, *token);
      return std::nullopt;
    }

    std::optional<FlexJustify> parseJustify(const UiTreeNode& node) {
      const std::string* token = strProp(node, "justify");
      if (token == nullptr) {
        return std::nullopt;
      }
      if (*token == "start") {
        return FlexJustify::Start;
      }
      if (*token == "center") {
        return FlexJustify::Center;
      }
      if (*token == "end") {
        return FlexJustify::End;
      }
      if (*token == "space_between") {
        return FlexJustify::SpaceBetween;
      }
      kLog.warn("ui node '{}': unknown justify '{}'", node.type, *token);
      return std::nullopt;
    }

    std::optional<TextAlign> parseTextAlign(const UiTreeNode& node) {
      const std::string* token = strProp(node, "textAlign");
      if (token == nullptr) {
        return std::nullopt;
      }
      if (*token == "start") {
        return TextAlign::Start;
      }
      if (*token == "center") {
        return TextAlign::Center;
      }
      if (*token == "end") {
        return TextAlign::End;
      }
      kLog.warn("ui node '{}': unknown textAlign '{}'", node.type, *token);
      return std::nullopt;
    }

    std::optional<ButtonVariant> parseButtonVariant(const UiTreeNode& node) {
      const std::string* token = strProp(node, "variant");
      if (token == nullptr) {
        return std::nullopt;
      }
      if (*token == "default") {
        return ButtonVariant::Default;
      }
      if (*token == "primary") {
        return ButtonVariant::Primary;
      }
      if (*token == "secondary") {
        return ButtonVariant::Secondary;
      }
      if (*token == "destructive") {
        return ButtonVariant::Destructive;
      }
      if (*token == "outline") {
        return ButtonVariant::Outline;
      }
      if (*token == "ghost") {
        return ButtonVariant::Ghost;
      }
      kLog.warn("ui node '{}': unknown button variant '{}'", node.type, *token);
      return std::nullopt;
    }

    // Named control-height tier, in unscaled logical pixels. Callers scale it.
    // Distinct from ui.glyph's numeric `size`; use `height` for exact pixels.
    std::optional<float> parseControlSize(const UiTreeNode& node) {
      const std::string* token = strProp(node, "controlSize");
      if (token == nullptr) {
        if (node.props.contains("controlSize")) {
          kLog.warn(
              "ui node '{}': controlSize expects 'sm'/'md'/'lg', not a number - use 'height' for exact pixels",
              node.type
          );
        }
        return std::nullopt;
      }
      if (*token == "sm") {
        return Style::controlHeightSm;
      }
      if (*token == "md") {
        return Style::controlHeight;
      }
      if (*token == "lg") {
        return Style::controlHeightLg;
      }
      kLog.warn("ui node '{}': unknown controlSize '{}'", node.type, *token);
      return std::nullopt;
    }

    InputArea* inputAreaFromSlot(Node* node) { return dynamic_cast<InputArea*>(node); }

    // The Node that a control's children reconcile into. Flex containers host
    // their children directly; a wrapped Flex hosts them in its inner Flex; a
    // ScrollView hosts them in its inner content Flex. Any other control
    // returns nullptr: it cannot have children.
    Node* childContainer(const std::string& type, Node* node) {
      if (node == nullptr) {
        return nullptr;
      }
      if (type == "column" || type == "row") {
        if (auto* inputArea = inputAreaFromSlot(node)) {
          const auto& kids = inputArea->children();
          return kids.empty() ? nullptr : kids.front().get();
        }
        return node;
      }
      if (type == "drag_source" || type == "drop_zone") {
        return node;
      }
      if (type == "scroll") {
        return static_cast<ScrollView*>(node)->content();
      }
      return nullptr;
    }

    std::vector<float> toFloatSeries(const std::vector<double>& values) {
      std::vector<float> out;
      out.reserve(values.size());
      for (double v : values) {
        out.push_back(std::clamp(static_cast<float>(v), 0.0F, 1.0F));
      }
      return out;
    }

    // ui.fillLabel `fillRanges`: a flat {first1, last1, first2, last2, ...} array of 1-based inclusive
    // byte indices (string.find results) mapped to 0-based [start, end) ranges. A malformed pair
    // becomes an empty range that FillLabel skips, so later pairs keep their segment index.
    std::vector<FillRange> parseFillRanges(const std::vector<double>& values) {
      constexpr auto kMaxByteIndex = static_cast<double>(std::numeric_limits<std::uint32_t>::max());
      std::vector<FillRange> out;
      out.reserve(values.size() / 2);
      for (std::size_t i = 0; i + 1 < values.size(); i += 2) {
        const double first = values[i];
        const double last = values[i + 1];
        const bool valid = first >= 1.0
            && last >= first
            && last <= kMaxByteIndex
            && std::floor(first) == first
            && std::floor(last) == last;
        out.push_back(
            valid
                ? FillRange{.startByte = static_cast<std::size_t>(first) - 1, .endByte = static_cast<std::size_t>(last)}
                : FillRange{}
        );
      }
      return out;
    }

    template <typename Control> Control* controlFromSlot(Node* node) {
      if (node == nullptr) {
        return nullptr;
      }
      if (auto* control = dynamic_cast<Control*>(node)) {
        return control;
      }
      if (auto* inputArea = dynamic_cast<InputArea*>(node)) {
        const auto& kids = inputArea->children();
        if (!kids.empty()) {
          return dynamic_cast<Control*>(kids.front().get());
        }
      }
      return nullptr;
    }

    // A callback prop with an empty name counts as unset. Callback wiring is
    // change-detected against the slot's empty-string default, so an empty
    // name would never wire a handler, but it WOULD create a wrapper that
    // swallows clicks/hover meant for ancestors and sits in tab order dead.
    const std::string* callbackProp(const UiTreeNode& node, const char* key) {
      const std::string* name = strProp(node, key);
      return name != nullptr && !name->empty() ? name : nullptr;
    }

    // Only these types can carry an InputArea wrapper (see createControl).
    bool wrappableType(const std::string& type) {
      return type == "box" || type == "image" || type == "row" || type == "column" || type == "graph";
    }

    // The props that make a wrappable type need its InputArea: pointer tracking
    // for a graph, click/hover for the rest.
    bool wantsInputAreaWrapper(const UiTreeNode& want) {
      if (want.type == "graph") {
        return callbackProp(want, "onPointerMove") != nullptr || callbackProp(want, "onPointerLeave") != nullptr;
      }
      return callbackProp(want, "onClick") != nullptr
          || callbackProp(want, "onHover") != nullptr
          || strProp(want, "tooltip") != nullptr;
    }

    // If a reconcile flips that need, the existing node cannot be reused (its
    // structure no longer matches), so it is rebuilt like a type change.
    bool clickableWrapMismatch(const UiTreeNode& want, Node* node) {
      if (!wrappableType(want.type)) {
        return false;
      }
      return wantsInputAreaWrapper(want) != (inputAreaFromSlot(node) != nullptr);
    }

    // InputArea never self-sizes; box/image mirror explicit sizes, but a
    // content-sized flex needs its child measurement forwarded.
    class ClickWrap final : public InputArea {
    protected:
      LayoutSize doMeasure(Renderer& renderer, const LayoutConstraints& constraints) override {
        if (!children().empty()) {
          const LayoutSize measured = children().front()->measure(renderer, constraints);
          setSize(measured.width, measured.height);
          return measured;
        }
        return InputArea::doMeasure(renderer, constraints);
      }

      void doArrange(Renderer& renderer, const LayoutRect& rect) override {
        setPosition(rect.x, rect.y);
        setSize(rect.width, rect.height);
        if (!children().empty()) {
          children().front()->arrange(
              renderer, LayoutRect{.x = 0.0F, .y = 0.0F, .width = rect.width, .height = rect.height}
          );
        }
      }
    };

    std::unique_ptr<Node> wrapClickable(std::unique_ptr<Node> control, bool acceptClicks) {
      auto inputArea = std::make_unique<ClickWrap>();
      // A hover-only wrapper must not swallow clicks meant for ancestors.
      inputArea->setAcceptedButtons(acceptClicks ? InputArea::buttonMask(BTN_LEFT) : 0);
      if (acceptClicks) {
        inputArea->setFocusable(true);
      }
      inputArea->addChild(std::move(control));
      return inputArea;
    }

    void wireWrapperActivation(InputArea* inputArea, const std::function<void()>& sink) {
      // A wrapper created hover-only starts with an empty button mask.
      inputArea->setAcceptedButtons(InputArea::buttonMask(BTN_LEFT));
      inputArea->setOnClick([sink](const InputArea::PointerData&) { sink(); });
      inputArea->setFocusable(true);
      inputArea->setOnKeyDown([sink](const InputArea::KeyData& key) {
        if (key.pressed && KeybindMatcher::matches(KeybindAction::Validate, key.sym, key.modifiers)) {
          sink();
        }
      });
    }

    // Wrapper input handlers deviate from the retain-absent-props default:
    // when onClick/onHover disappears while the other callback keeps the
    // wrapper alive, the stale handler must go with it; a retained one would
    // leave an invisible node that swallows clicks and sits in tab order as a
    // keyboard-activatable ghost.
    void clearWrapperActivation(InputArea* inputArea) {
      inputArea->setAcceptedButtons(0);
      inputArea->setFocusable(false);
      inputArea->setOnClick(nullptr);
      inputArea->setOnKeyDown(nullptr);
      // setOnClick(fn) auto-selects the pointer cursor; drop it with the click.
      inputArea->setCursorShape(0);
    }

    void clearWrapperHover(InputArea* inputArea) {
      inputArea->setOnEnter(nullptr);
      inputArea->setOnLeave(nullptr);
    }

    // Compositing props accepted by every control. They affect painting, hit-testing, and bounds only:
    // layout never reflows, so scripts can drive them per frame for slides, marquees, and reveals.
    // `clip` is intentionally not here: only Flex-backed containers expose a scriptable clip-children
    // flag. Label resets clipping on text changes, and Image/Scroll enable it themselves.
    const std::unordered_set<std::string> kCompositingProps = {"translateX", "translateY", "scale",
                                                               "scaleX",     "scaleY",     "rotation"};

    // Known prop keys per control type: an unknown prop is a loud skip, not a
    // silent no-op, so typos in plugin code surface immediately.
    const std::unordered_set<std::string>& knownProps(const std::string& type) {
      static const std::unordered_set<std::string> kCommon = {"width", "height", "flexGrow", "opacity", "visible"};
      static const std::unordered_set<std::string> kFlex = {
          "width",       "height",   "flexGrow",  "opacity", "visible", "gap",     "padding",
          "paddingH",    "paddingV", "align",     "justify", "fill",    "radius",  "border",
          "borderWidth", "minWidth", "minHeight", "onClick", "onHover", "tooltip", "clip"
      };
      static const std::unordered_set<std::string> kBox = {"width",   "height",  "flexGrow", "opacity",     "visible",
                                                           "fill",    "radius",  "border",   "borderWidth", "softness",
                                                           "onClick", "onHover", "tooltip"};
      static const std::unordered_set<std::string> kLabel = {
          "width",  "height",     "flexGrow", "opacity",   "visible",   "text",       "fontSize",
          "color",  "fontWeight", "maxWidth", "maxLines",  "textAlign", "fontFamily", "baseline",
          "shadow", "colors",     "stops",    "direction", "angleDeg",  "motion",     "duration",
          "offset", "offsetFrom", "offsetTo", "glowRadius"
      };
      static const std::unordered_set<std::string> kFillLabel = {"width",       "height",   "flexGrow",  "opacity",
                                                                 "visible",     "text",     "fontSize",  "color",
                                                                 "fontWeight",  "maxWidth", "textAlign", "fontFamily",
                                                                 "baseline",    "shadow",   "fillColor", "fillRanges",
                                                                 "fillProgress"};
      static const std::unordered_set<std::string> kGlyph = {"width",   "height", "flexGrow", "opacity",
                                                             "visible", "name",   "size",     "color"};
      static const std::unordered_set<std::string> kImage = {"width",   "height",      "flexGrow", "opacity",
                                                             "visible", "path",        "radius",   "fit",
                                                             "border",  "borderWidth", "colorize", "onClick",
                                                             "onHover", "tooltip"};
      static const std::unordered_set<std::string> kPixelStream = {
          "width",        "height",        "flexGrow",      "opacity",       "visible",     "path",
          "radius",       "fit",           "onPointerMove", "onPointerDown", "onPointerUp", "onPointerCancel",
          "onRightClick", "onMiddleClick", "onScroll",      "onTextInput",   "onKeyEvent",
      };
      static const std::unordered_set<std::string> kColorPicker = {
          "width",  "flexGrow", "opacity", "visible",  "value",       "alpha",
          "inputs", "swatches", "enabled", "onChange", "onChangeEnd",
      };
      static const std::unordered_set<std::string> kSeparator = {"width",   "height",  "flexGrow",
                                                                 "opacity", "visible", "thickness",
                                                                 "color",   "spacing", "orientation"};
      static const std::unordered_set<std::string> kProgress = {"width",   "height",   "flexGrow",   "opacity",
                                                                "visible", "progress", "fill",       "track",
                                                                "radius",  "marker",   "markerColor"};
      static const std::unordered_set<std::string> kRing = {"width",    "height", "flexGrow", "opacity",  "visible",
                                                            "progress", "fill",   "track",    "thickness"};
      static const std::unordered_set<std::string> kGradient = {"width",      "height",   "flexGrow", "opacity",
                                                                "visible",    "colors",   "stops",    "direction",
                                                                "angleDeg",   "motion",   "duration", "offset",
                                                                "offsetFrom", "offsetTo", "radius",   "softness"};
      static const std::unordered_set<std::string> kButton = {"width",       "height",  "flexGrow",     "opacity",
                                                              "visible",     "text",    "glyph",        "fontSize",
                                                              "glyphSize",   "variant", "contentAlign", "enabled",
                                                              "selected",    "onClick", "onRightClick", "tooltip",
                                                              "controlSize", "onHover"};
      static const std::unordered_set<std::string> kGraph = {
          "width", "height", "flexGrow",  "opacity",     "visible",       "values",        "values2",
          "color", "color2", "lineWidth", "fillOpacity", "onPointerMove", "onPointerLeave"
      };
      static const std::unordered_set<std::string> kInput = {"width",        "height",   "flexGrow",    "opacity",
                                                             "visible",      "value",    "placeholder", "fontSize",
                                                             "enabled",      "password", "multiline",   "focus",
                                                             "onChange",     "onSubmit", "controlSize", "submitOnEnter",
                                                             "frameVisible", "selectAll"};
      static const std::unordered_set<std::string> kMarkdown = {"width",   "height",  "flexGrow",
                                                                "opacity", "visible", "text"};
      static const std::unordered_set<std::string> kSelect = {"width",       "height",   "flexGrow",      "opacity",
                                                              "visible",     "options",  "selectedIndex", "enabled",
                                                              "placeholder", "onChange", "controlSize"};
      static const std::unordered_set<std::string> kSegmented = {"width",         "height",  "flexGrow",
                                                                 "opacity",       "visible", "options",
                                                                 "selectedIndex", "enabled", "onChange"};
      static const std::unordered_set<std::string> kSlider = {"width",      "height",  "flexGrow", "opacity",
                                                              "visible",    "min",     "max",      "step",
                                                              "value",      "enabled", "onChange", "onDragEnd",
                                                              "controlSize"};
      static const std::unordered_set<std::string> kToggle = {"width",   "height",  "flexGrow", "opacity",
                                                              "visible", "checked", "enabled",  "onChange"};
      static const std::unordered_set<std::string> kScroll = {
          "width",   "height",        "flexGrow", "opacity",           "visible",  "fill",     "radius",
          "border",  "borderWidth",   "gap",      "padding",           "paddingH", "paddingV", "align",
          "justify", "stickToBottom", "onScroll", "scrollToBottomRev", "revealKey"
      };
      static const std::unordered_set<std::string> kDragSource = {
          "width",           "height",         "flexGrow",   "opacity",  "visible", "gap",     "padding",
          "paddingH",        "paddingV",       "align",      "justify",  "fill",    "radius",  "border",
          "borderWidth",     "minWidth",       "minHeight",  "dragType", "payload", "enabled", "tooltip",
          "previewAncestor", "liftFromLayout", "grabCursor", "onClick",  "clip"
      };
      static const std::unordered_set<std::string> kDropZone = {
          "width",       "height",       "flexGrow",  "opacity", "visible", "gap",    "padding",
          "paddingH",    "paddingV",     "align",     "justify", "fill",    "radius", "border",
          "borderWidth", "minWidth",     "minHeight", "accepts", "value",   "onDrop", "direction",
          "enabled",     "expandOnDrag", "hitSlop",   "clip"
      };

      if (type == "column" || type == "row") {
        return kFlex;
      }
      if (type == "box") {
        return kBox;
      }
      if (type == "label") {
        return kLabel;
      }
      if (type == "fill_label") {
        return kFillLabel;
      }
      if (type == "glyph") {
        return kGlyph;
      }
      if (type == "image") {
        return kImage;
      }
      if (type == "pixel_stream") {
        return kPixelStream;
      }
      if (type == "color_picker") {
        return kColorPicker;
      }
      if (type == "separator") {
        return kSeparator;
      }
      if (type == "progress") {
        return kProgress;
      }
      if (type == "ring") {
        return kRing;
      }
      if (type == "gradient") {
        return kGradient;
      }
      if (type == "button") {
        return kButton;
      }
      if (type == "graph") {
        return kGraph;
      }
      if (type == "input") {
        return kInput;
      }
      if (type == "markdown") {
        return kMarkdown;
      }
      if (type == "select") {
        return kSelect;
      }
      if (type == "segmented") {
        return kSegmented;
      }
      if (type == "slider") {
        return kSlider;
      }
      if (type == "toggle") {
        return kToggle;
      }
      if (type == "scroll") {
        return kScroll;
      }
      if (type == "drag_source") {
        return kDragSource;
      }
      if (type == "drop_zone") {
        return kDropZone;
      }
      return kCommon;
    }

  } // namespace

  struct UiTreeReconciler::Slot {
    std::string type;
    std::string key;
    Node* node = nullptr;
    std::string callbackName;             // last-wired button onClick / control onChange target
    std::string rightCallbackName;        // last-wired button onRightClick target
    std::string hoverCallbackName;        // last-wired onHover target (button/box/image/row/column)
    std::string submitCallbackName;       // last-wired input onSubmit target
    std::string dragEndCallbackName;      // last-wired slider onDragEnd target
    std::string pointerMoveCallbackName;  // last-wired graph onPointerMove target
    std::string pointerLeaveCallbackName; // last-wired graph onPointerLeave target
    std::string pointerStreamKey; // coalescing stream shared by this graph's or pixel stream's pointer callbacks
    // Last-wired ui.pixelStream callback targets, indexed by PixelStreamCallback.
    std::array<std::string, StreamCallbackCount> pixelStreamCallbackNames;
    std::string imagePath;              // last-applied resolved image source
    std::string colorValue;             // last-applied colorPicker value prop
    std::string lastText;               // markdown source cache - setMarkdown re-parses, only call on change
    std::string revealKey;              // last-applied scroll revealKey, empty while no child carries it
    float lastMarkdownScale = 0.0F;     // content scale baked into the parsed markdown
    float lastMarkdownFontScale = 0.0F; // text-only multiplier baked into the parsed markdown
    // Controlled-with-change-detection: a value-driven control (toggle/slider/
    // select) only re-applies its declared value when it differs from the last
    // applied one, so an async re-render never fights an optimistic local change.
    std::optional<double> lastScalar;
    std::vector<UiOption> segmentOptions; // last applied ui.segmented options
    bool seeded = false;                  // an uncontrolled input has had its initial value applied
    std::vector<Slot> children;
  };

  UiTreeReconciler::UiTreeReconciler()
      : m_defaultFontWeight(FontWeight::Normal), m_dragDropController(std::make_unique<DragDropController>()) {
    m_dragDropController->setDropCallback([this](std::string callback, std::string payload, std::string target) {
      if (m_sink) {
        m_sink(ControlCallback{std::move(callback), std::move(payload), std::move(target), false});
      }
    });
  }

  UiTreeReconciler::~UiTreeReconciler() { reset(); }

  void UiTreeReconciler::setScale(float scale) {
    m_scale = scale;
    m_dragDropController->setScale(scale);
  }

  void UiTreeReconciler::setFontScale(float scale) { m_fontScale = scale; }

  void UiTreeReconciler::setDragDropEnabled(bool enabled) {
    if (m_dragDropEnabled == enabled) {
      return;
    }
    if (!enabled) {
      m_dragDropController->cancel();
    }
    m_dragDropEnabled = enabled;
  }

  void UiTreeReconciler::setDragDropOverlayRoot(Node* root) { m_dragDropController->setOverlayRoot(root); }

  void UiTreeReconciler::cancelDragDrop() { m_dragDropController->cancel(); }

  bool UiTreeReconciler::reconcile(Flex& host, const UiTreeNode& tree, Renderer& renderer) {
    std::vector<UiTreeNode> desired;
    desired.push_back(tree); // single root child of the host container
    return syncChildren(host, m_rootSlots, desired, renderer);
  }

  void UiTreeReconciler::reset() {
    m_dragDropController->cancel();
    // The host tree is gone, so any hover or graph pointer session it was
    // reporting has ended. The slots still name it; the Nodes they point at are
    // already freed.
    closeHover();
    closePointer();
    m_rootSlots.clear();
  }

  std::unique_ptr<Node> UiTreeReconciler::createControl(const UiTreeNode& desired) {
    if (isDragDropType(desired.type) && !m_dragDropEnabled) {
      kLog.error("ui tree: '{}' is only supported in plugin panels and bar widgets; node skipped", desired.type);
      return nullptr;
    }
    // ui.* flex containers default to stretching children across the cross axis
    // (like CSS flexbox), so a column fills its width without every plugin having
    // to say so. Override per node with `align`. (Flex's own C++ default is
    // Center, which the native shell relies on; only the ui.* layer changes.)
    if (desired.type == "column") {
      auto flex = std::make_unique<Flex>();
      flex->setDirection(FlexDirection::Vertical);
      flex->setAlign(FlexAlign::Stretch);
      if (wantsInputAreaWrapper(desired)) {
        return wrapClickable(std::move(flex), callbackProp(desired, "onClick") != nullptr);
      }
      return flex;
    }
    if (desired.type == "row") {
      auto flex = std::make_unique<Flex>();
      flex->setDirection(FlexDirection::Horizontal);
      flex->setAlign(FlexAlign::Stretch);
      if (wantsInputAreaWrapper(desired)) {
        return wrapClickable(std::move(flex), callbackProp(desired, "onClick") != nullptr);
      }
      return flex;
    }
    if (desired.type == "drag_source") {
      auto source = std::make_unique<DragSource>(m_dragDropController.get());
      source->setDirection(FlexDirection::Horizontal);
      source->setAlign(FlexAlign::Stretch);
      return source;
    }
    if (desired.type == "drop_zone") {
      auto zone = std::make_unique<DropZone>(m_dragDropController.get());
      zone->setDirection(FlexDirection::Vertical);
      zone->setAlign(FlexAlign::Stretch);
      return zone;
    }
    if (desired.type == "box") {
      if (wantsInputAreaWrapper(desired)) {
        return wrapClickable(std::make_unique<Box>(), callbackProp(desired, "onClick") != nullptr);
      }
      return std::make_unique<Box>();
    }
    if (desired.type == "label") {
      return std::make_unique<Label>();
    }
    if (desired.type == "fill_label") {
      return std::make_unique<FillLabel>();
    }
    if (desired.type == "glyph") {
      return std::make_unique<Glyph>();
    }
    if (desired.type == "image") {
      if (wantsInputAreaWrapper(desired)) {
        return wrapClickable(std::make_unique<Image>(), callbackProp(desired, "onClick") != nullptr);
      }
      return std::make_unique<Image>();
    }
    if (desired.type == "pixel_stream") {
      return std::make_unique<PixelStreamView>();
    }
    if (desired.type == "color_picker") {
      return std::make_unique<ColorPicker>();
    }
    if (desired.type == "separator") {
      return std::make_unique<Separator>();
    }
    if (desired.type == "spacer") {
      return std::make_unique<Spacer>();
    }
    if (desired.type == "progress") {
      return std::make_unique<ProgressBar>();
    }
    if (desired.type == "ring") {
      return std::make_unique<Ring>();
    }
    if (desired.type == "gradient") {
      return std::make_unique<Gradient>();
    }
    if (desired.type == "button") {
      return std::make_unique<Button>();
    }
    if (desired.type == "graph") {
      if (wantsInputAreaWrapper(desired)) {
        return wrapClickable(std::make_unique<Graph>(), /*acceptClicks=*/false);
      }
      return std::make_unique<Graph>();
    }
    if (desired.type == "input") {
      return std::make_unique<Input>();
    }
    if (desired.type == "markdown") {
      return std::make_unique<MarkdownView>();
    }
    if (desired.type == "select") {
      return std::make_unique<Select>();
    }
    if (desired.type == "segmented") {
      return std::make_unique<Segmented>();
    }
    if (desired.type == "slider") {
      return std::make_unique<Slider>();
    }
    if (desired.type == "toggle") {
      return std::make_unique<Toggle>();
    }
    if (desired.type == "scroll") {
      auto scroll = std::make_unique<ScrollView>();
      scroll->setContentScale(m_scale);
      scroll->content()->setAlign(FlexAlign::Stretch); // match the ui.* column/row default
      return scroll;
    }
    kLog.warn("ui tree: unknown control type '{}', node skipped", desired.type);
    return nullptr;
  }

  bool UiTreeReconciler::syncChildren(
      Node& parent, std::vector<Slot>& slots, const std::vector<UiTreeNode>& desired, Renderer& renderer
  ) {
    // Fast path: the (type, key) sequence is unchanged, so update props in place.
    bool sequenceMatches = slots.size() == desired.size();
    if (sequenceMatches) {
      for (std::size_t i = 0; i < slots.size(); ++i) {
        if (slots[i].type != desired[i].type
            || slots[i].key != desired[i].key
            || clickableWrapMismatch(desired[i], slots[i].node)
            || (isDragDropType(desired[i].type) && !m_dragDropEnabled)) {
          sequenceMatches = false;
          break;
        }
      }
    }

    bool structureChanged = false;
    if (!sequenceMatches) {
      structureChanged = true;
      // Detach the current children, then re-add in desired order, reusing a
      // detached control whose (type, key) matches; everything else is created
      // fresh and unmatched leftovers are dropped.
      struct Detached {
        Slot slot;
        std::unique_ptr<Node> node;
        bool used = false;
      };
      std::vector<Detached> detached;
      detached.reserve(slots.size());
      for (auto& slot : slots) {
        if (slot.node != nullptr) {
          m_dragDropController->cancelIfParticipantIn(slot.node);
          auto owned = parent.removeChild(slot.node);
          detached.push_back(Detached{.slot = std::move(slot), .node = std::move(owned)});
        }
      }
      slots.clear();
      slots.reserve(desired.size());

      for (const auto& want : desired) {
        Detached* match = nullptr;
        for (auto& candidate : detached) {
          if (candidate.used
              || (isDragDropType(want.type) && !m_dragDropEnabled)
              || candidate.slot.type != want.type
              || candidate.slot.key != want.key
              || clickableWrapMismatch(want, candidate.node.get())) {
            continue;
          }
          match = &candidate;
          break;
        }
        if (match != nullptr) {
          match->used = true;
          Slot slot = std::move(match->slot);
          slot.node = parent.addChild(std::move(match->node));
          slots.push_back(std::move(slot));
          continue;
        }

        auto control = createControl(want);
        if (control == nullptr) {
          continue;
        }
        Slot slot;
        slot.type = want.type;
        slot.key = want.key;
        slot.node = parent.addChild(std::move(control));
        slots.push_back(std::move(slot));
      }

      for (const auto& leftover : detached) {
        if (leftover.used) {
          continue;
        }
        if (subtreeOwnsHover(leftover.slot)) {
          closeHover();
        }
        if (subtreeOwnsPointer(leftover.slot)) {
          closePointer();
        }
      }
    }

    // Apply props and recurse. With a sequence mismatch slots were rebuilt above
    // and may be shorter than `desired` (unknown types skipped).
    std::size_t slotIndex = 0;
    for (const auto& want : desired) {
      if (slotIndex >= slots.size()) {
        break;
      }
      Slot& slot = slots[slotIndex];
      if (slot.type != want.type || slot.key != want.key) {
        continue; // skipped unknown type
      }
      ++slotIndex;
      applyProps(slot, want, renderer);
      Node* container = childContainer(want.type, slot.node);
      if (slot.node != nullptr && !want.children.empty()) {
        if (container == nullptr) {
          kLog.warn("ui tree: '{}' cannot have children, {} dropped", want.type, want.children.size());
        } else {
          structureChanged |= syncChildren(*container, slot.children, want.children, renderer);
        }
      } else if (container != nullptr && want.children.empty() && !slot.children.empty()) {
        structureChanged |= syncChildren(*container, slot.children, {}, renderer);
      }
      if (want.type == "scroll" && slot.node != nullptr) {
        syncScrollReveal(slot, want);
      }
    }
    return structureChanged;
  }

  const UiTreeReconciler::Slot*
  UiTreeReconciler::findKeyedSlot(const std::vector<Slot>& slots, const std::string& key) {
    for (const auto& slot : slots) {
      if (slot.key == key) {
        return &slot;
      }
      if (const Slot* match = findKeyedSlot(slot.children, key)) {
        return match;
      }
    }
    return nullptr;
  }

  void UiTreeReconciler::syncScrollReveal(Slot& slot, const UiTreeNode& desired) {
    const std::string* revealKey = strProp(desired, "revealKey");
    if (revealKey == nullptr || revealKey->empty()) {
      slot.revealKey.clear();
      return;
    }
    // Looked up before the unchanged check, so a key whose child is missing is
    // forgotten and the reveal lands on the render that adds or restores it.
    const Slot* target = findKeyedSlot(slot.children, *revealKey);
    if (target == nullptr) {
      slot.revealKey.clear();
      return;
    }
    if (*revealKey == slot.revealKey) {
      return;
    }
    slot.revealKey = *revealKey;
    static_cast<ScrollView*>(slot.node)->requestScrollIntoView(target->node);
  }

  void UiTreeReconciler::syncWrapperCallbacks(Slot& slot, const UiTreeNode& desired, Node* node) {
    InputArea* inputArea = inputAreaFromSlot(node);
    if (const std::string* onClick = callbackProp(desired, "onClick"); onClick != nullptr) {
      if (*onClick != slot.callbackName) {
        slot.callbackName = *onClick;
        if (inputArea != nullptr) {
          wireWrapperActivation(inputArea, [this, name = slot.callbackName] {
            if (m_sink) {
              m_sink(ControlCallback{name});
            }
          });
        }
      }
    } else if (!slot.callbackName.empty()) {
      slot.callbackName.clear();
      if (inputArea != nullptr) {
        clearWrapperActivation(inputArea);
      }
    }
    if (const std::string* onHover = callbackProp(desired, "onHover"); onHover != nullptr) {
      if (*onHover != slot.hoverCallbackName) {
        releaseHover(node);
        slot.hoverCallbackName = *onHover;
        if (inputArea != nullptr) {
          inputArea->setOnEnter([this, name = slot.hoverCallbackName, key = desired.key,
                                 node](const InputArea::PointerData&) { openHover(name, key, node); });
          inputArea->setOnLeave([this, node] { releaseHover(node); });
        }
      }
    } else if (!slot.hoverCallbackName.empty()) {
      releaseHover(node);
      slot.hoverCallbackName.clear();
      if (inputArea != nullptr) {
        clearWrapperHover(inputArea);
      }
    }
    // Tooltip on wrappable containers, unconditional so a dropped tooltip
    // clears on the retained InputArea. Empty routes to clearTooltip().
    if (inputArea != nullptr) {
      const std::string* tooltip = strProp(desired, "tooltip");
      if (tooltip != nullptr && !tooltip->empty()) {
        inputArea->setTooltip(*tooltip);
      } else {
        inputArea->clearTooltip();
      }
    }
  }

  // Hover is state the plugin mirrors, so every "true" owes a "false". Exactly
  // one InputArea is hovered at a time, so tracking the one node that opened the
  // hover is enough to close it when that node is dropped, rewired, or reset
  // away. None of those reach the dispatcher's leave path, which only tracks
  // areas still in the scene.
  void UiTreeReconciler::openHover(const std::string& name, const std::string& key, const Node* owner) {
    if (m_hoveredOwner == owner) {
      return;
    }
    closeHover();
    m_hoveredCallback = name;
    m_hoveredKey = key;
    m_hoveredOwner = owner;
    if (m_sink) {
      m_sink(ControlCallback{name, "true", key});
    }
  }

  void UiTreeReconciler::closeHover() {
    if (m_hoveredOwner == nullptr) {
      return;
    }
    const std::string name = std::exchange(m_hoveredCallback, std::string{});
    const std::string key = std::exchange(m_hoveredKey, std::string{});
    m_hoveredOwner = nullptr;
    if (m_sink) {
      m_sink(ControlCallback{name, "false", key});
    }
  }

  // Closes the hover only if `owner` is the node currently reporting it, so
  // sibling nodes sharing one callback name do not close each other's hover.
  void UiTreeReconciler::releaseHover(const Node* owner) {
    if (owner != nullptr && owner == m_hoveredOwner) {
      closeHover();
    }
  }

  bool UiTreeReconciler::subtreeOwnsHover(const Slot& slot) const {
    if (m_hoveredOwner == nullptr) {
      return false;
    }
    if (slot.node == m_hoveredOwner) {
      return true;
    }
    return std::ranges::any_of(slot.children, [&](const Slot& child) { return subtreeOwnsHover(child); });
  }

  // Both edges of a graph's pointer session are wired together: the enter/motion
  // reporter and the leave share one coalescing stream key, so the script queue
  // holds a single pending event per graph and the newest one always wins. A
  // fresh key per rewire keeps a superseded stream from swallowing the leave the
  // old wiring owes.
  void UiTreeReconciler::syncGraphPointerCallbacks(Slot& slot, const UiTreeNode& desired, Node* node) {
    const std::string* move = callbackProp(desired, "onPointerMove");
    const std::string* leave = callbackProp(desired, "onPointerLeave");
    const std::string moveName = move != nullptr ? *move : std::string{};
    const std::string leaveName = leave != nullptr ? *leave : std::string{};
    if (moveName == slot.pointerMoveCallbackName && leaveName == slot.pointerLeaveCallbackName) {
      return;
    }
    releasePointer(node);
    slot.pointerMoveCallbackName = moveName;
    slot.pointerLeaveCallbackName = leaveName;

    InputArea* inputArea = inputAreaFromSlot(node);
    if (inputArea == nullptr) {
      return; // no wrapper: clickableWrapMismatch rebuilds instead of rewiring
    }
    if (moveName.empty() && leaveName.empty()) {
      slot.pointerStreamKey.clear();
      inputArea->setOnEnter(nullptr);
      inputArea->setOnMotion(nullptr);
      inputArea->setOnLeave(nullptr);
      return;
    }
    slot.pointerStreamKey = std::format("graph-pointer:{}", ++m_pointerStreamSeq);

    // Position is normalized to [0,1] over the graph's content area, which fills
    // the whole control (Graph::setSize puts the render node at 0,0, no inset).
    auto report = [this, name = moveName, key = slot.pointerStreamKey,
                   inputArea](const InputArea::PointerData& pointer) {
      if (!m_sink || name.empty() || inputArea->width() <= 0.0F || inputArea->height() <= 0.0F) {
        return;
      }
      const float normX = std::clamp(pointer.localX / inputArea->width(), 0.0F, 1.0F);
      const float normY = std::clamp(pointer.localY / inputArea->height(), 0.0F, 1.0F);
      m_sink(ControlCallback{name, std::format("{:.4F}", normX), std::format("{:.4F}", normY), true, key});
    };
    inputArea->setOnEnter([this, node, leaveName, key = slot.pointerStreamKey,
                           report](const InputArea::PointerData& pointer) {
      openPointer(node, leaveName, key);
      report(pointer);
    });
    inputArea->setOnMotion(report);
    inputArea->setOnLeave([this, node] { releasePointer(node); });
  }

  void UiTreeReconciler::openPointer(const Node* owner, std::string leaveCallback, std::string streamKey) {
    if (m_pointerOwner == owner) {
      return;
    }
    closePointer();
    m_pointerLeaveCallback = std::move(leaveCallback);
    m_pointerStreamKey = std::move(streamKey);
    m_pointerOwner = owner;
  }

  void UiTreeReconciler::closePointer() {
    if (m_pointerOwner == nullptr) {
      return;
    }
    const std::string name = std::exchange(m_pointerLeaveCallback, std::string{});
    const std::string key = std::exchange(m_pointerStreamKey, std::string{});
    m_pointerOwner = nullptr;
    if (m_sink && !name.empty()) {
      m_sink(ControlCallback{name, {}, {}, true, key});
    }
  }

  void UiTreeReconciler::releasePointer(const Node* owner) {
    if (owner != nullptr && owner == m_pointerOwner) {
      closePointer();
    }
  }

  void UiTreeReconciler::endPointer(const Node* owner) {
    if (owner != nullptr && owner == m_pointerOwner) {
      m_pointerOwner = nullptr;
      m_pointerLeaveCallback.clear();
      m_pointerStreamKey.clear();
    }
  }

  void UiTreeReconciler::applyColorPickerProps(Slot& slot, const UiTreeNode& desired, ColorPicker& picker) {
    constexpr std::size_t kMaxSwatches = 16;
    picker.setScale(m_scale);
    if (const double* width = numProp(desired, "width")) {
      picker.setPickerWidth(static_cast<float>(*width) * m_scale);
    } else {
      picker.setFillWidth();
    }

    const bool* alpha = boolProp(desired, "alpha");
    const bool withAlpha = alpha != nullptr && *alpha;
    picker.setAlphaEnabled(withAlpha);

    ColorPicker::Inputs inputs = ColorPicker::Inputs::Full;
    if (const std::string* mode = strProp(desired, "inputs")) {
      if (*mode == "hex") {
        inputs = ColorPicker::Inputs::Hex;
      } else if (*mode == "none") {
        inputs = ColorPicker::Inputs::None;
      } else if (*mode != "full") {
        kLog.warn("ui tree: colorPicker has unknown inputs '{}'", *mode);
      }
    }
    picker.setInputs(inputs);

    std::vector<Color> swatches;
    if (const std::vector<std::string>* entries = strArrayProp(desired, "swatches")) {
      for (const std::string& entry : *entries) {
        if (swatches.size() == kMaxSwatches) {
          kLog.warn("ui tree: colorPicker keeps the first {} swatches", kMaxSwatches);
          break;
        }
        Color color{};
        if (tryParseHexColor(entry, color)) {
          swatches.push_back(color);
        } else {
          kLog.warn("ui tree: colorPicker skips invalid swatch '{}'", entry);
        }
      }
    }
    picker.setSwatches(std::move(swatches));

    // Reads the picker's current alpha mode, so callbacks wired earlier stay correct when it changes.
    const auto format = [owner = &picker](const Color& color) {
      return owner->alphaEnabled() ? formatRgbaHex(color) : formatRgbHex(color);
    };
    // Like a slider's value: applied only when the prop itself changes, so re-applying an
    // unchanged tree never undoes the user's edits, and never mid-drag.
    if (const std::string* value = strProp(desired, "value"); value != nullptr && !picker.dragging()) {
      Color color{};
      if (*value == slot.colorValue) {
        // Unchanged since the last render.
      } else if (!tryParseHexColor(*value, color)) {
        kLog.warn("ui tree: colorPicker has invalid value '{}'", *value);
        slot.colorValue = *value;
      } else {
        slot.colorValue = *value;
        if (!withAlpha) {
          color.a = 1.0F;
        }
        // Echoing onChange back is a no-op, so it never rewrites the field being typed in.
        if (format(color) != format(picker.color())) {
          picker.setColor(color);
        }
      }
    }
    if (const bool* enabled = boolProp(desired, "enabled")) {
      picker.setEnabled(*enabled);
    }

    const std::string* onChange = callbackProp(desired, "onChange");
    const std::string changeName = onChange != nullptr ? *onChange : std::string{};
    if (changeName != slot.callbackName) {
      slot.callbackName = changeName;
      picker.setOnColorChanged(
          changeName.empty() ? std::function<void(const Color&)>{} : [this, changeName, format](const Color& color) {
            if (m_sink) {
              m_sink(ControlCallback{changeName, format(color), "", true});
            }
          }
      );
    }
    const std::string* onChangeEnd = callbackProp(desired, "onChangeEnd");
    const std::string endName = onChangeEnd != nullptr ? *onChangeEnd : std::string{};
    if (endName != slot.dragEndCallbackName) {
      slot.dragEndCallbackName = endName;
      picker.setOnColorCommitted(
          endName.empty() ? std::function<void(const Color&)>{} : [this, endName, format](const Color& color) {
            if (m_sink) {
              m_sink(ControlCallback{endName, format(color)});
            }
          }
      );
    }
  }

  void UiTreeReconciler::syncPixelStreamCallbacks(Slot& slot, const UiTreeNode& desired, PixelStreamView& view) {
    std::array<std::string, StreamCallbackCount> names;
    for (std::size_t i = 0; i < names.size(); ++i) {
      if (const std::string* name = callbackProp(desired, kPixelStreamCallbackProps[i])) {
        names[i] = *name;
      }
    }
    if (names == slot.pixelStreamCallbackNames) {
      return;
    }
    // A drag that began under the old callbacks ends under them.
    view.cancelDrag();
    slot.pixelStreamCallbackNames = names;
    slot.pointerStreamKey = std::format("pixel-stream:{}", ++m_pointerStreamSeq);

    const auto wants = [&names](PixelStreamCallback callback) { return !names[callback].empty(); };
    std::uint32_t buttons = 0;
    if (wants(StreamDown) || wants(StreamUp) || wants(StreamCancel)) {
      buttons |= InputArea::buttonMask(BTN_LEFT);
    }
    if (wants(StreamRightClick)) {
      buttons |= InputArea::buttonMask(BTN_RIGHT);
    }
    if (wants(StreamMiddleClick)) {
      buttons |= InputArea::buttonMask(BTN_MIDDLE);
    }
    if (buttons != 0 || wants(StreamMove) || wants(StreamScroll)) {
      view.setPointerHandler(
          [this, owner = static_cast<const Node*>(&view), stream = slot.pointerStreamKey,
           names](const PixelStreamView::PointerEvent& event) {
            if (!m_sink) {
              return;
            }
            const auto coordinate = [](float value) { return std::format("{:.4F}", value); };
            // One coalescing stream per segment: a newer move may replace a queued one, but
            // never one queued before the press, release, or scroll that separates them.
            const std::string segment = std::format("{}:{}", stream, event.segment);
            const auto call = [this, &names, &event, &coordinate](PixelStreamCallback callback) {
              if (!names[callback].empty()) {
                m_sink(ControlCallback{names[callback], coordinate(event.x), coordinate(event.y)});
              }
            };
            switch (event.kind) {
            case PixelStreamView::PointerKind::Move:
              if (!names[StreamMove].empty()) {
                m_sink(ControlCallback{names[StreamMove], coordinate(event.x), coordinate(event.y), true, segment});
              }
              break;
            case PixelStreamView::PointerKind::Down:
              // The drag is a pointer session: if the view is dropped, rewired, or reset away
              // mid-drag, closing the session still delivers onPointerCancel.
              if (!names[StreamCancel].empty()) {
                openPointer(owner, names[StreamCancel], segment);
              }
              call(StreamDown);
              break;
            case PixelStreamView::PointerKind::Up:
              endPointer(owner);
              call(StreamUp);
              break;
            case PixelStreamView::PointerKind::Cancel:
              releasePointer(owner);
              break;
            case PixelStreamView::PointerKind::RightClick:
              call(StreamRightClick);
              break;
            case PixelStreamView::PointerKind::MiddleClick:
              call(StreamMiddleClick);
              break;
            case PixelStreamView::PointerKind::Scroll:
              if (!names[StreamScroll].empty()) {
                m_sink(ControlCallback{names[StreamScroll], std::format("{}", event.dx), std::format("{}", event.dy)});
              }
              break;
            }
          },
          buttons, wants(StreamScroll)
      );
    } else {
      view.setPointerHandler({}, 0, false);
    }

    if (wants(StreamTextInput) || wants(StreamKeyEvent)) {
      view.setKeyHandler([this, text = names[StreamTextInput],
                          keyEvent = names[StreamKeyEvent]](const InputArea::KeyData& key) {
        // Composition previews are not input yet; Super chords belong to the compositor.
        if (!m_sink || key.preedit || (key.modifiers & KeyMod::Super) != 0) {
          return;
        }
        if (isPlainPrintableKey(key.utf32, key.modifiers, key.preedit)) {
          if (key.pressed && !text.empty()) {
            if (std::string utf8 = StringUtils::utf32ToUtf8(key.utf32); !utf8.empty()) {
              m_sink(ControlCallback{text, std::move(utf8)});
            }
          }
          return;
        }
        if (keyEvent.empty()) {
          return;
        }
        if (std::string chord = keyChordToString(KeyChord{.sym = key.sym, .modifiers = key.modifiers});
            !chord.empty()) {
          m_sink(ControlCallback{keyEvent, std::move(chord), key.pressed ? "true" : "false"});
        }
      });
    } else {
      view.setKeyHandler({});
    }
  }

  bool UiTreeReconciler::subtreeOwnsPointer(const Slot& slot) const {
    if (m_pointerOwner == nullptr) {
      return false;
    }
    if (slot.node == m_pointerOwner) {
      return true;
    }
    return std::ranges::any_of(slot.children, [&](const Slot& child) { return subtreeOwnsPointer(child); });
  }

  void UiTreeReconciler::applyButtonGlyphNode(
      Button& button, const UiTreeNode& glyphNode, float defaultGlyphSize, Renderer& renderer
  ) {
    if (glyphNode.type == "glyph") {
      button.clearGlyphImage();
      if (const std::string* name = strProp(glyphNode, "name")) {
        button.setGlyph(*name);
      } else {
        kLog.warn("ui tree: glyph node without a name, node skipped");
      }
      const double* size = numProp(glyphNode, "size");
      button.setGlyphSize(size != nullptr ? static_cast<float>(*size) * m_scale : defaultGlyphSize);
      button.glyph()->setRotation(validatedRotationProp(glyphNode).value_or(0.0F));
    } else if (glyphNode.type == "image") {
      // An image replaces the font glyph in the slot, and vice versa, so the
      // slot never shows both at once.
      button.clearGlyph();
      if (const std::string* path = strProp(glyphNode, "path")) {
        const std::string resolved = m_resolver ? m_resolver(*path) : *path;
        const double* width = numProp(glyphNode, "width");
        const double* height = numProp(glyphNode, "height");
        button.setGlyphImageSource(
            renderer, resolved, width != nullptr ? static_cast<float>(*width) * m_scale : defaultGlyphSize,
            height != nullptr ? static_cast<float>(*height) * m_scale : defaultGlyphSize
        );
        button.glyphImage()->setRotation(validatedRotationProp(glyphNode).value_or(0.0F));
      } else {
        kLog.warn("ui tree: image glyph node without a path, node skipped");
        button.clearGlyphImage();
      }
    } else {
      kLog.warn("ui tree: glyph node of type '{}' is not a glyph or image, skipped", glyphNode.type);
      // An invalid occupant clears the slot, so the previous glyph or image
      // does not survive the re-render.
      button.clearGlyph();
      button.clearGlyphImage();
    }
  }

  void UiTreeReconciler::applyLabelProps(Label& label, const UiTreeNode& desired) {
    if (const std::string* fontFamily = strProp(desired, "fontFamily")) {
      label.setFontFamily(*fontFamily);
    } else {
      label.setFontFamily(m_defaultFontFamily);
    }
    LabelBaselineMode baselineMode = LabelBaselineMode::Text;
    if (const std::string* baseline = strProp(desired, "baseline")) {
      if (auto mode = labelBaselineModeFromToken(*baseline)) {
        baselineMode = *mode;
      } else {
        kLog.warn("ui node '{}': unknown baseline '{}'", desired.type, *baseline);
      }
    }
    label.setBaselineMode(baselineMode);
    if (const std::string* text = strProp(desired, "text")) {
      label.setText(*text);
    }
    if (const double* fontSize = numProp(desired, "fontSize")) {
      label.setFontSize(static_cast<float>(*fontSize) * m_scale * m_fontScale);
    } else {
      label.setFontSize(Style::fontSizeBody * m_scale * m_fontScale);
    }
    if (auto color = parseColor(desired, "color")) {
      label.setColor(*color);
    } else {
      label.setColor(m_defaultLabelColor);
    }
    if (auto weight = parseFontWeight(desired)) {
      label.setFontWeight(*weight);
    } else {
      label.setFontWeight(m_defaultFontWeight);
    }
    if (const double* maxWidth = numProp(desired, "maxWidth")) {
      label.setMaxWidth(static_cast<float>(*maxWidth) * m_scale);
    }
    if (auto align = parseTextAlign(desired)) {
      label.setTextAlign(*align);
    }
    const bool* shadow = boolProp(desired, "shadow");
    if (shadow == nullptr) {
      warnMistypedOptionalProp(desired, "shadow", "a boolean");
    }
    if (shadow != nullptr && *shadow) {
      // Same text shadow as the built-in desktop widgets.
      constexpr float kShadowAlpha = 0.3F;
      label.setShadow(
          colorSpecFromRole(ColorRole::Shadow, kShadowAlpha), Style::textShadowOffsetX, Style::textShadowOffsetY
      );
    } else {
      label.clearShadow();
    }
  }

  void UiTreeReconciler::applyProps(Slot& slot, const UiTreeNode& desired, Renderer& renderer) {
    Node* node = slot.node;
    if (node == nullptr) {
      return;
    }

    const auto& known = knownProps(desired.type);
    for (const auto& [key, value] : desired.props) {
      (void)value;
      if (!known.contains(key) && !kCompositingProps.contains(key)) {
        kLog.warn("ui tree: '{}' has no prop '{}', ignored", desired.type, key);
      }
    }

    const auto scaled = [this](double v) { return static_cast<float>(v) * m_scale; };
    const auto scaledFont = [this](double v) { return static_cast<float>(v) * m_scale * m_fontScale; };

    // Common node props.
    if (const bool* visible = boolProp(desired, "visible")) {
      if (!*visible) {
        m_dragDropController->cancelIfParticipantIn(node);
      }
      node->setVisible(*visible);
    }
    if (const double* opacity = numProp(desired, "opacity")) {
      const float clamped = std::clamp(static_cast<float>(*opacity), 0.0F, 1.0F);
      if (desired.type == "drag_source") {
        static_cast<DragSource*>(node)->setSourceOpacity(clamped);
      } else {
        node->setOpacity(clamped);
      }
    }
    if (const double* grow = numProp(desired, "flexGrow")) {
      node->setFlexGrow(static_cast<float>(*grow));
    }
    if (const double* rotation = numProp(desired, "rotation")) {
      if (std::isfinite(*rotation)) {
        node->setRotation(static_cast<float>(*rotation) * kDegreesToRadians);
      } else {
        kLog.warn(
            "ui tree: '{}' key '{}': prop 'rotation' expects a number of degrees; ignored", desired.type,
            desired.key.empty() ? "<unkeyed>" : desired.key
        );
      }
    } else {
      warnMistypedOptionalProp(desired, "rotation", "a number of degrees");
    }
    const double* translateX = numProp(desired, "translateX");
    const double* translateY = numProp(desired, "translateY");
    if (translateX == nullptr) {
      warnMistypedOptionalProp(desired, "translateX", "a number");
    }
    if (translateY == nullptr) {
      warnMistypedOptionalProp(desired, "translateY", "a number");
    }
    if (translateX != nullptr || translateY != nullptr) {
      const float x = translateX != nullptr ? scaled(*translateX) : node->translateX();
      const float y = translateY != nullptr ? scaled(*translateY) : node->translateY();
      node->setTranslate(x, y);
    }
    // Shared validation for the three positive scale props; `set` receives the
    // finite, positive value and leaves the node untouched when it is invalid.
    const auto applyPositiveScale = [&desired](const char* key, auto&& set) {
      const double* value = numProp(desired, key);
      if (value == nullptr) {
        warnMistypedOptionalProp(desired, key, "a positive number");
        return;
      }
      if (!std::isfinite(*value) || *value <= 0.0) {
        kLog.warn(
            "ui tree: '{}' key '{}': prop '{}' expects a positive number; ignored", desired.type,
            desired.key.empty() ? "<unkeyed>" : desired.key, key
        );
        return;
      }
      set(static_cast<float>(*value));
    };
    applyPositiveScale("scale", [node](float value) { node->setScale(value); });
    applyPositiveScale("scaleX", [node](float value) { node->setScale(value, node->scaleY()); });
    applyPositiveScale("scaleY", [node](float value) { node->setScale(node->scaleX(), value); });
    // Only Flex-backed containers own a scriptable clip-children flag; controls
    // such as Label, Image, and Scroll manage clipping themselves.
    if (known.contains("clip")) {
      if (const bool* clip = boolProp(desired, "clip")) {
        node->setClipChildren(*clip);
      } else {
        warnMistypedOptionalProp(desired, "clip", "a boolean");
        node->setClipChildren(false);
      }
    }

    const double* width = numProp(desired, "width");
    const double* height = numProp(desired, "height");

    if (desired.type == "drag_source") {
      auto* source = static_cast<DragSource*>(node);
      if (auto error = validateDragDropProps(desired)) {
        kLog.warn(
            "ui tree: '{}' key '{}': prop '{}' {}; control disabled", desired.type,
            desired.key.empty() ? "<unkeyed>" : desired.key, error->prop, error->reason
        );
        source->setDragType({});
        source->setPayload({});
        source->setEnabled(false);
      } else {
        source->setDragType(*strProp(desired, "dragType"));
        source->setPayload(*strProp(desired, "payload"));
        source->setEnabled(boolProp(desired, "enabled") == nullptr || *boolProp(desired, "enabled"));
      }
      const std::string* tooltip = strProp(desired, "tooltip");
      if (tooltip == nullptr) {
        warnMistypedOptionalProp(desired, "tooltip", "a string");
      }
      source->setTooltip(tooltip != nullptr ? *tooltip : "");
      const double* previewAncestor = numProp(desired, "previewAncestor");
      if (previewAncestor == nullptr) {
        warnMistypedOptionalProp(desired, "previewAncestor", "an integer from 0 to 8");
        source->setPreviewAncestor(0);
      } else if (*previewAncestor < 0.0 || *previewAncestor > 8.0 || std::floor(*previewAncestor) != *previewAncestor) {
        kLog.warn("ui tree: 'drag_source' key '{}': previewAncestor expects an integer from 0 to 8", desired.key);
        source->setPreviewAncestor(0);
      } else {
        source->setPreviewAncestor(static_cast<std::size_t>(*previewAncestor));
      }
      const bool* liftFromLayout = boolProp(desired, "liftFromLayout");
      if (liftFromLayout == nullptr) {
        warnMistypedOptionalProp(desired, "liftFromLayout", "a boolean");
      }
      source->setLiftFromLayout(liftFromLayout != nullptr && *liftFromLayout);
      const bool* grabCursor = boolProp(desired, "grabCursor");
      if (grabCursor == nullptr) {
        warnMistypedOptionalProp(desired, "grabCursor", "a boolean");
      }
      source->setGrabCursor(grabCursor == nullptr || *grabCursor);
      if (const std::string* onClick = callbackProp(desired, "onClick"); onClick != nullptr) {
        if (*onClick != slot.callbackName) {
          slot.callbackName = *onClick;
          source->setOnClick([this, name = slot.callbackName] {
            if (m_sink) {
              m_sink(ControlCallback{name});
            }
          });
        }
      } else if (!slot.callbackName.empty()) {
        slot.callbackName.clear();
        source->setOnClick(nullptr);
      }
    } else if (desired.type == "drop_zone") {
      auto* zone = static_cast<DropZone*>(node);
      if (auto error = validateDragDropProps(desired)) {
        kLog.warn(
            "ui tree: '{}' key '{}': prop '{}' {}; control disabled", desired.type,
            desired.key.empty() ? "<unkeyed>" : desired.key, error->prop, error->reason
        );
        zone->setAccepts({});
        zone->setValue({});
        zone->setOnDrop({});
        zone->setEnabled(false);
      } else {
        zone->setAccepts(*strArrayProp(desired, "accepts"));
        zone->setValue(*strProp(desired, "value"));
        zone->setOnDrop(*strProp(desired, "onDrop"));
        zone->setEnabled(boolProp(desired, "enabled") == nullptr || *boolProp(desired, "enabled"));
      }
      const bool* expandOnDrag = boolProp(desired, "expandOnDrag");
      if (expandOnDrag == nullptr) {
        warnMistypedOptionalProp(desired, "expandOnDrag", "a boolean");
      }
      zone->setExpandOnDrag(expandOnDrag != nullptr && *expandOnDrag);
      const double* hitSlop = numProp(desired, "hitSlop");
      if (hitSlop == nullptr) {
        warnMistypedOptionalProp(desired, "hitSlop", "a number");
      }
      zone->setHitSlop(hitSlop != nullptr ? scaled(std::max(0.0, *hitSlop)) : 0.0F);
    }

    if (desired.type == "column"
        || desired.type == "row"
        || desired.type == "drag_source"
        || desired.type == "drop_zone") {
      auto* flex = controlFromSlot<Flex>(node);
      if (flex == nullptr) {
        return;
      }
      if (desired.type == "drop_zone") {
        auto* zone = static_cast<DropZone*>(node);
        const std::string* direction = strProp(desired, "direction");
        if (direction == nullptr) {
          warnMistypedOptionalProp(desired, "direction", R"("column" or "row")");
          zone->setDirection(FlexDirection::Vertical);
        } else if (*direction == "column") {
          zone->setDirection(FlexDirection::Vertical);
        } else if (*direction == "row") {
          zone->setDirection(FlexDirection::Horizontal);
        } else {
          kLog.warn("ui tree: 'drop_zone' key '{}': unknown direction '{}'", desired.key, *direction);
          zone->setDirection(FlexDirection::Vertical);
        }
      }
      // Style and layout props reset to the ui.* defaults when dropped: a
      // retained node reused for a different section must not keep the old
      // section's styling. This mirrors the tooltip rule (a dropped tooltip
      // clears on the retained node).
      if (const double* gap = numProp(desired, "gap")) {
        flex->setGap(scaled(*gap));
      } else {
        flex->setGap(0.0F);
      }
      const double* padding = numProp(desired, "padding");
      const double* paddingV = numProp(desired, "paddingV");
      const double* paddingH = numProp(desired, "paddingH");
      if (padding != nullptr || paddingV != nullptr || paddingH != nullptr) {
        const float fallback = padding != nullptr ? scaled(*padding) : 0.0F;
        flex->setPadding(
            paddingV != nullptr ? scaled(*paddingV) : fallback, paddingH != nullptr ? scaled(*paddingH) : fallback
        );
      } else {
        flex->setPadding(0.0F);
      }
      if (auto align = parseAlign(desired)) {
        flex->setAlign(*align);
      } else {
        // ui.* flex containers default to stretching children across the
        // cross axis (see createControl).
        flex->setAlign(FlexAlign::Stretch);
      }
      if (auto justify = parseJustify(desired)) {
        flex->setJustify(*justify);
      } else {
        flex->setJustify(FlexJustify::Start);
      }
      if (auto fill = parseColor(desired, "fill")) {
        if (desired.type == "drop_zone") {
          static_cast<DropZone*>(node)->setZoneFill(*fill);
        } else {
          flex->setFill(*fill);
        }
      } else if (desired.type == "drop_zone") {
        static_cast<DropZone*>(node)->clearZoneFill();
      } else {
        flex->clearFill();
      }
      if (const double* radius = numProp(desired, "radius")) {
        if (desired.type == "drop_zone") {
          static_cast<DropZone*>(node)->setZoneRadius(Style::scaledRadius(static_cast<float>(*radius), m_scale));
        } else {
          flex->setRadius(scaled(*radius));
        }
      } else if (desired.type == "drop_zone") {
        static_cast<DropZone*>(node)->clearZoneRadius(Style::scaledRadiusSm(m_scale));
      } else {
        // clearRadius, not setRadius(0): setRadius would create the
        // background RectNode even for containers that never had styling.
        flex->clearRadius();
      }
      if (auto border = parseColor(desired, "border")) {
        const double* borderWidth = numProp(desired, "borderWidth");
        if (desired.type == "drop_zone") {
          static_cast<DropZone*>(node)->setZoneBorder(
              *border, borderWidth != nullptr ? scaled(*borderWidth) : Style::borderWidth
          );
        } else {
          flex->setBorder(*border, borderWidth != nullptr ? scaled(*borderWidth) : Style::borderWidth);
        }
      } else if (desired.type == "drop_zone") {
        static_cast<DropZone*>(node)->clearZoneBorder();
      } else {
        flex->clearBorder();
      }
      // `width` pins min and max together; without it, min comes from
      // `minWidth` (or 0) and max is unconstrained (0). A drop_zone instead
      // sizes its collapsed state from `width`/`height`.
      const double* minWidth = numProp(desired, "minWidth");
      const double* minHeight = numProp(desired, "minHeight");
      if (desired.type == "drop_zone") {
        auto* zone = static_cast<DropZone*>(node);
        const float collapsedWidth = width != nullptr ? scaled(*width) : 0.0F;
        const float collapsedHeight = height != nullptr ? scaled(*height) : 0.0F;
        zone->setCollapsedWidth(collapsedWidth);
        zone->setCollapsedHeight(collapsedHeight);
        // Min/max stay with the zone while `width`/`height` is set:
        // setCollapsedWidth feeds them through applyAnimatedWidth/Height,
        // which leaves the expanded size alone during an expandOnDrag
        // hover, so a re-render mid-drag must not pin them back to the
        // collapsed size. Only when the size prop is dropped do we reset
        // min/max from `minWidth`/`minHeight` (or 0), max unconstrained.
        if (width == nullptr) {
          flex->setMinWidth(minWidth != nullptr ? scaled(*minWidth) : 0.0F);
          flex->setMaxWidth(0.0F);
        }
        if (height == nullptr) {
          flex->setMinHeight(minHeight != nullptr ? scaled(*minHeight) : 0.0F);
          flex->setMaxHeight(0.0F);
        }
      } else {
        if (width != nullptr) {
          flex->setMinWidth(scaled(*width));
          flex->setMaxWidth(scaled(*width));
        } else {
          flex->setMinWidth(minWidth != nullptr ? scaled(*minWidth) : 0.0F);
          flex->setMaxWidth(0.0F);
        }
        if (height != nullptr) {
          flex->setMinHeight(scaled(*height));
          flex->setMaxHeight(scaled(*height));
        } else {
          flex->setMinHeight(minHeight != nullptr ? scaled(*minHeight) : 0.0F);
          flex->setMaxHeight(0.0F);
        }
      }
      syncWrapperCallbacks(slot, desired, node);
      return;
    }

    if (desired.type == "box") {
      auto* box = controlFromSlot<Box>(node);
      if (box == nullptr) {
        return;
      }
      // As in the flex branch, a dropped style prop resets to the default
      // so a retained box does not keep a removed section's styling.
      if (auto fill = parseColor(desired, "fill")) {
        box->setFill(*fill);
      } else {
        box->clearFill();
      }
      if (const double* radius = numProp(desired, "radius")) {
        box->setRadius(scaled(*radius));
      } else {
        box->setRadius(0.0F);
      }
      if (auto border = parseColor(desired, "border")) {
        const double* borderWidth = numProp(desired, "borderWidth");
        box->setBorder(*border, borderWidth != nullptr ? scaled(*borderWidth) : 1.0F);
      } else {
        box->clearBorder();
      }
      if (const double* softness = numProp(desired, "softness")) {
        box->setSoftness(static_cast<float>(*softness));
      } else {
        box->setSoftness(1.0F);
      }
      const float boxWidth = width != nullptr ? scaled(*width) : node->width();
      const float boxHeight = height != nullptr ? scaled(*height) : node->height();
      box->setSize(boxWidth, boxHeight);
      if (auto* inputArea = inputAreaFromSlot(node)) {
        inputArea->setSize(boxWidth, boxHeight);
      }
      syncWrapperCallbacks(slot, desired, node);
      return;
    }

    if (desired.type == "label") {
      auto* label = static_cast<Label*>(node);
      applyLabelProps(*label, desired);
      if (const double* maxLines = numProp(desired, "maxLines")) {
        label->setMaxLines(static_cast<int>(*maxLines));
      }

      // Gradient text. A label with no "colors" is the ordinary solid path and
      // must stay silent — parseGradientPaint warns on a missing array, so the
      // presence check happens here rather than inside it.
      if (strArrayProp(desired, "colors") == nullptr) {
        label->clearGradient();
        label->setGradientMotion(GradientMotion::None, 0.0F, 0.0F, 0.0F);
        label->setGradientMotionVisible(isEffectivelyVisible(node));
        return;
      }

      auto paint = parseGradientPaint(desired);
      const double* offset = numProp(desired, "offset");
      const double* glowRadius = numProp(desired, "glowRadius");
      const bool offsetValid = offset == nullptr || std::isfinite(*offset);
      const bool glowValid = glowRadius == nullptr
          || (std::isfinite(*glowRadius) && *glowRadius >= 0.0 && *glowRadius <= kMaxTextGlowRadius);
      if (!offsetValid) {
        kLog.warn("ui node '{}': offset must be finite", desired.type);
      }
      if (!glowValid) {
        kLog.warn("ui node '{}': glowRadius must be finite and within 0..{}", desired.type, kMaxTextGlowRadius);
      }
      if (!paint || !offsetValid || !glowValid) {
        // Falling back to the solid `color` keeps the text readable. Making it
        // vanish would be the one failure mode a plugin author cannot debug.
        label->clearGradient();
        label->setGradientMotion(GradientMotion::None, 0.0F, 0.0F, 0.0F);
        label->setGradientMotionVisible(isEffectivelyVisible(node));
        return;
      }

      const ParsedMotion motion = parseGradientMotion(desired);
      label->setGradient(paint->angleDeg, paint->stops);
      label->setGradientGlowRadius(glowRadius != nullptr ? scaled(*glowRadius) : 0.0F);
      if (offset != nullptr) {
        label->setGradientOffset(static_cast<float>(*offset));
      } else if (motion.motion == GradientMotion::None) {
        label->setGradientOffset(0.0F);
      }
      label->setGradientMotion(motion.motion, motion.durationMs, motion.from, motion.to);
      // Node::setVisible is non-virtual, so hand effective visibility over
      // explicitly, the same way ui.gradient does.
      label->setGradientMotionVisible(isEffectivelyVisible(node));
      return;
    }

    if (desired.type == "fill_label") {
      auto* fill = static_cast<FillLabel*>(node);
      applyLabelProps(fill->label(), desired);
      if (auto color = parseColor(desired, "fillColor")) {
        fill->setFillColor(*color);
      } else {
        fill->setFillColor(colorSpecFromRole(ColorRole::Primary));
      }
      const std::vector<double>* ranges = arrayProp(desired, "fillRanges");
      if (ranges != nullptr) {
        fill->setFillRanges(parseFillRanges(*ranges));
      } else {
        warnMistypedOptionalProp(desired, "fillRanges", "a flat number array");
        fill->setFillRanges({FillRange{.startByte = 0, .endByte = fill->label().text().size()}});
      }
      const double* progress = numProp(desired, "fillProgress");
      if (progress == nullptr) {
        warnMistypedOptionalProp(desired, "fillProgress", "a number");
      }
      const double value = progress != nullptr && std::isfinite(*progress) ? std::max(0.0, *progress) : 0.0;
      // Clamp before the integer cast: segments past the last range are all already filled.
      const double completed =
          std::min(std::floor(value), static_cast<double>(std::numeric_limits<std::uint32_t>::max()));
      fill->setFillProgress(static_cast<std::size_t>(completed), static_cast<float>(value - std::floor(value)));
      return;
    }

    if (desired.type == "glyph") {
      auto* glyph = static_cast<Glyph*>(node);
      if (const std::string* name = strProp(desired, "name")) {
        glyph->setGlyph(*name);
      }
      if (const double* size = numProp(desired, "size")) {
        glyph->setGlyphSize(scaled(*size));
      } else {
        glyph->setGlyphSize(Style::baseGlyphSize * m_scale);
      }
      if (auto color = parseColor(desired, "color")) {
        glyph->setColor(*color);
      } else {
        glyph->setColor(m_defaultGlyphColor);
      }
      return;
    }

    if (desired.type == "color_picker") {
      applyColorPickerProps(slot, desired, *static_cast<ColorPicker*>(node));
      return;
    }

    if (desired.type == "pixel_stream") {
      auto* view = static_cast<PixelStreamView*>(node);
      view->setSize(
          width != nullptr ? scaled(*width) : view->width(), height != nullptr ? scaled(*height) : view->height()
      );
      const std::string* path = strProp(desired, "path");
      view->setPath(path != nullptr && !path->empty() ? (m_resolver ? m_resolver(*path) : *path) : std::string{});
      const double* radius = numProp(desired, "radius");
      view->setRadius(radius != nullptr ? std::max(0.0F, scaled(*radius)) : 0.0F);
      const std::string* fit = strProp(desired, "fit");
      if (fit == nullptr || *fit == "contain") {
        view->setFit(ImageFit::Contain);
      } else if (*fit == "cover") {
        view->setFit(ImageFit::Cover);
      } else if (*fit == "stretch") {
        view->setFit(ImageFit::Stretch);
      } else {
        kLog.warn("ui tree: pixelStream has unknown fit '{}'", *fit);
      }
      syncPixelStreamCallbacks(slot, desired, *view);
      return;
    }

    if (desired.type == "image") {
      auto* image = controlFromSlot<Image>(node);
      if (image == nullptr) {
        return;
      }
      if (const double* radius = numProp(desired, "radius")) {
        image->setRadius(scaled(*radius));
      }
      if (const std::string* fit = strProp(desired, "fit")) {
        if (*fit == "contain") {
          image->setFit(ImageFit::Contain);
        } else if (*fit == "cover") {
          image->setFit(ImageFit::Cover);
        } else if (*fit == "stretch") {
          image->setFit(ImageFit::Stretch);
        } else {
          kLog.warn("ui tree: image has unknown fit '{}'", *fit);
        }
      }
      if (auto border = parseColor(desired, "border")) {
        const double* borderWidth = numProp(desired, "borderWidth");
        image->setBorder(*border, borderWidth != nullptr ? scaled(*borderWidth) : Style::borderWidth);
      } else {
        image->setBorder(clearColorSpec(), 0.0F);
      }
      const float imageWidth = width != nullptr ? scaled(*width) : node->width();
      const float imageHeight = height != nullptr ? scaled(*height) : imageWidth;
      image->setSize(imageWidth, imageHeight);
      if (auto* inputArea = inputAreaFromSlot(node)) {
        inputArea->setSize(imageWidth, imageHeight);
      }
      if (const std::string* path = strProp(desired, "path")) {
        const std::string resolved = m_resolver ? m_resolver(*path) : *path;
        if (resolved != slot.imagePath) {
          slot.imagePath = resolved;
          image->setAsyncReadyCallback([image, resolved] {
            if (image->loadState() == ImageLoadState::Failed) {
              kLog.warn("ui tree: image failed to load '{}'", resolved);
            }
          });
          const int targetSize = static_cast<int>(std::round(std::max({1.0F, imageWidth, imageHeight})));
          image->setSourceFile(renderer, resolved, {.targetSize = targetSize, .mipmap = true});
        }
      }
      const bool* colorize = boolProp(desired, "colorize");
      if (colorize == nullptr) {
        warnMistypedOptionalProp(desired, "colorize", "a boolean");
      }
      if (colorize != nullptr && *colorize) {
        image->setForegroundTint(m_defaultGlyphColor);
      } else {
        image->setForegroundTint(std::nullopt);
      }
      syncWrapperCallbacks(slot, desired, node);
      return;
    }

    if (desired.type == "separator") {
      auto* separator = static_cast<Separator*>(node);
      if (const double* thickness = numProp(desired, "thickness")) {
        separator->setThickness(scaled(*thickness));
      }
      if (auto color = parseColor(desired, "color")) {
        separator->setColor(*color);
      } else {
        separator->setColor(colorSpecFromRole(ColorRole::OutlineVariant));
      }
      if (const double* spacing = numProp(desired, "spacing")) {
        separator->setSpacing(scaled(*spacing));
      }
      if (const std::string* orientation = strProp(desired, "orientation")) {
        if (*orientation == "horizontal") {
          separator->setOrientation(SeparatorOrientation::HorizontalRule);
        } else if (*orientation == "vertical") {
          separator->setOrientation(SeparatorOrientation::VerticalRule);
        } else if (*orientation == "auto") {
          separator->setOrientation(SeparatorOrientation::Auto);
        } else {
          kLog.warn("ui tree: separator has unknown orientation '{}'", *orientation);
        }
      }
      return;
    }

    if (desired.type == "progress") {
      auto* progress = static_cast<ProgressBar*>(node);
      if (const double* value = numProp(desired, "progress")) {
        progress->setProgress(std::clamp(static_cast<float>(*value), 0.0F, 1.0F));
      }
      if (auto fill = parseColor(desired, "fill")) {
        progress->setFill(*fill);
      } else {
        progress->setFill(colorSpecFromRole(ColorRole::Primary));
      }
      if (auto track = parseColor(desired, "track")) {
        progress->setTrack(*track);
      } else {
        progress->setTrack(colorSpecFromRole(ColorRole::SurfaceContainer));
      }
      if (const double* radius = numProp(desired, "radius")) {
        progress->setRadius(scaled(*radius));
      } else {
        progress->setRadius(Style::scaledRadiusSm());
      }
      // An absent marker clears the line, so a tree can drop it without restructuring.
      if (const double* marker = numProp(desired, "marker")) {
        progress->setMarkerWidth(Style::progressMarkerWidth * m_scale);
        progress->setMarker(static_cast<float>(*marker));
      } else {
        progress->clearMarker();
      }
      if (auto markerColor = parseColor(desired, "markerColor")) {
        progress->setMarkerColor(*markerColor);
      }
      progress->setSize(
          width != nullptr ? scaled(*width) : node->width(), height != nullptr ? scaled(*height) : node->height()
      );
      return;
    }

    // Every ring prop is declarative: an absent key returns to its default, so a retained ring
    // matches a freshly built one with the same props.
    if (desired.type == "ring") {
      auto* ring = static_cast<Ring*>(node);
      const double* value = numProp(desired, "progress");
      ring->setProgress(value != nullptr ? static_cast<float>(*value) : 0.0F);
      const auto fill = parseColor(desired, "fill");
      ring->setFill(fill.value_or(Ring::kDefaultFill));
      const auto track = parseColor(desired, "track");
      ring->setTrack(track.value_or(Ring::kDefaultTrack));
      const double* thickness = numProp(desired, "thickness");
      ring->setThickness(thickness != nullptr ? scaled(*thickness) : Ring::kDefaultThickness * m_scale);
      ring->setSize(
          width != nullptr ? scaled(*width) : node->width(), height != nullptr ? scaled(*height) : node->height()
      );
      return;
    }

    if (desired.type == "gradient") {
      auto* gradient = static_cast<Gradient*>(node);
      auto paint = parseGradientPaint(desired);
      // Radius, softness and the static offset follow the same clear-on-invalid
      // rule as the paint props: a non-finite number kills the whole gradient.
      const double* radius = numProp(desired, "radius");
      const double* softness = numProp(desired, "softness");
      const double* offset = numProp(desired, "offset");
      const bool numbersValid = (radius == nullptr || std::isfinite(*radius))
          && (softness == nullptr || std::isfinite(*softness))
          && (offset == nullptr || std::isfinite(*offset));
      if (!numbersValid) {
        kLog.warn("ui node 'gradient': radius, softness and offset must be finite");
      }
      if (!paint || !numbersValid) {
        gradient->setMotion(GradientMotion::None, 0.0F, 0.0F, 0.0F);
        gradient->clearGradient();
        return;
      }
      // Equal endpoints need no trip; the control itself enforces that.
      const ParsedMotion motion = parseGradientMotion(desired);
      gradient->setGradient(paint->angleDeg, paint->stops);
      gradient->setRadius(radius != nullptr ? scaled(*radius) : 0.0F);
      gradient->setSoftness(softness != nullptr ? static_cast<float>(*softness) : 1.0F);
      if (offset != nullptr) {
        gradient->setOffset(static_cast<float>(*offset));
      } else if (motion.motion == GradientMotion::None) {
        gradient->setOffset(0.0F);
      }
      gradient->setSize(
          width != nullptr ? scaled(*width) : node->width(), height != nullptr ? scaled(*height) : node->height()
      );

      gradient->setMotion(motion.motion, motion.durationMs, motion.from, motion.to);
      // Node::setVisible is non-virtual, so the common-props path above cannot
      // reach Gradient; hand effective visibility over explicitly.
      gradient->setMotionVisible(isEffectivelyVisible(node));
      return;
    }

    if (desired.type == "button") {
      auto* button = static_cast<Button*>(node);
      const std::string* text = strProp(desired, "text");
      const std::string* glyph = strProp(desired, "glyph");
      // `glyph` also accepts a ui.glyph or ui.image node, so one icon can carry a
      // rotation or a custom image beside the name.
      const UiTreeNode* glyphNode = nodeProp(desired, "glyph");
      const bool hasGlyph = glyph != nullptr || glyphNode != nullptr;
      if (text != nullptr) {
        button->setText(*text);
      } else if (hasGlyph) {
        button->setText("");
      }
      if (const double* fontSize = numProp(desired, "fontSize")) {
        button->setFontSize(scaledFont(*fontSize));
      } else if (text != nullptr && !text->empty()) {
        // Guarded on non-empty text: setFontSize creates the label, which
        // would flip a glyph-only button to the taller text chrome tier.
        button->setFontSize(Style::fontSizeBody * m_scale * m_fontScale);
      }
      // After setFontSize, which also resizes an existing font glyph.
      const double* glyphSizeProp = numProp(desired, "glyphSize");
      const float resolvedGlyphSize = glyphSizeProp != nullptr ? scaled(*glyphSizeProp) : Style::fontSizeBody * m_scale;
      if (glyph != nullptr) {
        button->clearGlyphImage();
        button->setGlyph(*glyph);
        button->setGlyphSize(resolvedGlyphSize);
        button->glyph()->setRotation(0.0F);
      } else if (glyphNode != nullptr) {
        applyButtonGlyphNode(*button, *glyphNode, resolvedGlyphSize, renderer);
      }
      if (auto variant = parseButtonVariant(desired)) {
        button->setVariant(*variant);
      }
      if (const std::string* contentAlign = strProp(desired, "contentAlign")) {
        if (*contentAlign == "start") {
          button->setContentAlign(ButtonContentAlign::Start);
        } else if (*contentAlign == "end") {
          button->setContentAlign(ButtonContentAlign::End);
        } else if (*contentAlign == "center") {
          button->setContentAlign(ButtonContentAlign::Center);
        } else {
          kLog.warn("ui tree: unknown button contentAlign '{}'", *contentAlign);
        }
      }
      if (const bool* enabled = boolProp(desired, "enabled")) {
        button->setEnabled(*enabled);
      }
      if (const bool* selected = boolProp(desired, "selected")) {
        button->setSelected(*selected);
      }
      // Unconditional: a tooltip dropped between renders must clear on the
      // retained Button. An empty text routes to InputArea::clearTooltip().
      const std::string* tooltip = strProp(desired, "tooltip");
      button->setTooltip(tooltip != nullptr ? *tooltip : "");
      // Like the wrapper controls, hover handlers clear on removal instead of
      // being retained: a stale one keeps firing and keeps the Button's
      // InputArea enabled for a callback the tree no longer declares.
      if (const std::string* onHover = callbackProp(desired, "onHover"); onHover != nullptr) {
        if (*onHover != slot.hoverCallbackName) {
          releaseHover(node);
          slot.hoverCallbackName = *onHover;
          button->setOnEnter([this, name = slot.hoverCallbackName, key = desired.key, node] {
            openHover(name, key, node);
          });
          button->setOnLeave([this, node] { releaseHover(node); });
        }
      } else if (!slot.hoverCallbackName.empty()) {
        releaseHover(node);
        slot.hoverCallbackName.clear();
        button->setOnEnter(nullptr);
        button->setOnLeave(nullptr);
      }
      if (const std::string* onClick = strProp(desired, "onClick");
          onClick != nullptr && *onClick != slot.callbackName) {
        slot.callbackName = *onClick;
        button->setOnClick([this, name = slot.callbackName] {
          if (m_sink) {
            m_sink(ControlCallback{name});
          }
        });
      }
      if (const std::string* onRightClick = strProp(desired, "onRightClick");
          onRightClick != nullptr && *onRightClick != slot.rightCallbackName) {
        slot.rightCallbackName = *onRightClick;
        button->setOnRightClickWithPointer(
            [this, name = slot.rightCallbackName](float x, float y, std::uint32_t serial, std::uint32_t time) {
              if (m_sink) {
                ControlCallback callback{name};
                callback.pointerContext =
                    ControlCallback::PointerContext{.x = x, .y = y, .serial = serial, .time = time};
                m_sink(callback);
              }
            }
        );
      }
      // Compact hosts (bar widgets): drop the settings-tier control chrome
      // (min-height, wide padding) and hug the content: a bar capsule is
      // barely one control height tall. Applied after setText/setGlyph, whose
      // label creation re-applies the text-tier chrome. Explicit width/height
      // below still override.
      if (m_compactControls) {
        button->setMinHeight(0.0F);
        button->setPadding(Style::spaceXs * m_scale);
      }
      if (auto size = parseControlSize(desired)) {
        button->setControlHeight(scaled(*size));
      }
      if (width != nullptr) {
        button->setMinWidth(scaled(*width));
        button->setMaxWidth(scaled(*width));
      }
      if (height != nullptr) {
        button->setMinHeight(scaled(*height));
        button->setMaxHeight(scaled(*height));
      }
      return;
    }

    if (desired.type == "graph") {
      auto* graph = controlFromSlot<Graph>(node);
      if (graph == nullptr) {
        return;
      }
      if (const std::vector<double>* values = arrayProp(desired, "values")) {
        graph->setValues(toFloatSeries(*values));
      }
      if (const std::vector<double>* values2 = arrayProp(desired, "values2")) {
        graph->setValues2(toFloatSeries(*values2));
      }
      if (auto color = parseColor(desired, "color")) {
        graph->setColor(*color);
      } else {
        graph->setColor(colorSpecFromRole(ColorRole::Primary));
      }
      if (auto color2 = parseColor(desired, "color2")) {
        graph->setColor2(*color2);
      } else {
        graph->setColor2(colorSpecFromRole(ColorRole::Secondary));
      }
      if (const double* lineWidth = numProp(desired, "lineWidth")) {
        graph->setLineWidth(scaled(*lineWidth));
      }
      if (const double* fillOpacity = numProp(desired, "fillOpacity")) {
        graph->setFillOpacity(std::clamp(static_cast<float>(*fillOpacity), 0.0F, 1.0F));
      }
      const float graphWidth = width != nullptr ? scaled(*width) : graph->width();
      const float graphHeight = height != nullptr ? scaled(*height) : graph->height();
      graph->setSize(graphWidth, graphHeight);
      InputArea* inputArea = inputAreaFromSlot(node);
      if (inputArea != nullptr) {
        inputArea->setSize(graphWidth, graphHeight);
      }
      syncGraphPointerCallbacks(slot, desired, node);
      return;
    }

    if (desired.type == "toggle") {
      auto* toggle = static_cast<Toggle*>(node);
      if (const bool* checked = boolProp(desired, "checked")) {
        const double v = *checked ? 1.0 : 0.0;
        if (!slot.lastScalar.has_value() || *slot.lastScalar != v) {
          slot.lastScalar = v;
          toggle->setChecked(*checked);
        }
      }
      if (const bool* enabled = boolProp(desired, "enabled")) {
        toggle->setEnabled(*enabled);
      }
      if (const std::string* onChange = strProp(desired, "onChange");
          onChange != nullptr && *onChange != slot.callbackName) {
        slot.callbackName = *onChange;
        toggle->setOnChange([this, name = slot.callbackName](bool value) {
          if (m_sink) {
            m_sink(ControlCallback{name, value ? "true" : "false"});
          }
        });
      }
      return;
    }

    if (desired.type == "slider") {
      auto* slider = static_cast<Slider*>(node);
      const double* minV = numProp(desired, "min");
      const double* maxV = numProp(desired, "max");
      if (minV != nullptr || maxV != nullptr) {
        slider->setRange(minV != nullptr ? *minV : slider->minValue(), maxV != nullptr ? *maxV : slider->maxValue());
      }
      if (const double* step = numProp(desired, "step")) {
        slider->setStep(*step);
      }
      // Don't fight an in-progress drag, and only re-apply a changed value.
      if (const double* value = numProp(desired, "value");
          value && !slider->dragging() && (!slot.lastScalar.has_value() || *slot.lastScalar != *value)) {
        slot.lastScalar = *value;
        slider->setValue(*value);
      }

      if (const bool* enabled = boolProp(desired, "enabled")) {
        slider->setEnabled(*enabled);
      }
      if (const std::string* onChange = strProp(desired, "onChange");
          onChange != nullptr && *onChange != slot.callbackName) {
        slot.callbackName = *onChange;
        slider->setOnValueChanged([this, name = slot.callbackName](double value) {
          if (m_sink) {
            m_sink(ControlCallback{name, std::format("{}", value), "", true});
          }
        });
      }
      if (const std::string* onDragEnd = strProp(desired, "onDragEnd");
          onDragEnd != nullptr && *onDragEnd != slot.dragEndCallbackName) {
        slot.dragEndCallbackName = *onDragEnd;
        slider->setOnDragEnd([this, name = slot.dragEndCallbackName] {
          if (m_sink) {
            m_sink(ControlCallback{name});
          }
        });
      }
      if (auto size = parseControlSize(desired)) {
        slider->setControlHeight(scaled(*size));
      }
      return;
    }

    if (desired.type == "select") {
      auto* select = static_cast<Select*>(node);
      const std::string* onChangeProp = strProp(desired, "onChange");
      if (const std::vector<std::string>* options = strArrayProp(desired, "options")) {
        select->setOptions(*options);
        slot.lastScalar.reset(); // re-apply the selection against the new option set
      }
      if (const double* index = numProp(desired, "selectedIndex");
          index && (!slot.lastScalar.has_value() || *slot.lastScalar != *index)) {
        slot.lastScalar = *index;
        select->setSelectedIndexSilently(static_cast<std::size_t>(std::max(0.0, *index)));
      }

      if (const bool* enabled = boolProp(desired, "enabled")) {
        select->setEnabled(*enabled);
      }
      if (const std::string* placeholder = strProp(desired, "placeholder")) {
        select->setPlaceholder(*placeholder);
      }
      select->setFontSize(Style::fontSizeBody * m_scale * m_fontScale);
      if (onChangeProp != nullptr && *onChangeProp != slot.callbackName) {
        slot.callbackName = *onChangeProp;
        select->setOnSelectionChanged([this, name = slot.callbackName](std::size_t idx, std::string_view text) {
          if (m_sink) {
            m_sink(ControlCallback{name, std::format("{}", idx), std::string(text)});
          }
        });
      }
      if (width != nullptr) {
        const float w = scaled(*width);
        select->setMinWidth(w);
        if (const double* grow = numProp(desired, "flexGrow"); grow == nullptr || *grow <= 0.0) {
          select->setMaxWidth(w);
        }
      }
      if (auto size = parseControlSize(desired)) {
        select->setControlHeight(scaled(*size));
      }
      if (height != nullptr) {
        select->setControlHeight(scaled(*height));
      }
      return;
    }

    if (desired.type == "segmented") {
      auto* segmented = static_cast<Segmented*>(node);
      // Scale before options: buttons pick up their metrics at creation, and
      // effectiveFontSize applies m_scale itself, so the font is unscaled here
      // (a pre-scaled font would double-scale) and the chrome follows the
      // surface scale like every other native segmented control.
      segmented->setScale(m_scale);
      segmented->setFontSize(Style::fontSizeBody * m_fontScale);
      if (m_compactControls) {
        segmented->setCompact(true);
      }
      // Options are identity: a changed set rebuilds the segments and forgets
      // the selection, which is then re-applied below against the new set.
      if (const std::vector<UiOption>* options = optionProp(desired, "options");
          options && *options != slot.segmentOptions) {
        slot.segmentOptions = *options;
        slot.lastScalar.reset();
        slot.callbackName.clear();       // the change handler captures the option values
        segmented->setOnChange(nullptr); // drop the stale handler if onChange is absent
        segmented->clearOptions();
        for (std::size_t i = 0; i < options->size(); ++i) {
          const UiOption& option = (*options)[i];
          if (option.glyphNode.has_value()) {
            segmented->addOption(option.label); // the glyph slot is filled below
          } else {
            segmented->addOption(option.label, option.glyph);
          }
          segmented->setOptionTooltip(i, option.tooltip);
        }
      }
      // Object-form glyphs take the segment's glyph slot like a ui.button's.
      // Reapplied every render: setScale/setFontSize above reset glyph sizes.
      for (std::size_t i = 0; i < slot.segmentOptions.size(); ++i) {
        const UiOption& option = slot.segmentOptions[i];
        Button* segment = segmented->segmentButton(i);
        if (option.glyphNode.has_value() && segment != nullptr) {
          applyButtonGlyphNode(*segment, *option.glyphNode, segmented->glyphSize(), renderer);
        }
      }
      // Like a select's selectedIndex: applied only when it changed, and
      // silently, so a render never fires the callback for its own value.
      if (const double* index = numProp(desired, "selectedIndex");
          index && std::isfinite(*index) && (!slot.lastScalar.has_value() || *slot.lastScalar != *index)) {
        slot.lastScalar = *index;
        segmented->setSelectedIndexSilently(static_cast<std::size_t>(std::max(0.0, *index)));
      }
      if (const bool* enabled = boolProp(desired, "enabled")) {
        segmented->setEnabled(*enabled);
      }
      // setEnabled re-dims the whole control and would clobber the opacity the
      // common props pass applied above; an explicit opacity wins over the dim.
      if (const double* opacity = numProp(desired, "opacity")) {
        segmented->setOpacity(std::clamp(static_cast<float>(*opacity), 0.0F, 1.0F));
      }
      const std::string* onChange = strProp(desired, "onChange");
      const std::string changeName = onChange != nullptr ? *onChange : std::string{};
      if (changeName != slot.callbackName) {
        slot.callbackName = changeName;
        segmented->setOnChange(
            changeName.empty() ? std::function<void(std::size_t)>{}
                               : [this, changeName, options = slot.segmentOptions](std::size_t index) {
                                   if (m_sink) {
                                     const std::string value =
                                         index < options.size() ? options[index].value : std::string{};
                                     m_sink(ControlCallback{changeName, std::format("{}", index), value});
                                   }
                                 }
        );
      }
      if (width != nullptr) {
        const float w = scaled(*width);
        segmented->setMinWidth(w);
        if (const double* grow = numProp(desired, "flexGrow"); grow == nullptr || *grow <= 0.0) {
          segmented->setMaxWidth(w);
        }
      }
      if (height != nullptr) {
        segmented->setMinHeight(scaled(*height));
        segmented->setMaxHeight(scaled(*height));
      }
      return;
    }

    if (desired.type == "input") {
      auto* input = static_cast<Input*>(node);
      // Uncontrolled: the host owns the text buffer/cursor. `value` seeds the
      // field once at creation; later reconciles never overwrite what the user
      // typed (the node key keeps the same Input instance alive across renders).
      if (!slot.seeded) {
        if (const std::string* value = strProp(desired, "value")) {
          input->setValue(*value);
        }
        // `selectAll` selects the seeded text once, at creation, so the first
        // keystroke replaces it (a rename dialog) instead of appending.
        if (const bool* selectAll = boolProp(desired, "selectAll"); selectAll != nullptr && *selectAll) {
          input->selectAll();
        }
        // `focus` requests keyboard focus once, when the control is created
        // (a fresh key makes a new control), never on later re-renders.
        if (const bool* focus = boolProp(desired, "focus"); focus != nullptr && *focus && m_focusSink) {
          m_focusSink(input->inputArea());
        }
        slot.seeded = true;
      }
      if (const std::string* placeholder = strProp(desired, "placeholder")) {
        input->setPlaceholder(*placeholder);
      }
      if (const double* fontSize = numProp(desired, "fontSize")) {
        input->setFontSize(scaledFont(*fontSize));
      } else {
        input->setFontSize(Style::fontSizeBody * m_scale * m_fontScale);
      }
      // Multiline before password: they are mutually exclusive and multiline wins.
      if (const bool* multiline = boolProp(desired, "multiline")) {
        input->setMultiline(*multiline);
      }
      if (const bool* submitOnEnter = boolProp(desired, "submitOnEnter")) {
        input->setSubmitOnEnter(*submitOnEnter);
      }
      if (const bool* password = boolProp(desired, "password")) {
        input->setPasswordMode(*password);
      }
      if (const bool* enabled = boolProp(desired, "enabled")) {
        input->setEnabled(*enabled);
      }
      if (const bool* frameVisible = boolProp(desired, "frameVisible")) {
        input->setFrameVisible(*frameVisible);
      } else {
        input->setFrameVisible(true);
      }
      if (const std::string* onChange = strProp(desired, "onChange");
          onChange != nullptr && *onChange != slot.callbackName) {
        slot.callbackName = *onChange;
        input->setOnChange([this, name = slot.callbackName](const std::string& value) {
          if (m_sink) {
            m_sink(ControlCallback{name, value, "", true});
          }
        });
      }
      if (const std::string* onSubmit = strProp(desired, "onSubmit");
          onSubmit != nullptr && *onSubmit != slot.submitCallbackName) {
        slot.submitCallbackName = *onSubmit;
        input->setOnSubmit([this, name = slot.submitCallbackName](const std::string& value) {
          if (m_sink) {
            m_sink(ControlCallback{name, value});
          }
        });
      }
      if (width != nullptr) {
        input->setMinLayoutWidth(scaled(*width));
      }
      if (auto size = parseControlSize(desired)) {
        input->setControlHeight(scaled(*size));
      }
      if (height != nullptr) {
        input->setControlHeight(scaled(*height));
      }
      return;
    }

    if (desired.type == "markdown") {
      auto* md = static_cast<MarkdownView*>(node);
      // The scale check sits outside the text-presence gate: a render that
      // omits text (retained-prop convention) must still pick up a rescale.
      const std::string* text = strProp(desired, "text");
      if ((text != nullptr && *text != slot.lastText)
          || m_scale != slot.lastMarkdownScale
          || m_fontScale != slot.lastMarkdownFontScale) {
        if (text != nullptr) {
          slot.lastText = *text;
        }
        slot.lastMarkdownScale = m_scale;
        slot.lastMarkdownFontScale = m_fontScale;
        md->setMarkdown(slot.lastText, m_scale, m_fontScale);
      }
      if (width != nullptr) {
        md->setMinWidth(scaled(*width));
        md->setMaxWidth(scaled(*width));
      }
      if (height != nullptr) {
        md->setMinHeight(scaled(*height));
        md->setMaxHeight(scaled(*height));
      }
      return;
    }

    if (desired.type == "scroll") {
      auto* scroll = static_cast<ScrollView*>(node);
      // Dropped style props reset to the defaults, as in the flex branch.
      if (auto fill = parseColor(desired, "fill")) {
        scroll->setFill(*fill);
      } else {
        scroll->clearFill();
      }
      if (const double* radius = numProp(desired, "radius")) {
        scroll->setRadius(scaled(*radius));
      } else {
        // ScrollView's default radius is scaledRadiusMd(), not 0: resetting
        // to 0 on the first render would square off every scroll that only
        // sets a fill.
        scroll->setRadius(Style::scaledRadiusMd());
      }
      if (auto border = parseColor(desired, "border")) {
        const double* borderWidth = numProp(desired, "borderWidth");
        scroll->setBorder(*border, borderWidth != nullptr ? scaled(*borderWidth) : 1.0F);
      } else {
        scroll->clearBorder();
      }
      if (const bool* stickToBottom = boolProp(desired, "stickToBottom")) {
        scroll->setStickToBottom(*stickToBottom);
      } else {
        scroll->setStickToBottom(false);
      }
      if (const std::string* onScroll = strProp(desired, "onScroll");
          onScroll != nullptr && *onScroll != slot.callbackName) {
        slot.callbackName = *onScroll;
        scroll->setOnScrollChanged([this, name = slot.callbackName, scroll](float offset) {
          if (m_sink) {
            m_sink(ControlCallback{name, std::format("{}", offset), std::format("{}", scroll->maxScrollOffset())});
          }
        });
      }
      if (const double* scrollToBottomRev = numProp(desired, "scrollToBottomRev");
          scrollToBottomRev && (!slot.lastScalar.has_value() || *slot.lastScalar != *scrollToBottomRev)) {
        slot.lastScalar = *scrollToBottomRev;
        // Deferred: children reconcile after applyProps, so an immediate
        // setScrollOffset would clamp against the previous scroll extent.
        scroll->requestScrollToBottom();
      }

      // gap / padding / align / justify configure the inner content Flex that
      // hosts the children.
      Flex* content = scroll->content();
      if (const double* gap = numProp(desired, "gap")) {
        content->setGap(scaled(*gap));
      } else {
        content->setGap(0.0F);
      }
      if (auto align = parseAlign(desired)) {
        content->setAlign(*align);
      } else {
        content->setAlign(FlexAlign::Stretch);
      }
      if (auto justify = parseJustify(desired)) {
        content->setJustify(*justify);
      } else {
        content->setJustify(FlexJustify::Start);
      }
      const double* padding = numProp(desired, "padding");
      const double* paddingV = numProp(desired, "paddingV");
      const double* paddingH = numProp(desired, "paddingH");
      if (padding != nullptr || paddingV != nullptr || paddingH != nullptr) {
        const float fallback = padding != nullptr ? scaled(*padding) : 0.0F;
        content->setPadding(
            paddingV != nullptr ? scaled(*paddingV) : fallback, paddingH != nullptr ? scaled(*paddingH) : fallback
        );
      } else {
        content->setPadding(0.0F);
      }
      if (width != nullptr) {
        scroll->setMinWidth(scaled(*width));
        scroll->setMaxWidth(scaled(*width));
      } else {
        scroll->setMinWidth(0.0F);
        scroll->setMaxWidth(0.0F);
      }
      if (height != nullptr) {
        scroll->setMinHeight(scaled(*height));
        scroll->setMaxHeight(scaled(*height));
      } else {
        scroll->setMinHeight(0.0F);
        scroll->setMaxHeight(0.0F);
      }
      return;
    }

    // spacer (and any future no-prop control): common props only.
    if (width != nullptr || height != nullptr) {
      node->setSize(
          width != nullptr ? scaled(*width) : node->width(), height != nullptr ? scaled(*height) : node->height()
      );
    }
  }

} // namespace ui
