#include "shell/tray/tray_drawer_panel.h"

#include "config/config_service.h"
#include "dbus/tray/tray_service.h"
#include "shell/bar/widgets/tray_widget.h"
#include "shell/panel/panel_manager.h"
#include "shell/tray/tray_identifier.h"
#include "shell/tray/tray_settings.h"
#include "util/string_utils.h"

#include <algorithm>
#include <vector>

TrayDrawerPanel::TrayDrawerPanel(TrayService* tray, ConfigService* config) : m_tray(tray), m_config(config) {}

TrayDrawerPanel::~TrayDrawerPanel() = default;

std::string_view TrayDrawerPanel::widgetName() const noexcept {
  return pendingOpenContext().empty() ? tray::kCanonicalTrayWidgetName : pendingOpenContext();
}

bool TrayDrawerPanel::isContextActive(std::string_view context) const { return context == widgetName(); }

PanelPlacement TrayDrawerPanel::panelPlacement() const noexcept {
  if (m_config == nullptr) {
    return PanelPlacement::Attached;
  }
  return tray::resolvedTrayOptions(*m_config, {}, widgetName()).options.detachedPanel ? PanelPlacement::Floating
                                                                                      : PanelPlacement::Attached;
}

std::optional<float> TrayDrawerPanel::detachedBackgroundOpacityOverride() const noexcept {
  if (m_config == nullptr) {
    return std::nullopt;
  }
  const auto resolved = tray::resolvedTrayOptions(*m_config, {}, widgetName());
  if (!resolved.options.detachedPanel) {
    return std::nullopt;
  }
  return resolved.drawerBackgroundOpacity;
}

std::optional<float> TrayDrawerPanel::currentDrawerItemSize() const {
  return m_config != nullptr ? tray::resolvedTrayOptions(*m_config, {}, widgetName()).drawerItemSize : std::nullopt;
}

float TrayDrawerPanel::resolvedItemGap() const {
  float gap = Style::spaceXs;
  if (m_config == nullptr) {
    return gap;
  }

  const auto resolved = tray::resolvedTrayOptions(*m_config, {}, widgetName());
  if (!m_config->config().bars.empty()) {
    gap = static_cast<float>(m_config->config().bars.front().widgetSpacing);
  }
  if (!resolved.options.matchAdjacentSpacing || m_config->config().bars.empty()) {
    return gap;
  }
  const auto capsule = tray::resolvedTrayCapsuleSpec(*m_config, m_config->config().bars.front(), widgetName());
  const float padding = capsule.enabled ? capsule.padding * contentScale() : 0.0F;
  return gap + 2.0F * padding;
}

float TrayDrawerPanel::preferredWidth() const {
  const float itemSize = scaled(currentDrawerItemSize().value_or(Style::baseGlyphSize));
  const float gap = resolvedItemGap();
  const std::size_t drawerColumns = currentDrawerColumns();
  const std::size_t cols = std::min<std::size_t>(drawerColumns, std::max<std::size_t>(1, visibleItemCount()));
  const float contentWidth = static_cast<float>(cols) * itemSize + static_cast<float>(cols > 1 ? cols - 1 : 0) * gap;
  const float panelPadding = scaled(Style::panelPadding) * 2.0F;
  return contentWidth + panelPadding;
}

float TrayDrawerPanel::preferredHeight() const {
  const float itemSize = scaled(currentDrawerItemSize().value_or(Style::baseGlyphSize));
  const float gap = resolvedItemGap();
  const std::size_t count = std::max<std::size_t>(1, visibleItemCount());
  const std::size_t drawerColumns = currentDrawerColumns();
  const std::size_t rows = (count + drawerColumns - 1U) / drawerColumns;
  const float contentHeight = static_cast<float>(rows) * itemSize + static_cast<float>(rows > 1 ? rows - 1 : 0) * gap;
  const float panelPadding = scaled(Style::panelPadding) * 2.0F;
  return contentHeight + panelPadding;
}

