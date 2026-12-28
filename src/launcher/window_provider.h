#pragma once

#include "launcher/launcher_provider.h"

#include <optional>
#include <string>

class CompositorPlatform;

// Lists currently open windows reported by the compositor and lets the user
// fuzzy-search them by title, app id or workspace and focus one. Activating a result
// asks the compositor to focus the window, switching workspace if needed.
class WindowProvider : public LauncherProvider {
public:
  explicit WindowProvider(CompositorPlatform* platform);

  std::string_view defaultPrefix() const override { return "win"; }
  std::string_view id() const override { return "Windows"; }
  std::string displayName() const override;
  std::string_view defaultGlyphName() const override { return "app-window"; }
  bool supportsGrid() const override { return false; }

  void onLauncherOpened() override;
  void reset() override { m_focusedId.reset(); }
  std::vector<LauncherResult> query(std::string_view text) const override;

  bool activate(const LauncherResult& result) override;

private:
  CompositorPlatform* m_platform = nullptr;
  std::optional<std::string> m_focusedId;
};
