#pragma once

#include "config/config_types.h"
#include "shell/bar/widget.h"

#include <string_view>

class Glyph;
class InputArea;

// Bar-owned arrow that leads a click-trigger capsule group accordion. It is never configured as a
// widget: the bar prepends one to the group's members, so the existing accordion layout keeps it as
// the always-visible member while every configured member folds away behind it. The bar handles its clicks.
class AccordionToggleWidget : public Widget {
public:
  explicit AccordionToggleWidget(BarAccordionDirection direction) : m_direction(direction) {}

  void create() override;

  // Mirrors the run's state into the glyph direction and tooltip.
  void setExpanded(bool expanded);

private:
  void doLayout(Renderer& renderer, float containerWidth, float containerHeight) override;
  std::string_view resolveGlyphName() const;
  void syncTooltip();

  BarAccordionDirection m_direction;
  bool m_expanded = false;
  bool m_vertical = false;
  InputArea* m_area = nullptr;
  Glyph* m_glyph = nullptr;
};
