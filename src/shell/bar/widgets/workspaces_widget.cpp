#include "shell/bar/widgets/workspaces_widget.h"

#include "compositors/workspace_backend.h"
#include "config/config_service.h"
#include "config/config_types.h"
#include "core/ui_phase.h"
#include "render/animation/animation.h"
#include "render/animation/animation_manager.h"
#include "render/core/renderer.h"
#include "render/scene/input_area.h"
#include "render/scene/node.h"
#include "shell/app_icon_colorization_settings.h"
#include "system/app_identity.h"
#include "system/desktop_entry.h"
#include "system/icon_resolver.h"
#include "system/internal_app_metadata.h"
#include "ui/builders.h"
#include "ui/controls/image.h"
#include "ui/style.h"
#include "util/string_utils.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <linux/input-event-codes.h>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <wayland-client-protocol.h>

namespace {
  bool isEmptyWorkspace(const Workspace& workspace) {
    return !workspace.occupied && !workspace.active && !workspace.urgent;
  }

  constexpr float kWorkspaceGap = Style::spaceXs;
  constexpr float kWorkspacePillDefaultHeight = Style::baseGlyphSize;
  constexpr float kWorkspaceAnimDurationMs = static_cast<float>(Style::animNormal);

  constexpr float workspaceLabelFontSize(bool minimal) { return minimal ? Style::fontSizeBody : Style::fontSizeMini; }

  // Numeric workspace IDs ("10", "11") must not be truncated like word labels.
  bool isNumericLabel(std::string_view label) {
    return !label.empty()
        && std::ranges::all_of(label, [](char c) { return std::isdigit(static_cast<unsigned char>(c)); });
  }

  std::string workspaceIdentityKey(const Workspace& workspace, wl_output* output = nullptr) {
    const std::string outputKey =
        output == nullptr ? "" : std::to_string(reinterpret_cast<std::uintptr_t>(output)) + ":";
    if (!workspace.id.empty()) {
      return outputKey + "id:" + workspace.id;
    }
    if (!workspace.name.empty()) {
      return outputKey + "name:" + workspace.name;
    }
    if (!workspace.coordinates.empty()) {
      std::string key = "coords:";
      for (const auto coord : workspace.coordinates) {
        key += "/" + std::to_string(coord);
      }
      return outputKey + key;
    }
    if (workspace.index.has_value()) {
      return outputKey + "index:" + std::to_string(*workspace.index);
    }
    return {};
  }
} // namespace

WorkspacesWidget::WorkspacesWidget(
    CompositorPlatform& platform, ConfigService& config, wl_output* output, Options options
)
    : m_platform(platform), m_configService(config), m_output(output), m_labelSource(options.labelSource),
      m_showLabels(options.showLabels), m_maxLabelChars(options.maxLabelChars),
      m_labelsOnlyWhenOccupied(options.labelsOnlyWhenOccupied), m_showIcons(options.showIcons),
      m_colorizeIcons(options.colorizeIcons), m_hideWhenEmpty(options.hideWhenEmpty),
      m_monitors(std::move(options.monitors)), m_separator(std::move(options.separator)),
      m_pillScale(options.pillScale), m_activePillSize(std::clamp(options.activePillSize, 0.25F, 8.0F)),
      m_inactivePillSize(std::clamp(options.inactivePillSize, 0.25F, 8.0F)), m_style(options.style),
      m_focusedOutputOnly(options.focusedOutputOnly), m_sortOrder(options.sortOrder),
      m_changeColorOnHover(options.changeColorOnHover), m_focusedColor(options.focusedColor),
      m_occupiedColor(options.occupiedColor), m_emptyColor(options.emptyColor), m_urgentColor(options.urgentColor),
      m_separatorColor(options.separatorColor) {
  buildDesktopIconIndex();
}

// Precedence: the master switch wins everywhere, then the style's own annotation
// rule, then label content, then the occupied filter. FocusHint annotates only the
// focused workspace, so the occupied filter never applies to it.
// An empty label still annotates when the focused app icon fills the pill.
bool WorkspacesWidget::shouldShowWorkspaceLabel(const Workspace& workspace, std::string_view label) const noexcept {
  if (!m_showLabels) {
    return false;
  }
  if (isFocusHint()) {
    return workspace.active && (!label.empty() || (m_showIcons && !activeWindowAppId().empty()));
  }
  if (label.empty()) {
    return false;
  }
  if (m_labelsOnlyWhenOccupied && !workspace.occupied && !workspace.active) {
    return false;
  }
  return true;
}

bool WorkspacesWidget::isWorkspaceHidden(const Workspace& workspace) const noexcept {
  return m_hideWhenEmpty && isEmptyWorkspace(workspace);
}

void WorkspacesWidget::create() {
  auto container = ui::inputArea({});
  m_container = container.get();
  setRoot(std::move(container));

  if (showsActiveIcon()) {
    m_appIconColorizeConn = shellAppIconColorizationChanged().connect([this] {
      m_iconColorizeRefreshPending = true;
      requestUpdate();
    });
  }
}

void WorkspacesWidget::doLayout(Renderer& renderer, float containerWidth, float containerHeight) {
  const bool wasVertical = m_isVertical;
  m_isVertical = containerHeight > containerWidth;
  if (wasVertical != m_isVertical) {
    m_rebuildPending = true;
    m_rebuildSnapshot.clear();
  }
  const std::uint64_t textMetricsGeneration = renderer.textMetricsGeneration();
  if (m_textMetricsGeneration != textMetricsGeneration) {
    m_textMetricsGeneration = textMetricsGeneration;
    m_rebuildPending = true;
  }
  if (m_rebuildPending) {
    rebuild(renderer);
    m_rebuildPending = false;
  }
}

void WorkspacesWidget::syncWidgetVisibility(bool showWidget) {
  if (Node* rootNode = root(); rootNode != nullptr) {
    rootNode->setVisible(showWidget);
    rootNode->setParticipatesInLayout(showWidget);
  }
}

void WorkspacesWidget::setWorkspaceClickHandler(InputArea& area, wl_output* output, const Workspace& workspace) {
  area.setOnClick([this, output, workspace](const InputArea::PointerData& data) {
    if (data.button == BTN_LEFT) {
      m_platform.activateWorkspace(output, workspace);
    }
  });
}

void WorkspacesWidget::applyItemVisualStyle(Item& item) {
  if (item.indicator != nullptr) {
    item.indicator->setFill(workspaceFillColor(item.visualWorkspace, item.output));
    item.indicator->clearBorder();
  }
  if (item.text != nullptr && item.showLabel) {
    item.text->setColor(workspaceTextColor(item.visualWorkspace, item.output));
  }
}

bool WorkspacesWidget::shouldHoldPreviousVisualWorkspace(
    const Workspace& previousVisualWorkspace, const Workspace& currentWorkspace
) const noexcept {
  return previousVisualWorkspace.active && isWorkspaceHidden(currentWorkspace);
}

bool WorkspacesWidget::releaseHeldVisualStyles() {
  bool changed = false;
  for (auto& item : m_items) {
    if (!item.releaseVisualAfterAnimation || item.exiting) {
      continue;
    }
    item.visualWorkspace = item.workspace;
    item.releaseVisualAfterAnimation = false;
    applyItemVisualStyle(item);
    changed = true;
  }
  return changed;
}