void TrayDrawerPanel::create() {
  if (m_config == nullptr) {
    return;
  }

  float widgetSpacing = Style::spaceXs;
  std::string barPosition = "top";
  if (!m_config->config().bars.empty()) {
    const auto& barConfig = m_config->config().bars.front();
    widgetSpacing = static_cast<float>(barConfig.widgetSpacing);
    barPosition = barConfig.position;
  }

  auto resolved = tray::resolvedTrayOptions(
      *m_config,
      TrayWidgetDefinitionContext{
          .barPosition = barPosition,
          .inlineEntryGap = widgetSpacing,
      },
      widgetName()
  );
  auto options = std::move(resolved.options);
  options.drawerMode = false;
  options.itemActivated = [] { PanelManager::instance().closePanelById("tray-drawer"); };
  options.panelGridMode = true;
  options.customItemSize = resolved.drawerItemSize;
  m_drawerWidget = std::make_unique<TrayWidget>(*m_config, m_tray, std::move(options));
  // Item menus opened from the drawer follow the settings of the tray widget the drawer belongs to.
  m_drawerWidget->setConfigName(std::string(widgetName()));
  m_drawerWidget->setContentScale(contentScale());
  if (!m_config->config().bars.empty()) {
    const auto& barConfig = m_config->config().bars.front();
    m_drawerWidget->setBarCapsuleSpec(tray::resolvedTrayCapsuleSpec(*m_config, barConfig, widgetName()));
  }
  m_drawerWidget->setAnimationManager(m_animations);
  // Replacing the icon grid is structural. An update-only frame ignores the layout
  // invalidation raised by those new nodes, so they stay stacked at the origin.
  m_drawerWidget->setUpdateCallback([] {
    PanelManager::instance().requestUpdateOnly();
    PanelManager::instance().requestLayout();
  });
  m_drawerWidget->setRedrawCallback([] { PanelManager::instance().requestRedraw(); });
  m_drawerWidget->setFrameTickRequestCallback([] { PanelManager::instance().requestFrameTick(); });
  m_drawerWidget->setPanelToggleCallback([](std::string_view id, std::string_view context, std::optional<float> ax,
                                            std::optional<float> ay, Widget::PanelActivation activation) {
    PanelOpenRequest request{
        .anchorX = ax.has_value() ? std::round(*ax) : 0.0F,
        .anchorY = ay.has_value() ? std::round(*ay) : 0.0F,
        .hasAnchorPosition = ax.has_value() && ay.has_value(),
        .context = context,
    };
    if (activation == Widget::PanelActivation::Open) {
      PanelManager::instance().openPanel(std::string(id), request);
    } else {
      PanelManager::instance().togglePanel(std::string(id), request);
    }
  });
  m_drawerWidget->create();
  setRoot(m_drawerWidget->releaseRoot());
}

void TrayDrawerPanel::onClose() {
  m_drawerWidget.reset();
  clearReleasedRoot();
}

void TrayDrawerPanel::setAnimationManager(AnimationManager* mgr) noexcept {
  Panel::setAnimationManager(mgr);
  if (m_drawerWidget != nullptr) {
    m_drawerWidget->setAnimationManager(mgr);
  }
}

void TrayDrawerPanel::doLayout(Renderer& renderer, float width, float height) {
  if (m_drawerWidget == nullptr || m_drawerWidget->root() == nullptr) {
    return;
  }
  m_drawerWidget->layout(renderer, width, height);
}

void TrayDrawerPanel::doUpdate(Renderer& renderer) {
  if (m_drawerWidget == nullptr || m_drawerWidget->root() == nullptr) {
    return;
  }
  m_drawerWidget->setColorizeIcons(tray::resolvedTrayOptions(*m_config, {}, widgetName()).options.colorizeIcons);
  m_drawerWidget->update(renderer);
}

std::size_t TrayDrawerPanel::currentDrawerColumns() const {
  return m_config != nullptr ? tray::resolvedTrayOptions(*m_config, {}, widgetName()).options.panelGridColumns
                             : TrayWidget::Options{}.panelGridColumns;
}

std::size_t TrayDrawerPanel::visibleItemCount() const {
  if (m_tray == nullptr) {
    return 0;
  }
  const auto options =
      m_config != nullptr ? tray::resolvedTrayOptions(*m_config, {}, widgetName()).options : TrayWidget::Options{};
  std::size_t visible = 0;
  for (const auto& item : m_tray->items()) {
    if (options.hidePassive && tray::isPassiveStatus(item)) {
      continue;
    }
    const bool hidden = std::ranges::any_of(options.hiddenItems, [&](const std::string& token) {
      return tray::hiddenTokenMatchesItem(token, item);
    });
    const bool pinned = std::ranges::any_of(options.pinnedItems, [&](const std::string& token) {
      return tray::pinnedTokenMatchesItem(token, item);
    });
    if (!hidden && !pinned) {
      ++visible;
    }
  }
  return visible;
}
