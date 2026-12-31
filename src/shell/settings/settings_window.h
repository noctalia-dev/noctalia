#pragma once

#include "core/timer_manager.h"
#include "render/animation/animation_manager.h"
#include "render/scene/input_dispatcher.h"
#include "render/scene/node.h"
#include "scripting/plugin_file_cache.h"
#include "scripting/plugin_manager.h"
#include "shell/dialogs/layer_popup_host.h"
#include "shell/dialogs/search_picker_popup.h"
#include "shell/settings/config_export_dialog_modal.h"
#include "shell/settings/settings_control_factory.h"
#include "shell/settings/settings_modal_host.h"
#include "shell/settings/settings_registry.h"
#include "shell/settings/settings_security_hardware.h"
#include "shell/settings/settings_sheet_modal.h"
#include "shell/settings/widget_add_popup.h"
#include "ui/controls/context_menu_popup.h"
#include "ui/controls/roving_list_nav.h"
#include "ui/controls/scroll_view.h"
#include "ui/controls/select_dropdown_popup.h"
#include "wayland/toplevel_surface.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

class Box;
class AsyncTextureCache;
class Button;
class AccountsService;
class CalendarService;
class ClipboardService;
class NotificationManager;
class IpcService;
class ConfigService;
class CompositorPlatform;
class ColorPickerDialogPresenter;
class DependencyService;
class FileDialogPresenter;
class Flex;
class GlyphPickerDialogPresenter;
class IdleManager;
class IdleInhibitor;
class Input;
class Label;
class RenderContext;
class ScreenSaverService;
class SecurityKeyManager;
class ThumbnailService;
class UPowerService;
class WaylandConnection;
struct KeyboardEvent;
struct PointerEvent;
struct wl_output;
struct wl_surface;

namespace scripting {
  class PluginRecommendations;
}

namespace noctalia::theme {
  struct GeneratedPalette;
}

namespace settings {
  class PaletteInspectorContent;
  class SettingsDialogPresenter;
  struct SettingsContentContext;
} // namespace settings

// Standalone xdg-toplevel settings UI (same binary as the shell; shares RenderContext).
class SettingsWindow {
public:
  SettingsWindow();
  ~SettingsWindow();

  void initialize(
      WaylandConnection& wayland, ConfigService* config, RenderContext* renderContext, DependencyService* dependencies,
      UPowerService* upower, IdleManager* idleManager, IdleInhibitor* idleInhibitor, CompositorPlatform* platform,
      AccountsService* accounts = nullptr
  );

  void open(std::string context = "");
  void openToBarWidget(std::string barName, std::string widgetName);
  // Opens the window on the plugins section with the plugin's settings editor.
  // Returns false when the plugin is unknown, disabled, or exposes no settings.
  [[nodiscard]] bool openToPlugin(std::string pluginId);
  void close();
  // Closes the window for a widget editor while preserving the active section for its return.
  void closeForWidgetEditor();
  // Reopens the section saved by closeForWidgetEditor(), if any.
  void reopenAfterWidgetEditor();
  bool isOpen() const noexcept { return m_surface != nullptr && m_surface->isRunning(); }
  wl_surface* wlSurface() const noexcept { return m_surface != nullptr ? m_surface->wlSurface() : nullptr; }
  bool ownsKeyboardSurface(wl_surface* surface) const noexcept;
  std::optional<LayerPopupParentContext> popupParentContextForSurface(wl_surface* surface) const;
  std::optional<LayerPopupParentContext> fallbackPopupParentContext() const;