void WorkspacesWidget::doUpdate(Renderer& renderer) {
  if (m_iconColorizeRefreshPending && showsActiveIcon()) {
    for (auto& item : m_items) {
      syncActiveWindowIcon(renderer, item);
    }
    m_iconColorizeRefreshPending = false;
    if (root() != nullptr) {
      root()->markPaintDirty();
    }
  }

  std::vector<WorkspaceState> current;
  const auto appendWorkspaces = [&](wl_output* output) {
    if (output == nullptr) {
      return;
    }
    for (auto& workspace : m_platform.workspaces(output)) {
      current.push_back({.workspace = std::move(workspace), .output = output});
    }
  };

  if (m_monitors.empty()) {
    appendWorkspaces(m_output);
  } else {
    std::vector<wl_output*> selected;
    const auto addOutput = [&selected](wl_output* output) {
      if (output != nullptr && !std::ranges::contains(selected, output)) {
        selected.push_back(output);
      }
    };
    for (const auto& monitor : m_monitors) {
      // "*" selects every monitor, starting with the one hosting this bar.
      const bool all = monitor == "*";
      if (all) {
        addOutput(m_output);
      }
      for (const auto& output : m_platform.outputs()) {
        if (all || outputMatchesSelector(monitor, output)) {
          addOutput(output.output);
        }
      }
    }
    for (auto* output : selected) {
      appendWorkspaces(output);
    }
  }

  if (m_sortOrder == WorkspacesSortOrder::Number) {
    std::ranges::stable_sort(current, [](const WorkspaceState& lhs, const WorkspaceState& rhs) {
      const auto lhsId = numericWorkspaceId(lhs.workspace);
      const auto rhsId = numericWorkspaceId(rhs.workspace);
      if (lhsId.has_value() != rhsId.has_value()) {
        return lhsId.has_value();
      }
      if (lhsId.has_value()) {
        return *lhsId < *rhsId;
      }
      const std::string_view lhsName = lhs.workspace.name.empty() ? lhs.workspace.id : lhs.workspace.name;
      const std::string_view rhsName = rhs.workspace.name.empty() ? rhs.workspace.id : rhs.workspace.name;
      return lhsName < rhsName;
    });
  }

  if (!m_cachedState.empty() && !current.empty() && !std::ranges::any_of(current, [](const WorkspaceState& state) {
        return state.workspace.active;
      })) {
    return;
  }

  const bool showWidget =
      !current.empty() && (!m_hideWhenEmpty || std::ranges::any_of(current, [](const WorkspaceState& state) {
        return !isEmptyWorkspace(state.workspace);
      }));
  syncWidgetVisibility(showWidget);
  if (!showWidget) {
    m_rebuildSnapshot.clear();
    if (m_animations != nullptr) {
      m_animations->cancelForOwner(&m_hoverProgress);
    }
    m_hoveredArea = nullptr;
    m_hoverOverlay = nullptr;
    m_hoverProgress = 0.0F;
    if (!m_cachedState.empty() || !m_items.empty()) {
      cancelAnimation();
      m_cachedState.clear();
      m_items.clear();
      if (m_container != nullptr) {
        m_container->setFrameSize(0.0F, 0.0F);
        while (!m_container->children().empty()) {
          m_container->removeChild(m_container->children().back().get());
        }
      }
      m_rebuildPending = true;
      if (root() != nullptr) {
        root()->markLayoutDirty();
      }
    }
    return;
  }

  if (m_cachedState.empty() && current.empty()) {
    return;
  }

  bool structuralChange = current.size() != m_cachedState.size();
  bool activeChange = false;
  bool hideWhenEmptyTransition = false;
  if (showsActiveIcon()) {
    const auto desktopVersion = desktopEntriesVersion();
    if (desktopVersion != m_desktopEntriesVersion) {
      buildDesktopIconIndex();
      activeChange = true;
    }
    const std::string nextActiveWindowAppId = activeWindowAppId();
    if (nextActiveWindowAppId != m_cachedActiveWindowAppId) {
      m_cachedActiveWindowAppId = nextActiveWindowAppId;
      activeChange = true;
    }
  }
  if (!structuralChange) {
    for (std::size_t i = 0; i < current.size(); ++i) {
      const auto& a = current[i];
      const auto& b = m_cachedState[i];
      if (a.output != b.output
          || a.workspace.id != b.workspace.id
          || a.workspace.name != b.workspace.name
          || a.workspace.index != b.workspace.index
          || a.workspace.coordinates != b.workspace.coordinates) {
        structuralChange = true;
        break;
      }
      if (a.workspace.active != b.workspace.active || a.workspace.urgent != b.workspace.urgent) {
        activeChange = true;
      }
      if (a.workspace.occupied != b.workspace.occupied) {
        activeChange = true;
      }
      if (m_hideWhenEmpty && isEmptyWorkspace(a.workspace) != isEmptyWorkspace(b.workspace)) {
        hideWhenEmptyTransition = true;
      }
    }
  }
  if (!structuralChange && m_rebuildPending && !m_items.empty()) {
    structuralChange = !std::ranges::equal(m_items, m_cachedState, {}, &Item::key, [](const WorkspaceState& state) {
      return workspaceIdentityKey(state.workspace, state.output);
    });
  }

  if (!structuralChange && !activeChange && !hideWhenEmptyTransition) {
    if (m_focusedOutputOnly) {
      // Focus moving between two other outputs changes which workspace is styled as focused.
      wl_output* focusedOutput = m_platform.preferredInteractiveOutput();
      if (focusedOutput != m_lastFocusedOutput) {
        m_lastFocusedOutput = focusedOutput;
        retarget(renderer);
      }
    }
    return;
  }

  if (structuralChange && m_rebuildSnapshot.empty()) {
    snapshotItemsForRebuild();
  }

  m_cachedState.clear();
  m_cachedState.reserve(current.size());
  m_cachedState = std::move(current);

  if (structuralChange || hideWhenEmptyTransition) {
    m_rebuildPending = true;
    if (root() != nullptr) {
      root()->markLayoutDirty();
    }
  } else {
    retarget(renderer);
  }
}

