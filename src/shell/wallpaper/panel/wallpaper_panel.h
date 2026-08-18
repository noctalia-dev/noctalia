#pragma once

#include "core/timer_manager.h"
#include "render/codecs/thumbnail_service.h"
#include "render/core/color.h"
#include "shell/controls/search_picker.h"
#include "shell/panel/panel.h"
#include "shell/wallpaper/panel/wallpaper_scanner.h"
#include "ui/controls/color_swatch_preview.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

class Button;
class ConfigService;
class Flex;
class Input;
class Label;
class Segmented;
class Select;
class Spinner;
class Toggle;
class VirtualGridView;
class WallpaperGridAdapter;
class WaylandConnection;

namespace noctalia::theme {
  class ThemeService;
}

class WallpaperPanel : public Panel {
public:
  enum class SortMode : std::uint8_t {
    NameAsc,
    NameDesc,
    DateAsc,
    DateDesc,
    Random,
  };

  WallpaperPanel(
      WaylandConnection* wayland, ConfigService* config, ThumbnailService* thumbnails, WallpaperScanner* scanner,
      noctalia::theme::ThemeService* themeService = nullptr
  );
  ~WallpaperPanel() override;

  void create() override;
  void onOpen(std::string_view context) override;
  void onClose() override;
  void onConfigReload() { m_themeRefreshPending = true; }
  void onWallpaperChanged();
  void setFavoritesChangedCallback(std::function<void()> callback) { m_favoritesChanged = std::move(callback); }
  bool handleGlobalKey(std::uint32_t sym, std::uint32_t modifiers, bool pressed, bool preedit, bool repeat) override;

  float preferredWidth() const override { return scaled(980.0F); }
  float preferredHeight() const override { return scaled(700.0F); }
  PanelPlacement panelPlacement() const noexcept override;
  LayerShellKeyboard keyboardMode() const override { return LayerShellKeyboard::Exclusive; }
  InputArea* initialFocusArea() const override;

private:
  void doLayout(Renderer& renderer, float width, float height) override;
  void doUpdate(Renderer& renderer) override;
  void onPanelCardOpacityChanged(float opacity) override;
  // "ALL" is represented by an empty connector string.
  struct MonitorChoice {
    std::string connector; // empty = ALL
    std::string label;
  };

  void populateMonitorChoices(std::string_view favoritePath);
  void refreshVisibleEntries();
  void refreshScan();
  void onScanComplete();
  void syncLoadingState();
  void applyFilter();
  void syncBrowseChrome();
  void syncBackButton();
  void navigateInto(const std::filesystem::path& dir);
  void navigateUp();
  void refreshBrowseDirectory();
  [[nodiscard]] std::optional<std::string> selectedMonitorConnector() const;
  [[nodiscard]] ThemeMode browseThemeMode() const;
  [[nodiscard]] std::optional<ThemeMode> themeSyncBindingMode() const;
  void applyWallpaperFromEntry(const WallpaperEntry& entry);
  void applyWallpaperPath(const std::string& path);
  const WallpaperFavorite* themeFavorite() const;
  WallpaperFavorite themeSettingsFor(const WallpaperFavorite* favorite) const;
  void applyThemeMode(ThemeMode mode);
  void applyPaletteFromControls();
  void setRememberTheme(bool remember);
  void saveFavoriteTheme(const WallpaperFavorite& preset);
  void toggleFavoriteForPath(const std::string& path);
  void syncThemeControls();
  void syncFillModeControl();
  void rebuildPalettePicker(const WallpaperFavorite* theme);
  void openPalettePicker();
  std::optional<PaletteSource> paletteSourceForSegment(std::size_t index) const;
  std::size_t segmentForPaletteSource(PaletteSource source) const;
  void appendFilteredFavoriteEntries(
      std::vector<WallpaperEntry>& out, std::unordered_set<std::string>& favoritePaths,
      const std::filesystem::path& activeDir, const std::filesystem::path& rootDir
  ) const;
  void sortVisibleEntries();
  void reseedRandomSort();
  void syncSortButtonGlyph();
  void cycleSortMode();
  void setSortMode(SortMode mode);
  static SortMode sortModeFromState(std::string_view value);
  static std::string_view sortModeStateValue(SortMode mode);
  static std::string_view sortModeGlyph(SortMode mode);
  static const char* sortModeTooltipKey(SortMode mode);
  void applyColorWallpaper();
  void rebindGrid(bool resetScroll = false);
  void resetSelection();
  bool hasVisibleSelection() const;
  std::string selectedEntryPath() const;
  void restoreSelection(std::string_view path);
  void selectVisibleIndex(std::size_t index);
  void activateSelectedEntry();
  bool handleKeyEvent(std::uint32_t sym, std::uint32_t modifiers);
  std::filesystem::path activeDirectoryForSelection() const;
  std::filesystem::path rootDirectoryForSelection() const;
  std::string currentWallpaperPathForSelection() const;
  std::vector<std::string> allMonitorConnectors() const;
  std::optional<Color> selectedFillColor() const;

