#pragma once

#include "compositors/compositor_platform.h"
#include "render/animation/animation_manager.h"
#include "shell/bar/widget.h"
#include "system/icon_resolver.h"
#include "ui/palette.h"
#include "ui/signal.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

class Box;
class ConfigService;
class Image;
class InputArea;
class Label;
class WorkspacesWidgetTestAccess;

enum class WorkspacesStyle : std::uint8_t {
  Regular,
  Minimal,
  FocusHint,
};

enum class WorkspacesLabelSource : std::uint8_t {
  Id,
  Name,
};

enum class WorkspacesActiveWorkspaceScope : std::uint8_t {
  Global,
  Local,
};

// The workspace name without a leading "<index>:" such as Sway's "1: web", or "<index>" if nothing follows.
std::string_view workspaceDisplayName(const Workspace& workspace);

class WorkspacesWidget : public Widget {
public:
  struct Options {
    WorkspacesStyle style = WorkspacesStyle::Regular;
    WorkspacesLabelSource labelSource = WorkspacesLabelSource::Id;
    bool showLabels = true;
    bool showIcons = true;
    bool colorizeIcons = false;
    ColorSpec focusedColor = colorSpecFromRole(ColorRole::Primary);
    ColorSpec occupiedColor = colorSpecFromRole(ColorRole::Secondary);
    ColorSpec emptyColor = colorSpecFromRole(ColorRole::Secondary);
    ColorSpec urgentColor = colorSpecFromRole(ColorRole::Error);
    ColorSpec separatorColor = colorSpecFromRole(ColorRole::OnSurface);
    bool changeColorOnHover = true;
    std::size_t maxLabelChars = 1;
    bool labelsOnlyWhenOccupied = false;
    bool hideWhenEmpty = false;
    std::vector<std::string> monitors;
    std::string separator;
    float pillScale = 1.0F;
    float activePillSize = 2.2F;
    float inactivePillSize = 1.0F;
    bool focusedOutputOnly = false;
    WorkspacesActiveWorkspaceScope activeWorkspaceScope = WorkspacesActiveWorkspaceScope::Global;
  };

  WorkspacesWidget(CompositorPlatform& platform, ConfigService& config, wl_output* output, Options options);
  ~WorkspacesWidget() override;

  void create() override;
  bool wantsBarHoverHighlight() const noexcept override { return false; }

private:
  friend class WorkspacesWidgetTestAccess;

  struct Item;

  void doLayout(Renderer& renderer, float containerWidth, float containerHeight) override;
  void doUpdate(Renderer& renderer) override;
  void rebuild(Renderer& renderer);
  void computeTargets();
  void updateItemFlowPositions();
  void retarget(Renderer& renderer);
  void updateContainerSize();
  void startAnimation();
  void cancelAnimation();
  void finishAnimation();
  void applyItemLayout(Item& item);
  void applyItemLayouts();
  void snapshotItemsForRebuild();
  void scheduleRebuildFromSnapshot();
  float workspacePillRadius(float width, float height) const noexcept;
  float workspaceMainAxisMinWidth(float baseSize, bool active) const noexcept;

  static std::optional<std::size_t> numericWorkspaceId(const Workspace& workspace);
  std::string workspaceLabel(const Workspace& workspace, std::size_t displayIndex) const;
  // The workspace name, unless the pill already shows it in full. Empty means no tooltip.
  static std::string workspaceTooltipText(const Workspace& workspace, const std::string& label, bool showLabel);
  std::string activeWindowAppId() const;
  std::string resolveIconPath(const std::string& appId);
  float focusedPillIconSize() const noexcept;
  float focusedPillDotSize() const noexcept;
  float focusedPillActiveMainAxisSize(
      float textWidth, float textHeight, bool showLabel, bool hasIcon, float baseSize, float padding
  ) const noexcept;
  void buildDesktopIconIndex();
  void syncActiveWindowIcon(Renderer& renderer, Item& item);
  bool shouldShowWorkspaceLabel(const Workspace& workspace, wl_output* output, std::string_view label) const noexcept;
  bool isMinimal() const noexcept { return m_style == WorkspacesStyle::Minimal; }
  bool isFocusHint() const noexcept { return m_style == WorkspacesStyle::FocusHint; }
  // FocusHint is the only style that draws the focused app icon.
  bool showsActiveIcon() const noexcept { return isFocusHint() && m_showIcons; }
  bool isWorkspaceHidden(const Workspace& workspace) const noexcept;
  void syncWidgetVisibility(bool showWidget);
  void recalculateItemMetrics(Renderer& renderer, Item& item, const Workspace& workspace, std::size_t displayIndex);
  void ensureItemLabel(Renderer& renderer, Item& item, const Workspace& workspace);
  void syncItemTooltip(Item& item, const Workspace& workspace);
  void setWorkspaceClickHandler(InputArea& area, wl_output* output, const Workspace& workspace);
  void applyItemVisualStyle(Item& item);
  void updateHoverOverlay();
  bool shouldHoldPreviousVisualWorkspace(
      const Workspace& previousVisualWorkspace, const Workspace& currentWorkspace
  ) const noexcept;
  bool releaseHeldVisualStyles();

