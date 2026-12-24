#pragma once

#include "notification/notification.h"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

class Button;
class Renderer;

// Action buttons of the notification toast.

struct NotificationActionItem {
  std::string key;   // passed back when the button is clicked, and the glyph of an icon button
  std::string label; // text, or the tooltip of an icon button
};

// An icon button showing the glyph with the label as tooltip, or a text button.
std::unique_ptr<Button>
makeNotificationActionButton(std::string_view glyph, std::string_view label, bool icon, float scale);

// Whether the buttons draw as icons, all or none. A row gives its buttons equal widths, so Auto picks text only when
// the widest label fits an equal share of rowWidth.
bool notificationActionsUseIcons(
    Renderer& renderer, NotificationActionStyle style, const std::vector<NotificationActionItem>& items, float scale,
    float rowWidth, float gap
);
