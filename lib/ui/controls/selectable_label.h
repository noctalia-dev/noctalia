#pragma once

#include "render/scene/input_area.h"
#include "ui/controls/label.h"

#include <memory>
#include <optional>
#include <string>

// Read-only text selection. Configure the label's font and appearance through label(), and
// set its content with setText(). Selection geometry is independent of the glyph texture.
class SelectableLabel final : public InputArea {
public:
  SelectableLabel();

  Label& label() noexcept { return *m_label; }
  void setText(std::string_view text, bool markup = false);
  void clearSelection();
  std::string_view selectedText() const;
  bool selectionKey(std::uint32_t sym, std::uint32_t modifiers);

private:
  struct ShapeKey {
    TextFont font;
    float size, width, scale;
    int lines;
    TextAlign align;
    TextEllipsize ellipsize;
    std::uint64_t generation;
    bool operator==(const ShapeKey&) const = default;
  };

  LayoutSize doMeasure(Renderer& renderer, const LayoutConstraints& constraints) override;
  void doArrange(Renderer& renderer, const LayoutRect& rect) override;
  void doRebindRenderer(Renderer& renderer) override;
  std::size_t indexAt(const PointerData& pointer) const;
  void select(std::size_t anchor, std::size_t caret);
  void applySelection();

  Label* m_label;
  class Backdrop;
  Backdrop* m_selection;
  std::unique_ptr<TextSelectionLayout> m_layout;
  std::optional<ShapeKey> m_key;
  std::size_t m_anchor = 0;
  std::size_t m_caret = 0;
  Signal<>::ScopedConnection m_paletteConn;
};
