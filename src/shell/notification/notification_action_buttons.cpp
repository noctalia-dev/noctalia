#include "shell/notification/notification_action_buttons.h"

#include "render/core/renderer.h"
#include "ui/builders.h"
#include "ui/controls/button.h"
#include "ui/style.h"

#include <algorithm>

std::unique_ptr<Button>
makeNotificationActionButton(std::string_view glyph, std::string_view label, bool icon, float scale) {
  if (icon) {
    auto button = ui::button({
        .glyph = std::string(glyph),
        .glyphSize = Style::fontSizeBody * scale,
        .variant = ButtonVariant::Default,
        .padding = Style::spaceXs * scale,
        .styleRadius = Style::radiusMd,
        .styleRadiusScale = scale,
    });
    button->setTooltip(label);
    return button;
  }
  return ui::button({
      .text = std::string(label),
      .fontSize = Style::fontSizeCaption * scale,
      .variant = ButtonVariant::Default,
  });
}

bool notificationActionsUseIcons(
    Renderer& renderer, NotificationActionStyle style, const std::vector<NotificationActionItem>& items, float scale,
    float rowWidth, float gap
) {
  switch (style) {
  case NotificationActionStyle::Text:
    return false;
  case NotificationActionStyle::Icon:
    return true;
  case NotificationActionStyle::Auto:
    break;
  }
  float widest = 0.0F;
  for (const auto& item : items) {
    const auto button = makeNotificationActionButton(item.key, item.label, false, scale);
    widest = std::max(widest, button->measure(renderer, LayoutConstraints{}).width);
  }
  const auto count = static_cast<float>(items.size());
  return widest * count + gap * (count - 1.0F) > rowWidth;
}
