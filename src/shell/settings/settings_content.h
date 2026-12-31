#pragma once

#include "shell/settings/settings_registry.h"

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

class Flex;
class InputArea;
class Label;
class Node;
class ConfigService;

namespace settings {

  // Pango line budget for setting descriptions: wrap up to this many lines, then ellipsize.
  inline constexpr int kSettingDescriptionMaxLines = 5;

  [[nodiscard]] std::unique_ptr<Label> makeSettingSubtitleLabel(std::string_view text, float scale);

  struct SearchPickerOpenRequest {
    std::string title;
    std::vector<SelectOption> options;
    std::string selectedValue;
    std::string placeholder;
    std::string emptyText;
    std::vector<std::string> settingPath;
    // When set, replaces the default "empty clears, otherwise set" commit for settingPath.
    // Needed where the chosen option is not itself the stored value.
    std::function<void(const std::string&)> onSelect;
    bool keepOpenOnSelect = false;
  };

  struct SettingsContentContext {
    const Config& config;
    ConfigService* configService = nullptr;
    float scale = 1.0F;
    std::string_view searchQuery;
    std::string_view selectedSection;
    const BarConfig* selectedBar = nullptr;
    std::string_view selectedMonitorOverride;
    bool showAdvanced = false;
    bool showOverriddenOnly = false;
    std::vector<SelectOption> batteryDeviceOptions;
    std::vector<SelectOption> availableOutputs;

    std::string& editingWidgetName;
    std::string& editingCapsuleGroupId;
    // Which idle profile the Power → Idle editor shows: "default" (AC/default) or "battery".
    // UI state only; not persisted to the config.
    std::string& idleProfile;
    std::vector<std::string>& selectedLaneWidgets;
    std::string& pendingDeleteWidgetName;
    std::string& pendingDeleteWidgetSettingPath;
    std::string& renamingWidgetName;
    std::string& pendingGestureKey;
    std::string& pendingGestureVerb;
    std::unordered_map<std::string, std::unordered_set<std::string>>& expandedWidgetGroups;
    std::unordered_map<std::string, std::unordered_set<std::string>>& expandedGroupsByPage;
    // Fixed page title row above the group pills, null when no host exists.
    Flex* pageTitleRow = nullptr;
    // Sticky pill row above the content scroll view, null when no host exists.
    Flex* groupJumpRow = nullptr;
    // Bindable IPC commands for the gesture action picker: value = command, label = usage,
    // description = the command's --help text.
    std::vector<GestureActionOption> actionCatalog;

    std::function<void()> requestRebuild;
    std::function<void()> requestContentRebuild;
    std::function<void()> resetContentScroll;
    std::function<void(Node*)> setScrollTarget;
    std::function<void(const Node&)> scrollContentToTop;
    std::function<void(InputArea*)> focusArea;
    std::function<void(const std::string&)> openBrowserUrl;
    std::function<void(std::string_view)> openWallpaperPanel;
    std::function<void(const std::vector<std::string>&)> openBarWidgetAddPopup;
    std::function<void(SearchPickerOpenRequest request)> openSearchPickerPopup;
    std::function<void(std::vector<std::string>, ConfigOverrideValue)> setOverride;
    std::function<void(std::vector<std::pair<std::vector<std::string>, ConfigOverrideValue>>)> setOverrides;
    std::function<void(std::vector<std::string>)> clearOverride;
    std::function<void(std::vector<std::vector<std::string>>)> clearOverrides;
    std::function<void(std::vector<std::string>)> resetBarLane;
    std::function<bool(const std::vector<std::vector<std::string>>&)> isResetConfirmationPending;
    std::function<void(std::vector<std::vector<std::string>>)> requestResetConfirmation;
    std::function<void(std::string, std::string, std::vector<std::pair<std::vector<std::string>, ConfigOverrideValue>>)>
        renameWidgetInstance;

    std::function<void(std::size_t)> openSessionActionEntryEditor;
    std::function<void(std::size_t, bool)> openIdleBehaviorEntryEditor;
    std::function<void(bool)> openIdleBehaviorCreateEditor;
    std::function<void(std::size_t)> openNotificationFilterEntryEditor;
    std::function<void()> openNotificationFilterCreateEditor;
    std::function<void(std::vector<std::string> laneListPath, std::string widgetName)> openWidgetInspectorEditor;
    std::function<void(std::vector<std::string> laneListPath, std::string groupId)> openCapsuleGroupEditor;

    std::function<void(Label*)> registerIdleLiveStatusLabel;
    std::function<void(std::size_t, Label*)> registerSessionActionSummaryLabel;
    std::function<void(std::shared_ptr<std::vector<SessionPanelActionConfig>>)> bindSessionActionsEditState;

    // When set (session action entry popup), called after commits instead of requestRebuild.
    std::function<void()> afterSessionActionsCommit;
    std::function<void()> afterIdleBehaviorApply;
    std::function<void()> afterNotificationFilterApply;
    std::function<void()> closeHostedEditor;
    bool supportsTaskbarWorkspaceGrouping = true;
  };

  std::size_t
  addSettingsContentSections(Flex& content, const std::vector<SettingEntry>& registry, SettingsContentContext ctx);

  void buildSessionActionEntryDetailContent(
      Flex& parent, SettingsContentContext& ctx, SessionPanelActionConfig& row, const std::function<void()>& persist
  );
  void buildIdleBehaviorEntryDetailContent(
      Flex& parent, SettingsContentContext& ctx, IdleBehaviorConfig& row, const std::function<void()>& persist
  );
  void buildNotificationFilterEntryDetailContent(
      Flex& parent, SettingsContentContext& ctx, NotificationFilterConfig& row, const std::function<void()>& persist
  );

} // namespace settings
