#include "shell/settings/template_store_tile.h"

#include "render/scene/tooltip_content.h"
#include "ui/builders.h"
#include "ui/controls/checkbox.h"
#include "ui/controls/label.h"
#include "ui/palette.h"
#include "ui/style.h"

namespace settings {

  TemplateStoreTile::TemplateStoreTile(float scale) : m_scale(scale) {
    // Match built-in template cards in settings_content makeTemplateGridBlock.
    setDirection(FlexDirection::Horizontal);
    setAlign(FlexAlign::Center);
    setGap(Style::spaceXs * scale);
    setPadding(Style::spaceXs * scale, Style::spaceSm * scale);
    setFill(colorSpecFromRole(ColorRole::SurfaceContainerLow));
    setBorder(colorSpecFromRole(ColorRole::OutlineVariant, Style::disabledOutlineAlpha), Style::borderWidth * scale);
    setStyleRadius(Style::radiusMd, scale);

    addChild(
        ui::checkbox({
            .out = &m_checkbox,
            .scale = scale,
            .checkedFill = colorSpecFromRole(ColorRole::Surface),
            .checkedBorder = colorSpecFromRole(ColorRole::OnPrimary),
            .checkedGlyph = colorSpecFromRole(ColorRole::Primary),
        })
    );

    auto text = ui::column({.align = FlexAlign::Start, .flexGrow = 1.0F});
    text->addChild(
        ui::label({
            .out = &m_nameLabel,
            .fontSize = Style::fontSizeBody * scale,
            .fontWeight = FontWeight::Medium,
            .color = colorSpecFromRole(ColorRole::OnSurface),
            .maxLines = 1,
            .ellipsize = TextEllipsize::End,
        })
    );
    text->addChild(
        ui::label({
            .out = &m_categoryLabel,
            .fontSize = Style::fontSizeCaption * scale,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
            .maxLines = 1,
            .ellipsize = TextEllipsize::End,
            .visible = false,
        })
    );
    addChild(std::move(text));
    addChild(
        ui::button({
            .out = &m_readmeButton,
            .glyph = "external-link",
            .glyphSize = Style::fontSizeBody * scale,
            .controlHeight = Style::controlHeightSm * scale,
            .variant = ButtonVariant::Ghost,
            .width = Style::controlHeightSm * scale,
            .height = Style::controlHeightSm * scale,
            .visible = false,
            .participatesInLayout = false,
            .configure = [](Button& button) {
              button.setHitTestVisible(false);
              button.setTabStop(false);
            },
        })
    );
  }

  void TemplateStoreTile::bind(
      std::string_view name, std::string_view category, bool enabled, bool selected, bool hovered, bool hasReadme,
      std::function<void(bool enabled)> onToggle
  ) {
    m_nameLabel->setText(name);
    m_categoryLabel->setText(category);

    const bool hasCategory = !category.empty();
    m_categoryLabel->setVisible(hasCategory);
    m_categoryLabel->setParticipatesInLayout(hasCategory);
    m_readmeButton->setVisible(hasReadme);
    m_readmeButton->setParticipatesInLayout(hasReadme);
    // A click toggles the template, so the grid selection marks where Enter acts: the focus ring, with the
    // highlight fill unless the template is enabled (chosen).
    const bool resting = !enabled && !selected && !hovered;
    const auto state = selected && !enabled
        ? highlightedItemColors()
        : itemStateColors(
              enabled, hovered,
              {colorSpecFromRole(ColorRole::SurfaceContainerLow), colorSpecFromRole(ColorRole::OnSurface)}
          );
    auto readmePalette = Button::defaultPalette(ButtonVariant::Ghost);
    readmePalette.normal.label = state.label;
    readmePalette.hover.bg = colorSpecFromRole(ColorRole::Surface);
    readmePalette.hover.label = colorSpecFromRole(ColorRole::OnSurface);
    m_readmeButton->setCustomPalette(readmePalette);

    if (m_checkbox != nullptr) {
      m_checkbox->setOnChange(nullptr);
      m_checkbox->setChecked(enabled);
      m_checkbox->setCheckedColors(
          colorSpecFromRole(ColorRole::Surface), state.label, colorSpecFromRole(ColorRole::Primary)
      );
      m_checkbox->setOnChange([onToggle = std::move(onToggle)](bool next) {
        if (onToggle) {
          onToggle(next);
        }
      });
    }

    setFill(state.fill);
    if (selected) {
      setBorder(focusRingColorSpec(), Style::focusRingWidth * m_scale);
    } else {
      setBorder(
          resting ? colorSpecFromRole(ColorRole::OutlineVariant, Style::disabledOutlineAlpha) : state.fill,
          Style::borderWidth * m_scale
      );
    }
    m_nameLabel->setColor(state.label);
    m_categoryLabel->setColor(resting ? colorSpecFromRole(ColorRole::OnSurfaceVariant) : state.label);
  }

  void TemplateStoreTile::setReadmeHovered(bool hovered) { m_readmeButton->setHoveredVisual(hovered); }

  bool TemplateStoreTile::hitTestReadme(float cellWidth, float cellHeight, float scale, float localX, float localY) {
    const auto insets = readmeTooltipAnchorInsets(cellWidth, cellHeight, scale);
    return localX >= insets.left
        && localX < cellWidth - insets.right
        && localY >= insets.top
        && localY < cellHeight - insets.bottom;
  }

  TooltipAnchorInsets TemplateStoreTile::readmeTooltipAnchorInsets(float cellWidth, float cellHeight, float scale) {
    const float size = Style::controlHeightSm * scale;
    const float inset = Style::spaceSm * scale;
    const float left = Style::rtl() ? inset : cellWidth - inset - size;
    const float top = (cellHeight - size) * 0.5F;
    return TooltipAnchorInsets{.top = top, .right = cellWidth - left - size, .bottom = top, .left = left};
  }

} // namespace settings
