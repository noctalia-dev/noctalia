#include "shell/wallpaper/panel/wallpaper_panel.h"

#include "config/config_service.h"
#include "core/input/keybind_matcher.h"
#include "core/log.h"
#include "core/random.h"
#include "core/ui_phase.h"
#include "cursor-shape-v1-client-protocol.h"
#include "i18n/i18n.h"
#include "render/codecs/thumbnail_service.h"
#include "render/core/renderer.h"
#include "render/scene/input_area.h"
#include "render/scene/input_dispatcher.h"
#include "shell/dialogs/color_picker_dialog.h"
#include "shell/dialogs/search_picker_popup.h"
#include "shell/palette_swatch_preview.h"
#include "shell/panel/panel_manager.h"
#include "shell/tooltip/tooltip_manager.h"
#include "shell/wallpaper/favorite_theme.h"
#include "shell/wallpaper/panel/wallpaper_tile.h"
#include "shell/wallpaper/wallpaper_paths.h"
#include "shell/wayland/layer_shell.h"
#include "theme/builtin_palettes.h"
#include "theme/community_palettes.h"
#include "theme/custom_palettes.h"
#include "theme/theme_service.h"
#include "ui/builders.h"
#include "ui/palette.h"
#include "ui/style.h"
#include "util/file_utils.h"
#include "util/string_utils.h"
#include "wayland/wayland_connection.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <random>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>

namespace {

  bool isDescendantOf(const Node* node, const Node* ancestor) {
    if (node == nullptr || ancestor == nullptr) {
      return false;
    }
    for (const Node* p = node->parent(); p != nullptr; p = p->parent()) {
      if (p == ancestor) {
        return true;
      }
    }
    return false;
  }

  constexpr Logger kLog("wp-panel");
  constexpr auto kFilterDebounceInterval = std::chrono::milliseconds(120);
  constexpr float kMinTileWidth = 180.0F;
  constexpr float kMonitorSelectMinWidth = 136.0F;
  // The palette button only opens the picker dialog, so it stays compact and long names ellipsize.
  constexpr float kPaletteButtonMinWidth = 96.0F;
  constexpr float kPaletteButtonMaxWidth = 160.0F;
  constexpr float kThemeRowGap = Style::spaceSm;
  constexpr float kTileAspect = 0.78F; // height / width, leaves room for label under widescreen thumb

  std::size_t themeModeSegmentIndex(ThemeMode mode) {
    switch (mode) {
    case ThemeMode::Dark:
      return 0;
    case ThemeMode::Light:
      return 1;
    case ThemeMode::Auto:
    default:
      return 2;
    }
  }

  ThemeMode themeModeFromSegmentIndex(std::size_t index) {
    switch (index) {
    case 0:
      return ThemeMode::Dark;
    case 1:
      return ThemeMode::Light;
    default:
      return ThemeMode::Auto;
    }
  }

  std::vector<SearchPickerOption> wallpaperSchemePickerOptions() {
    return {
        {.value = "m3-content", .label = i18n::tr("theme.scheme.m3-content")},
        {.value = "m3-tonal-spot", .label = i18n::tr("theme.scheme.m3-tonal-spot")},
        {.value = "m3-fruit-salad", .label = i18n::tr("theme.scheme.m3-fruit-salad")},
        {.value = "m3-rainbow", .label = i18n::tr("theme.scheme.m3-rainbow")},
        {.value = "m3-monochrome", .label = i18n::tr("theme.scheme.m3-monochrome")},
        {.value = "vibrant", .label = i18n::tr("theme.scheme.vibrant")},
        {.value = "faithful", .label = i18n::tr("theme.scheme.faithful")},
        {.value = "soft", .label = i18n::tr("theme.scheme.soft")},
        {.value = "dysfunctional", .label = i18n::tr("theme.scheme.dysfunctional")},
        {.value = "muted", .label = i18n::tr("theme.scheme.muted")},
    };
  }

  bool parseColorWallpaperPath(std::string_view path, Color& out) {
    constexpr std::string_view kPrefix = "color:";
    if (!path.starts_with(kPrefix)) {
      return false;
    }
    return tryParseHexColor(path.substr(kPrefix.size()), out);
  }

  std::string colorWallpaperPath(const Color& color) { return "color:" + formatRgbHex(color); }

  bool wallpaperEntryIsCurrent(const WallpaperEntry& entry, std::string_view currentWallpaperPath) {
    if (entry.isDir) {
      return false;
    }
    return FileUtils::normalizeWallpaperPath(entry.absPath.string())
        == FileUtils::normalizeWallpaperPath(currentWallpaperPath);
  }

  WallpaperFavorite wallpaperFavoriteFromTheme(const ThemeConfig& theme) {
    WallpaperFavorite favorite;
    favorite.themeMode = theme.mode;
    favorite.paletteSource = theme.source;
    favorite.builtinPalette = theme.builtinPalette;
    favorite.communityPalette = theme.communityPalette;
    favorite.customPalette = theme.customPalette;
    favorite.wallpaperScheme = theme.wallpaperScheme;
    return favorite;
  }

  std::filesystem::path canonicalWallpaperDirectory(const std::filesystem::path& dir) {
    if (dir.empty()) {
      return {};
    }
    std::error_code ec;
    const auto canonical = std::filesystem::weakly_canonical(dir, ec);
    return ec ? dir.lexically_normal() : canonical;
  }

  bool wallpaperDirectoriesEquivalent(const std::filesystem::path& a, const std::filesystem::path& b) {
    if (a.empty() || b.empty()) {
      return a.empty() && b.empty();
    }
    std::error_code ec;
    if (std::filesystem::equivalent(a, b, ec)) {
      return true;
    }
    return canonicalWallpaperDirectory(a) == canonicalWallpaperDirectory(b);
  }

  bool wallpaperPathInsideDirectory(const std::filesystem::path& file, const std::filesystem::path& directory) {
    const std::filesystem::path dir = canonicalWallpaperDirectory(directory);
    if (dir.empty()) {
      return false;
    }
    std::error_code ec;
    const auto filePath = std::filesystem::weakly_canonical(file, ec);
    if (ec) {
      return false;
    }
    const auto rel = std::filesystem::relative(filePath.parent_path(), dir, ec);
    if (ec || rel.empty()) {
      return wallpaperDirectoriesEquivalent(filePath.parent_path(), dir);
    }
    const std::string relText = rel.generic_string();
    return !relText.starts_with("..");
  }

  int caseInsensitiveNameOrder(std::string_view a, std::string_view b) {
    return StringUtils::naturalCaseInsensitiveCompare(a, b);
  }

  std::optional<std::filesystem::file_time_type> entryModifiedTime(const WallpaperEntry& entry) {
    if (entry.isDir || entry.absPath.string().starts_with("color:")) {
      return std::nullopt;
    }
    // Scanned entries carry the mtime captured during the directory walk, so the
    // sort comparator never stats. Pinned favorites lack it and stat once here.
    if (entry.hasMtime) {
      return entry.mtime;
    }
    std::error_code ec;
    const auto mtime = std::filesystem::last_write_time(entry.absPath, ec);
    if (ec) {
      return std::nullopt;
    }
    return mtime;
  }

  // Ordering key for SortMode::Random. Hashing the path against a seed keeps the
  // shuffled order fixed until the seed changes, so filtering or starring a tile
  // rebuilds the visible entries without reordering the grid.
  std::uint64_t randomOrderKey(const WallpaperEntry& entry, std::uint64_t seed) {
    std::uint64_t hash = std::filesystem::hash_value(entry.absPath) ^ seed;
    hash ^= hash >> 30U;
    hash *= 0xBF58476D1CE4E5B9ULL;
    hash ^= hash >> 27U;
    hash *= 0x94D049BB133111EBULL;
    return hash ^ (hash >> 31U);
  }

  bool favoriteVisibleInBrowseContext(
      std::string_view favoritePath, const std::filesystem::path& activeDir, const std::filesystem::path& rootDir,
      bool flatten
  ) {
    if (favoritePath.starts_with("color:")) {
      return wallpaperDirectoriesEquivalent(activeDir, rootDir);
    }

    const std::filesystem::path favoriteFile = std::filesystem::path(FileUtils::normalizeWallpaperPath(favoritePath));
    if (wallpaperDirectoriesEquivalent(activeDir, rootDir)) {
      return true;
    }
    if (!flatten) {
      return wallpaperDirectoriesEquivalent(favoriteFile.parent_path(), activeDir);
    }
    return wallpaperPathInsideDirectory(favoriteFile, activeDir);
  }

} // namespace

class WallpaperGridAdapter : public VirtualGridAdapter {
public:
  using ActivateCallback = std::function<void(const WallpaperEntry&)>;
  using StarCallback = std::function<void(const WallpaperEntry&)>;

  WallpaperGridAdapter(float scale, WaylandConnection* wayland) : m_scale(scale), m_wayland(wayland) {}

  void setEntries(const std::vector<WallpaperEntry>* entries) { m_entries = entries; }
  void setRenderer(Renderer* renderer) { m_renderer = renderer; }
  void setConfig(ConfigService* config) { m_config = config; }
  void setMonitorConnector(std::optional<std::string> connector) { m_monitorConnector = std::move(connector); }
  void setCurrentWallpaperPath(std::string path) { m_currentWallpaperPath = std::move(path); }
  void setThumbnailService(ThumbnailService* service) {
    m_thumbnails = service;
    for (WallpaperTile* tile : m_pool) {
      if (tile != nullptr) {
        tile->setThumbnailService(service);
      }
    }
  }
  void setOnActivate(ActivateCallback callback) { m_onActivate = std::move(callback); }
  void setOnStarToggle(StarCallback callback) { m_onStarToggle = std::move(callback); }
  void setShowNames(bool showNames) {
    if (m_showNames == showNames) {
      return;
    }
    m_showNames = showNames;
    for (WallpaperTile* tile : m_pool) {
      if (tile != nullptr) {
        tile->setShowName(showNames);
      }
    }
  }

