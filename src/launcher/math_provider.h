#pragma once

#include "core/inotify/inotify.h"
#include "launcher/launcher_provider.h"

#include <filesystem>
#include <memory>
#include <optional>

class ClipboardService;
class ConfigService;
class HttpClient;
class Calculator;

class MathProvider : public LauncherProvider {
public:
  MathProvider(ClipboardService* clipboard, ConfigService* config, HttpClient* httpClient);
  ~MathProvider() override;

  std::string_view defaultPrefix() const override { return "calc"; }
  bool defaultIncludeInGlobalSearch() const override { return true; }
  std::string_view id() const override { return "Calculator"; }
  std::string displayName() const override;
  std::string_view defaultGlyphName() const override { return "calculator"; }
  bool supportsGrid() const override { return false; }
  bool supportsAutoPaste() const override { return true; }

  void initialize() override;
  void onLauncherOpened() override;
  void reset() override;

  std::vector<LauncherResult> query(std::string_view text) const override;
  std::vector<LauncherResult> queryPrefixed(std::string_view text) const override;

  bool activate(const LauncherResult& result) override;

private:
  std::vector<LauncherResult> evaluate(std::string_view text) const;

  // The Calculator, built on first use and freed when the launcher closes: its unit and currency definitions take
  // about 11 MB, which a session that is not calculating does not need. Building it takes about 30 ms.
  Calculator* calculator() const;

  // Replace m_calc with a fresh Calculator loaded with exchange rates and global + user
  // definitions, with unsafe functions disabled.
  void rebuildCalculator() const;

  // Start watching the user definitions directory if it exists. Returns whether a watch was added.
  bool watchDefinitionsDir();

  // Download fresh exchange rates over the async HTTP client, gated on
  // shell.launcher.fetch_exchange_rates and shell.offline_mode. Runs once per process.
  void refreshExchangeRates() const;

  ClipboardService* m_clipboard = nullptr;
  ConfigService* m_config = nullptr;
  HttpClient* m_httpClient = nullptr;
  mutable std::unique_ptr<Calculator> m_calc;
  mutable bool m_exchangeRatesRequested = false;
  std::filesystem::path m_definitionsDir;
  Inotify m_inotify;
  std::optional<int> m_definitionsWatcher;
};