void WorkspacesWidget::rebuild(Renderer& renderer) {
  uiAssertNotRendering("WorkspacesWidget::rebuild");
  const bool animateFromSnapshot = !isMinimal() && !m_rebuildSnapshot.empty();
  cancelAnimation();
  if (m_animations != nullptr) {
    m_animations->cancelForOwner(&m_hoverProgress);
  }
  m_hoveredArea = nullptr;
  m_hoverOverlay = nullptr;
  m_hoverProgress = 0.0F;
  while (!m_container->children().empty()) {
    m_container->removeChild(m_container->children().back().get());
  }
  m_items.clear();

  struct RebuildEntry {
    Workspace workspace;
    wl_output* output = nullptr;
    std::string key;
    std::string label;
    bool showLabel = false;
    bool exiting = false;
    const ItemSnapshot* snapshot = nullptr;
  };

  const auto& workspaces = m_cachedState;
  auto currentHasKey = [&](const std::string& key) {
    return std::ranges::any_of(workspaces, [&](const WorkspaceState& state) {
      return workspaceIdentityKey(state.workspace, state.output) == key;
    });
  };
  auto snapshotIndexForKey = [&](const std::string& key) -> std::optional<std::size_t> {
    for (std::size_t i = 0; i < m_rebuildSnapshot.size(); ++i) {
      if (m_rebuildSnapshot[i].key == key) {
        return i;
      }
    }
    return std::nullopt;
  };

  std::vector<RebuildEntry> entries;
  entries.reserve(workspaces.size() + m_rebuildSnapshot.size());

  if (animateFromSnapshot) {
    std::size_t snapshotCursor = 0;
    auto appendOldOnlyBefore = [&](std::size_t limit) {
      while (snapshotCursor < limit && snapshotCursor < m_rebuildSnapshot.size()) {
        const auto& snapshot = m_rebuildSnapshot[snapshotCursor++];
        if (snapshot.key.empty() || currentHasKey(snapshot.key)) {
          continue;
        }
        entries.push_back(
            RebuildEntry{
                .workspace = snapshot.workspace,
                .output = snapshot.output,
                .key = snapshot.key,
                .label = snapshot.label,
                .showLabel = snapshot.showLabel,
                .exiting = true,
                .snapshot = &snapshot,
            }
        );
      }
    };

    for (std::size_t i = 0; i < workspaces.size(); ++i) {
      const auto& state = workspaces[i];
      const auto& workspace = state.workspace;
      const std::string key = workspaceIdentityKey(workspace, state.output);
      const auto snapshotIndex = snapshotIndexForKey(key);
      if (snapshotIndex.has_value()) {
        appendOldOnlyBefore(*snapshotIndex);
      }

      const std::string label = workspaceLabel(workspace, i);
      entries.push_back(
          RebuildEntry{
              .workspace = workspace,
              .output = state.output,
              .key = key,
              .label = label,
              .showLabel = shouldShowWorkspaceLabel(workspace, label),
              .exiting = false,
              .snapshot = snapshotIndex.has_value() ? &m_rebuildSnapshot[*snapshotIndex] : nullptr,
          }
      );

      if (snapshotIndex.has_value() && snapshotCursor == *snapshotIndex) {
        ++snapshotCursor;
      }
    }
    appendOldOnlyBefore(m_rebuildSnapshot.size());
  } else {
    for (std::size_t i = 0; i < workspaces.size(); ++i) {
      const auto& state = workspaces[i];
      const auto& workspace = state.workspace;
      const std::string label = workspaceLabel(workspace, i);
      entries.push_back(
          RebuildEntry{
              .workspace = workspace,
              .output = state.output,
              .key = workspaceIdentityKey(workspace, state.output),
              .label = label,
              .showLabel = shouldShowWorkspaceLabel(workspace, label),
          }
      );
    }
  }

  const float gap = kWorkspaceGap * m_contentScale;
  const float labelFontSize = workspaceLabelFontSize(isMinimal()) * fontScale();
  const float pillHeight = std::round(kWorkspacePillDefaultHeight * m_contentScale * m_pillScale);
  // Active and inactive labels share the configured weight: a heavier weight selects a different
  // face whose digits sit at a different height.
  const FontWeight configuredFontWeight = labelFontWeight();

  // Measure text and compute per-slot widths along the bar main axis.
  // Width = max(baseSize * pill_size, textWidth + padding); pill_size comes from active/inactive settings.
  struct SlotMetrics {
    float textWidth = 0.0F;
    float textHeight = 0.0F;
    float inactiveWidth = 0.0F;
    float activeWidth = 0.0F;
  };
  std::vector<SlotMetrics> slots(entries.size());

  for (std::size_t i = 0; i < entries.size(); ++i) {
    auto& slot = slots[i];
    const auto& entry = entries[i];

    if (entry.showLabel) {
      const TextMetrics tm = renderer.measureText(
          entry.label, labelFontSize, {configuredFontWeight, labelFontFamily()}, 0.0F, 0, TextAlign::Start
      );
      slot.textWidth = std::max(tm.right - tm.left, tm.inkRight - tm.inkLeft);
      slot.textHeight = tm.bottom - tm.top;
    }
  }

  const float baseSize = std::round(pillHeight);
  const float padding = isMinimal() ? (Style::spaceXs * m_contentScale) : (baseSize * 0.6F);
  float maxLabelHeight = labelFontSize;

  for (std::size_t i = 0; i < entries.size(); ++i) {
    auto& slot = slots[i];
    auto& entry = entries[i];
    if (!entry.exiting && isWorkspaceHidden(entry.workspace)) {
      entry.showLabel = false;
      slot.inactiveWidth = 0.0F;
      slot.activeWidth = 0.0F;
      continue;
    }

    if (isMinimal()) {
      const float minWidth = baseSize;
      if (!entry.showLabel) {
        slot.inactiveWidth = minWidth;
        slot.activeWidth = minWidth;
      } else {
        const float textBasedWidth = slot.textWidth + padding * 2.0F;
        slot.inactiveWidth = std::max(minWidth, textBasedWidth);
        slot.activeWidth = slot.inactiveWidth;
      }
      if (entry.showLabel) {
        const TextMetrics tm = renderer.measureText(
            entry.label, labelFontSize, {configuredFontWeight, labelFontFamily()}, 0.0F, 0, TextAlign::Start
        );
        maxLabelHeight = std::max(maxLabelHeight, tm.bottom - tm.top);
      }
      continue;
    }

    if (isFocusHint()) {
      const float dotSize = focusedPillDotSize();
      const bool hasIcon = m_showIcons && entry.workspace.active && !activeWindowAppId().empty();
      if (!entry.workspace.active) {
        slot.inactiveWidth = dotSize;
        slot.activeWidth = dotSize;
      } else {
        slot.inactiveWidth = dotSize;
        slot.activeWidth =
            focusedPillActiveMainAxisSize(slot.textWidth, slot.textHeight, entry.showLabel, hasIcon, baseSize, padding);
      }
      continue;
    }

    const float minWidth = workspaceMainAxisMinWidth(baseSize, false);
    const float minActiveWidth = workspaceMainAxisMinWidth(baseSize, true);

    if (!entry.showLabel) {
      slot.inactiveWidth = minWidth;
      slot.activeWidth = minActiveWidth;
    } else {
      const float textBasedWidth = slot.textWidth + padding;
      slot.inactiveWidth = std::max(minWidth, textBasedWidth);
      slot.activeWidth = std::max(minActiveWidth, textBasedWidth);
    }
  }

  m_gap = gap;
  m_indicatorHeight = isMinimal() ? std::round(maxLabelHeight + padding) : pillHeight;
  m_crossSize = m_indicatorHeight;

  for (std::size_t i = 0; i < entries.size(); ++i) {
    const auto& entry = entries[i];
    const auto& ws = entry.workspace;
    const auto& slot = slots[i];

    auto area = ui::inputArea({});
    area->setClipChildren(true);
    const float w = entry.exiting && entry.snapshot != nullptr ? entry.snapshot->width
        : ws.active                                            ? slot.activeWidth
                                                               : slot.inactiveWidth;
    area->setFrameSize(w, m_indicatorHeight);

    const bool hasSnapshot = entry.snapshot != nullptr;
    Item item{};
    if (!m_separator.empty()) {
      item.separator = static_cast<Label*>(m_container->addChild(
          ui::label({
              .text = m_separator,
              .fontSize = labelFontSize,
              .fontWeight = configuredFontWeight,
              .fontFamily = labelFontFamily(),
              .color = m_separatorColor,
              .visible = false,
              .participatesInLayout = false,
          })
      ));
      item.separator->measure(renderer);
      const float separatorMainSize = m_isVertical ? item.separator->height() : item.separator->width();
      const float separatorCrossSize = m_isVertical ? item.separator->width() : item.separator->height();
      m_gap = std::max(m_gap, gap * 2.0F + separatorMainSize);
      m_crossSize = std::max(m_crossSize, separatorCrossSize);
    }
    item.workspace = ws;
    item.visualWorkspace = ws;
    item.output = entry.output;
    item.key = entry.key;
    item.active = ws.active;
    item.exiting = entry.exiting;
    item.label = entry.label;
    item.showLabel = entry.showLabel;
    item.inactiveWidth = slot.inactiveWidth;
    item.activeWidth = slot.activeWidth;
    if (hasSnapshot) {
      item.fromWidth = entry.snapshot->width;
      item.fromOpacity = entry.snapshot->opacity;
    } else {
      item.fromOpacity = 0.0F;
    }

    // Minimal draws labels and nothing else; an unlabeled entry keeps its layout
    // slot as empty space.
    if (!isMinimal()) {
      const float indicatorW = m_isVertical ? m_indicatorHeight : w;
      const float indicatorH = m_isVertical ? w : m_indicatorHeight;
      item.indicator = static_cast<Box*>(area->addChild(
          ui::box({
              .fill = workspaceFillColor(ws, entry.output),
              .radius = workspacePillRadius(indicatorW, indicatorH),
              .width = w,
              .height = m_indicatorHeight,
              .configure = [](Box& box) { box.clearBorder(); },
          })
      ));
    }

    if (entry.showLabel && !entry.label.empty()) {
      item.text = static_cast<Label*>(area->addChild(
          ui::label({
              .text = entry.label,
              .fontSize = labelFontSize,
              .fontWeight = configuredFontWeight,
              .fontFamily = labelFontFamily(),
              .color = workspaceTextColor(ws, entry.output),
              .baselineMode = LabelBaselineMode::Text,
          })
      ));
      item.text->measure(renderer);
    }

    if (showsActiveIcon() && ws.active) {
      item.showIcon = true;
      item.icon = static_cast<Image*>(area->addChild(
          ui::image({
              .fit = ImageFit::Contain,
              .styleRadius = Style::radiusSm,
              .width = focusedPillIconSize(),
              .height = focusedPillIconSize(),
          })
      ));
      syncActiveWindowIcon(renderer, item);
    }

    InputArea* areaPtr = area.get();
    if (!entry.exiting) {
      setWorkspaceClickHandler(*area, entry.output, ws);

      area->setOnEnter([this, areaPtr](const InputArea::PointerData&) {
        if (!m_changeColorOnHover) {
          return;
        }

        const auto itemIt = std::ranges::find(m_items, areaPtr, &Item::area);
        if (itemIt == m_items.end() || itemIt->exiting) {
          return;
        }

        m_hoveredArea = areaPtr;
        updateHoverOverlay();

        const ColorSpec fill = widgetForegroundOr(colorSpecFromRole(ColorRole::OnSurface));
        auto applyHoverProgress = [this, fill](float p) {
          m_hoverProgress = p;
          if (m_hoverOverlay != nullptr) {
            m_hoverOverlay->setVisible(p > 0.001F);
            ColorSpec color = fill;
            color.alpha = 0.1F * p;
            m_hoverOverlay->setFill(color);
          }
          updateHoverOverlay();
          requestRedraw();
        };

        if (m_animations == nullptr) {
          applyHoverProgress(1.0F);
          return;
        }

        m_animations->cancelForOwner(&m_hoverProgress);
        m_animations->animate(
            m_hoverProgress, 1.0F, Style::animFast, Easing::EaseOutCubic, applyHoverProgress, {}, &m_hoverProgress
        );
        requestFrameTick();
      });

      area->setOnLeave([this, areaPtr] {
        if (m_hoveredArea != areaPtr) {
          return;
        }

        m_hoveredArea = nullptr;
        updateHoverOverlay();

        const ColorSpec fill = widgetForegroundOr(colorSpecFromRole(ColorRole::OnSurface));
        auto applyHoverProgress = [this, fill](float p) {
          m_hoverProgress = p;
          if (m_hoverOverlay != nullptr) {
            m_hoverOverlay->setVisible(p > 0.001F);
            ColorSpec color = fill;
            color.alpha = 0.1F * p;
            m_hoverOverlay->setFill(color);
          }
          requestRedraw();
        };

        if (m_animations == nullptr) {
          applyHoverProgress(0.0F);
          return;
        }

        m_animations->cancelForOwner(&m_hoverProgress);
        m_animations->animate(
            m_hoverProgress, 0.0F, Style::animFast, Easing::EaseOutCubic, applyHoverProgress, {}, &m_hoverProgress
        );
        requestFrameTick();
      });
    }
    item.area = static_cast<InputArea*>(m_container->addChild(std::move(area)));
    if (!entry.exiting) {
      syncItemTooltip(item, ws);
    }
    m_items.push_back(item);
  }

  // Size the container after targets are known.
  computeTargets();
  for (auto& it : m_items) {
    if (!animateFromSnapshot) {
      it.fromWidth = it.targetWidth;
      it.fromOpacity = it.targetOpacity;
    }
    it.currentWidth = it.fromWidth;
    it.currentOpacity = it.fromOpacity;
  }
  updateItemFlowPositions();

  const bool needsAnimation = std::ranges::any_of(m_items, [](const Item& it) {
    return std::fabs(it.targetX - it.currentX) > 0.5F
        || std::fabs(it.targetWidth - it.currentWidth) > 0.5F
        || std::fabs(it.targetOpacity - it.currentOpacity) > 0.01F;
  });
  applyItemLayouts();
  m_rebuildSnapshot.clear();

  float total = 0.0F;
  for (const auto& item : m_items) {
    if (item.currentWidth > 0.0F) {
      total = std::max(total, item.currentX + item.currentWidth);
    }
  }
  if (total <= 0.0F) {
    if (m_isVertical) {
      m_container->setFrameSize(m_crossSize, 0.0F);
    } else {
      m_container->setFrameSize(0.0F, m_crossSize);
    }
  } else if (m_isVertical) {
    m_container->setFrameSize(m_crossSize, total);
  } else {
    m_container->setFrameSize(total, m_crossSize);
  }

  // Only minimal style draws the translucent per-item hover overlay.
  if (m_changeColorOnHover && isMinimal() && barCapsuleSpec().hoverHighlight) {
    ColorSpec hoverFill = widgetForegroundOr(colorSpecFromRole(ColorRole::OnSurface));
    hoverFill.alpha = 0.0F;
    m_hoverOverlay = static_cast<Box*>(m_container->addChild(
        ui::box({
            .fill = hoverFill,
            .visible = false,
            .configure = [](Box& box) {
              box.setParticipatesInLayout(false);
              box.setHitTestVisible(false);
            },
        })
    ));
  }

  if (needsAnimation) {
    startAnimation();
  } else {
    finishAnimation();
  }
}

