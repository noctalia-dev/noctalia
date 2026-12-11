#include "launcher/app_provider.h"

#include "compositors/compositor_platform.h"
#include "config/config_service.h"
#include "core/log.h"
#include "i18n/i18n.h"
#include "launcher/fuzzy_match.h"
#include "launcher/launcher_provider.h"
#include "shell/panel/panel_manager.h"
#include "system/desktop_entry_launch.h"
#include "util/string_utils.h"

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace {

  constexpr Logger kLog("app-provider");
  constexpr std::size_t kMaxSearchResults = 50;
  constexpr std::string_view kDefaultAppIcon = "application-x-executable";
  constexpr double kNameMatchPriority = 3'000.0;
  constexpr double kLocalizedNameMatchPriority = 1'500.0;

  double scoreEntry(std::string_view pattern, const DesktopEntry& entry) {
    if (pattern.empty()) {
      return 0.0;
    }

    double nameScore = FuzzyMatch::score(pattern, entry.nameLower) * 5.0;
    if (FuzzyMatch::isMatch(nameScore) && entry.nameLower.starts_with(pattern)) {
      nameScore += 500.0;
    }
    // Unweighted (see the secondary-field block below for why): a long
    // GenericName subtitle is exactly the kind of field fzy's word-boundary
    // bonus can turn into a surprisingly high score for a short, unrelated
    // query - e.g. "asdf" against "Java, Kotlin, Groovy and Scala IDE from
    // JetBrains" scores high purely because a/s/d/f each happen to start a
    // word ("and", "Scala", "from"), not because the query means anything
    // about this app.
    const double genericScore = FuzzyMatch::score(pattern, entry.genericNameLower);

    // Keep the application name as the primary match field.
    if (FuzzyMatch::isMatch(nameScore)) {
      return nameScore + kNameMatchPriority;
    }

    double localizedNameScore = FuzzyMatch::noMatchScore;
    for (const std::string& name : entry.localizedNamesLower) {
      localizedNameScore = std::max(localizedNameScore, FuzzyMatch::score(pattern, name) * 5.0);
    }
    if (FuzzyMatch::isMatch(localizedNameScore)) {
      return localizedNameScore + kLocalizedNameMatchPriority;
    }

    auto scoreList = [&](std::string_view list, double weight) {
      double best = FuzzyMatch::noMatchScore;
      std::size_t start = 0;
      while (start < list.size()) {
        auto semi = list.find(';', start);
        auto word = (semi == std::string_view::npos) ? list.substr(start) : list.substr(start, semi - start);
        if (!word.empty()) {
          best = std::max(best, FuzzyMatch::score(pattern, word) * weight);
        }
        if (semi == std::string_view::npos) {
          break;
        }
        start = semi + 1;
      }
      return best;
    };

    // All unweighted, like genericScore above: keywords/categories/id/exec
    // are fallback identification fields, not the app's displayed identity.
    // A per-field weight here previously meant a match through any of them
    // was scored on a different scale than every other launcher provider's
    // raw fuzzy score for its own best-match field - a scale mismatch, not a
    // deliberate statement that these fields matter more than, say, an open
    // window's title or a browser tab's URL. Only an actual name match (above)
    // gets a structural boost, because it alone is the thing the user
    // recognizes and is plausibly typing.
    const double keywordScore = scoreList(entry.keywordsLower, 1.0);
    const double catScore = scoreList(entry.categoriesLower, 1.0);
    const double idScore = FuzzyMatch::score(pattern, entry.idLower);
    const double execScore = FuzzyMatch::score(pattern, entry.execLower);

    // Unlike localizedNamesLower above, these are translations unrelated to the
    // active language (see noctalia-dev/noctalia#5428) - still searchable (a
    // multilingual user may know an app's name in another language), but
    // deliberately unweighted and without a priority bonus, so a coincidental
    // subsequence match in one of a few dozen irrelevant translations can't
    // outrank a real match here or in another provider.
    double otherLocalizedNameScore = FuzzyMatch::noMatchScore;
    for (const std::string& name : entry.otherLocalizedNamesLower) {
      otherLocalizedNameScore = std::max(otherLocalizedNameScore, FuzzyMatch::score(pattern, name));
    }

    return std::max({nameScore, genericScore, keywordScore, catScore, idScore, execScore, otherLocalizedNameScore});
  }

  double scoreAction(std::string_view pattern, const DesktopAction& action) {
    if (pattern.empty()) {
      return 0.0;
    }

    double nameScore = FuzzyMatch::score(pattern, action.nameLower) * 5.0;
    if (FuzzyMatch::isMatch(nameScore) && action.nameLower.starts_with(pattern)) {
      nameScore += 500.0;
    }
    const double execScore = FuzzyMatch::score(pattern, action.execLower);

    return std::max(nameScore, execScore);
  }

  struct AppCategoryDef {
    std::string_view id;
    std::string_view glyph;
    std::string_view desktopTokens;
  };

  // Stable category ids (used for matching) paired with chip glyphs and freedesktop
  // Categories keys. Display labels are resolved from i18n via appCategoryLabel().
  constexpr std::array<AppCategoryDef, 9> kAppCategories = {{
      {"internet", "world", "Network"},
      {"multimedia", "player-play", "AudioVideo;Audio;Video"},
      {"development", "code", "Development"},
      {"games", "device-gamepad-2", "Game"},
      {"graphics", "photo", "Graphics"},
      {"office", "briefcase", "Office"},
      {"education", "school", "Education;Science"},
      {"system", "settings", "System"},
      {"utilities", "tool", "Utility;Settings"},
  }};

  template <typename Fn> void forEachSemicolonToken(std::string_view list, Fn&& fn) {
    std::size_t start = 0;
    while (start < list.size()) {
      const auto semi = list.find(';', start);
      const auto token = (semi == std::string_view::npos) ? list.substr(start) : list.substr(start, semi - start);
      if (!token.empty() && !fn(token)) {
        return;
      }
      if (semi == std::string_view::npos) {
        break;
      }
      start = semi + 1;
    }
  }

  const std::unordered_map<std::string_view, std::size_t>& desktopCategoryIndexByToken() {
    static const auto map = [] {
      std::unordered_map<std::string_view, std::size_t> result;
      for (std::size_t i = 0; i < kAppCategories.size(); ++i) {
        forEachSemicolonToken(kAppCategories[i].desktopTokens, [&](std::string_view token) {
          result.emplace(token, i);
          return true;
        });
      }
      return result;
    }();
    return map;
  }

  std::string appCategoryLabel(std::string_view id) {
    return i18n::tr("launcher.categories.applications." + std::string(id));
  }

  std::string originLabel(DesktopEntryOrigin origin) {
    switch (origin) {
    case DesktopEntryOrigin::User:
      return i18n::tr("launcher.origins.user");
    case DesktopEntryOrigin::System:
      return i18n::tr("launcher.origins.system");
    case DesktopEntryOrigin::Flatpak:
      return i18n::tr("launcher.origins.flatpak");
    case DesktopEntryOrigin::Snap:
      return i18n::tr("launcher.origins.snap");
    case DesktopEntryOrigin::Nix:
      return i18n::tr("launcher.origins.nix");
    case DesktopEntryOrigin::AppImage:
      return i18n::tr("launcher.origins.appimage");
    case DesktopEntryOrigin::Unknown:
      return {};
    }
    return {};
  }

  std::string_view originGlyph(DesktopEntryOrigin origin) {
    switch (origin) {
    case DesktopEntryOrigin::Flatpak:
    case DesktopEntryOrigin::Snap:
      return "package";
    case DesktopEntryOrigin::AppImage:
      return "settings-automation";
    case DesktopEntryOrigin::Unknown:
    case DesktopEntryOrigin::User:
    case DesktopEntryOrigin::System:
    case DesktopEntryOrigin::Nix:
      return {};
    }
    return {};
  }

  std::optional<std::size_t> primaryCategoryIndex(std::string_view categories) {
    const auto& indexByToken = desktopCategoryIndexByToken();
    std::optional<std::size_t> found;
    forEachSemicolonToken(categories, [&](std::string_view token) {
      if (const auto it = indexByToken.find(token); it != indexByToken.end()) {
        found = it->second;
        return false;
      }
      return true;
    });
    return found;
  }

} // namespace