  bool onPointerEvent(const PointerEvent& event);
  void onKeyboardEvent(const KeyboardEvent& event);
  void onThemeChanged();
  void onWallpaperChanged(bool themeChanged = false);
  void setResolvedPalette(const noctalia::theme::GeneratedPalette& generated, std::string_view mode);
  void onFontChanged();
  // Text size multiplier for the settings window and the popups it opens (its own, not the shell's).
  void setTextScale(float scale);
  void requestRedraw();
  void onExternalOptionsChanged();
  void onPluginsChanged();
  // Drop cached plugin-store files for a source that just advanced its git revision.
  void invalidatePluginSourceCache(const std::string& sourceName);
  void setOpenDesktopWidgetEditor(std::function<void()> callback) { m_openDesktopWidgetEditor = std::move(callback); }
  void setOpenLockscreenWidgetEditor(std::function<void()> callback) {
    m_openLockscreenWidgetEditor = std::move(callback);
  }
  void setOpenWallpaperPanel(std::function<void(std::string_view)> callback) {
    m_openWallpaperPanel = std::move(callback);
  }
  void setPluginRecommendations(scripting::PluginRecommendations* recommendations) {
    m_pluginRecommendations = recommendations;
  }
  void setPluginManager(scripting::PluginManager* manager) { m_pluginManager = manager; }
  void setScreenSaverService(ScreenSaverService* service) { m_screenSaverService = service; }
  void setSyncGreeterAppearance(std::function<void()> callback) { m_syncGreeterAppearance = std::move(callback); }
  // Security key blocks on the Security page; null hides them.
  void setSecurityKeys(SecurityKeyManager* securityKeys);
  void setResetLauncherUsage(std::function<void()> callback) { m_resetLauncherUsage = std::move(callback); }
  void setResetScreenTime(std::function<void()> callback) { m_resetScreenTime = std::move(callback); }
  void setResetEncryptedStorage(std::function<void()> callback) { m_resetEncryptedStorage = std::move(callback); }
  void setSaveWallpaperPaletteAsCustom(std::function<void()> callback) {
    m_saveWallpaperPaletteAsCustom = std::move(callback);
  }
  // Also rebuilds the calendar account rows when an account's sync failure changes.
  void setCalendarService(CalendarService* service);
  // Source for the bar widget gesture action picker.
  void setIpcService(IpcService* service) { m_ipcService = service; }
  void setNotificationManager(NotificationManager* manager) { m_notificationManager = manager; }
  void setClipboardService(ClipboardService* service) { m_clipboardService = service; }
  // Backs plugin-store thumbnails; trimmed when the window closes.
  void setAsyncTextureCache(AsyncTextureCache* cache) { m_asyncTextures = cache; }
  void initializeDialogPresenter(
      ColorPickerDialogPresenter& colorFallback, GlyphPickerDialogPresenter& glyphFallback,
      FileDialogPresenter& fileFallback, ThumbnailService& thumbnails
  );
  void shutdownDialogPresenter();
  ColorPickerDialogPresenter* colorPickerDialogPresenter() noexcept;
  GlyphPickerDialogPresenter* glyphPickerDialogPresenter() noexcept;
  FileDialogPresenter* fileDialogPresenter() noexcept;

