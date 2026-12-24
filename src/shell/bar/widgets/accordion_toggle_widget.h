#pragma once

#include "config/config_types.h"
#include "shell/bar/widget.h"

#include <functional>
#include <string>

class Glyph;
class InputArea;

// Bar-owned arrow that leads a click-trigger capsule group accordion. It is never configured as a
// widget: the bar prepends one to the group's members, so the existing accordion layout keeps it as
// the always-visible member while every configured member folds away behind it.
class AccordionToggleWidget : public Widget {
public:
  struct Options {
    BarAccordionDirection direction = BarAccordionDirection::End;
    // Empty selects a chevron that points along the reveal (and back once expanded).
    std::string glyph;
  };

  explicit AccordionToggleWidget(Options options);

  void create() override;

  // Left click on the arrow; the bar resolves it to the owning run and flips it.
  void setOnToggle(std::function<void()> callback) { m_onToggle = std::move(callback); }
  // Mirrors the run's state into the glyph direction and tooltip.
  void setExpanded(bool expanded);

private:
  void doLayout(Renderer& renderer, float containerWidth, float containerHeight) override;
  std::string resolveGlyphName() const;
  void syncTooltip();

  Options m_options;
  std::function<void()> m_onToggle;
  bool m_expanded = false;
  bool m_vertical = false;
  InputArea* m_area = nullptr;
  Glyph* m_glyph = nullptr;
};