  void refreshVisibleThumbnails(Renderer& renderer) {
    for (WallpaperTile* tile : m_pool) {
      if (tile != nullptr && tile->visible()) {
        tile->refreshThumbnail(renderer);
      }
    }
  }

  std::size_t itemCount() const override { return m_entries == nullptr ? 0U : m_entries->size(); }

  [[nodiscard]] std::unique_ptr<Node> createTile() override {
    auto tile = std::make_unique<WallpaperTile>(0.0F, 0.0F, m_scale);
    tile->setThumbnailService(m_thumbnails);
    tile->setShowName(m_showNames);
    tile->setOnStarClick([this](const WallpaperEntry& entry) {
      if (m_onStarToggle) {
        m_onStarToggle(entry);
      }
    });
    m_pool.push_back(tile.get());
    return tile;
  }

  [[nodiscard]] const WaylandOutput* monitorOutput() const {
    if (m_wayland == nullptr || !m_monitorConnector.has_value()) {
      return nullptr;
    }
    for (const auto& output : m_wayland->outputs()) {
      if (output.connectorName == *m_monitorConnector) {
        return &output;
      }
    }
    return nullptr;
  }

  void bindTile(Node& tile, std::size_t index, bool selected, bool hovered) override {
    auto* wt = static_cast<WallpaperTile*>(&tile);
    wt->setShowName(m_showNames);
    wt->setCellSize(wt->width(), wt->height());
    if (m_renderer != nullptr && m_entries != nullptr && index < m_entries->size()) {
      const auto& entry = (*m_entries)[index];
      wt->setEntry(entry, *m_renderer);
      const WallpaperFavorite* favorite =
          m_config != nullptr && !entry.isDir ? m_config->wallpaperFavorite(entry.absPath.string()) : nullptr;
      std::optional<ThemeMode> modeBadge;
      if (favorite != nullptr && (favorite->themeMode == ThemeMode::Light || favorite->themeMode == ThemeMode::Dark)) {
        modeBadge = favorite->themeMode;
      } else if (m_config != nullptr && !entry.isDir && m_config->config().wallpaper.themeSync.enabled) {
        modeBadge =
            wallpaper::themeSyncModeForPath(m_config->config().wallpaper, entry.absPath.string(), monitorOutput());
      }
      wt->setFavoriteState(favorite, modeBadge);
    }
    wt->setSelected(selected);
    wt->setCurrent(
        m_entries != nullptr
        && index < m_entries->size()
        && wallpaperEntryIsCurrent((*m_entries)[index], m_currentWallpaperPath)
    );
    wt->setHoveredVisual(hovered && !selected);
  }

  // Grid overlay owns clicks; star toggles dispatch here.
  bool
  onPointerPress(std::size_t index, float cellLocalX, float cellLocalY, float cellWidth, float cellHeight) override {
    if (m_entries == nullptr || index >= m_entries->size()) {
      return false;
    }
    const auto& entry = (*m_entries)[index];
    if (entry.isDir) {
      return false;
    }
    if (!WallpaperTile::hitTestStarRegion(cellWidth, cellHeight, m_scale, cellLocalX, cellLocalY)) {
      return false;
    }
    if (m_onStarToggle) {
      m_onStarToggle(entry);
    }
    return true;
  }

  bool overlayHitTest(
      std::size_t index, float cellLocalX, float cellLocalY, float cellWidth, float cellHeight
  ) const override {
    if (m_entries == nullptr || index >= m_entries->size()) {
      return false;
    }
    if ((*m_entries)[index].isDir) {
      return false;
    }
    return WallpaperTile::hitTestStarRegion(cellWidth, cellHeight, m_scale, cellLocalX, cellLocalY);
  }

  void applyOverlayHover(Node& tile, bool hovered) override {
    static_cast<WallpaperTile&>(tile).setStarHovered(hovered);
  }

  std::string itemTooltip(std::size_t index) const override {
    if (m_config == nullptr || m_entries == nullptr || index >= m_entries->size() || (*m_entries)[index].isDir) {
      return {};
    }
    const auto* favorite = m_config->wallpaperFavorite((*m_entries)[index].absPath.string());
    return wallpaper::hasSavedTheme(favorite)
        ? i18n::tr("wallpaper.panel.saved-theme", "theme", wallpaper::savedThemeSummary(*favorite))
        : std::string{};
  }

  std::string overlayTooltip(std::size_t index) const override {
    if (m_config == nullptr || m_entries == nullptr || index >= m_entries->size() || (*m_entries)[index].isDir) {
      return {};
    }
    return i18n::tr(
        m_config->isWallpaperFavorite((*m_entries)[index].absPath.string()) ? "wallpaper.panel.favorite-remove"
                                                                            : "wallpaper.panel.favorite-add"
    );
  }

  std::optional<TooltipAnchorInsets>
  itemTooltipAnchorInsets(std::size_t index, float cellWidth, float cellHeight, bool overlayHovered) const override {
    if (!overlayHovered || m_entries == nullptr || index >= m_entries->size() || (*m_entries)[index].isDir) {
      return std::nullopt;
    }
    return WallpaperTile::starTooltipAnchorInsets(cellWidth, cellHeight, m_scale);
  }

  void onActivate(std::size_t index) override {
    if (!m_onActivate || m_entries == nullptr || index >= m_entries->size()) {
      return;
    }
    m_onActivate((*m_entries)[index]);
  }

private:
  float m_scale;
  WaylandConnection* m_wayland = nullptr;
  const std::vector<WallpaperEntry>* m_entries = nullptr;
  std::string m_currentWallpaperPath;
  Renderer* m_renderer = nullptr;
  ThumbnailService* m_thumbnails = nullptr;
  ConfigService* m_config = nullptr;
  bool m_showNames = true;
  std::optional<std::string> m_monitorConnector;

  std::vector<WallpaperTile*> m_pool;
  ActivateCallback m_onActivate;
  StarCallback m_onStarToggle;
};

WallpaperPanel::WallpaperPanel(
    WaylandConnection* wayland, ConfigService* config, ThumbnailService* thumbnails, WallpaperScanner* scanner,
    noctalia::theme::ThemeService* themeService
)
    : m_wayland(wayland), m_config(config), m_thumbnails(thumbnails), m_scanner(scanner), m_themeService(themeService) {
  if (m_config != nullptr) {
    m_flatten = m_config->stateBool("wallpaper_panel", "flatten").value_or(false);
    m_showNames = m_config->config().shell.panel.wallpaperShowNames;
    if (const std::optional<std::string> sort = m_config->stateString("wallpaper_panel", "sort")) {
      m_sortMode = sortModeFromState(*sort);
    }
  }
  if (m_scanner != nullptr) {
    m_scanner->setOnComplete([this] { onScanComplete(); });
  }
}

WallpaperPanel::~WallpaperPanel() {
  if (m_scanner != nullptr) {
    m_scanner->setOnComplete(nullptr);
  }
}

PanelPlacement WallpaperPanel::panelPlacement() const noexcept {
  return m_config == nullptr ? PanelPlacement::Attached : m_config->config().shell.panel.wallpaperPlacement;
}

