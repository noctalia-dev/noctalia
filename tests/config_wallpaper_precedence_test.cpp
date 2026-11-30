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
      out << "[wallpaper]\nenabled = true\n\n[wallpaper.default]\npath = \"/tmp/from-config.png\"\n";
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

  // A favorite starred without a preset must not touch the global theme mode when applied;
  // one with an explicit theme_mode must restore it.
  void checkFavoriteThemeModeOverride() {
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
      out << "[theme]\nmode = \"dark\"\n\n"
             "[[wallpaper.favorite]]\npath = \"/tmp/explicit.png\"\ntheme_mode = \"light\"\n";
    }
    ConfigService config;
    TEST_CHECK(config.config().theme.mode == ThemeMode::Dark);

    config.addWallpaperFavorite("/tmp/bookmark.png");
    config.forceReload();
    const WallpaperFavorite* bookmark = config.wallpaperFavorite("/tmp/bookmark.png");
    TEST_CHECK(bookmark != nullptr && !bookmark->themeMode.has_value());

    config.applyWallpaperSelection(std::nullopt, "/tmp/bookmark.png", bookmark, {});
    TEST_CHECK(config.config().theme.mode == ThemeMode::Dark);

    config.applyWallpaperSelection(
        std::nullopt, "/tmp/explicit.png", config.wallpaperFavorite("/tmp/explicit.png"), {}
    );
    TEST_CHECK(config.config().theme.mode == ThemeMode::Light);

    ::unsetenv("NOCTALIA_CONFIG_HOME");
    ::unsetenv("NOCTALIA_STATE_HOME");
    ::unsetenv("NOCTALIA_DATA_HOME");
    std::filesystem::remove_all(root);
  }

  // Temp config/state/data roots wired through the NOCTALIA_*_HOME env vars.
  struct TestRoot {
    std::filesystem::path root;

    explicit TestRoot(const std::string& name, std::string_view configToml = {})
        : root(std::filesystem::temp_directory_path() / (name + std::to_string(::getpid()))) {
      std::filesystem::remove_all(root);
      std::filesystem::create_directories(root / "config" / "noctalia");
      std::filesystem::create_directories(root / "state" / "noctalia");
      std::filesystem::create_directories(root / "data");
      ::setenv("NOCTALIA_CONFIG_HOME", (root / "config").c_str(), 1);
      ::setenv("NOCTALIA_STATE_HOME", (root / "state").c_str(), 1);
      ::setenv("NOCTALIA_DATA_HOME", (root / "data").c_str(), 1);
      if (!configToml.empty()) {
        std::ofstream out(root / "config" / "noctalia" / "config.toml", std::ios::trunc);
        out << configToml;
      }
    }

    ~TestRoot() {
      ::unsetenv("NOCTALIA_CONFIG_HOME");
      ::unsetenv("NOCTALIA_STATE_HOME");
      ::unsetenv("NOCTALIA_DATA_HOME");
      std::error_code ec;
      std::filesystem::permissions(
          root / "state" / "noctalia", std::filesystem::perms::owner_all, std::filesystem::perm_options::replace, ec
      );
      std::filesystem::remove_all(root, ec);
    }
  };

  // The lock screen inherits each output's own desktop wallpaper until an override is set, and the
  // override applies to every output and survives a reload.
  void checkLockscreenWallpaperResolution() {
    TestRoot env("noctalia-lockscreen-wallpaper-resolve-");
    ConfigService config;
    config.setWallpaperPath(std::nullopt, "/tmp/default.png");
    config.setWallpaperPath("DP-1", "/tmp/dp1.png");

    TEST_CHECK(config.getLockscreenWallpaperPath("DP-1") == "/tmp/dp1.png");
    TEST_CHECK(config.getLockscreenWallpaperPath("DP-2") == "/tmp/default.png");
    TEST_CHECK(config.getLockscreenWallpaperPath("") == "/tmp/default.png");

    TEST_CHECK(config.setLockscreenWallpaperPath("/tmp/lock.png"));
    TEST_CHECK(config.getLockscreenWallpaperPath("DP-1") == "/tmp/lock.png");
    TEST_CHECK(config.getLockscreenWallpaperPath("DP-2") == "/tmp/lock.png");

    config.forceReload();
    TEST_CHECK(config.getLockscreenWallpaperPath("DP-1") == "/tmp/lock.png");
  }

  // Clearing removes the override and falls back to config.toml, else the desktop wallpaper.
  // Clearing again succeeds as a no-op.
  void checkLockscreenWallpaperClear() {
    {
      TestRoot env("noctalia-lockscreen-wallpaper-clear-");
      ConfigService config;
      config.setWallpaperPath(std::nullopt, "/tmp/default.png");
      TEST_CHECK(config.setLockscreenWallpaperPath("/tmp/lock.png"));
      TEST_CHECK(config.clearLockscreenWallpaperPath());
      TEST_CHECK(config.getLockscreenWallpaperPath("") == "/tmp/default.png");
      TEST_CHECK(config.clearLockscreenWallpaperPath());
    }
    {
      TestRoot env("noctalia-lockscreen-wallpaper-config-", "[lockscreen]\nwallpaper = \"/tmp/from-config.png\"\n");
      ConfigService config;
      config.setWallpaperPath(std::nullopt, "/tmp/default.png");
      TEST_CHECK(config.getLockscreenWallpaperPath("") == "/tmp/from-config.png");
      TEST_CHECK(config.setLockscreenWallpaperPath("/tmp/lock.png"));
      TEST_CHECK(config.getLockscreenWallpaperPath("") == "/tmp/lock.png");
      TEST_CHECK(config.clearLockscreenWallpaperPath());
      TEST_CHECK(config.getLockscreenWallpaperPath("") == "/tmp/from-config.png");
    }
  }

  // A failed settings write is reported and leaves the effective wallpaper unchanged.
  void checkLockscreenWallpaperSaveFailure() {
    if (::geteuid() == 0) {
      return;
    }
    TestRoot env("noctalia-lockscreen-wallpaper-readonly-");
    ConfigService config;
    config.setWallpaperPath(std::nullopt, "/tmp/default.png");
    TEST_CHECK(config.setLockscreenWallpaperPath("/tmp/lock.png"));

    std::filesystem::permissions(
        env.root / "state" / "noctalia", std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec,
        std::filesystem::perm_options::replace
    );
    TEST_CHECK(!config.setLockscreenWallpaperPath("/tmp/other.png"));
    TEST_CHECK(!config.clearLockscreenWallpaperPath());
    TEST_CHECK(config.getLockscreenWallpaperPath("") == "/tmp/lock.png");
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
      config.addWallpaperFavorite("/tmp/starred.png");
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
  checkFavoriteThemeModeOverride();
  checkLockscreenWallpaperResolution();
  checkLockscreenWallpaperClear();
  checkLockscreenWallpaperSaveFailure();
  checkFavoriteKeepsConfiguredPathOnSave();

  return 0;
}
