#include "config/config_service.h"
#include "config/config_types.h"
#include "core/files/resource_paths.h"
#include "tests/test_check.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <unistd.h>

namespace {

  void checkBundledWallpaperRemainsFallback() {
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("noctalia-wallpaper-fallback-" + std::to_string(::getpid()));
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "config" / "noctalia");
    std::filesystem::create_directories(root / "state" / "noctalia");
    std::filesystem::create_directories(root / "data");
    ::setenv("NOCTALIA_CONFIG_HOME", (root / "config").c_str(), 1);
    ::setenv("NOCTALIA_STATE_HOME", (root / "state").c_str(), 1);
    ::setenv("NOCTALIA_DATA_HOME", (root / "data").c_str(), 1);

    const auto bundled = paths::assetPath("noctalia-wallpaper.png").string();
    TEST_CHECK(std::filesystem::exists(bundled));
    {
      ConfigService config;
      TEST_CHECK(config.getWallpaperPath("DP-1") == bundled);
      TEST_CHECK(config.markSetupWizardCompleted());
      TEST_CHECK(config.getDefaultWallpaperPath() == bundled);
      TEST_CHECK(config.getPaletteWallpaperPath() == bundled);
      TEST_CHECK(config.getGreeterSyncWallpaperPath() == bundled);
      TEST_CHECK(!config.hasOverride({"wallpaper", "default", "path"}));
      TEST_CHECK(!config.hasOverride({"wallpaper", "last", "path"}));
      TEST_CHECK(config.setOverride({"accessibility", "ui_scale"}, 1.25));
    }
    {
      ConfigService config;
      TEST_CHECK(config.getWallpaperPath("DP-1") == bundled);
      {
        std::ofstream out(root / "config" / "noctalia" / "config.toml");
        out << "[wallpaper.default]\npath = \"/tmp/declared.png\"\n";
      }
      config.forceReload();
      TEST_CHECK(config.getWallpaperPath("DP-1") == "/tmp/declared.png");
      config.setWallpaperPath(std::nullopt, "/tmp/picked.png");
      config.forceReload();
      TEST_CHECK(config.getWallpaperPath("DP-1") == "/tmp/picked.png");
    }
    {
      ConfigService config;
      TEST_CHECK(config.getDefaultWallpaperPath() == "/tmp/picked.png");
    }
    ::unsetenv("NOCTALIA_CONFIG_HOME");
    ::unsetenv("NOCTALIA_STATE_HOME");
    ::unsetenv("NOCTALIA_DATA_HOME");
    std::filesystem::remove_all(root);
  }

  // Check that wallpaper setting from config.toml isn't dropped when state/settings.toml
  // is written for the first time.
  void checkConfigSurvivesFirstSidecarWrite() {
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("noctalia-wallpaper-config-file-" + std::to_string(::getpid()));
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "config" / "noctalia");
    std::filesystem::create_directories(root / "state" / "noctalia");
    std::filesystem::create_directories(root / "data");
    ::setenv("NOCTALIA_CONFIG_HOME", (root / "config").c_str(), 1);
    ::setenv("NOCTALIA_STATE_HOME", (root / "state").c_str(), 1);
    ::setenv("NOCTALIA_DATA_HOME", (root / "data").c_str(), 1);

    {
      std::ofstream out(root / "config" / "noctalia" / "config.toml", std::ios::trunc);
      out << "[wallpaper]\nenabled = true\n\n[wallpaper.default]\npath = \"/tmp/from-config.png\"\n"
             "[[wallpaper.favorite]]\npath = \"/tmp/from-config.png\"\ntheme_mode = \"light\"\n";
    }
    const auto sidecar = root / "state" / "noctalia" / "settings.toml";
    TEST_CHECK(!std::filesystem::exists(sidecar));

    ConfigService config;
    TEST_CHECK(config.getDefaultWallpaperPath() == "/tmp/from-config.png");
    TEST_CHECK(config.markSetupWizardCompleted());
    TEST_CHECK(!config.hasOverride({"wallpaper", "default", "path"}));

    TEST_CHECK(config.setOverride({"accessibility", "ui_scale"}, 1.25));
    TEST_CHECK(std::filesystem::exists(sidecar));

    TEST_CHECK(config.getDefaultWallpaperPath() == "/tmp/from-config.png");
    TEST_CHECK(config.activeTheme().mode == ThemeMode::Light);
    config.removeWallpaperFavorite("/tmp/from-config.png");
    config.forceReload();
    TEST_CHECK(config.wallpaperFavorites().empty());
    TEST_CHECK(config.activeTheme() == config.config().theme);

    ::unsetenv("NOCTALIA_CONFIG_HOME");
    ::unsetenv("NOCTALIA_STATE_HOME");
    ::unsetenv("NOCTALIA_DATA_HOME");
    std::filesystem::remove_all(root);
  }

  // State settings loads last, so it should outranks config.toml
  void checkSidecarPathOutranksConfigFilePath() {
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("noctalia-wallpaper-sidecar-" + std::to_string(::getpid()));
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "config" / "noctalia");
    std::filesystem::create_directories(root / "state" / "noctalia");
    std::filesystem::create_directories(root / "data");
    ::setenv("NOCTALIA_CONFIG_HOME", (root / "config").c_str(), 1);
    ::setenv("NOCTALIA_STATE_HOME", (root / "state").c_str(), 1);
    ::setenv("NOCTALIA_DATA_HOME", (root / "data").c_str(), 1);

    {
      std::ofstream out(root / "config" / "noctalia" / "config.toml", std::ios::trunc);
      out << "[wallpaper]\nenabled = true\n\n[wallpaper.default]\npath = \"/tmp/from-config.png\"\n";
    }
    ConfigService config;
    config.setWallpaperPath(std::nullopt, "/tmp/picked.png");
    TEST_CHECK(config.getDefaultWallpaperPath() == "/tmp/picked.png");

    config.forceReload();
    TEST_CHECK(config.getDefaultWallpaperPath() == "/tmp/picked.png");

    config.setWallpaperPath("DP-9", "/tmp/dp9.png");
    config.forceReload();
    TEST_CHECK(config.getWallpaperPath("DP-9") == "/tmp/dp9.png");
    TEST_CHECK(config.getWallpaperPath("DP-8") == "/tmp/picked.png");

    ::unsetenv("NOCTALIA_CONFIG_HOME");
    ::unsetenv("NOCTALIA_STATE_HOME");
    ::unsetenv("NOCTALIA_DATA_HOME");
    std::filesystem::remove_all(root);
  }

  // Path fields document that ~ and $VARS expand on read (see field.h
  // pathStringField). Regression guard: wallpaper.directory must expand $VARS.
  void checkDirectoryExpandsEnvVars() {
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("noctalia-wallpaper-envvar-" + std::to_string(::getpid()));
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "config" / "noctalia");
    std::filesystem::create_directories(root / "state" / "noctalia");
    std::filesystem::create_directories(root / "data");
    ::setenv("NOCTALIA_CONFIG_HOME", (root / "config").c_str(), 1);
    ::setenv("NOCTALIA_STATE_HOME", (root / "state").c_str(), 1);
    ::setenv("NOCTALIA_DATA_HOME", (root / "data").c_str(), 1);
    ::setenv("NOCTALIA_WP_TEST", "/tmp/wp-root", 1);

    {
      std::ofstream out(root / "config" / "noctalia" / "config.toml", std::ios::trunc);
      out << "[wallpaper]\nenabled = true\ndirectory = \"$NOCTALIA_WP_TEST/pics\"\n";
    }

    ConfigService config;
    TEST_CHECK(config.config().wallpaper.directory == "/tmp/wp-root/pics");

    ::unsetenv("NOCTALIA_WP_TEST");
    ::unsetenv("NOCTALIA_CONFIG_HOME");
    ::unsetenv("NOCTALIA_STATE_HOME");
    ::unsetenv("NOCTALIA_DATA_HOME");
    std::filesystem::remove_all(root);
  }

  void checkFavoriteThemeOverride() {
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("noctalia-wallpaper-favorite-" + std::to_string(::getpid()));
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "config" / "noctalia");
    std::filesystem::create_directories(root / "state" / "noctalia");
    std::filesystem::create_directories(root / "data");
    ::setenv("NOCTALIA_CONFIG_HOME", (root / "config").c_str(), 1);
    ::setenv("NOCTALIA_STATE_HOME", (root / "state").c_str(), 1);
    ::setenv("NOCTALIA_DATA_HOME", (root / "data").c_str(), 1);

    {
      std::ofstream out(root / "state" / "noctalia" / "settings.toml", std::ios::trunc);
      out << R"(
[theme]
mode = "dark"
source = "wallpaper"
wallpaper_scheme = "m3-content"

[[wallpaper.favorite]]
path = "/tmp/explicit.png"
theme_mode = "light"
palette_source = "builtin"
builtin_palette = "Nord"

[[wallpaper.favorite]]
path = "/tmp/generated.png"
palette_source = "wallpaper"
wallpaper_scheme = "faithful"
)";
    }
    {
      ConfigService config;
      const auto global = config.config().theme;
      config.setWallpaperFavorite("/tmp/bookmark.png");
      config.setWallpaperPath(std::nullopt, "/tmp/explicit.png", {"DP-1", "DP-2"});
      TEST_CHECK(config.activeTheme().mode == ThemeMode::Light);
      TEST_CHECK(config.activeTheme().source == PaletteSource::Builtin);
      TEST_CHECK(config.activeTheme().builtinPalette == "Nord");
      TEST_CHECK(config.config().theme == global);

      config.setWallpaperPath(std::nullopt, "/tmp/ordinary.png");
      TEST_CHECK(config.activeTheme() == global);
      config.setWallpaperPath(std::nullopt, "/tmp/explicit.png");
      config.setWallpaperPath(std::nullopt, "/tmp/bookmark.png");
      TEST_CHECK(config.activeTheme() == global);

      int changes = 0;
      config.setWallpaperChangeCallback([&] {
        ++changes;
        TEST_CHECK(config.activeTheme().mode == ThemeMode::Dark);
        TEST_CHECK(config.activeTheme().source == PaletteSource::Wallpaper);
        TEST_CHECK(config.activeTheme().wallpaperScheme == "faithful");
      });
      {
        ConfigService::WallpaperBatch batch(config);
        config.setWallpaperPath("DP-1", "/tmp/explicit.png");
        config.setWallpaperPath("DP-2", "/tmp/generated.png");
      }
      TEST_CHECK(changes == 1);
    }
    {
      ConfigService config;
      TEST_CHECK(config.activeTheme().wallpaperScheme == "faithful");
      TEST_CHECK(config.config().theme.wallpaperScheme == "m3-content");
      TEST_CHECK(config.config().theme.mode == ThemeMode::Dark);
      TEST_CHECK(!config.hasOverride({"theme", "builtin"}));

      // The active preset inherits live changes to fields it does not own.
      config.setThemeMode(ThemeMode::Light);
      TEST_CHECK(config.activeTheme().mode == ThemeMode::Light);
      TEST_CHECK(config.activeTheme().wallpaperScheme == "faithful");
      config.setWallpaperFavorite("/tmp/generated.png", WallpaperFavorite{.themeMode = ThemeMode::Auto});
      TEST_CHECK(config.activeTheme().mode == ThemeMode::Auto);
      TEST_CHECK(config.activeTheme().wallpaperScheme == "m3-content");
      config.removeWallpaperFavorite("/tmp/generated.png");
      TEST_CHECK(config.activeTheme() == config.config().theme);
      TEST_CHECK(config.activeTheme().mode == ThemeMode::Light);
    }

    ::unsetenv("NOCTALIA_CONFIG_HOME");
    ::unsetenv("NOCTALIA_STATE_HOME");
    ::unsetenv("NOCTALIA_DATA_HOME");
    std::filesystem::remove_all(root);
  }

  // Saving favorites from the panel must keep ~ and $VAR paths as written, while matching on the expanded path.
  void checkFavoriteKeepsConfiguredPathOnSave() {
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("noctalia-wallpaper-favorite-path-" + std::to_string(::getpid()));
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "config" / "noctalia");
    std::filesystem::create_directories(root / "state" / "noctalia");
    std::filesystem::create_directories(root / "data");
    ::setenv("NOCTALIA_CONFIG_HOME", (root / "config").c_str(), 1);
    ::setenv("NOCTALIA_STATE_HOME", (root / "state").c_str(), 1);
    ::setenv("NOCTALIA_DATA_HOME", (root / "data").c_str(), 1);
    ::setenv("NOCTALIA_WP_TEST", "/tmp/wp-root", 1);
    const char* home = std::getenv("HOME");
    TEST_CHECK(home != nullptr && home[0] == '/');

    const std::filesystem::path settings = root / "state" / "noctalia" / "settings.toml";
    {
      std::ofstream out(settings, std::ios::trunc);
      out << "[[wallpaper.favorite]]\npath = \"~/pics/tilde.png\"\n\n"
             "[[wallpaper.favorite]]\npath = \"$NOCTALIA_WP_TEST/env.png\"\n";
    }
    {
      ConfigService config;
      TEST_CHECK(config.isWallpaperFavorite(std::string(home) + "/pics/tilde.png"));
      TEST_CHECK(config.isWallpaperFavorite("/tmp/wp-root/env.png"));
      config.setWallpaperFavorite("/tmp/wp-root/env.png", WallpaperFavorite{.themeMode = ThemeMode::Light});
      config.setWallpaperFavorite("/tmp/starred.png");
    }

    const toml::table saved = toml::parse_file(settings.string());
    const auto* favorites = saved["wallpaper"]["favorite"].as_array();
    TEST_CHECK(favorites != nullptr && favorites->size() == 3);
    if (favorites != nullptr && favorites->size() == 3) {
      TEST_CHECK((*favorites)[0].as_table()->get("path")->value<std::string>() == "~/pics/tilde.png");
      TEST_CHECK((*favorites)[1].as_table()->get("path")->value<std::string>() == "$NOCTALIA_WP_TEST/env.png");
      TEST_CHECK((*favorites)[2].as_table()->get("path")->value<std::string>() == "/tmp/starred.png");
    }

    ::unsetenv("NOCTALIA_WP_TEST");
    ::unsetenv("NOCTALIA_CONFIG_HOME");
    ::unsetenv("NOCTALIA_STATE_HOME");
    ::unsetenv("NOCTALIA_DATA_HOME");
    std::filesystem::remove_all(root);
  }

} // namespace

int main(int argc, char** argv) {
  TEST_CHECK(argc == 2);
  ::setenv("NOCTALIA_APP_ASSETS_DIR", argv[1], 1);
  checkBundledWallpaperRemainsFallback();
  checkConfigSurvivesFirstSidecarWrite();
  checkSidecarPathOutranksConfigFilePath();
  checkDirectoryExpandsEnvVars();
  checkFavoriteThemeOverride();
  checkFavoriteKeepsConfiguredPathOnSave();

  return 0;
}