  WaylandConnection* m_wayland = nullptr;
  ConfigService* m_config = nullptr;
  ThumbnailService* m_thumbnails = nullptr;
  WallpaperScanner* m_scanner = nullptr;
  noctalia::theme::ThemeService* m_themeService = nullptr;
  std::function<void()> m_favoritesChanged;

  // UI nodes (owned by the root flex tree).
  Flex* m_rootLayout = nullptr;
  Flex* m_toolbar = nullptr;
  Flex* m_themeRow = nullptr;
  Label* m_title = nullptr;
  Button* m_backButton = nullptr;
  Label* m_themeScope = nullptr;
  Label* m_rememberThemeLabel = nullptr;
  Toggle* m_rememberThemeToggle = nullptr;
  Segmented* m_themeModeSegmented = nullptr;
  Segmented* m_paletteSourceSegmented = nullptr;
  Button* m_paletteButton = nullptr;
  Select* m_monitorSelect = nullptr;
  Input* m_filterInput = nullptr;
  Button* m_favoriteCurrentButton = nullptr;
  Select* m_fillModeSelect = nullptr;
  Toggle* m_flattenToggle = nullptr;
  Label* m_flattenLabel = nullptr;
  Button* m_sortButton = nullptr;
  Button* m_refreshButton = nullptr;
  Button* m_colorButton = nullptr;
  Button* m_closeButton = nullptr;
  VirtualGridView* m_grid = nullptr;
  Flex* m_loadingBox = nullptr;
  Spinner* m_spinner = nullptr;
  std::unique_ptr<WallpaperGridAdapter> m_adapter;

  std::vector<MonitorChoice> m_monitorChoices;
  std::size_t m_selectedMonitorIndex = 0;

  // Navigation state for the current selected monitor.
  std::vector<std::filesystem::path> m_navStack;

  // Filtered view of the scanner's entries for the currently active
  // directory. The grid reads a page-sized slice of this vector via a
  // raw pointer; any mutation of the vector must be followed by applyPage().
  std::vector<WallpaperEntry> m_visibleEntries;

  std::string m_filterQuery;
  std::string m_pendingFilterQuery;
  Timer m_filterDebounceTimer;

  bool m_flatten = false;
  bool m_showNames = true;
  bool m_scanPending = false;
  SortMode m_sortMode = SortMode::NameAsc;
  std::uint64_t m_randomSeed = 0;
  std::size_t m_pinnedFavoriteCount = 0;
  bool m_syncingThemeControls = false;
  bool m_themeRefreshPending = false;
  bool m_syncingGridSelectionVisual = false;
  bool m_gridKeyboardActive = false;
  // Options of the palette picker for the active palette source.
  std::vector<SearchPickerOption> m_paletteOptions;
  std::size_t m_paletteIndex = 0;
  std::vector<PaletteSource> m_paletteSourceOrder;
  static constexpr std::size_t kNoVisibleSelection = std::numeric_limits<std::size_t>::max();
  std::size_t m_selectedVisibleIndex = kNoVisibleSelection;
  float m_lastWidth = 0.0F;
  float m_lastHeight = 0.0F;
  bool m_dirty = false;
  bool m_thumbnailRefreshPending = false;
  ThumbnailService::Subscription m_thumbnailPendingSub;
};
