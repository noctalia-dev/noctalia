#include "shell/control_center/tab.h"

#include "ui/builders.h"
#include "ui/controls/collapsible.h"

#include <memory>
#include <utility>

namespace control_center {

  void applySectionCardStyle(Flex& card, float scale, float fillOpacity) {
    card.setCardStyle(scale, fillOpacity);
    card.setDirection(FlexDirection::Vertical);
    card.setAlign(FlexAlign::Stretch);
    card.setGap(Style::spaceSm * scale);
    card.setPadding(Style::spaceMd * scale);
  }

  Label* addTitle(Flex& parent, const std::string& text, float scale) {
    Label* ptr = nullptr;
    auto label = ui::label({
        .out = &ptr,
        .text = text,
        .fontSize = Style::fontSizeTitle * scale,
        .fontWeight = FontWeight::Bold,
        .color = colorSpecFromRole(ColorRole::OnSurface),
    });
    parent.addChild(std::move(label));
    return ptr;
  }

  std::unique_ptr<Flex> makeCardHeaderRow(const std::string& title, float scale) {
    return ui::row(
        {.align = FlexAlign::Center, .gap = Style::spaceSm * scale, .minHeight = Style::controlHeightSm * scale},
        ui::label({
            .text = title,
            .fontSize = Style::fontSizeBody * scale,
            .fontWeight = FontWeight::Bold,
            .color = colorSpecFromRole(ColorRole::OnSurface),
            .flexGrow = 1.0F,
        })
    );
  }

  void applyExpandableRowStyle(Collapsible& row, float scale) {
    row.setScale(scale);
    row.setStyleRadius(Style::radiusMd, scale);
    row.setFill(colorSpecFromRole(ColorRole::Surface));
    row.clearBorder();
  }

  std::unique_ptr<Flex> makeExpandableRowHeader(float scale) {
    auto header = ui::row(
        {.align = FlexAlign::Center, .gap = Style::spaceSm * scale, .minHeight = Style::controlHeightLg * scale}
    );
    header->setPadding(Style::spaceSm * scale, Style::spaceMd * scale);
    return header;
  }

  std::unique_ptr<Flex> makeExpandableRowBody(float scale) {
    return ui::column({
        .align = FlexAlign::Stretch,
        .gap = Style::spaceSm * scale,
        .configure = [scale](Flex& col) {
          col.setPadding(
              Style::spaceXs * scale, Style::spaceMd * scale, Style::spaceSm * scale, Style::spaceMd * scale
          );
        },
    });
  }

  std::unique_ptr<Flex> makeExpandableRowDetail(const std::string& label, std::unique_ptr<Node> control, float scale) {
    auto row = ui::row(
        {.align = FlexAlign::Center, .gap = Style::spaceSm * scale},
        ui::label({
            .text = label,
            .fontSize = Style::fontSizeCaption * scale,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
            .flexGrow = 1.0F,
        })
    );
    row->addChild(std::move(control));
    return row;
  }

  std::unique_ptr<Button>
  makeRowActionButton(std::string glyph, ButtonVariant variant, float scale, std::function<void()> onClick) {
    return ui::button({
        .glyph = std::move(glyph),
        .glyphSize = Style::fontSizeBody * scale,
        .variant = variant,
        .minWidth = Style::controlHeightSm * scale,
        .minHeight = Style::controlHeightSm * scale,
        .padding = Style::spaceXs * scale,
        .styleRadius = Style::radiusSm,
        .styleRadiusScale = scale,
        .onClick = std::move(onClick),
    });
  }

} // namespace control_center

std::unique_ptr<Flex> Tab::createHeaderActions() { return nullptr; }