AppProvider::AppProvider(ConfigService* config, CompositorPlatform* platform)
    : m_config(config), m_platform(platform) {}

std::string AppProvider::actionResultId(std::string_view desktopEntryPath, std::string_view desktopActionId) {
  constexpr std::string_view prefix = "desktop-action:";
  const std::string pathLength = std::to_string(desktopEntryPath.size());
  std::string result;
  result.reserve(prefix.size() + pathLength.size() + 2 + desktopEntryPath.size() + desktopActionId.size());
  result.append(prefix);
  result.append(pathLength);
  result.push_back(':');
  result.append(desktopEntryPath);
  result.push_back(':');
  result.append(desktopActionId);
  return result;
}

void AppProvider::initialize() { refreshEntriesIfNeeded(); }

std::string AppProvider::displayName() const { return i18n::tr("launcher.providers.applications.title"); }

std::vector<LauncherCategory> AppProvider::categories() const {
  refreshEntriesIfNeeded();

  std::array<bool, kAppCategories.size()> populated{};
  for (const auto& entry : *m_entries) {
    if (const auto index = primaryCategoryIndex(entry.categories)) {
      populated[*index] = true;
    }
  }

  std::vector<LauncherCategory> result;
  for (std::size_t i = 0; i < kAppCategories.size(); ++i) {
    if (!populated[i]) {
      continue;
    }
    result.push_back({appCategoryLabel(kAppCategories[i].id), std::string(kAppCategories[i].glyph)});
  }
  return result;
}

