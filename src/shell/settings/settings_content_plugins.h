#pragma once

#include "config/config_types.h"
#include "scripting/plugin_manager.h"

#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class Flex;
class Node;

namespace scripting {
  struct PluginManifest;
}

namespace settings {

  class SettingsControlFactory;

  // Data + actions for the Plugins settings section. Populated by SettingsWindow
  // from the PluginManager; the section is fully custom (no registry entries).
  struct SettingsPluginsContext {
    float scale = 1.0F;
    std::string_view selectedSection;
    // In page search query and empty means no filtering. Owned copy so the context
    // never views a string that a debounced rebuild could observe mid mutation.
    std::string searchQuery;
    std::function<void(std::string)> setSearchQuery;
    std::vector<scripting::PluginStatus> plugins;
    std::vector<PluginSourceConfig> sources;
    bool searchActive = false;
    Flex* pageTitleRow = nullptr;
    Flex* groupJumpRow = nullptr;
    std::function<void(const Node&)> scrollContentToTop;
    std::unordered_map<std::string, std::unordered_set<std::string>>& expandedGroupsByPage;
    bool expandAllGroups = false;
    bool pluginsLoading = false;

    std::function<void(std::string id, bool enable)> setEnabled;
    // True while a git-source plugin's runtime export runs in the background; the row
    // shows a spinner in place of the toggle until it lands.
    std::function<bool(const std::string& id)> isEnabling;
    std::function<void()> addSource;
    std::function<void(PluginSourceConfig source, bool enabled)> setSourceEnabled;
    std::function<void(PluginSourceConfig source)> editSource;
    std::function<void(std::string source)> updateSource;
    std::function<void()> refresh;
    std::function<void(const std::string&)> openBrowserUrl;

    // Background auto-update scope for git sources; drives the "auto-update plugins"
    // dropdown. setAutoUpdate persists the mode for all git sources.
    PluginAutoUpdateMode autoUpdateMode = PluginAutoUpdateMode::All;
    std::function<void(PluginAutoUpdateMode)> setAutoUpdate;
    // Update every enabled git source at once (the "update all" action).
    std::function<void()> updateAll;

    // Used to derive current toggle state while async discovery refreshes.
    const Config* config = nullptr;
    std::function<void(std::string id)> onConfigure;
    std::function<void(std::string id)> onRemove;
    std::function<void()> openStore;
    bool storeLoading = false;

    // Plugin id awaiting delete confirmation; its row shows an inline confirm panel.
    std::string pendingDeletePluginId;
    std::function<void(std::string id)> requestDeleteConfirm;
    std::function<void()> cancelDelete;
  };

  // Render the Plugins section into `content` when ctx.selectedSection == "plugins".
  void addSettingsPlugins(Flex& content, SettingsPluginsContext ctx);

  // True when the plugin exposes anything the settings editor can show.
  bool pluginHasSettings(const scripting::PluginManifest& manifest);

  void buildPluginSettingsEditor(
      Flex& body, const Config& cfg, SettingsControlFactory& factory, const std::string& pluginId,
      const scripting::PluginManifest& manifest, bool showAdvanced, float scale
  );

} // namespace settings