void WallpaperPanel::create() {
  const float scale = contentScale();

  auto root = ui::column({
      .out = &m_rootLayout,
      .align = FlexAlign::Stretch,
      .gap = Style::spaceSm * scale,
  });

  auto toolbar = ui::row({
      .out = &m_toolbar,
      .align = FlexAlign::Center,
      .gap = Style::spaceSm * scale,
      .fillWidth = true,
  });

  toolbar->addChild(
      ui::label({
          .out = &m_title,
          .text = i18n::tr("wallpaper.panel.title"),
          .fontSize = Style::fontSizeTitle * scale,
          .fontWeight = FontWeight::Bold,
          .color = colorSpecFromRole(ColorRole::Primary),
      })
  );

  toolbar->addChild(
      ui::input({
          .out = &m_filterInput,
          .placeholder = i18n::tr("wallpaper.panel.filter-placeholder"),
          .fontSize = Style::fontSizeBody * scale,
          .controlHeight = Style::controlHeightSm * scale,
          .horizontalPadding = Style::spaceMd * scale,
          .surfaceOpacity = panelCardOpacity(),
          .width = 210.0F * scale,
          .height = 0.0F,
          .onChange =
              [this](const std::string& text) {
                if (text == m_pendingFilterQuery) {
                  return;
                }
                m_pendingFilterQuery = text;
                m_filterDebounceTimer.start(kFilterDebounceInterval, [this] {
                  if (m_pendingFilterQuery == m_filterQuery) {
                    return;
                  }
                  m_filterQuery = m_pendingFilterQuery;
                  applyFilter();
                  resetSelection();
                  rebindGrid();
                  syncBrowseChrome();
                  m_dirty = true;
                  PanelManager::instance().refresh();
                });
              },
          .onKeyEvent = [this](std::uint32_t sym, std::uint32_t modifiers) { return handleKeyEvent(sym, modifiers); },
      })
  );

  toolbar->addChild(
      ui::button({
          .out = &m_backButton,
          .glyph = "arrow-big-up",
          .glyphSize = Style::fontSizeBody * scale,
          .variant = ButtonVariant::Secondary,
          .tooltip = i18n::tr("wallpaper.panel.navigate-up"),
          .minWidth = Style::controlHeightSm * scale,
          .minHeight = Style::controlHeightSm * scale,
          .padding = Style::spaceXs * scale,
          .styleRadius = Style::radiusMd,
          .styleRadiusScale = scale,
          .onClick = [this] { navigateUp(); },
      })
  );

  toolbar->addChild(ui::spacer());

  toolbar->addChild(
      ui::label({
          .out = &m_flattenLabel,
          .text = i18n::tr("wallpaper.panel.flatten"),
          .fontSize = Style::fontSizeBody * scale,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
      })
  );

  toolbar->addChild(
      ui::toggle({
          .out = &m_flattenToggle,
          .checked = m_flatten,
          .onChange = [this](bool checked) {
            m_flatten = checked;
            if (m_config != nullptr) {
              m_config->setStateBool("wallpaper_panel", "flatten", checked);
            }
            refreshVisibleEntries();
            resetSelection();
            rebindGrid();
            syncBrowseChrome();
            m_dirty = true;
            PanelManager::instance().refresh();
          },
      })
  );

  toolbar->addChild(
      ui::select({
          .out = &m_monitorSelect,
          .fontSize = Style::fontSizeBody * scale,
          .controlHeight = Style::controlHeightSm * scale,
          .surfaceOpacity = panelCardOpacity(),
          .onSelectionChanged =
              [this](std::size_t idx, std::string_view) {
                m_selectedMonitorIndex = idx;
                m_navStack.clear();
                refreshVisibleEntries();
                resetSelection();
                rebindGrid();
                syncBackButton();
                syncBrowseChrome();
                m_dirty = true;
                PanelManager::instance().refresh();
              },
          .configure = [scale](Select& select) { select.setMinWidth(kMonitorSelectMinWidth * scale); },
      })
  );

  toolbar->addChild(
      ui::button({
          .out = &m_colorButton,
          .glyph = "color-picker",
          .glyphSize = Style::fontSizeBody * scale,
          .variant = ButtonVariant::Default,
          .tooltip = i18n::tr("wallpaper.panel.choose-color"),
          .minWidth = Style::controlHeightSm * scale,
          .minHeight = Style::controlHeightSm * scale,
          .padding = Style::spaceXs * scale,
          .styleRadius = Style::radiusMd,
          .styleRadiusScale = scale,
          .onClick = [this] { applyColorWallpaper(); },
      })
  );

  toolbar->addChild(
      ui::button({
          .out = &m_sortButton,
          .glyph = std::string(sortModeGlyph(m_sortMode)),
          .glyphSize = Style::fontSizeBody * scale,
          .variant = ButtonVariant::Default,
          .tooltip = i18n::tr(sortModeTooltipKey(m_sortMode)),
          .minWidth = Style::controlHeightSm * scale,
          .minHeight = Style::controlHeightSm * scale,
          .padding = Style::spaceXs * scale,
          .styleRadius = Style::radiusMd,
          .styleRadiusScale = scale,
          .onClick = [this] { cycleSortMode(); },
      })
  );

  toolbar->addChild(
      ui::button({
          .out = &m_refreshButton,
          .glyph = "refresh",
          .glyphSize = Style::fontSizeBody * scale,
          .variant = ButtonVariant::Default,
          .tooltip = i18n::tr("wallpaper.panel.refresh"),
          .minWidth = Style::controlHeightSm * scale,
          .minHeight = Style::controlHeightSm * scale,
          .padding = Style::spaceXs * scale,
          .styleRadius = Style::radiusMd,
          .styleRadiusScale = scale,
          .onClick = [this] {
            if (m_scanner != nullptr) {
              m_scanner->invalidate();
            }
            refreshVisibleEntries();
            resetSelection();
            rebindGrid();
            syncBrowseChrome();
            m_dirty = true;
            PanelManager::instance().refresh();
          },
      })
  );

  if (Style::closeButtonsEnabled()) {
    toolbar->addChild(
        ui::button({
            .out = &m_closeButton,
            .glyph = "close",
            .glyphSize = Style::fontSizeBody * scale,
            .tooltip = i18n::tr("wallpaper.panel.close"),
            .minWidth = Style::controlHeightSm * scale,
            .minHeight = Style::controlHeightSm * scale,
            .padding = Style::spaceXs * scale,
            .styleRadius = Style::radiusMd,
            .styleRadiusScale = scale,
            .onClick = [] { PanelManager::instance().close(); },
        })
    );
  }

  root->addChild(std::move(toolbar));

  root->addChild(
      ui::row(
          {.align = FlexAlign::Center,
           .gap = kThemeRowGap * scale,
           .minHeight = (Style::toggleThumbSizeMd + 2.0F * Style::toggleInsetMd) * scale,
           .fillWidth = true},
          ui::label({
              .out = &m_themeScope,
              .fontSize = Style::fontSizeBody * scale,
              .fontWeight = FontWeight::Bold,
              .color = colorSpecFromRole(ColorRole::Primary),
              .maxLines = 1,
          }),
          ui::spacer(),
          ui::label({
              .out = &m_rememberThemeLabel,
              .fontSize = Style::fontSizeBody * scale,
              .color = colorSpecFromRole(ColorRole::OnSurface),
              .maxLines = 1,
              .ellipsize = TextEllipsize::Middle,
          }),
          ui::toggle({
              .out = &m_rememberThemeToggle,
              .scale = scale,
              .onChange = [this](bool remember) { setRememberTheme(remember); },
          })
      )
  );

  const float themeControlHeight = Style::controlHeightSm * scale;

  // Two groups so long translations or wide fonts wrap the theme controls onto a second line instead of
  // overflowing; SpaceBetween keeps them at opposite ends while they fit on one line.
  auto themeRow = ui::row({
      .out = &m_themeRow,
      .align = FlexAlign::Center,
      .justify = FlexJustify::SpaceBetween,
      .wrap = true,
      .gap = kThemeRowGap * scale,
      .fillWidth = true,
  });
  auto paletteGroup = ui::row({.align = FlexAlign::Center, .gap = kThemeRowGap * scale});
  auto displayGroup = ui::row({.align = FlexAlign::Center, .gap = kThemeRowGap * scale});

  // Only offer palette sources that actually have palettes; Community/Custom are empty
  // when nothing is fetched/installed, and selecting them would do nothing.
  m_paletteSourceOrder.clear();
  std::vector<ui::SegmentedOption> paletteSourceOptions;
  const auto addPaletteSource = [&](PaletteSource source, const char* labelKey) {
    m_paletteSourceOrder.push_back(source);
    paletteSourceOptions.push_back({.label = i18n::tr(labelKey)});
  };
  addPaletteSource(PaletteSource::Builtin, "settings.options.theme.source.built-in");
  addPaletteSource(PaletteSource::Wallpaper, "settings.options.theme.source.wallpaper");
  if (!noctalia::theme::availableCommunityPalettes().empty()) {
    addPaletteSource(PaletteSource::Community, "settings.options.theme.source.community");
  }
  if (!noctalia::theme::availableCustomPalettes().empty()) {
    addPaletteSource(PaletteSource::Custom, "settings.options.theme.source.custom");
  }

  paletteGroup->addChild(
      ui::segmented({
          .out = &m_paletteSourceSegmented,
          .options = std::move(paletteSourceOptions),
          .selectedIndex = static_cast<std::size_t>(0),
          .scale = scale,
          .compact = true,
          .surfaceOpacity = panelCardOpacity(),
          .onChange = [this](std::size_t index) {
            if (m_syncingThemeControls || m_config == nullptr) {
              return;
            }
            const std::optional<PaletteSource> source = paletteSourceForSegment(index);
            if (!source.has_value()) {
              return;
            }
            // Repopulate the palette picker for the newly chosen source, then apply.
            WallpaperFavorite seed = themeSettingsFor(themeFavorite());
            seed.paletteSource = source;
            if (m_themeModeSegmented != nullptr) {
              seed.themeMode = themeModeFromSegmentIndex(m_themeModeSegmented->selectedIndex());
            }
            m_syncingThemeControls = true;
            rebuildPalettePicker(&seed);
            m_syncingThemeControls = false;

            applyPaletteFromControls();
            m_dirty = true;
            PanelManager::instance().refresh();
          },
      })
  );

  paletteGroup->addChild(
      ui::button({
          .out = &m_paletteButton,
          .fontSize = Style::fontSizeBody * scale,
          .controlHeight = themeControlHeight,
          .contentAlign = ButtonContentAlign::Start,
          .variant = ButtonVariant::Default,
          .surfaceOpacity = panelCardOpacity(),
          .minWidth = kPaletteButtonMinWidth * scale,
          .maxWidth = kPaletteButtonMaxWidth * scale,
          .paddingH = Style::spaceSm * scale,
          .styleRadius = Style::radiusMd,
          .styleRadiusScale = scale,
          .visible = false,
          .onClick = [this] { openPalettePicker(); },
      })
  );

  paletteGroup->addChild(
      ui::button({
          .out = &m_favoriteCurrentButton,
          .glyph = "star",
          .glyphSize = Style::fontSizeBody * scale,
          .variant = ButtonVariant::Default,
          .tooltip = i18n::tr("wallpaper.panel.favorite-current"),
          .minWidth = Style::controlHeightSm * scale,
          .minHeight = Style::controlHeightSm * scale,
          .padding = Style::spaceXs * scale,
          .styleRadius = Style::radiusMd,
          .styleRadiusScale = scale,
          .onClick = [this] { toggleFavoriteForPath(currentWallpaperPathForSelection()); },
      })
  );

  themeRow->addChild(std::move(paletteGroup));

  std::vector<std::string> fillModeOptions;
  fillModeOptions.reserve(std::size(kWallpaperFillModes));
  for (const auto& option : kWallpaperFillModes) {
    fillModeOptions.emplace_back(i18n::tr(option.labelKey));
  }

  displayGroup->addChild(
      ui::select(
          {.out = &m_fillModeSelect,
           .options = std::move(fillModeOptions),
           .fontSize = Style::fontSizeBody * scale,
           .controlHeight = Style::controlHeightSm * scale,
           .surfaceOpacity = panelCardOpacity(),
           .onSelectionChanged = [this](std::size_t idx, std::string_view) {
             if (m_config == nullptr || idx >= std::size(kWallpaperFillModes)) {
               return;
             }
             const std::string key{kWallpaperFillModes[idx].key};
             if (!m_config->setOverride({"wallpaper", "fill_mode"}, key)) {
               kLog.warn("failed to set wallpaper fill mode {}", key);
             }
             syncFillModeControl();
           }}
      )
  );

  displayGroup->addChild(
      ui::segmented({
          .out = &m_themeModeSegmented,
          .options =
              std::vector<ui::SegmentedOption>{
                  {.label = i18n::tr("settings.options.theme.mode.dark")},
                  {.label = i18n::tr("settings.options.theme.mode.light")},
                  {.label = i18n::tr("common.states.auto")},
              },
          .selectedIndex = static_cast<std::size_t>(0),
          .scale = scale,
          .compact = true,
          .surfaceOpacity = panelCardOpacity(),
          .onChange = [this](std::size_t index) {
            if (m_syncingThemeControls || m_config == nullptr) {
              return;
            }
            applyThemeMode(themeModeFromSegmentIndex(index));
            refreshBrowseDirectory();
            m_dirty = true;
            PanelManager::instance().refresh();
          },
      })
  );

  themeRow->addChild(std::move(displayGroup));
  root->addChild(std::move(themeRow));

  // ── Body: virtualized scrolling grid ──────────────────────────────────
  m_adapter = std::make_unique<WallpaperGridAdapter>(scale, m_wayland);
  m_adapter->setThumbnailService(m_thumbnails);
  m_adapter->setShowNames(m_showNames);
  m_adapter->setConfig(m_config);
  m_adapter->setEntries(&m_visibleEntries);
  m_adapter->setOnActivate([this](const WallpaperEntry& entry) {
    if (entry.isDir) {
      navigateInto(entry.absPath);
    } else {
      applyWallpaperFromEntry(entry);
    }
  });
  m_adapter->setOnStarToggle([this](const WallpaperEntry& entry) {
    if (!entry.isDir) {
      toggleFavoriteForPath(entry.absPath.string());
    }
  });

  root->addChild(
      ui::virtualGridView({
          .out = &m_grid,
          .contentScale = scale,
          .minCellWidth = kMinTileWidth * scale,
          .squareCells = false,
          .columnGap = Style::spaceMd * scale,
          .rowGap = Style::spaceMd * scale,
          .overscanRows = 2,
          .itemCursorShape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER,
          .adapter = m_adapter.get(),
          .flexGrow = 1.0F,
          .onSelectionChanged =
              [this](std::optional<std::size_t> idx) {
                if (m_syncingGridSelectionVisual) {
                  return;
                }
                if (idx.has_value() && *idx < m_visibleEntries.size()) {
                  m_selectedVisibleIndex = *idx;
                } else {
                  m_selectedVisibleIndex = kNoVisibleSelection;
                }
                syncThemeControls();
              },
          .configure = [](VirtualGridView& grid) { grid.setFillWidth(true); },
      })
  );

  if (m_grid != nullptr && m_grid->focusArea() != nullptr) {
    m_grid->focusArea()->setOnFocusGain([this] {
      // A click into the grid shows no cursor; the first arrow key does (selectVisibleIndex).
      m_gridKeyboardActive = InputDispatcher::keyboardModality();
      if (m_grid != nullptr && m_gridKeyboardActive && hasVisibleSelection()) {
        m_syncingGridSelectionVisual = true;
        m_grid->setSelectedIndex(m_selectedVisibleIndex);
        m_syncingGridSelectionVisual = false;
      }
    });
    m_grid->focusArea()->setOnFocusLoss([this] {
      m_gridKeyboardActive = false;
      if (m_grid != nullptr) {
        m_syncingGridSelectionVisual = true;
        m_grid->setSelectedIndex(std::nullopt);
        m_syncingGridSelectionVisual = false;
      }
    });
  }

  // Loading state shown while the directory scan runs on the worker thread.
  // Occupies the body in place of the grid (only one is visible at a time).
  root->addChild(
      ui::column(
          {
              .out = &m_loadingBox,
              .align = FlexAlign::Center,
              .justify = FlexJustify::Center,
              .gap = Style::spaceMd * scale,
              .fillWidth = true,
              .flexGrow = 1.0F,
              .visible = false,
          },
          ui::spinner({
              .out = &m_spinner,
              .spinnerSize = Style::fontSizeTitle * scale * 1.6F,
              .spinning = false,
          }),
          ui::label({
              .text = i18n::tr("wallpaper.panel.loading"),
              .fontSize = Style::fontSizeBody * scale,
              .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          })
      )
  );

  setRoot(std::move(root));
  if (m_animations != nullptr) {
    this->root()->setAnimationManager(m_animations);
  }

  if (m_thumbnails != nullptr) {
    m_thumbnailPendingSub = m_thumbnails->subscribePendingUpload([this] {
      if (m_rootLayout == nullptr) {
        return;
      }
      m_thumbnailRefreshPending = true;
      PanelManager::instance().requestUpdateOnly();
    });
  }
}

