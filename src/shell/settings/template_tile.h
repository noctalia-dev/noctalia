#pragma once

#include "ui/controls/grid_tile.h"

#include <functional>
#include <memory>
#include <string_view>

class Button;
class Checkbox;
class InputArea;
class Label;
struct TooltipAnchorInsets;

namespace noctalia::theme {
  struct AvailableTemplate;
}

namespace settings {

  // Template card shared by the built-in template grid and the community template store.
  class TemplateTile : public GridTile {
  public:
    explicit TemplateTile(float scale);

    // Standalone card for a plain layout: it owns pointer, Tab focus and Enter, and its readme
    // button is a real button. Without it, the tile is passive and a VirtualGridView drives it.
    [[nodiscard]] static std::unique_ptr<TemplateTile> card(
        float scale, const noctalia::theme::AvailableTemplate& entry, bool enabled, std::string_view readmeTooltip,
        std::function<void(bool enabled)> onToggle, std::function<void()> onOpenReadme
    );

    void setContent(std::string_view name, std::string_view category, bool hasReadme);
    // `focused` marks where Enter acts: the grid selection or the keyboard-focused card.
    void setState(bool enabled, bool focused, bool hovered);
    void setReadmeHovered(bool hovered);
    static bool hitTestReadme(float cellWidth, float cellHeight, float scale, float localX, float localY);
    static TooltipAnchorInsets readmeTooltipAnchorInsets(float cellWidth, float cellHeight, float scale);

  protected:
    void doLayout(Renderer& renderer) override;

  private:
    void syncStandaloneState();

    float m_scale;
    Checkbox* m_checkbox = nullptr;
    Label* m_nameLabel = nullptr;
    Label* m_categoryLabel = nullptr;
    Button* m_readmeButton = nullptr;
    // Standalone mode only.
    InputArea* m_inputArea = nullptr;
    bool m_enabled = false;
  };

} // namespace settings
