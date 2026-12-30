#include "shell/bar/widgets/accordion_toggle_widget.h"

#include "cursor-shape-v1-client-protocol.h"
#include "i18n/i18n.h"
#include "render/scene/input_area.h"
#include "ui/builders.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <string>
#include <utility>

void AccordionToggleWidget::create() {
  auto area = ui::inputArea({.cursorShape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER});
  area->addChild(
      ui::glyph({
          .out = &m_glyph,
          .glyph = std::string(resolveGlyphName()),
          .glyphSize = Style::baseGlyphSize * m_contentScale,
          .color = widgetIconColorOr(colorSpecFromRole(ColorRole::OnSurface)),
      })
  );
  m_area = area.get();
  setRoot(std::move(area));
  syncTooltip();
}

void AccordionToggleWidget::setExpanded(bool expanded) {
  if (m_expanded == expanded) {
    return;
  }
  m_expanded = expanded;
  if (m_glyph != nullptr) {
    m_glyph->setGlyph(resolveGlyphName());
  }
  syncTooltip();
  requestRedraw();
}

void AccordionToggleWidget::doLayout(Renderer& renderer, float containerWidth, float containerHeight) {
  if (m_glyph == nullptr) {
    return;
  }
  const bool vertical = containerHeight > containerWidth;
  if (vertical != m_vertical) {
    m_vertical = vertical;
    m_glyph->setGlyph(resolveGlyphName());
  }
  m_glyph->setGlyphSize(Style::baseGlyphSize * m_contentScale);
  m_glyph->setColor(widgetIconColorOr(colorSpecFromRole(ColorRole::OnSurface)));
  m_glyph->measure(renderer);
  if (auto* node = root(); node != nullptr) {
    node->setSize(m_glyph->width(), m_glyph->height());
  }
}

std::string_view AccordionToggleWidget::resolveGlyphName() const {
  // Collapsed: point toward where the members unfold. Expanded: point back, toward where they fold.
  const bool towardEnd = (m_direction == BarAccordionDirection::End) != m_expanded;
  if (m_vertical) {
    return towardEnd ? "chevron-down" : "chevron-up";
  }
  return towardEnd ? "chevron-right" : "chevron-left";
}

void AccordionToggleWidget::syncTooltip() {
  if (m_area == nullptr) {
    return;
  }
  m_area->setTooltip(
      i18n::tr(m_expanded ? "bar.widgets.accordion-toggle.collapse" : "bar.widgets.accordion-toggle.expand")
  );
}