void WorkspacesWidget::computeTargets() {
  float cursor = 0.0F;
  for (auto& it : m_items) {
    const bool hidden = isWorkspaceHidden(it.workspace);
    const float w = (it.exiting || hidden) ? 0.0F : (it.workspace.active ? it.activeWidth : it.inactiveWidth);
    it.targetX = cursor;
    it.targetWidth = w;
    it.targetOpacity = (it.exiting || hidden) ? 0.0F : 1.0F;
    it.active = it.workspace.active;
    if (w > 0.0F) {
      cursor += w + m_gap;
    }
  }
}

void WorkspacesWidget::updateItemFlowPositions() {
  // A gap precedes an item only in proportion to how visible both it and the items before it are, so
  // gaps grow and collapse with the pills they separate. precedingProgress is the accumulated (clamped)
  // visibility of earlier items: it keeps the first visible pill from getting a leading gap.
  float cursor = 0.0F;
  float precedingProgress = 0.0F;
  for (auto& item : m_items) {
    const float itemProgress = std::clamp(item.currentOpacity, 0.0F, 1.0F);
    cursor += m_gap * std::min(precedingProgress, itemProgress);
    item.currentX = cursor;
    cursor += item.currentWidth;
    precedingProgress = std::min(1.0F, precedingProgress + itemProgress);
  }
}