  void onSecondTick();
  // True while the idle settings pane renders a live seconds counter.
  bool wantsSecondTicks() const noexcept;
  void onIdleLiveStatusChanged();
  void markSettingsWriteSuccess(bool requestRebuild = true);
  void markSettingsWriteError(std::string message);
  void warnOnUnusableCustomSchedule(const std::vector<std::string>& path);
  void showTransientStatus(std::string message, bool isError = false);

private:
  void destroyWindow();
  void openBrowserUrl(std::string url);
  bool shouldUseModalDialogs() const noexcept;
  void prepareFrame(bool needsUpdate, bool needsLayout);
  void buildScene(std::uint32_t width, std::uint32_t height);
  void rebuildSettingsContent();
  settings::RegistryEnvironment buildRegistryEnvironment() const;
  std::vector<settings::SelectOption> availableOutputs() const;
  void refreshSettingsRegistry(const Config& cfg);
  void syncSelectedBarState(const Config& cfg, const std::vector<std::string>& availableBars);
  [[nodiscard]] std::unique_ptr<Flex> buildHeaderRow(float scale);
  [[nodiscard]] std::unique_ptr<Flex>
  buildFilterRow(float scale, const std::string& resetPageScope, std::vector<std::vector<std::string>> resetPagePaths);
  [[nodiscard]] std::unique_ptr<Flex> buildStatusRow(float scale);
  [[nodiscard]] std::unique_ptr<Flex> buildBody(
      float scale, const Config& cfg, const std::vector<settings::SettingsSection>& sections,
      const std::vector<std::string>& availableBars
  );
  std::vector<settings::SelectOption> batteryDeviceOptions() const;
  // Bindable IPC commands, for the bar widget gesture action picker.
  std::vector<settings::GestureActionOption> gestureActionCatalog() const;
  settings::SettingsContentContext makeContentContext(
      const Config& cfg, const BarConfig* selectedBar, const BarMonitorOverride* selectedMonitorOverride
  );
  std::vector<std::vector<std::string>> currentPageResetPaths() const;
  [[nodiscard]] bool
  tryPatchSettingsRegistryValue(const std::vector<std::string>& path, const ConfigOverrideValue& value);
  [[nodiscard]] bool tryPatchSettingsRegistryOverrides(
      const std::vector<std::pair<std::vector<std::string>, ConfigOverrideValue>>& overrides
  );
  [[nodiscard]] bool tryPatchSettingsRegistryResetValues(const std::vector<std::vector<std::string>>& paths);
  void rebuildFilterRow(float scale);
  void requestSceneRebuild();
  void
  requestContentRebuild(bool refreshRegistry = false, bool refreshFilterRow = false, bool rebuildEditorSheet = false);
  void scheduleDeferredRebuild();
  void markPluginListDirty();
  void refreshPluginListIfNeeded();
  void maybeOpenPendingEditor();
  void applyPendingContentScrollTarget(float margin);
  void scrollFocusedAreaIntoView(class InputArea* area);
  void scrollSidebarNodeIntoView(const Node* node);
  void clearStatusMessage();
  void clearTransientSettingsState();
  void finishSettingsWrite(
      bool changed, bool forceSceneRebuild, bool pageResetPathsChanged, bool registryAlreadyCurrent,
      bool rebuildWhenUnchanged = false
  );
  void openActionsMenu();
  void openConfigExportDialog();
  void openBarWidgetAddPopup(const std::vector<std::string>& lanePath);
  // Request is taken by value because opening the popup can close the sheet that owns the forwarding control.
  void openSearchPickerPopup(settings::SearchPickerOpenRequest request);
  void openMonitorOverrideCreateDialog(std::optional<std::string> barName);
  void openSessionActionEntryEditor(std::size_t index);
  void syncSessionActionInlineSummary(std::size_t index, const SessionPanelActionConfig& row);
  void openIdleBehaviorEntryEditor(std::size_t index);
  void openIdleBehaviorCreateEditor();
  void openNotificationFilterEntryEditor(std::size_t index);
  void openNotificationFilterCreateEditor();
  void openCalendarAccountEditor(std::optional<std::string> accountId);
  void openWidgetInspectorEditor(std::vector<std::string> laneListPath, std::string widgetName);
  void openCapsuleGroupEditor(std::vector<std::string> laneListPath, std::string groupId);
  void openPluginSourceCreateEditor(std::optional<PluginSourceConfig> existing = std::nullopt);
  void openPluginSettingsEditor(std::string pluginId);
  void openPluginStore();
  // Which sheet the shared editor sheet shows for the security keys, if any.
  enum class SecuritySheet : std::uint8_t { None, Pin, SshCreate };
  void insertSecurityKeyEntries(const Config& cfg);
  void openSshCreateSheet();
  void submitSshCreateSheet();
  // Opens the PIN sheet when an operation waits for the key's PIN, and closes it once that
  // operation is over.
  void syncSecurityKeyPinSheet();
  void openSecurityKeyPinSheet();
  // Readies the shared editor sheet for <sheet>, closing whatever it shows; returns the close action.
  std::function<void()> prepareSecuritySheet(SecuritySheet sheet);
  void wipeSecurityKeyPin();
  void browseGpgPublicKey();
  void stopSecurityKeys();
  [[nodiscard]] settings::SecurityHardwareActions securityHardwareActions(const Config& cfg);
  void openCommunityTemplateStore();
  void openPaletteInspector();
  void openBarWidgetEditorSheet(
      std::string title, std::function<void(Flex&)> populate, std::function<void()> removeAction = nullptr
  );
  void closeWidgetInspectorPopup();
  void refreshIdleLiveStatusText();
  void saveSupportReport();
  void saveConfigExport(settings::ConfigExportMode mode, noctalia::config::CredentialExportMode credentials);
  bool headerDragRegionContains(float sceneX, float sceneY) const;
  void setSettingOverride(std::vector<std::string> path, ConfigOverrideValue value);
  void setSettingOverrides(std::vector<std::pair<std::vector<std::string>, ConfigOverrideValue>> overrides);
  void clearSettingOverride(std::vector<std::string> path);
  void clearSettingOverrides(std::vector<std::vector<std::string>> paths);
  // Reverts a bar lane to the config file, including the capsule groups that lane holds.
  void resetBarLane(std::vector<std::string> lanePath);
  void renameWidgetInstance(
      std::string oldName, std::string newName,
      std::vector<std::pair<std::vector<std::string>, ConfigOverrideValue>> referenceOverrides
  );
  void createBar(std::string name);
  void renameBar(std::string oldName, std::string newName);
  void deleteBar(std::string name);
  void moveBar(std::string name, int direction);
  void createMonitorOverride(std::string barName, std::string match);
  void renameMonitorOverride(std::string barName, std::string oldMatch, std::string newMatch);
  void deleteMonitorOverride(std::string barName, std::string match);
  void createDockMonitorOverride(std::string match);
  void renameDockMonitorOverride(std::string oldTableName, std::string newMatch);
  void deleteDockMonitorOverride(std::string tableName);
  float uiScale() const;