void WallpaperPanel::doLayout(Renderer& renderer, float width, float height) {
  if (m_rootLayout == nullptr) {
    return;
  }
  m_lastWidth = width;
  m_lastHeight = height;

  if (m_thumbnails != nullptr) {
    m_thumbnails->uploadPending(renderer.textureManager());
    m_thumbnailRefreshPending = false;
  }

  if (m_adapter != nullptr) {
    m_adapter->setRenderer(&renderer);
  }

  // Drive cell height from current tile width via VirtualGridView's resolved
  // geometry: configure the cell height to follow the chosen tile aspect.
  // Hiding the captions only removes the row they reserved, so the thumbnails
  // keep the exact size and framing they have with a caption.
  if (m_grid != nullptr) {
    const float scale = contentScale();
    const float captionH = m_showNames ? 0.0F : WallpaperTile::captionHeight(scale);
    m_grid->setCellHeight(kMinTileWidth * scale * kTileAspect - captionH);
  }

  m_rootLayout->setSize(width, height);
  m_rootLayout->layout(renderer);
  m_dirty = false;
}

void WallpaperPanel::doUpdate(Renderer& renderer) {
  if (m_rootLayout == nullptr) {
    return;
  }

  if (m_themeRefreshPending) {
    rebindGrid();
    syncBrowseChrome();
  }
  if (m_thumbnailRefreshPending && m_thumbnails != nullptr) {
    const bool changed = m_thumbnails->uploadPending(renderer.textureManager());
    m_thumbnailRefreshPending = false;
    if (changed && m_adapter != nullptr) {
      m_adapter->setRenderer(&renderer);
      m_adapter->refreshVisibleThumbnails(renderer);
    }
  }
}

void WallpaperPanel::onPanelCardOpacityChanged(float opacity) {
  if (m_filterInput != nullptr) {
    m_filterInput->setSurfaceOpacity(opacity);
  }
  if (m_monitorSelect != nullptr) {
    m_monitorSelect->setSurfaceOpacity(opacity);
  }
  if (m_fillModeSelect != nullptr) {
    m_fillModeSelect->setSurfaceOpacity(opacity);
  }
  if (m_themeModeSegmented != nullptr) {
    m_themeModeSegmented->setSurfaceOpacity(opacity);
  }
  if (m_paletteSourceSegmented != nullptr) {
    m_paletteSourceSegmented->setSurfaceOpacity(opacity);
  }
  if (m_paletteButton != nullptr) {
    m_paletteButton->setSurfaceOpacity(opacity);
  }
}

void WallpaperPanel::onOpen(std::string_view context) {
  m_filterQuery.clear();
  m_pendingFilterQuery.clear();
  m_filterDebounceTimer.stop();
  if (m_filterInput != nullptr) {
    m_filterInput->setValue("");
  }
  if (m_flattenToggle != nullptr) {
    m_flattenToggle->setCheckedImmediate(m_flatten);
  }
  const bool showNames = m_config == nullptr || m_config->config().shell.panel.wallpaperShowNames;
  if (showNames != m_showNames) {
    m_showNames = showNames;
    if (m_adapter != nullptr) {
      m_adapter->setShowNames(m_showNames);
    }
  }
  m_navStack.clear();
  populateMonitorChoices(context);
  syncFillModeControl();
  syncSortButtonGlyph();
  reseedRandomSort();
  refreshVisibleEntries();
  restoreSelection(context);
  rebindGrid();
  if (hasVisibleSelection() && m_grid != nullptr) {
    m_grid->scrollToIndex(m_selectedVisibleIndex);
  }
  syncBrowseChrome();
  syncBackButton();
  m_dirty = true;
}

void WallpaperPanel::onWallpaperChanged() {
  // Rotation and IPC can replace the wallpaper while the picker is open.
  if (hasVisibleSelection() && selectedEntryPath() != m_config->getPaletteWallpaperPath()) {
    resetSelection();
  }
  m_themeRefreshPending = true;
}

void WallpaperPanel::syncFillModeControl() {
  if (m_fillModeSelect == nullptr || m_config == nullptr) {
    return;
  }
  const WallpaperFillMode current = m_config->config().wallpaper.fillMode;
  for (std::size_t i = 0; i < std::size(kWallpaperFillModes); ++i) {
    if (kWallpaperFillModes[i].value == current) {
      m_fillModeSelect->setSelectedIndexSilently(i);
      return;
    }
  }
}