void WorkspacesWidget::updateContainerSize() {
  if (m_container == nullptr || m_items.empty()) {
    return;
  }
  float total = 0.0F;
  for (const auto& item : m_items) {
    if (item.currentWidth > 0.0F) {
      total = std::max(total, item.currentX + item.currentWidth);
    }
  }

  if (m_animId != 0) {
    // The container is not clipped: it must always enclose the pills, so reserve the larger of the
    // current and target bounds. Taking the max keeps a shrinking transition from clipping pills that
    // are still wide, and a growing one from snapping the bar wider than the pills have reached.
    float targetTotal = 0.0F;
    for (const auto& item : m_items) {
      if (item.targetWidth > 0.0F) {
        targetTotal = std::max(targetTotal, item.targetX + item.targetWidth);
      }
    }
    total = std::max(total, targetTotal);
  }
  const float nextWidth = m_isVertical ? m_crossSize : total;
  const float nextHeight = m_isVertical ? total : m_crossSize;
  const bool sizeChanged = m_container->width() != nextWidth || m_container->height() != nextHeight;
  m_container->setFrameSize(nextWidth, nextHeight);
  if (Node* bounds = layoutBoundsNode(); sizeChanged && bounds != nullptr) {
    bounds->markLayoutDirty();
    requestUpdate();
  }
}

void WorkspacesWidget::ensureItemLabel(Renderer& renderer, Item& item, const Workspace& workspace) {
  if (!item.showLabel || item.area == nullptr || item.label.empty()) {
    return;
  }
  if (item.text != nullptr) {
    return;
  }

  const float labelFontSize = workspaceLabelFontSize(isMinimal()) * fontScale();
  item.text = static_cast<Label*>(item.area->addChild(
      ui::label({
          .text = item.label,
          .fontSize = labelFontSize,
          .fontWeight = labelFontWeight(),
          .fontFamily = labelFontFamily(),
          .color = workspaceTextColor(workspace, item.output),
          .baselineMode = LabelBaselineMode::Text,
      })
  ));
  item.text->measure(renderer);
}

void WorkspacesWidget::recalculateItemMetrics(
    Renderer& renderer, Item& item, const Workspace& workspace, std::size_t displayIndex
) {
  const std::string label = workspaceLabel(workspace, displayIndex);
  const float labelFontSize = workspaceLabelFontSize(isMinimal()) * fontScale();
  const float pillHeight = std::round(kWorkspacePillDefaultHeight * m_contentScale * m_pillScale);
  const float baseSize = std::round(pillHeight);
  const float padding = isMinimal() ? (Style::spaceXs * m_contentScale) : (baseSize * 0.6F);
  const FontWeight configuredFontWeight = labelFontWeight();

  item.label = label;
  item.showLabel = shouldShowWorkspaceLabel(workspace, label);
  syncItemTooltip(item, workspace);

  if (isWorkspaceHidden(workspace)) {
    item.inactiveWidth = 0.0F;
    item.activeWidth = 0.0F;
    if (item.text != nullptr) {
      item.text->setVisible(false);
    }
    return;
  }

  float textWidth = 0.0F;
  float textHeight = 0.0F;
  if (item.showLabel) {
    const TextMetrics tm = renderer.measureText(
        label, labelFontSize, {configuredFontWeight, labelFontFamily()}, 0.0F, 0, TextAlign::Start
    );
    textWidth = std::max(tm.right - tm.left, tm.inkRight - tm.inkLeft);
    textHeight = tm.bottom - tm.top;
  }

  if (isMinimal()) {
    const float minWidth = baseSize;
    if (!item.showLabel) {
      item.inactiveWidth = minWidth;
      item.activeWidth = minWidth;
    } else {
      const float textBasedWidth = textWidth + padding * 2.0F;
      item.inactiveWidth = std::max(minWidth, textBasedWidth);
      item.activeWidth = item.inactiveWidth;
    }
  } else if (isFocusHint()) {
    const float dotSize = focusedPillDotSize();
    const bool hasIcon = m_showIcons && workspace.active && !activeWindowAppId().empty();
    if (!workspace.active) {
      item.inactiveWidth = dotSize;
      item.activeWidth = dotSize;
    } else {
      item.inactiveWidth = dotSize;
      item.activeWidth =
          focusedPillActiveMainAxisSize(textWidth, textHeight, item.showLabel, hasIcon, baseSize, padding);
    }
  } else {
    const float minWidth = workspaceMainAxisMinWidth(baseSize, false);
    const float minActiveWidth = workspaceMainAxisMinWidth(baseSize, true);
    if (!item.showLabel) {
      item.inactiveWidth = minWidth;
      item.activeWidth = minActiveWidth;
    } else {
      const float textBasedWidth = textWidth + padding;
      item.inactiveWidth = std::max(minWidth, textBasedWidth);
      item.activeWidth = std::max(minActiveWidth, textBasedWidth);
    }
  }

  ensureItemLabel(renderer, item, workspace);
  if (showsActiveIcon() && workspace.active && item.icon == nullptr && item.area != nullptr) {
    item.showIcon = true;
    item.icon = static_cast<Image*>(item.area->addChild(
        ui::image({
            .fit = ImageFit::Contain,
            .styleRadius = Style::radiusSm,
            .width = focusedPillIconSize(),
            .height = focusedPillIconSize(),
        })
    ));
  }
  syncActiveWindowIcon(renderer, item);
  if (item.text != nullptr) {
    item.text->setVisible(item.showLabel);
    if (item.showLabel) {
      item.text->setText(label);
      item.text->setFontWeight(configuredFontWeight);
      item.text->setColor(workspaceTextColor(workspace, item.output));
      item.text->measure(renderer);
    }
  }
}

void WorkspacesWidget::retarget(Renderer& renderer) {
  if (std::ranges::any_of(m_items, [](const Item& item) { return item.exiting; })) {
    scheduleRebuildFromSnapshot();
    return;
  }
  if (m_items.size() != m_cachedState.size()) {
    scheduleRebuildFromSnapshot();
    return;
  }

  for (auto& item : m_items) {
    const auto workspaceIt = std::ranges::find(m_cachedState, item.key, [](const WorkspaceState& state) {
      return workspaceIdentityKey(state.workspace, state.output);
    });
    if (workspaceIt == m_cachedState.end()) {
      scheduleRebuildFromSnapshot();
      return;
    }

    const auto displayIndex = static_cast<std::size_t>(std::ranges::distance(m_cachedState.begin(), workspaceIt));

    const auto& workspace = workspaceIt->workspace;
    const Workspace previousVisualWorkspace = item.visualWorkspace;
    const bool holdPreviousVisualWorkspace = shouldHoldPreviousVisualWorkspace(previousVisualWorkspace, workspace);
    item.workspace = workspace;
    item.output = workspaceIt->output;
    item.visualWorkspace = holdPreviousVisualWorkspace ? previousVisualWorkspace : workspace;
    item.releaseVisualAfterAnimation = holdPreviousVisualWorkspace;
    item.active = workspace.active;
    if (item.area != nullptr) {
      setWorkspaceClickHandler(*item.area, item.output, workspace);
    }
    recalculateItemMetrics(renderer, item, workspace, displayIndex);
    applyItemVisualStyle(item);
  }

  if (isMinimal()) {
    computeTargets();
    for (auto& it : m_items) {
      it.currentX = it.targetX;
      it.currentWidth = it.targetWidth;
      it.currentOpacity = it.targetOpacity;
    }
    applyItemLayouts();
    updateContainerSize();
    if (root() != nullptr) {
      root()->markPaintDirty();
    }
    if (releaseHeldVisualStyles()) {
      requestRedraw();
    }
    return;
  }

  for (auto& it : m_items) {
    it.fromWidth = it.currentWidth;
    it.fromOpacity = it.currentOpacity;
  }
  computeTargets();
  applyItemLayouts();
  startAnimation();
}