  struct WorkspaceState {
    Workspace workspace;
    wl_output* output = nullptr;
  };

  struct Item {
    InputArea* area = nullptr;
    Box* indicator = nullptr;
    Label* text = nullptr;
    Image* icon = nullptr;
    Label* separator = nullptr;
    Workspace workspace;
    Workspace visualWorkspace;
    wl_output* output = nullptr;
    std::string key;
    std::string label;
    std::string tooltip;
    std::string iconPath;
    bool showLabel = false;
    bool showIcon = false;
    bool active = false;
    bool exiting = false;
    bool releaseVisualAfterAnimation = false;
    float inactiveWidth = 0.0F;
    float activeWidth = 0.0F;
    float fromWidth = 0.0F;
    float targetX = 0.0F;
    float targetWidth = 0.0F;
    float currentX = 0.0F;
    float currentWidth = 0.0F;
    float fromOpacity = 1.0F;
    float targetOpacity = 1.0F;
    float currentOpacity = 1.0F;
  };

  struct ItemSnapshot {
    std::string key;
    Workspace workspace;
    wl_output* output = nullptr;
    std::string label;
    bool showLabel = false;
    float width = 0.0F;
    float opacity = 1.0F;
  };

  bool workspaceUsesFocusedStyle(const Workspace& workspace, wl_output* output) const;
  ColorSpec workspaceFillColor(const Workspace& workspace, wl_output* output) const;
  ColorSpec workspaceTextColor(const Workspace& workspace, wl_output* output) const;
  static ColorRole onRoleForFill(ColorRole fill);
  static ColorSpec readableColorForFill(const ColorSpec& fill);

  CompositorPlatform& m_platform;
  ConfigService& m_configService;
  wl_output* m_output = nullptr;
  WorkspacesLabelSource m_labelSource = WorkspacesLabelSource::Id;
  bool m_showLabels = true;
  std::size_t m_maxLabelChars = 1;
  bool m_labelsOnlyWhenOccupied = false;
  bool m_showIcons = true;
  bool m_colorizeIcons = false;
  bool m_hideWhenEmpty = false;
  std::vector<std::string> m_monitors;
  std::string m_separator;
  float m_pillScale = 1.0F;
  float m_activePillSize = 2.2F;
  float m_inactivePillSize = 1.0F;
  WorkspacesStyle m_style = WorkspacesStyle::Regular;
  bool m_focusedOutputOnly = false;
  WorkspacesActiveWorkspaceScope m_activeWorkspaceScope = WorkspacesActiveWorkspaceScope::Global;
  bool m_changeColorOnHover = true;
  wl_output* m_lastFocusedOutput = nullptr;
  std::string m_cachedActiveWindowAppId;
  IconResolver m_iconResolver;
  std::unordered_map<std::string, std::string> m_appIcons;
  std::uint64_t m_desktopEntriesVersion = 0;
  Node* m_container = nullptr;
  std::vector<WorkspaceState> m_cachedState;
  std::vector<Item> m_items;
  std::vector<ItemSnapshot> m_rebuildSnapshot;
  bool m_rebuildPending = true;
  bool m_iconColorizeRefreshPending = false;
  std::uint64_t m_textMetricsGeneration = 0;
  Signal<>::ScopedConnection m_appIconColorizeConn;

  float m_gap = 0.0F;
  float m_indicatorHeight = 0.0F;
  float m_crossSize = 0.0F;
  Box* m_hoverOverlay = nullptr;
  float m_hoverProgress = 0.0F;
  InputArea* m_hoveredArea = nullptr;
  bool m_isVertical = false;

  AnimationManager::Id m_animId = 0;
  ColorSpec m_focusedColor = colorSpecFromRole(ColorRole::Primary);
  ColorSpec m_occupiedColor = colorSpecFromRole(ColorRole::Secondary);
  ColorSpec m_emptyColor = colorSpecFromRole(ColorRole::Secondary);
  ColorSpec m_urgentColor = colorSpecFromRole(ColorRole::Error);
  ColorSpec m_separatorColor = colorSpecFromRole(ColorRole::OnSurface);
};