void WallpaperPanel::onClose() {
  m_filterDebounceTimer.stop();
  m_pendingFilterQuery.clear();
  m_filterQuery.clear();

  m_visibleEntries.clear();

  // Detach adapter from grid before either is destroyed; the pool tiles were
  // minted by the adapter.
  if (m_grid != nullptr) {
    m_grid->setAdapter(nullptr);
  }
  m_adapter.reset();
  m_thumbnailPendingSub.disconnect();

  m_rootLayout = nullptr;
  m_toolbar = nullptr;
  m_themeRow = nullptr;
  m_title = nullptr;
  m_themeScope = nullptr;
  m_rememberThemeLabel = nullptr;
  m_rememberThemeToggle = nullptr;
  m_backButton = nullptr;
  m_monitorSelect = nullptr;
  m_favoriteCurrentButton = nullptr;
  m_fillModeSelect = nullptr;
  m_filterInput = nullptr;
  m_flattenToggle = nullptr;
  m_flattenLabel = nullptr;
  m_sortButton = nullptr;
  m_refreshButton = nullptr;
  m_colorButton = nullptr;
  m_closeButton = nullptr;
  m_themeModeSegmented = nullptr;
  m_paletteSourceSegmented = nullptr;
  m_paletteButton = nullptr;
  m_grid = nullptr;
  m_loadingBox = nullptr;
  m_spinner = nullptr;
  m_scanPending = false;

  clearReleasedRoot();
  m_lastWidth = 0.0F;
  m_lastHeight = 0.0F;
  m_thumbnailRefreshPending = false;
}

bool WallpaperPanel::handleGlobalKey(
    std::uint32_t sym, std::uint32_t modifiers, bool pressed, bool preedit, bool /*repeat*/
) {
  if (!pressed || preedit) {
    return false;
  }

  auto& dispatcher = PanelManager::instance().inputDispatcher();
  InputArea* focused = dispatcher.focusedArea();

  if (m_themeModeSegmented != nullptr && focused == m_themeModeSegmented->focusArea()) {
    const bool moveIntoGrid = KeybindMatcher::matches(KeybindAction::Down, sym, modifiers)
        || KeybindMatcher::matches(KeybindAction::TabNext, sym, modifiers);
    if (moveIntoGrid && m_grid != nullptr && m_grid->focusArea() != nullptr) {
      dispatcher.setFocus(m_grid->focusArea());
      if (!hasVisibleSelection() && !m_visibleEntries.empty()) {
        selectVisibleIndex(0);
      }
      return true;
    }
  }

  if (m_paletteSourceSegmented != nullptr && focused == m_paletteSourceSegmented->focusArea()) {
    const bool moveIntoGrid = KeybindMatcher::matches(KeybindAction::Down, sym, modifiers);
    if (moveIntoGrid && m_grid != nullptr && m_grid->focusArea() != nullptr) {
      dispatcher.setFocus(m_grid->focusArea());
      if (!hasVisibleSelection() && !m_visibleEntries.empty()) {
        selectVisibleIndex(0);
      }
      return true;
    }
  }

  if (focused != nullptr && !isDescendantOf(focused, m_grid)) {
    return false;
  }

  return handleKeyEvent(sym, modifiers);
}

InputArea* WallpaperPanel::initialFocusArea() const {
  return m_filterInput != nullptr ? m_filterInput->inputArea() : nullptr;
}

void WallpaperPanel::populateMonitorChoices(std::string_view favoritePath) {
  m_monitorChoices.clear();
  m_monitorChoices.push_back({"", i18n::tr("wallpaper.panel.all-monitors")});
  if (m_wayland != nullptr) {
    for (const auto& out : m_wayland->outputs()) {
      if (out.connectorName.empty()) {
        continue;
      }
      m_monitorChoices.push_back({out.connectorName, out.connectorName});
    }
  }

  if (m_selectedMonitorIndex >= m_monitorChoices.size()) {
    m_selectedMonitorIndex = 0;
  }

  // The favorite opened from Appearance can be active on just one output.
  if (!favoritePath.empty() && m_config != nullptr) {
    const auto target = FileUtils::normalizeWallpaperPath(favoritePath);
    for (std::size_t i = 0; i < m_monitorChoices.size(); ++i) {
      const auto& connector = m_monitorChoices[i].connector;
      const auto path = connector.empty() ? m_config->getDefaultWallpaperPath() : m_config->getWallpaperPath(connector);
      if (FileUtils::normalizeWallpaperPath(path) == target) {
        m_selectedMonitorIndex = i;
        break;
      }
    }
  }

  if (m_monitorSelect != nullptr) {
    std::vector<std::string> labels;
    labels.reserve(m_monitorChoices.size());
    for (const auto& c : m_monitorChoices) {
      labels.push_back(c.label);
    }
    m_monitorSelect->setOptions(std::move(labels));
    m_monitorSelect->setSelectedIndexSilently(m_selectedMonitorIndex);
  }
}

ThemeMode WallpaperPanel::browseThemeMode() const {
  if (m_favoriteThemeSegmented != nullptr) {
    const ThemeMode selected = themeModeFromSegmentIndex(m_favoriteThemeSegmented->selectedIndex());
    if (selected != ThemeMode::Auto) {
      return selected;
    }
  }

  const ThemeMode configured = m_config != nullptr ? shellThemeMode(m_config->config().theme) : ThemeMode::Dark;
  const bool isLight = m_themeService != nullptr ? m_themeService->isLightMode() : configured == ThemeMode::Light;
  return wallpaper::effectiveThemeMode(configured, isLight);
}

std::filesystem::path WallpaperPanel::rootDirectoryForSelection() const {
  if (m_config == nullptr || m_selectedMonitorIndex >= m_monitorChoices.size()) {
    return {};
  }
  const auto& wp = m_config->config().wallpaper;
  const ThemeMode configured = shellThemeMode(m_config->activeTheme());
  const bool isLight = m_themeService != nullptr ? m_themeService->isLightMode() : configured == ThemeMode::Light;
  const ThemeMode mode = wallpaper::effectiveThemeMode(configured, isLight);

  const auto& choice = m_monitorChoices[m_selectedMonitorIndex];
  if (choice.connector.empty() || !wp.perMonitorDirectories) {
    return std::filesystem::path(wallpaper::resolveGlobalWallpaperDirectory(wp, mode));
  }

  if (m_wayland != nullptr) {
    for (const auto& out : m_wayland->outputs()) {
      if (out.connectorName == choice.connector) {
        return std::filesystem::path(wallpaper::resolveWallpaperDirectory(wp, out, mode));
      }
    }
  }
  return std::filesystem::path(wallpaper::resolveGlobalWallpaperDirectory(wp, mode));
}

std::filesystem::path WallpaperPanel::activeDirectoryForSelection() const {
  if (!m_navStack.empty()) {
    return m_navStack.back();
  }
  return rootDirectoryForSelection();
}

std::string WallpaperPanel::currentWallpaperPathForSelection() const {
  if (m_config == nullptr || m_selectedMonitorIndex >= m_monitorChoices.size()) {
    return {};
  }

  const auto& choice = m_monitorChoices[m_selectedMonitorIndex];
  return choice.connector.empty() ? m_config->getDefaultWallpaperPath() : m_config->getWallpaperPath(choice.connector);
}

std::optional<Color> WallpaperPanel::selectedFillColor() const {
  if (m_config == nullptr || m_selectedMonitorIndex >= m_monitorChoices.size()) {
    return std::nullopt;
  }

  const auto& wp = m_config->config().wallpaper;
  const auto& choice = m_monitorChoices[m_selectedMonitorIndex];
  Color sourceColor;
  const std::string currentPath =
      choice.connector.empty() ? m_config->getDefaultWallpaperPath() : m_config->getWallpaperPath(choice.connector);
  if (parseColorWallpaperPath(currentPath, sourceColor)) {
    return sourceColor;
  }

  if (!choice.connector.empty()) {
    for (const auto& ovr : wp.monitorOverrides) {
      if (ovr.match == choice.connector && ovr.fillColor.has_value()) {
        return resolveColorSpec(*ovr.fillColor);
      }
    }
  }

  if (wp.fillColor.has_value()) {
    return resolveColorSpec(*wp.fillColor);
  }
  return std::nullopt;
}

std::vector<std::string> WallpaperPanel::allMonitorConnectors() const {
  std::vector<std::string> connectors;
  if (m_wayland == nullptr) {
    return connectors;
  }
  for (const auto& out : m_wayland->outputs()) {
    if (!out.connectorName.empty()) {
      connectors.push_back(out.connectorName);
    }
  }
  return connectors;
}

void WallpaperPanel::syncBrowseChrome() {
  if (m_backButton != nullptr) {
    m_backButton->setVisible(!m_navStack.empty());
  }
  if (m_favoriteCurrentButton != nullptr && m_config != nullptr) {
    const std::string current = currentWallpaperPathForSelection();
    const bool favorite = !current.empty() && m_config->isWallpaperFavorite(current);
    m_favoriteCurrentButton->setEnabled(!current.empty());
    m_favoriteCurrentButton->setGlyph(favorite ? "star-filled" : "star");
    m_favoriteCurrentButton->setTooltip(
        i18n::tr(favorite ? "wallpaper.panel.unfavorite-current" : "wallpaper.panel.favorite-current")
    );
  }
  syncThemeControls();
}

void WallpaperPanel::appendFilteredFavoriteEntries(
    std::vector<WallpaperEntry>& out, std::unordered_set<std::string>& favoritePaths,
    const std::filesystem::path& activeDir, const std::filesystem::path& rootDir
) const {
  if (m_config == nullptr) {
    return;
  }

  const std::string filterNeedle = StringUtils::toLower(m_filterQuery);
  for (const auto& favorite : m_config->wallpaperFavorites()) {
    if (!favoriteVisibleInBrowseContext(favorite.path, activeDir, rootDir, m_flatten)) {
      continue;
    }

    const std::string displayName = wallpaper::displayName(favorite.path);
    if (!filterNeedle.empty() && !StringUtils::toLower(displayName).contains(filterNeedle)) {
      continue;
    }

    const std::string normalized = FileUtils::normalizeWallpaperPath(favorite.path);
    if (!favoritePaths.insert(normalized).second) {
      continue;
    }

    WallpaperEntry entry;
    entry.absPath = std::filesystem::path(favorite.path);
    entry.name = displayName;
    entry.isDir = false;
    out.push_back(std::move(entry));
  }
}