void WorkspacesWidget::startAnimation() {
  auto* mgr = m_animations;
  if (mgr == nullptr) {
    for (auto& item : m_items) {
      item.currentWidth = item.targetWidth;
      item.currentOpacity = item.targetOpacity;
    }
    updateItemFlowPositions();
    applyItemLayouts();
    updateContainerSize();
    finishAnimation();
    return;
  }
  cancelAnimation();
  requestFrameTick();
  requestRedraw();
  m_animId = mgr->animate(
      0.0F, 1.0F, kWorkspaceAnimDurationMs, Easing::EaseOutCubic,
      [this](float t) {
        for (auto& item : m_items) {
          item.currentWidth = std::lerp(item.fromWidth, item.targetWidth, t);
          item.currentOpacity = std::lerp(item.fromOpacity, item.targetOpacity, t);
        }
        updateItemFlowPositions();
        applyItemLayouts();
        updateContainerSize();
        if (root() != nullptr) {
          root()->markPaintDirty();
        }
      },
      [this] { finishAnimation(); }, this
  );

  // Reserve final bounds before the first animated frame to avoid one-frame overflow.
  updateContainerSize();

  if (root() != nullptr) {
    root()->markPaintDirty();
  }
}

void WorkspacesWidget::cancelAnimation() {
  if (m_animId != 0 && m_animations != nullptr) {
    m_animations->cancel(m_animId);
  }
  m_animId = 0;
}

void WorkspacesWidget::finishAnimation() {
  m_animId = 0;
  const bool hasExitingItems = std::ranges::any_of(m_items, [](const Item& item) { return item.exiting; });

  if (m_container != nullptr && hasExitingItems) {
    for (const auto& item : m_items) {
      if (item.exiting && item.area != nullptr) {
        m_container->removeChild(item.area);
        if (item.separator != nullptr) {
          m_container->removeChild(item.separator);
        }
      }
    }
    std::erase_if(m_items, [](const Item& item) { return item.exiting; });
    updateItemFlowPositions();
    applyItemLayouts();
    updateContainerSize();
    requestUpdate();
  }

  if (releaseHeldVisualStyles()) {
    requestRedraw();
  }
}

void WorkspacesWidget::snapshotItemsForRebuild() {
  m_rebuildSnapshot.clear();
  if (isMinimal() || m_items.empty()) {
    return;
  }

  m_rebuildSnapshot.reserve(m_items.size());
  for (const auto& item : m_items) {
    if (item.key.empty()) {
      continue;
    }
    m_rebuildSnapshot.push_back(
        ItemSnapshot{
            .key = item.key,
            .workspace = item.visualWorkspace,
            .output = item.output,
            .label = item.label,
            .showLabel = item.showLabel,
            .width = item.currentWidth,
            .opacity = item.currentOpacity,
        }
    );
  }
}

void WorkspacesWidget::scheduleRebuildFromSnapshot() {
  if (m_rebuildSnapshot.empty()) {
    snapshotItemsForRebuild();
  }
  m_rebuildPending = true;
  if (root() != nullptr) {
    root()->markLayoutDirty();
  }
}

void WorkspacesWidget::applyItemLayouts() {
  float precedingProgress = 0.0F;
  for (auto& item : m_items) {
    applyItemLayout(item);
    const float itemProgress = std::clamp(item.currentOpacity, 0.0F, 1.0F);
    const float separatorProgress = std::min(precedingProgress, itemProgress);
    if (item.separator != nullptr) {
      item.separator->setVisible(separatorProgress > 0.0F);
      item.separator->setOpacity(separatorProgress);
      const float gapCenter = item.currentX - m_gap * separatorProgress * 0.5F;
      if (m_isVertical) {
        item.separator->setPosition(
            (m_crossSize - item.separator->width()) * 0.5F, gapCenter - item.separator->height() * 0.5F
        );
      } else {
        item.separator->setPosition(
            gapCenter - item.separator->width() * 0.5F, (m_crossSize - item.separator->height()) * 0.5F
        );
      }
    }
    precedingProgress = std::min(1.0F, precedingProgress + itemProgress);
  }
}

void WorkspacesWidget::applyItemLayout(Item& it) {
  if (it.area == nullptr) {
    return;
  }
  const bool hidden = it.exiting || isWorkspaceHidden(it.workspace);
  const bool visible = !hidden || it.currentWidth > 0.0F;
  it.area->setVisible(visible);
  it.area->setParticipatesInLayout(visible);
  it.area->setOpacity(std::clamp(it.currentOpacity, 0.0F, 1.0F));

  const float position = std::round(it.currentX);
  const float itemW = m_isVertical ? m_indicatorHeight : it.currentWidth;
  const float itemH = m_isVertical ? it.currentWidth : m_indicatorHeight;

  const float crossPosition = (m_crossSize - m_indicatorHeight) * 0.5F;
  it.area->setPosition(m_isVertical ? crossPosition : position, m_isVertical ? position : crossPosition);
  it.area->setFrameSize(itemW, itemH);
  if (it.indicator != nullptr) {
    if (isFocusHint() && !it.workspace.active) {
      const float dotSize = focusedPillDotSize();
      const float dotX = (itemW - dotSize) * 0.5F;
      const float dotY = (itemH - dotSize) * 0.5F;
      it.indicator->setPosition(dotX, dotY);
      it.indicator->setFrameSize(dotSize, dotSize);
      it.indicator->setRadius(dotSize * 0.5F);
    } else {
      it.indicator->setPosition(0.0F, 0.0F);
      it.indicator->setFrameSize(itemW, itemH);
      it.indicator->setRadius(workspacePillRadius(itemW, itemH));
    }
  }

  if (m_hoveredArea == it.area) {
    updateHoverOverlay();
  }

  if (it.text == nullptr && it.icon == nullptr) {
    return;
  }

  const bool showText = it.showLabel
      && it.text != nullptr
      && !it.label.empty()
      && it.currentWidth + 0.5F >= it.inactiveWidth
      && (!isFocusHint() || it.workspace.active);
  const bool showIcon =
      showsActiveIcon() && it.workspace.active && it.showIcon && it.icon != nullptr && it.icon->hasImage();
  if (it.text != nullptr) {
    it.text->setVisible(showText);
  }
  if (it.icon != nullptr) {
    it.icon->setVisible(showIcon);
  }
  if (!showText && !showIcon) {
    return;
  }

  const float iconSize = focusedPillIconSize();
  const float iconGap = Style::spaceXs * m_contentScale;

  if (m_isVertical) {
    const float textHeight = showText ? it.text->height() : 0.0F;
    const float contentWidth = std::max(showText ? it.text->width() : 0.0F, showIcon ? iconSize : 0.0F);
    const float contentHeight = textHeight + (showText && showIcon ? iconGap : 0.0F) + (showIcon ? iconSize : 0.0F);
    const float contentX = (itemW - contentWidth) * 0.5F;
    float cursorY = (itemH - contentHeight) * 0.5F;

    if (showText) {
      const float textX = contentX + (contentWidth - it.text->width()) * 0.5F;
      it.text->setPosition(std::max(0.0F, textX), cursorY);
      cursorY += textHeight + iconGap;
    }
    if (showIcon) {
      it.icon->setSize(iconSize, iconSize);
      const float iconX = contentX + (contentWidth - iconSize) * 0.5F;
      it.icon->setPosition(std::max(0.0F, iconX), cursorY);
    }
    return;
  }

  const float textWidth = showText ? it.text->width() : 0.0F;
  const float iconWidth = showIcon ? iconSize : 0.0F;
  const float contentWidth = textWidth + (showText && showIcon ? iconGap : 0.0F) + iconWidth;
  const float contentHeight = std::max(showText ? it.text->height() : 0.0F, iconWidth);
  float cursorX = (itemW - contentWidth) * 0.5F;
  const float contentY = (itemH - contentHeight) * 0.5F;

  if (showText) {
    const float textY = contentY + (contentHeight - it.text->height()) * 0.5F;
    it.text->setPosition(std::max(0.0F, cursorX), textY);
    cursorX += textWidth + iconGap;
  }
  if (showIcon) {
    it.icon->setSize(iconSize, iconSize);
    it.icon->setPosition(std::max(0.0F, cursorX), contentY + (contentHeight - iconSize) * 0.5F);
  }
}

