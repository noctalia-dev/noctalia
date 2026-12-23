#include "ui/controls/selectable_label.h"

#include "core/input/key_modifiers.h"
#include "core/text_clipboard.h"
#include "cursor-shape-v1-client-protocol.h"
#include "render/backend/render_backend.h"
#include "render/scene/custom_draw_node.h"
#include "ui/controls/input.h"

#include <algorithm>
#include <xkbcommon/xkbcommon-keysyms.h>

class SelectableLabel::Backdrop final : public CustomDrawNode {
public:
  Backdrop() { setHitTestVisible(false); }

  void setRanges(std::vector<TextSelectionRect> ranges, float x, float y) {
    if (m_ranges == ranges && m_x == x && m_y == y) {
      return;
    }
    m_ranges = std::move(ranges);
    m_x = x;
    m_y = y;
    markPaintDirty();
  }

  void draw(RenderBackend& backend, const CustomDrawContext& context) const override {
    const RoundedRectStyle style{.fill = colorForRole(ColorRole::PrimaryContainer, context.opacity)};
    for (const auto& range : m_ranges) {
      backend.drawRect(
          context.surfaceWidth, context.surfaceHeight, range.width, range.height, style,
          context.transform * Mat3::translation(range.x + m_x, range.y + m_y)
      );
    }
  }

private:
  std::vector<TextSelectionRect> m_ranges;
  float m_x = 0.0F;
  float m_y = 0.0F;
};

SelectableLabel::SelectableLabel() {
  auto selection = std::make_unique<Backdrop>();
  m_selection = selection.get();
  addChild(std::move(selection));
  auto label = std::make_unique<Label>();
  m_label = label.get();
  addChild(std::move(label));

  setFocusable(true);
  setRetainsFocusOnPointerRelease(true);
  setAcceptedButtons(buttonMask(BTN_LEFT));
  setCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT);
  setOnPress([this](const PointerData& pointer) {
    const auto index = indexAt(pointer);
    select(pointer.pressed ? index : m_anchor, index);
  });
  setOnMotion([this](const PointerData& pointer) {
    if (pressed()) {
      select(m_anchor, indexAt(pointer));
    }
  });
  setOnKeyDown([this](const KeyData& key) {
    if (!key.preedit) {
      selectionKey(key.sym, key.modifiers);
    }
  });
  m_paletteConn = paletteChanged().connect([this] { m_selection->markPaintDirty(); });
}

void SelectableLabel::setText(std::string_view text, bool markup) {
  const bool modeChanged = m_label->useMarkup() != markup;
  m_label->setUseMarkup(markup);
  if (m_label->setText(text) || modeChanged) {
    m_key.reset();
    markLayoutDirty();
  }
}

void SelectableLabel::clearSelection() { select(0, 0); }

std::string_view SelectableLabel::selectedText() const {
  if (!m_layout) {
    return {};
  }
  const auto [begin, end] = std::minmax(m_anchor, m_caret);
  return m_layout->text().substr(begin, end - begin);
}

bool SelectableLabel::selectionKey(std::uint32_t sym, std::uint32_t modifiers) {
  if (!focused() || !m_key || !m_layout || m_layout->text().empty() || modifiers != KeyMod::Ctrl) {
    return false;
  }
  if (sym == XKB_KEY_a || sym == XKB_KEY_A) {
    select(0, m_layout->text().size());
    return true;
  }
  if (sym == XKB_KEY_c || sym == XKB_KEY_C) {
    if (auto* clipboard = Input::textClipboard(); clipboard && !selectedText().empty()) {
      clipboard->setClipboardText(std::string(selectedText()));
    }
    return true;
  }
  return false;
}

LayoutSize SelectableLabel::doMeasure(Renderer& renderer, const LayoutConstraints& constraints) {
  return static_cast<Node&>(*m_label).measure(renderer, constraints);
}

void SelectableLabel::doArrange(Renderer& renderer, const LayoutRect& rect) {
  setPosition(rect.x, rect.y);
  setSize(rect.width, rect.height);
  m_label->arrange(renderer, {.width = rect.width, .height = rect.height});
  const ShapeKey key{
      m_label->font(),         m_label->fontSize(),  m_label->textWrapWidth(), renderer.renderScale(),
      m_label->textMaxLines(), m_label->textAlign(), m_label->ellipsize(),     renderer.textMetricsGeneration(),
  };
  if (m_key != key) {
    auto layout = renderer.makeTextSelectionLayout(
        m_label->text(), key.size, key.font, key.width, key.lines, key.align, key.ellipsize, m_label->useMarkup()
    );
    if (!layout || !m_layout || layout->text() != m_layout->text()) {
      m_anchor = m_caret = 0;
    }
    m_layout = std::move(layout);
    m_key = key;
  }
  applySelection();
}

void SelectableLabel::doRebindRenderer(Renderer&) {
  m_key.reset();
  markLayoutDirty();
}

std::size_t SelectableLabel::indexAt(const PointerData& pointer) const {
  return m_key && m_layout
      ? m_layout->indexAt({pointer.localX - m_label->textOriginX(), pointer.localY - m_label->baselineOffset()})
      : 0;
}

void SelectableLabel::select(std::size_t anchor, std::size_t caret) {
  if (m_anchor != anchor || m_caret != caret) {
    m_anchor = anchor;
    m_caret = caret;
    applySelection();
  }
}

void SelectableLabel::applySelection() {
  const auto [begin, end] = std::minmax(m_anchor, m_caret);
  m_selection->setRanges(
      m_layout ? m_layout->rects(begin, end) : std::vector<TextSelectionRect>{}, m_label->textOriginX(),
      m_label->baselineOffset()
  );
}