  std::optional<LayerPopupParentContext> topmostPopupParentContext() const;
  void dismissOpenSelectDropdown();

  WaylandConnection* m_wayland = nullptr;
  CompositorPlatform* m_platform = nullptr;
  IdleManager* m_idleManager = nullptr;
  IdleInhibitor* m_idleInhibitor = nullptr;
  ScreenSaverService* m_screenSaverService = nullptr;
  ConfigService* m_config = nullptr;
  scripting::PluginManager* m_pluginManager = nullptr;
  scripting::PluginRecommendations* m_pluginRecommendations = nullptr;
  // Cached PluginManager::list() — discovery can spawn git, so refresh it off the UI path.
  std::vector<scripting::PluginStatus> m_pluginList;
  bool m_pluginListDirty = true;
  bool m_pluginListRefreshInFlight = false;
  std::uint64_t m_pluginListRefreshGeneration = 0;
  // The plugin store sheet is the sheet currently on screen, so plugin events may rebuild
  // the sheet body; any other editor sheet must be left alone.
  bool m_pluginStoreSheetOpen = false;
  // Catalog discovery for the store runs in the background; the browse button shows a spinner meanwhile.
  bool m_pluginStoreLoading = false;
  // Plugin catalog scroll state outlives both the store sheet and its async file callbacks.
  ScrollViewState m_pluginStoreScrollState;
  scripting::PluginFileCache m_pluginFileCache;
  RenderContext* m_renderContext = nullptr;
  DependencyService* m_dependencies = nullptr;
  UPowerService* m_upower = nullptr;
  AccountsService* m_accounts = nullptr;
  CalendarService* m_calendarService = nullptr;
  std::optional<std::uint64_t> m_calendarCallbackId;
  std::uint64_t m_calendarSyncStatusRevision = 0;
  NotificationManager* m_notificationManager = nullptr;
  ClipboardService* m_clipboardService = nullptr;
  std::unordered_map<std::string, std::uint32_t> m_templateColors;
  std::string m_templateColorMode;
  std::shared_ptr<settings::PaletteInspectorContent> m_paletteInspectorContent;
  IpcService* m_ipcService = nullptr;
  AsyncTextureCache* m_asyncTextures = nullptr;
  Label* m_idleLiveStatusLabel = nullptr;
  std::vector<Label*> m_sessionActionSummaryLabels;
  std::shared_ptr<std::vector<SessionPanelActionConfig>> m_sessionActionsEditState;

  // m_sceneRoot must be destroyed before m_animations — ~Node() calls cancelForOwner().
  AnimationManager m_animations;
  std::unique_ptr<ToplevelSurface> m_surface;
  float m_textScale = 1.0F;
  std::unique_ptr<Node> m_sceneRoot;
  Flex* m_mainContainer = nullptr; // Outer Flex inside m_sceneRoot, sized to the window
  Box* m_panelBackground = nullptr;
  Node* m_headerRow = nullptr;
  Node* m_filterRow = nullptr;
  Button* m_actionsMenuButton = nullptr;
  Flex* m_contentContainer = nullptr;
  Flex* m_pageTitleRow = nullptr;
  Flex* m_groupJumpRow = nullptr;
  ScrollView* m_contentScrollView = nullptr;
  ScrollView* m_sidebarScrollView = nullptr;
  RovingListNavHost* m_sidebarNav = nullptr;
  std::unique_ptr<ContextMenuPopup> m_actionsMenuPopup;
  std::unique_ptr<settings::WidgetAddPopup> m_widgetAddPopup;
  std::unique_ptr<settings::ConfigExportDialogModal> m_configExportDialogModal;
  std::unique_ptr<SearchPickerPopup> m_searchPickerPopup;
  InputDispatcher m_inputDispatcher;
  settings::SettingsModalHost m_modalHost;
  std::unique_ptr<settings::SettingsDialogPresenter> m_dialogPresenter;
  std::unique_ptr<settings::SettingsSheetModal> m_editorSheetModal;
  std::unique_ptr<settings::SettingsControlFactory> m_editorSheetFactory;
  std::vector<std::string> m_editorSheetListPath;
  std::unique_ptr<SelectDropdownPopup> m_selectPopup;
  bool m_pointerInside = false;
  wl_output* m_output = nullptr;
  std::uint32_t m_minWidthHint = 0;
  std::uint32_t m_minHeightHint = 0;