void WorkspacesWidget::updateHoverOverlay() {
  const auto hoveredIt =
      m_hoveredArea != nullptr ? std::ranges::find(m_items, m_hoveredArea, &Item::area) : m_items.end();
  if (hoveredIt == m_items.end() || hoveredIt->exiting) {
    m_hoveredArea = nullptr;
    for (auto& item : m_items) {
      applyItemVisualStyle(item);
    }
    return;
  }

  Item& hoveredItem = *hoveredIt;

  for (auto& item : m_items) {
    if (&item == &hoveredItem) {
      if (item.indicator != nullptr) {
        item.indicator->setFill(colorSpecFromRole(ColorRole::Hover));
      }
      if (item.text != nullptr) {
        item.text->setColor(colorSpecFromRole(isMinimal() ? ColorRole::Hover : ColorRole::OnHover));
      }
    } else {
      applyItemVisualStyle(item);
    }
  }

  // Minimal mode uses the translucent overlay
  if (m_hoverOverlay == nullptr) {
    return;
  }
  const float w = hoveredItem.currentWidth;
  const float indicatorW = m_isVertical ? m_indicatorHeight : w;
  const float indicatorH = m_isVertical ? w : m_indicatorHeight;

  m_hoverOverlay->setRadius(workspacePillRadius(indicatorW, indicatorH));
  const float crossPosition = (m_crossSize - m_indicatorHeight) * 0.5F;
  if (m_isVertical) {
    m_hoverOverlay->setPosition(crossPosition, std::round(hoveredItem.currentX));
    m_hoverOverlay->setFrameSize(m_indicatorHeight, w);
  } else {
    m_hoverOverlay->setPosition(std::round(hoveredItem.currentX), crossPosition);
    m_hoverOverlay->setFrameSize(w, m_indicatorHeight);
  }
}

float WorkspacesWidget::workspacePillRadius(float width, float height) const noexcept {
  return resolvedBarCapsuleRadius(width, height);
}

float WorkspacesWidget::workspaceMainAxisMinWidth(float baseSize, bool active) const noexcept {
  return baseSize * (active ? m_activePillSize : m_inactivePillSize);
}

WorkspacesWidget::~WorkspacesWidget() {
  cancelAnimation();
  if (m_animations != nullptr) {
    m_animations->cancelForOwner(&m_hoverProgress);
  }
}

std::string WorkspacesWidget::activeWindowAppId() const {
  const auto active = m_platform.activeToplevel();
  if (!active.has_value() || active->appId.empty()) {
    return {};
  }
  wl_output* const toplevelOutput = m_platform.activeToplevelOutput();
  if (toplevelOutput != nullptr && m_output != nullptr && toplevelOutput != m_output) {
    return {};
  }
  return active->appId;
}

float WorkspacesWidget::focusedPillIconSize() const noexcept {
  return Style::baseGlyphSize * 0.75F * m_contentScale * m_pillScale;
}

float WorkspacesWidget::focusedPillDotSize() const noexcept {
  const float pillHeight = std::round(kWorkspacePillDefaultHeight * m_contentScale * m_pillScale);
  return std::max(4.0F * m_contentScale, std::round(pillHeight * 0.28F));
}

float WorkspacesWidget::focusedPillActiveMainAxisSize(
    float textWidth, float textHeight, bool showLabel, bool hasIcon, float baseSize, float padding
) const noexcept {
  const float iconGap = Style::spaceXs * m_contentScale;
  const float iconReserve = hasIcon ? focusedPillIconSize() + iconGap : 0.0F;
  const float minActive = workspaceMainAxisMinWidth(baseSize, true);
  if (!showLabel && iconReserve <= 0.0F) {
    return minActive;
  }
  const float textExtent = showLabel ? (m_isVertical ? textHeight : textWidth) : 0.0F;
  return std::max(minActive, textExtent + iconReserve + padding);
}

void WorkspacesWidget::buildDesktopIconIndex() {
  m_appIcons.clear();
  auto addIndexKey = [this](std::string_view key, const std::string& icon) {
    if (key.empty() || icon.empty()) {
      return;
    }
    m_appIcons.try_emplace(std::string{key}, icon);
    m_appIcons.try_emplace(StringUtils::toLower(key), icon);
  };

  const auto& entries = desktopEntries();
  for (const auto& entry : entries) {
    if (entry.id.empty() || entry.icon.empty()) {
      continue;
    }

    addIndexKey(entry.id, entry.icon);
    if (const auto dot = entry.id.rfind('.'); dot != std::string::npos && dot + 1 < entry.id.size()) {
      addIndexKey(entry.id.substr(dot + 1), entry.icon);
    }
    if (const auto dash = entry.id.rfind('-'); dash != std::string::npos && dash + 1 < entry.id.size()) {
      const std::string suffix = entry.id.substr(dash + 1);
      if (suffix == "bin" || suffix == "desktop") {
        addIndexKey(entry.id.substr(0, dash), entry.icon);
      }
    }
    if (!entry.startupWmClass.empty()) {
      addIndexKey(entry.startupWmClass, entry.icon);
    }
  }
  m_desktopEntriesVersion = desktopEntriesVersion();
}

std::string WorkspacesWidget::resolveIconPath(const std::string& appId) {
  if (appId.empty()) {
    return {};
  }

  if (const auto internal = internal_apps::metadataForAppId(appId); internal.has_value()) {
    return internal->iconPath;
  }

  if (const auto entry = app_identity::findDesktopEntry(appId, desktopEntries());
      entry.has_value() && !entry->icon.empty()) {
    const int iconTargetSize = static_cast<int>(std::round(focusedPillIconSize() * 2.0F));
    const std::string& resolved = m_iconResolver.resolve(entry->icon, iconTargetSize);
    if (!resolved.empty()) {
      return resolved;
    }
  }

  const int iconTargetSize = static_cast<int>(std::round(focusedPillIconSize() * 2.0F));
  auto resolveByName = [this, iconTargetSize](const std::string& name) -> std::string {
    if (name.empty()) {
      return {};
    }
    return m_iconResolver.resolve(name, iconTargetSize);
  };

  if (auto it = m_appIcons.find(appId); it != m_appIcons.end()) {
    const auto path = resolveByName(it->second);
    if (!path.empty()) {
      return path;
    }
  }

  const std::string appIdLower = StringUtils::toLower(appId);
  if (auto it = m_appIcons.find(appIdLower); it != m_appIcons.end()) {
    const auto path = resolveByName(it->second);
    if (!path.empty()) {
      return path;
    }
  }

  if (const auto slash = appId.find_last_of('/'); slash != std::string::npos && slash + 1 < appId.size()) {
    const std::string tail = appId.substr(slash + 1);
    if (auto it = m_appIcons.find(tail); it != m_appIcons.end()) {
      const auto path = resolveByName(it->second);
      if (!path.empty()) {
        return path;
      }
    }
  }

  return resolveByName(appId);
}