void WallpaperPanel::rebuildPalettePicker(const WallpaperFavorite* theme) {
  if (m_paletteButton == nullptr) {
    return;
  }

  m_paletteOptions.clear();
  m_paletteIndex = 0;
  std::string selectedValue;

  if (theme != nullptr) {
    // Swatches follow the mode these settings apply; Auto previews whichever variant is showing now.
    ThemeMode previewMode =
        theme->themeMode.value_or(m_config != nullptr ? m_config->config().theme.mode : ThemeMode::Dark);
    if (previewMode == ThemeMode::Auto) {
      previewMode = m_themeService != nullptr && m_themeService->isLightMode() ? ThemeMode::Light : ThemeMode::Dark;
    }
    const PaletteSource source = theme->paletteSource.value_or(PaletteSource::Builtin);
    switch (source) {
    case PaletteSource::Builtin:
      for (const auto& builtin : noctalia::theme::builtinPalettes()) {
        m_paletteOptions.push_back(
            SearchPickerOption{
                .value = std::string(builtin.name),
                .label = std::string(builtin.name),
                .preview = builtinPaletteSwatchPreview(builtin, previewMode),
            }
        );
      }
      selectedValue = theme->builtinPalette;
      break;
    case PaletteSource::Wallpaper:
      // Generation schemes have no fixed colors to preview.
      m_paletteOptions = wallpaperSchemePickerOptions();
      selectedValue = theme->wallpaperScheme;
      break;
    case PaletteSource::Community:
      for (const auto& community : noctalia::theme::availableCommunityPalettes()) {
        m_paletteOptions.push_back(
            SearchPickerOption{
                .value = community.name,
                .label = community.name,
                .group = community.base,
                .preview = availablePaletteSwatchPreview(community, previewMode),
            }
        );
      }
      selectedValue = theme->communityPalette;
      break;
    case PaletteSource::Custom:
      for (const auto& custom : noctalia::theme::availableCustomPalettes()) {
        m_paletteOptions.push_back(
            SearchPickerOption{
                .value = custom.name,
                .label = custom.name,
                .group = custom.base,
                .preview = availablePaletteSwatchPreview(custom, previewMode),
            }
        );
      }
      selectedValue = theme->customPalette;
      break;
    }
  }

  const bool visible = !m_paletteOptions.empty();
  m_paletteButton->setVisible(visible);
  if (!visible) {
    m_paletteButton->setText("");
    return;
  }

  if (!selectedValue.empty()) {
    const auto it = std::ranges::find(m_paletteOptions, selectedValue, &SearchPickerOption::value);
    if (it != m_paletteOptions.end()) {
      m_paletteIndex = static_cast<std::size_t>(it - m_paletteOptions.begin());
    }
  }
  m_paletteButton->setText(m_paletteOptions[m_paletteIndex].label);
}

void WallpaperPanel::openPalettePicker() {
  if (m_paletteOptions.empty()) {
    return;
  }

  const char* titleKey = "settings.schema.appearance.builtin-palette.label";
  if (m_paletteSourceSegmented != nullptr) {
    switch (paletteSourceForSegment(m_paletteSourceSegmented->selectedIndex()).value_or(PaletteSource::Builtin)) {
    case PaletteSource::Builtin:
      break;
    case PaletteSource::Wallpaper:
      titleKey = "settings.schema.appearance.wallpaper-generation-scheme.label";
      break;
    case PaletteSource::Community:
      titleKey = "settings.schema.appearance.community-palette.label";
      break;
    case PaletteSource::Custom:
      titleKey = "settings.schema.appearance.custom-palette.label";
      break;
    }
  }

  SearchPickerDialog::open(
      SearchPickerPopupRequest{
          .title = i18n::tr(titleKey),
          .options = m_paletteOptions,
          .selectedValue = m_paletteOptions[m_paletteIndex].value,
          .placeholder = i18n::tr("ui.controls.search-picker.placeholder"),
          .emptyText = i18n::tr("ui.controls.search-picker.empty"),
          .scale = contentScale(),
          // Stay open so palettes can be tried one after another; each pick applies immediately.
          .keepOpenOnSelect = true,
      },
      [this](const std::string& value) {
        const auto it = std::ranges::find(m_paletteOptions, value, &SearchPickerOption::value);
        if (it == m_paletteOptions.end() || m_config == nullptr) {
          return;
        }
        m_paletteIndex = static_cast<std::size_t>(it - m_paletteOptions.begin());
        if (m_paletteButton != nullptr) {
          m_paletteButton->setText(m_paletteOptions[m_paletteIndex].label);
        }
        applyPaletteFromControls();
        m_dirty = true;
        PanelManager::instance().refresh();
      }
  );
}

std::optional<PaletteSource> WallpaperPanel::paletteSourceForSegment(std::size_t index) const {
  if (index >= m_paletteSourceOrder.size()) {
    return std::nullopt;
  }
  return m_paletteSourceOrder[index];
}

std::size_t WallpaperPanel::segmentForPaletteSource(PaletteSource source) const {
  for (std::size_t i = 0; i < m_paletteSourceOrder.size(); ++i) {
    if (m_paletteSourceOrder[i] == source) {
      return i;
    }
  }
  return 0;
}

const WallpaperFavorite* WallpaperPanel::themeFavorite() const {
  if (m_config == nullptr) {
    return nullptr;
  }
  const auto* active = m_config->wallpaperFavorite(m_config->getPaletteWallpaperPath());
  if (!hasVisibleSelection() || m_visibleEntries[m_selectedVisibleIndex].isDir) {
    return active;
  }
  // Browsing or starring another image must not send edits to hidden global defaults.
  const auto* selected = m_config->wallpaperFavorite(selectedEntryPath());
  return wallpaper::hasSavedTheme(active) && !wallpaper::hasSavedTheme(selected) ? active : selected;
}

WallpaperFavorite WallpaperPanel::themeSettingsFor(const WallpaperFavorite* favorite) const {
  return wallpaperFavoriteFromTheme(
      favorite != nullptr ? m_config->themeForWallpaper(favorite->path) : m_config->config().theme
  );
}

void WallpaperPanel::setRememberTheme(bool remember) {
  const auto* favorite = themeFavorite();
  if (favorite == nullptr) {
    return;
  }
  if (remember) {
    m_config->setWallpaperFavorite(favorite->path, themeSettingsFor(favorite));
  } else {
    m_config->setWallpaperFavorite(favorite->path);
  }
  if (m_favoritesChanged) {
    m_favoritesChanged();
  }
  rebindGrid();
  syncThemeControls();
  PanelManager::instance().refresh();
}

void WallpaperPanel::saveFavoriteTheme(const WallpaperFavorite& preset) {
  m_config->setWallpaperFavorite(preset.path, preset);
  if (m_favoritesChanged) {
    m_favoritesChanged();
  }
  // Editing the active preset must leave the other monitors' wallpapers alone.
  if (preset.path == FileUtils::normalizeWallpaperPath(m_config->getPaletteWallpaperPath())) {
    rebindGrid();
    syncThemeControls();
  } else {
    applyWallpaperPath(preset.path);
  }
}

void WallpaperPanel::applyThemeMode(ThemeMode mode) {
  const auto* favorite = themeFavorite();
  if (wallpaper::hasSavedTheme(favorite)) {
    WallpaperFavorite preset = *favorite;
    preset.themeMode = mode;
    saveFavoriteTheme(preset);
  } else {
    m_config->setThemeMode(mode);
  }
}

void WallpaperPanel::applyPaletteFromControls() {
  if (m_paletteSourceSegmented == nullptr || m_paletteIndex >= m_paletteOptions.size()) {
    return;
  }
  const auto source = paletteSourceForSegment(m_paletteSourceSegmented->selectedIndex());
  if (!source.has_value()) {
    return;
  }
  const auto& value = m_paletteOptions[m_paletteIndex].value;
  const auto* favorite = themeFavorite();
  if (!wallpaper::hasSavedTheme(favorite)) {
    (void)m_config->setThemeColorScheme(*source, value);
    return;
  }
  WallpaperFavorite preset;
  preset.path = favorite->path;
  preset.themeMode = favorite->themeMode;
  preset.paletteSource = source;
  switch (*source) {
  case PaletteSource::Builtin:
    preset.builtinPalette = value;
    break;
  case PaletteSource::Wallpaper:
    preset.wallpaperScheme = value;
    break;
  case PaletteSource::Community:
    preset.communityPalette = value;
    break;
  case PaletteSource::Custom:
    preset.customPalette = value;
    break;
  }
  saveFavoriteTheme(preset);
}

void WallpaperPanel::syncThemeControls() {
  m_themeRefreshPending = false;
  if (m_themeModeSegmented == nullptr || m_config == nullptr) {
    return;
  }

  const auto* favorite = themeFavorite();
  const bool remember = wallpaper::hasSavedTheme(favorite);
  m_themeScope->setText(i18n::tr(remember ? "wallpaper.panel.editing-favorite" : "wallpaper.panel.editing-global"));
  m_rememberThemeLabel->setVisible(favorite != nullptr);
  m_rememberThemeToggle->setVisible(favorite != nullptr);
  m_rememberThemeToggle->setCheckedImmediate(remember);
  if (favorite != nullptr) {
    m_rememberThemeLabel->setText(
        i18n::tr("wallpaper.panel.remember-theme", "name", wallpaper::displayName(favorite->path))
    );
  }
  const WallpaperFavorite themeSettings = themeSettingsFor(favorite);

  m_syncingThemeControls = true;

  // A favorite without a stored mode keeps the global mode, so show that.
  m_themeModeSegmented->setSelectedIndex(
      themeModeSegmentIndex(themeSettings.themeMode.value_or(m_config->config().theme.mode))
  );

  if (m_paletteSourceSegmented != nullptr) {
    const std::size_t sourceIndex =
        themeSettings.paletteSource.has_value() ? segmentForPaletteSource(*themeSettings.paletteSource) : 0;
    m_paletteSourceSegmented->setSelectedIndex(sourceIndex);
  }

  rebuildPalettePicker(&themeSettings);
  m_syncingThemeControls = false;
}