void AppProvider::refreshEntriesIfNeeded() const {
  const auto version = desktopEntriesVersion();
  if (version == m_entriesVersion) {
    return;
  }

  m_entries = desktopEntriesSnapshot();
  m_entriesVersion = version;
}

std::vector<LauncherResult> AppProvider::query(std::string_view text) const {
  refreshEntriesIfNeeded();
  const std::string normalizedText = StringUtils::toLower(text);
  const std::string_view pattern = normalizedText;

  auto buildResult = [&](const DesktopEntry& entry, double s) {
    LauncherResult result;
    result.id = entry.path;
    result.desktopEntryPath = entry.path;
    result.appIcon = true;
    result.title = entry.name;
    result.subtitle = entry.genericName.empty() ? entry.comment : entry.genericName;
    result.origin = originLabel(entry.origin);
    result.originGlyph = originGlyph(entry.origin);
    result.iconName = entry.icon.empty() ? std::string(kDefaultAppIcon) : entry.icon;
    result.glyphName = "app-window";
    if (const auto index = primaryCategoryIndex(entry.categories)) {
      result.category = appCategoryLabel(kAppCategories[*index].id);
    }
    result.score = s;
    return result;
  };

  auto buildActionResult = [&](const DesktopEntry& entry, const DesktopAction& action, double s) {
    LauncherResult result = buildResult(entry, s);
    result.id = actionResultId(entry.path, action.id);
    result.title = action.name;
    result.subtitle = entry.name;
    result.desktopActionId = action.id;
    return result;
  };

  std::vector<std::pair<double, std::pair<const DesktopEntry*, const DesktopAction*>>> scored;
  // Empty query: return all entries in alphabetical order (as stored)
  if (pattern.empty()) {
    std::vector<LauncherResult> results;
    results.reserve(m_entries->size());
    for (const auto& entry : *m_entries) {
      results.push_back(buildResult(entry, 0));
    }
    return results;
  }

  for (const auto& entry : *m_entries) {
    const double s = scoreEntry(pattern, entry);
    if (FuzzyMatch::isMatch(s)) {
      scored.emplace_back(s, std::make_pair(&entry, nullptr));
    }

    if (m_config == nullptr || !m_config->config().shell.launcher.showAppActions) {
      continue;
    }
    for (const auto& action : entry.actions) {
      const double actionScore = scoreAction(pattern, action);
      if (FuzzyMatch::isMatch(actionScore)) {
        scored.emplace_back(actionScore, std::make_pair(&entry, &action));
      }
    }
  }

  const auto cmp = [](const auto& a, const auto& b) { return a.first > b.first; };
  const std::size_t limit = std::min(scored.size(), kMaxSearchResults);
  std::partial_sort(scored.begin(), scored.begin() + static_cast<std::ptrdiff_t>(limit), scored.end(), cmp);

  std::vector<LauncherResult> results;
  results.reserve(limit);
  for (std::size_t i = 0; i < limit; ++i) {
    const auto& [s, pair] = scored[i];
    const auto& [entry, action] = pair;
    results.push_back(action ? buildActionResult(*entry, *action, s) : buildResult(*entry, s));
  }

  return results;
}