void WorkspacesWidget::syncActiveWindowIcon(Renderer& renderer, Item& item) {
  if (!showsActiveIcon() || item.icon == nullptr) {
    return;
  }

  if (!item.workspace.active) {
    item.showIcon = false;
    if (!item.iconPath.empty() || item.icon->hasImage()) {
      item.iconPath.clear();
      item.icon->clear(renderer);
    }
    item.icon->setVisible(false);
    return;
  }

  item.showIcon = true;
  item.icon->setAppIconColorization(
      effectiveShellAppIconColorizationTint(m_configService.config().shell, m_colorizeIcons)
  );

  const std::string appId = activeWindowAppId();
  const std::string iconPath = appId.empty() ? std::string{} : resolveIconPath(appId);
  const bool forceReload = m_iconColorizeRefreshPending;
  if (!forceReload && iconPath == item.iconPath) {
    return;
  }

  item.iconPath = iconPath;
  if (!iconPath.empty()) {
    // applyItemLayout shows the icon only once it has a texture.
    item.icon->setAsyncReadyCallback([this] {
      applyItemLayouts();
      requestRedraw();
    });
    item.icon->setSourceFile(
        renderer, iconPath, {.targetSize = static_cast<int>(std::round(focusedPillIconSize())), .mipmap = true}
    );
  } else {
    item.icon->clear(renderer);
  }
}

std::string WorkspacesWidget::workspaceLabel(const Workspace& workspace, std::size_t displayIndex) const {
  std::string label;
  if (m_labelSource == WorkspacesLabelSource::Id) {
    if (workspace.index.has_value()) {
      label = std::to_string(*workspace.index);
    } else if (const auto numericId = numericWorkspaceId(workspace); numericId.has_value()) {
      label = std::to_string(*numericId);
    } else if (!workspace.name.empty()) {
      // Named workspaces have no numeric id, so the name beats labeling them by bar position.
      label = workspace.name;
    } else {
      label = std::to_string(displayIndex + 1);
    }
  } else {
    label = !workspace.name.empty() ? std::string(workspaceDisplayName(workspace)) : workspace.id;
  }

  // Only truncate non-numeric labels (words like "VESKTOP" → "VE").
  // Numeric labels (workspace IDs like "10", "11") stay as-is.
  if (!isNumericLabel(label) && m_maxLabelChars > 0) {
    label = StringUtils::truncateUtf8CodePoints(label, m_maxLabelChars);
  }

  return label;
}

std::string_view workspaceDisplayName(const Workspace& workspace) {
  const std::string_view name = workspace.name;
  if (!workspace.index.has_value()) {
    return name;
  }
  const std::string indexStr = std::to_string(*workspace.index);
  if (name.size() <= indexStr.size() || !name.starts_with(indexStr) || name[indexStr.size()] != ':') {
    return name;
  }
  std::string_view rest = name.substr(indexStr.size() + 1);
  rest.remove_prefix(std::min(rest.find_first_not_of(' '), rest.size()));
  return rest.empty() ? name.substr(0, indexStr.size()) : rest;
}

std::string
WorkspacesWidget::workspaceTooltipText(const Workspace& workspace, const std::string& label, bool showLabel) {
  if (workspace.name.empty() || (showLabel && label == workspace.name)) {
    return {};
  }
  return workspace.name;
}

void WorkspacesWidget::syncItemTooltip(Item& item, const Workspace& workspace) {
  if (item.area == nullptr) {
    return;
  }

  // retarget() runs on every workspace update; only touch the tooltip when its text changes.
  std::string tooltip = workspaceTooltipText(workspace, item.label, item.showLabel);
  if (tooltip == item.tooltip) {
    return;
  }
  item.tooltip = tooltip;
  if (tooltip.empty()) {
    item.area->clearTooltip();
  } else {
    item.area->setTooltip(std::move(tooltip));
  }
}

std::optional<std::size_t> WorkspacesWidget::numericWorkspaceId(const Workspace& workspace) {
  const auto parseLeadingNumber = [](const std::string& value) -> std::optional<std::size_t> {
    if (value.empty() || !std::isdigit(static_cast<unsigned char>(value.front()))) {
      return std::nullopt;
    }

    std::size_t parsed = 0;
    std::size_t index = 0;
    while (index < value.size() && std::isdigit(static_cast<unsigned char>(value[index]))) {
      parsed = (parsed * 10) + static_cast<std::size_t>(value[index] - '0');
      ++index;
    }
    return parsed > 0 ? std::optional<std::size_t>(parsed) : std::nullopt;
  };

  if (const auto id = parseLeadingNumber(workspace.id); id.has_value()) {
    return id;
  }
  if (const auto name = parseLeadingNumber(workspace.name); name.has_value()) {
    return name;
  }
  return std::nullopt;
}

bool WorkspacesWidget::workspaceUsesFocusedStyle(const Workspace& workspace, wl_output* output) const {
  return workspace.active && (!m_focusedOutputOnly || m_platform.preferredInteractiveOutput() == output);
}

ColorSpec WorkspacesWidget::workspaceFillColor(const Workspace& workspace, wl_output* output) const {
  if (workspace.active) {
    return workspaceUsesFocusedStyle(workspace, output) ? m_focusedColor : m_occupiedColor;
  }
  if (workspace.urgent) {
    return m_urgentColor;
  }
  if (workspace.occupied) {
    return m_occupiedColor;
  }
  ColorSpec color = m_emptyColor;
  color.alpha *= 0.55F;
  return color;
}

ColorSpec WorkspacesWidget::workspaceTextColor(const Workspace& workspace, wl_output* output) const {
  if (workspace.urgent) {
    return isMinimal() ? m_urgentColor : readableColorForFill(m_urgentColor);
  }
  if (!isMinimal()) {
    return readableColorForFill(workspaceFillColor(workspace, output));
  }
  if (workspace.active) {
    return workspaceUsesFocusedStyle(workspace, output) ? m_focusedColor : m_occupiedColor;
  }
  if (workspace.occupied) {
    return m_occupiedColor;
  }
  ColorSpec color = m_emptyColor;
  color.alpha *= 0.55F;
  return color;
}

ColorRole WorkspacesWidget::onRoleForFill(ColorRole fill) {
  switch (fill) {
  case ColorRole::Primary:
    return ColorRole::OnPrimary;
  case ColorRole::Secondary:
    return ColorRole::OnSecondary;
  case ColorRole::Tertiary:
    return ColorRole::OnTertiary;
  case ColorRole::Error:
    return ColorRole::OnError;
  case ColorRole::PrimaryContainer:
    return ColorRole::OnPrimaryContainer;
  case ColorRole::SecondaryContainer:
    return ColorRole::OnSecondaryContainer;
  case ColorRole::TertiaryContainer:
    return ColorRole::OnTertiaryContainer;
  case ColorRole::ErrorContainer:
    return ColorRole::OnErrorContainer;
  case ColorRole::Surface:
  case ColorRole::SurfaceContainerLow:
  case ColorRole::SurfaceContainer:
  case ColorRole::SurfaceContainerHigh:
  case ColorRole::SurfaceContainerHighest:
  case ColorRole::OutlineVariant:
  case ColorRole::Shadow:
  case ColorRole::Scrim:
  case ColorRole::Hover:
  case ColorRole::OnPrimary:
  case ColorRole::OnPrimaryContainer:
  case ColorRole::OnSecondary:
  case ColorRole::OnSecondaryContainer:
  case ColorRole::OnTertiary:
  case ColorRole::OnTertiaryContainer:
  case ColorRole::OnError:
  case ColorRole::OnErrorContainer:
  case ColorRole::OnSurface:
  case ColorRole::OnSurfaceVariant:
  case ColorRole::OnHover:
    return ColorRole::OnSurface;
  }
  return ColorRole::OnSurface;
}

ColorSpec WorkspacesWidget::readableColorForFill(const ColorSpec& fill) {
  if (fill.role.has_value()) {
    return colorSpecFromRole(onRoleForFill(*fill.role));
  }
  return fixedColorSpec(readableTextColorForBackground(resolveColorSpec(fill)));
}