void WallpaperPanel::refreshScan() {
  const auto dir = activeDirectoryForSelection();
  if (dir.empty() || m_scanner == nullptr) {
    m_scanPending = false;
    return;
  }
  // requestScan() returns false when a worker scan was queued; the entries
  // arrive later via onScanComplete(). A cached/fresh dir returns true.
  m_scanPending = !m_scanner->requestScan(dir, m_flatten);
}

void WallpaperPanel::refreshVisibleEntries() {
  refreshScan();
  applyFilter();
  syncLoadingState();
}

void WallpaperPanel::onScanComplete() {
  // The scanner outlives the panel's UI; ignore late results after teardown.
  if (m_rootLayout == nullptr) {
    return;
  }
  const auto dir = activeDirectoryForSelection();
  m_scanPending = !dir.empty() && m_scanner != nullptr && m_scanner->scanning(dir, m_flatten);

  const auto selected = selectedEntryPath();
  applyFilter();
  restoreSelection(selected);
  rebindGrid();
  syncBrowseChrome();
  syncLoadingState();
  m_dirty = true;
  PanelManager::instance().refresh();
}

void WallpaperPanel::syncLoadingState() {
  const bool loading = m_scanPending;
  if (m_loadingBox != nullptr) {
    m_loadingBox->setVisible(loading);
  }
  if (m_grid != nullptr) {
    m_grid->setVisible(!loading);
  }
  if (m_spinner != nullptr) {
    if (loading) {
      m_spinner->start();
    } else {
      m_spinner->stop();
    }
  }
}

void WallpaperPanel::applyFilter() {
  m_visibleEntries.clear();
  std::unordered_set<std::string> favoritePaths;
  const auto dir = activeDirectoryForSelection();
  const auto rootDir = rootDirectoryForSelection();
  appendFilteredFavoriteEntries(m_visibleEntries, favoritePaths, dir, rootDir);
  m_pinnedFavoriteCount = m_visibleEntries.size();

  const WallpaperScanResult* result =
      (dir.empty() || m_scanner == nullptr) ? nullptr : m_scanner->cached(dir, m_flatten);
  if (result != nullptr) {
    const std::string needle = StringUtils::toLower(m_filterQuery);
    const bool filterActive = !needle.empty();
    m_visibleEntries.reserve(m_visibleEntries.size() + result->entries.size());
    for (const auto& entry : result->entries) {
      if (!entry.isDir) {
        const std::string normalized = FileUtils::normalizeWallpaperPath(entry.absPath.string());
        if (favoritePaths.contains(normalized)) {
          continue;
        }
      }
      if (filterActive && !StringUtils::toLower(entry.name).contains(needle)) {
        continue;
      }
      m_visibleEntries.push_back(entry);
    }
  }

  sortVisibleEntries();
  if (m_selectedVisibleIndex >= m_visibleEntries.size()) {
    resetSelection();
  }
}

void WallpaperPanel::rebindGrid(bool resetScroll) {
  if (m_grid == nullptr) {
    return;
  }
  if (m_adapter != nullptr) {
    m_adapter->setMonitorConnector(selectedMonitorConnector());
    m_adapter->setCurrentWallpaperPath(currentWallpaperPathForSelection());
  }
  m_grid->notifyDataChanged();
  if (resetScroll || m_visibleEntries.empty()) {
    m_grid->scrollView().setScrollOffset(0.0F);
  }
  // The grid's highlight is only the keyboard cursor; hiding it must not clear the logical selection.
  m_syncingGridSelectionVisual = true;
  if (m_visibleEntries.empty() || !hasVisibleSelection() || !m_gridKeyboardActive) {
    m_grid->setSelectedIndex(std::nullopt);
  } else {
    m_grid->setSelectedIndex(m_selectedVisibleIndex);
  }
  m_syncingGridSelectionVisual = false;
}

void WallpaperPanel::resetSelection() { m_selectedVisibleIndex = kNoVisibleSelection; }

bool WallpaperPanel::hasVisibleSelection() const { return m_selectedVisibleIndex < m_visibleEntries.size(); }

std::string WallpaperPanel::selectedEntryPath() const {
  return hasVisibleSelection() ? m_visibleEntries[m_selectedVisibleIndex].absPath.string() : std::string{};
}

void WallpaperPanel::restoreSelection(std::string_view path) {
  resetSelection();
  if (path.empty()) {
    return;
  }
  const auto selected =
      std::ranges::find(m_visibleEntries, FileUtils::normalizeWallpaperPath(path), [](const auto& entry) {
        return FileUtils::normalizeWallpaperPath(entry.absPath.string());
      });
  if (selected != m_visibleEntries.end()) {
    m_selectedVisibleIndex = static_cast<std::size_t>(selected - m_visibleEntries.begin());
  }
}

void WallpaperPanel::toggleFavoriteForPath(const std::string& path) {
  if (m_config == nullptr || path.empty()) {
    return;
  }

  // Pinning can put a different tile under the pointer while the old star hint is pending.
  TooltipManager::instance().forceDestroy();
  if (m_config->isWallpaperFavorite(path)) {
    m_config->removeWallpaperFavorite(path);
  } else {
    m_config->setWallpaperFavorite(path);
  }

  if (m_favoritesChanged) {
    m_favoritesChanged();
  }
  refreshVisibleEntries();
  // Pinning moves the tile. The theme controls must still target the wallpaper just starred.
  restoreSelection(path);
  rebindGrid();
  syncBrowseChrome();
  m_dirty = true;
  PanelManager::instance().refresh();
}

void WallpaperPanel::applyWallpaperPath(const std::string& path) {
  if (m_config == nullptr || m_selectedMonitorIndex >= m_monitorChoices.size()) {
    return;
  }

  const auto& choice = m_monitorChoices[m_selectedMonitorIndex];
  const std::optional<std::string> connector =
      choice.connector.empty() ? std::optional<std::string>{} : std::optional<std::string>{choice.connector};

  if (!path.empty() && !path.starts_with("color:")) {
    wallpaper::setThemeSyncBinding(*m_config, connector, browseThemeMode(), path, allMonitorConnectors());
  }

  m_config->setWallpaperPath(connector, path, allMonitorConnectors());
  rebindGrid();
  syncBrowseChrome();
}

std::optional<std::string> WallpaperPanel::selectedMonitorConnector() const {
  if (m_selectedMonitorIndex >= m_monitorChoices.size()) {
    return std::nullopt;
  }
  const auto& choice = m_monitorChoices[m_selectedMonitorIndex];
  if (choice.connector.empty()) {
    return std::nullopt;
  }
  return choice.connector;
}

void WallpaperPanel::refreshBrowseDirectory() {
  m_navStack.clear();
  refreshVisibleEntries();
  resetSelection();
  rebindGrid();
  syncBackButton();
  syncBrowseChrome();
}

void WallpaperPanel::selectVisibleIndex(std::size_t index) {
  if (m_visibleEntries.empty() || index >= m_visibleEntries.size()) {
    return;
  }

  m_selectedVisibleIndex = index;
  if (m_grid != nullptr) {
    if (m_grid->focusArea() != nullptr && m_grid->focusArea()->focused()) {
      m_gridKeyboardActive = true;
    }
    m_grid->setSelectedIndex(index);
    m_grid->scrollToIndex(index);
  }
  syncThemeControls();

  m_dirty = true;
  PanelManager::instance().refresh();
}

void WallpaperPanel::activateSelectedEntry() {
  if (!hasVisibleSelection()) {
    return;
  }

  const auto& entry = m_visibleEntries[m_selectedVisibleIndex];
  if (entry.isDir) {
    navigateInto(entry.absPath);
  } else {
    applyWallpaperFromEntry(entry);
  }
}

bool WallpaperPanel::handleKeyEvent(std::uint32_t sym, std::uint32_t modifiers) {
  if (m_visibleEntries.empty()) {
    return false;
  }

  // Approximate column count from current grid layout. VirtualGridView does
  // not expose its column count directly, so we recompute from viewport width.
  std::size_t columns = 1;
  if (m_grid != nullptr) {
    const float viewportW = m_grid->scrollView().contentViewportWidth();
    const float cellW = kMinTileWidth * contentScale();
    const float gap = Style::spaceMd * contentScale();
    if (cellW > 0.0F) {
      columns = std::max<std::size_t>(1, static_cast<std::size_t>((viewportW + gap) / (cellW + gap)));
    }
  }

  if (KeybindMatcher::matches(KeybindAction::Left, sym, modifiers)) {
    if (!hasVisibleSelection()) {
      return true;
    }
    if (m_selectedVisibleIndex > 0) {
      selectVisibleIndex(m_selectedVisibleIndex - 1);
    }
    return true;
  }

  if (KeybindMatcher::matches(KeybindAction::Right, sym, modifiers)) {
    if (!hasVisibleSelection()) {
      selectVisibleIndex(0);
    } else if (m_selectedVisibleIndex + 1 < m_visibleEntries.size()) {
      selectVisibleIndex(m_selectedVisibleIndex + 1);
    }
    return true;
  }

  if (KeybindMatcher::matches(KeybindAction::Up, sym, modifiers)) {
    if (!hasVisibleSelection()) {
      selectVisibleIndex(0);
    } else if (m_selectedVisibleIndex >= columns) {
      selectVisibleIndex(m_selectedVisibleIndex - columns);
    }
    return true;
  }

  if (KeybindMatcher::matches(KeybindAction::Down, sym, modifiers)) {
    if (!hasVisibleSelection()) {
      selectVisibleIndex(0);
    } else {
      const std::size_t nextIndex = m_selectedVisibleIndex + columns;
      if (nextIndex < m_visibleEntries.size()) {
        selectVisibleIndex(nextIndex);
      }
    }
    return true;
  }

  if (KeybindMatcher::matches(KeybindAction::Validate, sym, modifiers)) {
    activateSelectedEntry();
    return true;
  }

  return false;
}

