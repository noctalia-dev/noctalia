#include "shell/dock/pinned_apps.h"

#include "core/log.h"
#include "system/internal_app_metadata.h"
#include "util/file_utils.h"
#include "util/string_utils.h"

#include <algorithm>

namespace shell::dock::pinned_apps {
  namespace {

    constexpr Logger kLog("dock");

    DesktopEntry placeholderEntry(std::string_view pinnedId) {
      DesktopEntry placeholder;
      placeholder.id = std::string(pinnedId);
      placeholder.name = std::string(pinnedId);
      placeholder.nameLower = std::string(pinnedId);
      return placeholder;
    }

    DesktopEntry folderEntry(std::string_view pinnedId) {
      std::filesystem::path path = folderPath(pinnedId);
      if (!path.has_filename()) {
        path = path.parent_path();
      }
      DesktopEntry entry;
      entry.id = std::string(pinnedId);
      entry.name = path.filename().string();
      if (entry.name.empty()) {
        entry.name = path.string();
      }
      entry.nameLower = StringUtils::toLower(entry.name);
      entry.icon = "folder";
      return entry;
    }

  } // namespace

  bool isFolderId(std::string_view pinnedId) {
    return pinnedId.starts_with(kFolderPrefix) && pinnedId.size() > kFolderPrefix.size();
  }

  std::filesystem::path folderPath(std::string_view pinnedId) {
    if (!isFolderId(pinnedId)) {
      return {};
    }
    return FileUtils::expandUserPath(FileUtils::expandEnvVars(pinnedId.substr(kFolderPrefix.size())));
  }

  bool isFolderEntry(const DesktopEntry& entry) { return isFolderId(entry.id); }

  bool matchesEntry(const DesktopEntry& entry, std::string_view pinnedId) {
    if (pinnedId.empty()) {
      return false;
    }

    return entry.id == pinnedId;
  }

  bool containsEntry(const std::vector<std::string>& pinned, const DesktopEntry& entry) {
    return std::ranges::any_of(pinned, [&](const std::string& pinnedId) { return matchesEntry(entry, pinnedId); });
  }

  void removeEntry(std::vector<std::string>& pinned, const DesktopEntry& entry) {
    std::erase_if(pinned, [&](const std::string& pinnedId) { return matchesEntry(entry, pinnedId); });
  }

  std::vector<DesktopEntry> resolveEntries(const std::vector<std::string>& pinned) {
    std::vector<DesktopEntry> resolved;
    resolved.reserve(pinned.size());

    const auto& entries = desktopEntries();
    for (const auto& pinnedId : pinned) {
      if (isFolderId(pinnedId)) {
        resolved.push_back(folderEntry(pinnedId));
        continue;
      }

      const auto match = std::ranges::find_if(entries, [&](const DesktopEntry& entry) {
        return !entry.hidden && !entry.noDisplay && entry.id == pinnedId;
      });

      DesktopEntry entry = match != entries.end() ? *match : [&] {
        kLog.debug("pinned app not found: {}", pinnedId);
        return placeholderEntry(pinnedId);
      }();
      internal_apps::applyMetadataToDesktopEntry(entry);
      resolved.push_back(std::move(entry));
    }

    return resolved;
  }

} // namespace shell::dock::pinned_apps