bool AppProvider::activate(const LauncherResult& result) {
  refreshEntriesIfNeeded();

  for (const auto& entry : *m_entries) {
    if (entry.path != result.desktopEntryPath) {
      continue;
    }

    const DesktopAction* chosen = nullptr;
    if (!result.desktopActionId.empty()) {
      for (const auto& action : entry.actions) {
        if (action.id == result.desktopActionId) {
          chosen = &action;
          break;
        }
      }
      if (chosen == nullptr || chosen->exec.empty()) {
        kLog.warn(
            "launcher activate: missing desktop action '{}' for '{}'", result.desktopActionId,
            entry.id.empty() ? entry.path : entry.id
        );
        return false;
      }
    }

    wl_surface* launchSurface = nullptr;
    wl_output* launchOutput = nullptr;
    if (m_platform != nullptr) {
      if (auto context = PanelManager::instance().popupParentContextForPanel("launcher"); context.has_value()) {
        launchSurface = context->surface;
        launchOutput = context->output;
      }

      if (launchOutput == nullptr) {
        if (wl_surface* pointerSurface = m_platform->lastPointerSurface(); pointerSurface != nullptr) {
          launchOutput = m_platform->outputForSurface(pointerSurface);
        }
      }
      if (launchOutput == nullptr) {
        launchOutput = m_platform->preferredInteractiveOutput();
      }
    }

    std::string token;
    if (m_platform != nullptr && m_platform->hasXdgActivation()) {
      token = m_platform->requestActivationToken(launchSurface);
    }
    desktop_entry_launch::LaunchOptions launchOptions{
        .activationToken = std::move(token),
        .runAsSystemdService = m_config->config().shell.launchAppsAsSystemdServices,
        .customCommand = m_config->config().shell.launchAppsCustomCommand,
        .dbusActivatable = entry.dbusActivatable,
        .dbusAppId = entry.id,
    };

    if (m_platform != nullptr) {
      m_platform->prepareAppLaunchOnOutput(launchOutput);
    }

    const bool launched = chosen != nullptr
        ? desktop_entry_launch::launchAction(*chosen, entry.id, entry.workingDir, entry.terminal, launchOptions)
        : desktop_entry_launch::launchEntry(entry, launchOptions);
    if (!launched) {
      kLog.warn("launcher activate: failed to launch '{}'", entry.id.empty() ? entry.path : entry.id);
    }
    return launched;
  }
  kLog.warn("launcher activate: no desktop entry for '{}'", result.id);
  return false;
}