  std::uint32_t m_lastSceneWidth = 0;
  std::uint32_t m_lastSceneHeight = 0;
  ScrollViewState m_sidebarScrollState;
  ScrollViewState m_contentScrollState;
  std::vector<settings::SettingEntry> m_settingsRegistry;
  bool m_rebuildRequested = false;
  bool m_contentRebuildRequested = false;
  bool m_settingsRegistryRefreshRequested = false;
  bool m_filterRowRefreshRequested = false;
  bool m_deferredRebuildQueued = false;
  bool m_deferredSceneRebuild = false;
  bool m_deferredRefreshRegistry = false;
  bool m_deferredRefreshFilterRow = false;
  bool m_deferredRebuildEditorSheet = false;
  bool m_focusSearchOnRebuild = false;
  Input* m_settingsSearchInput = nullptr;
  bool m_scrollToPendingContentTarget = false;
  // While restoring focus after a content rebuild, defer scroll-into-view until the scene is laid
  // out; applying it against un-positioned nodes would collapse the scroll offset to the top.
  bool m_deferFocusScrollToLayout = false;
  Node* m_pendingContentScrollTarget = nullptr;
  std::string m_searchQuery;
  std::string m_pluginSearchQuery;
  Timer m_searchDebounceTimer;
  Timer m_pluginSearchDebounceTimer;
  // Set by openToBarWidget (e.g. middle-click on a bar widget) / openToPlugin and consumed after
  // the Settings scene is available so the requested editor can be mounted into it.
  std::string m_pendingOpenWidgetInspectorName;
  std::string m_pendingOpenPluginSettingsId;
  std::string m_editingWidgetName;
  std::string m_editingCapsuleGroupId;
  std::vector<std::string> m_selectedLaneWidgets;
  std::string m_pendingDeleteWidgetName;
  std::string m_pendingDeleteWidgetSettingPath;
  std::string m_renamingWidgetName;
  // Gesture whose action row has a chosen command that still needs its argument typed.
  std::string m_pendingGestureKey;
  std::string m_pendingGestureVerb;
  // Expanded bar-widget settings group cards, keyed by widget name. Kept here so a card survives the
  // rebuild an edit triggers; a widget gets its default expansion the first time it is opened.
  std::unordered_map<std::string, std::unordered_set<std::string>> m_expandedWidgetGroups;
  // Expanded setting groups per page, keyed by content section key (pageScopeKey).
  // A page gets its default expansion (first group, or all with settings_expand_all_groups) when first
  // rendered; changing settings_expand_all_groups drops this state so every page re-seeds.
  std::unordered_map<std::string, std::unordered_set<std::string>> m_expandedSettingGroups;
  bool m_expandedSettingGroupsSeededExpandAll = false;
  std::string m_creatingBarName;
  std::string m_renamingBarName;
  std::string m_pendingDeleteBarName;
  std::string m_renamingMonitorOverrideBarName;
  std::string m_renamingMonitorOverrideMatch;
  std::string m_pendingDeleteMonitorOverrideBarName;
  std::string m_pendingDeleteMonitorOverrideMatch;
  std::string m_renamingDockMonitorOverride;
  std::string m_pendingDeleteDockMonitorOverride;
  std::string m_pendingDeletePluginId;
  std::string m_selectedBarName;
  std::string m_selectedMonitorOverride;
  std::string m_selectedSection;
  std::string m_reopenAfterWidgetEditorSection;
  std::string m_statusMessage;
  std::string m_pendingResetPageScope;
  std::vector<std::vector<std::string>> m_pendingResetSettingPaths;
  bool m_forceEnTranslation = false;
  bool m_showAdvanced = false;
  bool m_showOverriddenOnly = false;
  bool m_statusIsError = false;
  bool m_pendingEncryptedStorageReset = false;
  std::function<void()> m_openDesktopWidgetEditor;
  std::function<void()> m_openLockscreenWidgetEditor;
  std::function<void(std::string_view)> m_openWallpaperPanel;
  std::optional<WallpaperFavorite> m_activeWallpaperTheme;
  std::function<void()> m_syncGreeterAppearance;
  std::function<void()> m_resetLauncherUsage;
  std::function<void()> m_resetScreenTime;
  std::function<void()> m_resetEncryptedStorage;
  std::function<void()> m_saveWallpaperPaletteAsCustom;
  SecurityKeyManager* m_securityKeys = nullptr;
  settings::SecurityHardwareUiState m_securityHardwareState;
  std::string m_securityKeyPin;
  Input* m_securityPinInput = nullptr;
  settings::SshCreateForm m_sshCreateForm;
  SecuritySheet m_securitySheet = SecuritySheet::None;
  bool m_closingSecuritySheet = false;
  std::shared_ptr<void> m_securityAlive = std::make_shared<int>(0);
};
