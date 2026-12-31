#include "launcher/window_provider.h"

#include "compositors/compositor_platform.h"
#include "i18n/i18n.h"
#include "launcher/fuzzy_match.h"
#include "system/app_identity.h"
#include "system/desktop_entry.h"
#include "system/internal_app_metadata.h"
#include "util/string_utils.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

  constexpr std::size_t kMaxResults = 50;

  struct WindowCandidate {
    WorkspaceWindowAssignment window;
    std::string title;
    std::string searchable;
  };

  // A Wayland app id (e.g. "dev.zed.Zed") is rarely a valid icon theme name;
  // resolve it to a desktop entry's Icon key like the other window surfaces do,
  // then fall back to the raw app id.
  void assignWindowIcon(LauncherResult& result, const std::string& appId) {
    if (appId.empty()) {
      return;
    }
    result.appIcon = true;
    if (const auto internal = internal_apps::metadataForAppId(appId);
        internal.has_value() && !internal->iconPath.empty()) {
      result.iconPath = internal->iconPath;
      return;
    }
    if (const auto entry = app_identity::findDesktopEntry(appId, desktopEntries());
        entry.has_value() && !entry->icon.empty()) {
      result.iconName = entry->icon;
      return;
    }
    result.iconName = appId;
  }

  std::vector<WindowCandidate> collectWindows(const CompositorPlatform* platform) {
    std::vector<WindowCandidate> candidates;
    if (platform == nullptr) {
      return candidates;
    }

    // No output filter: surface windows from every monitor/workspace.
    auto assignments = platform->workspaceWindowAssignments();
    std::unordered_set<std::string> windowIds;
    for (const auto& assignment : assignments) {
      windowIds.insert(assignment.windowId);
    }
    const auto addToplevels = [&](const std::vector<ToplevelInfo>& windows) {
      for (const auto& window : windows) {
        if (!window.minimizeState.has_value()) {
          continue;
        }
        const auto id = window.handle != nullptr
            ? toplevel_identity::wlr(reinterpret_cast<std::uintptr_t>(window.handle))
            : window.identifier;
        if (id.empty() || !windowIds.insert(id).second) {
          continue;
        }
        assignments.push_back(
            WorkspaceWindowAssignment{
                .windowId = id,
                .appId = window.appId,
                .title = window.title,
                .minimizeState = window.minimizeState,
            }
        );
      }
    };
    for (const auto& appId : platform->runningAppIds()) {
      const auto lower = StringUtils::toLower(appId);
      addToplevels(platform->enrichedWindowsForApp(lower, lower));
    }
    addToplevels(platform->enrichedWindowsWithoutAppId());
    candidates.reserve(assignments.size());
    for (auto& assignment : assignments) {
      if (assignment.windowId.empty()) {
        continue;
      }
      WindowCandidate candidate;
      candidate.title = !assignment.title.empty() ? assignment.title : assignment.appId;
      candidate.searchable =
          StringUtils::toLower(candidate.title + " " + assignment.appId + " " + assignment.workspaceKey);
      candidate.window = std::move(assignment);
      candidates.push_back(std::move(candidate));
    }

    std::ranges::sort(candidates, [](const WindowCandidate& a, const WindowCandidate& b) {
      return StringUtils::toLower(a.title) < StringUtils::toLower(b.title);
    });
    return candidates;
  }

} // namespace

WindowProvider::WindowProvider(CompositorPlatform* platform) : m_platform(platform) {}

std::string WindowProvider::displayName() const { return i18n::tr("launcher.providers.window.title"); }

void WindowProvider::onLauncherOpened() {
  // An exclusive launcher surface can clear toplevel focus. Keep the initial
  // window through filtering and in-place provider switches until reset().
  if (m_platform != nullptr && !m_focusedId.has_value()) {
    m_focusedId = m_platform->focusedCompositorWindowId();
  }
}

std::vector<LauncherResult> WindowProvider::query(std::string_view text) const {
  auto candidates = collectWindows(m_platform);
  if (candidates.empty()) {
    return {};
  }

  auto makeResult = [this](const WindowCandidate& candidate, double score) {
    LauncherResult result;
    result.id = candidate.window.windowId;
    result.title = candidate.title;
    result.subtitle = candidate.window.appId;
    const auto appendDetail = [&](std::string_view detail) {
      if (!result.subtitle.empty()) {
        result.subtitle += " · ";
      }
      result.subtitle += detail;
    };
    if (!candidate.window.workspaceKey.empty()) {
      appendDetail(i18n::tr("launcher.providers.window.workspace", "name", candidate.window.workspaceKey));
    }
    if (m_focusedId == result.id) {
      appendDetail(i18n::tr("launcher.providers.window.active"));
    }
    if (candidate.window.minimizeState.has_value() && candidate.window.minimizeState->minimized) {
      appendDetail(i18n::tr("common.minimized"));
    }
    assignWindowIcon(result, candidate.window.appId);
    result.glyphName = "app-window";
    result.score = score;
    return result;
  };

  const std::string query = StringUtils::toLower(StringUtils::trim(text));
  if (query.empty()) {
    const auto limit = std::min(candidates.size(), kMaxResults);
    std::vector<LauncherResult> results;
    results.reserve(limit);
    for (std::size_t i = 0; i < limit; ++i) {
      results.push_back(makeResult(candidates[i], 0.0));
    }
    return results;
  }

  std::vector<std::pair<double, WindowCandidate>> scored;
  scored.reserve(candidates.size());
  for (auto& candidate : candidates) {
    const double score = FuzzyMatch::score(query, candidate.searchable);
    if (FuzzyMatch::isMatch(score)) {
      scored.emplace_back(score, std::move(candidate));
    }
  }

  const auto limit = std::min(scored.size(), kMaxResults);
  std::partial_sort(
      scored.begin(), scored.begin() + static_cast<std::ptrdiff_t>(limit), scored.end(),
      [](const auto& a, const auto& b) { return a.first > b.first; }
  );

  std::vector<LauncherResult> results;
  results.reserve(limit);
  for (std::size_t i = 0; i < limit; ++i) {
    const auto& [score, candidate] = scored[i];
    results.push_back(makeResult(candidate, score));
  }
  return results;
}

bool WindowProvider::activate(const LauncherResult& result) {
  if (m_platform == nullptr || result.id.empty()) {
    return false;
  }
  if (!result.providerId.empty() && result.providerId != id()) {
    return false;
  }

  m_platform->focusCompositorWindow(result.id);
  return true;
}
