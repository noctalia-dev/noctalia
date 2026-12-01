#pragma once

#include "launcher/launcher_provider.h"
#include "system/desktop_entry.h"

#include <cstdint>
#include <memory>
#include <vector>

class ConfigService;
class CompositorPlatform;
struct wl_surface;
struct wl_output;

class AppProvider : public LauncherProvider {
public:
  explicit AppProvider(ConfigService* config, CompositorPlatform* platform = nullptr);
  static std::string actionResultId(std::string_view desktopEntryPath, std::string_view desktopActionId);

  std::string_view defaultPrefix() const override { return ""; }
  bool allowCustomPrefix() const override { return false; }
  std::string_view id() const override { return "Applications"; }
  std::string displayName() const override;
  std::string_view defaultGlyphName() const override { return "app-window"; }
  bool supportsGrid() const override { return true; }
  bool trackUsage() const override { return true; }

  void initialize() override;

  std::vector<LauncherCategory> categories() const override;
  std::vector<LauncherResult> query(std::string_view text) const override;

  bool activate(const LauncherResult& result) override;
  bool activateFromSurface(const LauncherResult& result, wl_surface* surface, wl_output* output);

private:
  void refreshEntriesIfNeeded() const;

  ConfigService* m_config = nullptr;
  CompositorPlatform* m_platform = nullptr;
  // Shares the desktop-entry cache's snapshot instead of copying every entry.
  mutable std::shared_ptr<const std::vector<DesktopEntry>> m_entries =
      std::make_shared<const std::vector<DesktopEntry>>();
  mutable std::uint64_t m_entriesVersion = 0;
};