void WallpaperPanel::syncBackButton() {
  uiAssertNotRendering("WallpaperPanel::syncBackButton");
  if (m_backButton == nullptr) {
    return;
  }
  const bool canNavigateUp = !m_navStack.empty();
  m_backButton->setEnabled(canNavigateUp);
  m_backButton->setVisible(canNavigateUp);
}

void WallpaperPanel::navigateInto(const std::filesystem::path& dir) {
  m_navStack.push_back(dir);
  refreshVisibleEntries();
  resetSelection();
  rebindGrid(true);
  syncBackButton();
  syncBrowseChrome();
  m_dirty = true;
  PanelManager::instance().refresh();
}

void WallpaperPanel::navigateUp() {
  if (m_navStack.empty()) {
    return;
  }
  m_navStack.pop_back();
  refreshVisibleEntries();
  resetSelection();
  rebindGrid(true);
  syncBackButton();
  syncBrowseChrome();
  m_dirty = true;
  PanelManager::instance().refresh();
}

WallpaperPanel::SortMode WallpaperPanel::sortModeFromState(std::string_view value) {
  if (value == "name_desc") {
    return SortMode::NameDesc;
  }
  if (value == "date_asc") {
    return SortMode::DateAsc;
  }
  if (value == "date_desc") {
    return SortMode::DateDesc;
  }
  if (value == "random") {
    return SortMode::Random;
  }
  return SortMode::NameAsc;
}

std::string_view WallpaperPanel::sortModeStateValue(SortMode mode) {
  switch (mode) {
  case SortMode::NameDesc:
    return "name_desc";
  case SortMode::DateAsc:
    return "date_asc";
  case SortMode::DateDesc:
    return "date_desc";
  case SortMode::Random:
    return "random";
  case SortMode::NameAsc:
  default:
    return "name_asc";
  }
}

std::string_view WallpaperPanel::sortModeGlyph(SortMode mode) {
  switch (mode) {
  case SortMode::NameDesc:
    return "sort-z-a";
  case SortMode::DateAsc:
    return "sort-ascending-2";
  case SortMode::DateDesc:
    return "sort-descending-2";
  case SortMode::Random:
    return "arrows-random";
  case SortMode::NameAsc:
  default:
    return "sort-a-z";
  }
}

const char* WallpaperPanel::sortModeTooltipKey(SortMode mode) {
  switch (mode) {
  case SortMode::NameDesc:
    return "wallpaper.panel.sort-name-desc";
  case SortMode::DateAsc:
    return "wallpaper.panel.sort-date-asc";
  case SortMode::DateDesc:
    return "wallpaper.panel.sort-date-desc";
  case SortMode::Random:
    return "wallpaper.panel.sort-random";
  case SortMode::NameAsc:
  default:
    return "wallpaper.panel.sort-name-asc";
  }
}

void WallpaperPanel::syncSortButtonGlyph() {
  if (m_sortButton == nullptr) {
    return;
  }
  m_sortButton->setGlyph(sortModeGlyph(m_sortMode));
  m_sortButton->setTooltip(i18n::tr(sortModeTooltipKey(m_sortMode)));

  if (!m_sortButton->hovered()) {
    return;
  }
  InputArea* area = m_sortButton->inputArea();
  if (area == nullptr || !area->hasTooltip()) {
    return;
  }
  const auto parentCtx = PanelManager::instance().fallbackPopupParentContext();
  if (!parentCtx.has_value() || parentCtx->output == nullptr || m_wayland == nullptr) {
    return;
  }
  zwlr_layer_surface_v1* layerSurface = m_wayland->extension<LayerShell>().layerSurfaceFor(parentCtx->surface);
  if (layerSurface == nullptr) {
    return;
  }
  TooltipManager::instance().onHoverChange(area, layerSurface, parentCtx->output);
}

void WallpaperPanel::cycleSortMode() {
  SortMode next = SortMode::NameAsc;
  switch (m_sortMode) {
  case SortMode::NameAsc:
    next = SortMode::NameDesc;
    break;
  case SortMode::NameDesc:
    next = SortMode::DateAsc;
    break;
  case SortMode::DateAsc:
    next = SortMode::DateDesc;
    break;
  case SortMode::DateDesc:
    next = SortMode::Random;
    break;
  case SortMode::Random:
    next = SortMode::NameAsc;
    break;
  }
  setSortMode(next);
}

void WallpaperPanel::setSortMode(SortMode mode) {
  if (m_sortMode == mode) {
    return;
  }
  m_sortMode = mode;
  if (mode == SortMode::Random) {
    reseedRandomSort();
  }
  if (m_config != nullptr) {
    m_config->setStateString("wallpaper_panel", "sort", sortModeStateValue(mode));
  }
  syncSortButtonGlyph();
  const auto selected = selectedEntryPath();
  sortVisibleEntries();
  restoreSelection(selected);
  rebindGrid();
  m_dirty = true;
  PanelManager::instance().refresh();
}

void WallpaperPanel::reseedRandomSort() {
  m_randomSeed = std::uniform_int_distribution<std::uint64_t>{}(Random::rng());
}

void WallpaperPanel::sortVisibleEntries() {
  if (m_visibleEntries.empty()) {
    return;
  }

  const auto compareEntries = [this](const WallpaperEntry& a, const WallpaperEntry& b) {
    switch (m_sortMode) {
    case SortMode::NameDesc: {
      const int order = caseInsensitiveNameOrder(a.name, b.name);
      return order > 0;
    }
    case SortMode::DateAsc: {
      const auto aTime = entryModifiedTime(a);
      const auto bTime = entryModifiedTime(b);
      if (aTime.has_value() && bTime.has_value()) {
        if (*aTime != *bTime) {
          return *aTime < *bTime;
        }
      } else if (aTime.has_value() != bTime.has_value()) {
        return !aTime.has_value();
      }
      return caseInsensitiveNameOrder(a.name, b.name) < 0;
    }
    case SortMode::DateDesc: {
      const auto aTime = entryModifiedTime(a);
      const auto bTime = entryModifiedTime(b);
      if (aTime.has_value() && bTime.has_value()) {
        if (*aTime != *bTime) {
          return *aTime > *bTime;
        }
      } else if (aTime.has_value() != bTime.has_value()) {
        return aTime.has_value();
      }
      return caseInsensitiveNameOrder(a.name, b.name) < 0;
    }
    case SortMode::Random: {
      const std::uint64_t aKey = randomOrderKey(a, m_randomSeed);
      const std::uint64_t bKey = randomOrderKey(b, m_randomSeed);
      if (aKey != bKey) {
        return aKey < bKey;
      }
      return caseInsensitiveNameOrder(a.name, b.name) < 0;
    }
    case SortMode::NameAsc:
    default: {
      const int order = caseInsensitiveNameOrder(a.name, b.name);
      return order < 0;
    }
    }
  };

  const auto sortRange = [&](const std::size_t beginIndex, const std::size_t endIndex, const bool foldersFirst) {
    if (beginIndex >= endIndex || beginIndex >= m_visibleEntries.size()) {
      return;
    }
    const std::size_t end = std::min(endIndex, m_visibleEntries.size());
    const auto begin = m_visibleEntries.begin() + static_cast<std::ptrdiff_t>(beginIndex);
    const auto endIt = m_visibleEntries.begin() + static_cast<std::ptrdiff_t>(end);
    if (foldersFirst) {
      const auto folderEnd = std::partition(begin, endIt, [](const WallpaperEntry& entry) { return entry.isDir; });
      std::sort(begin, folderEnd, compareEntries);
      std::sort(folderEnd, endIt, compareEntries);
    } else {
      std::sort(begin, endIt, compareEntries);
    }
  };

  sortRange(0, m_pinnedFavoriteCount, false);
  sortRange(m_pinnedFavoriteCount, m_visibleEntries.size(), !m_flatten);
}

void WallpaperPanel::applyWallpaperFromEntry(const WallpaperEntry& entry) {
  if (entry.isDir) {
    return;
  }

  const std::string path = entry.absPath.string();
  applyWallpaperPath(path);
  kLog.info(
      "applied wallpaper {} to {}", path,
      m_selectedMonitorIndex == 0 ? "ALL" : m_monitorChoices[m_selectedMonitorIndex].connector
  );
}

void WallpaperPanel::applyColorWallpaper() {
  if (m_config == nullptr || m_selectedMonitorIndex >= m_monitorChoices.size()) {
    return;
  }

  ColorPickerDialogOptions options;
  options.title = i18n::tr("wallpaper.panel.color-title");
  if (auto color = selectedFillColor()) {
    options.initialColor = *color;
  } else if (auto last = ColorPickerDialog::lastResult()) {
    options.initialColor = *last;
  }

  (void)ColorPickerDialog::open(std::move(options), [this](std::optional<Color> result) {
    if (!result.has_value() || m_config == nullptr) {
      return;
    }

    Color rgb = *result;
    rgb.a = 1.0F;
    applyWallpaperPath(colorWallpaperPath(rgb));
    kLog.info("applied color wallpaper {}", colorWallpaperPath(rgb));
  });
}
