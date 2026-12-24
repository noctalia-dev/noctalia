#pragma once

#include "system/desktop_entry.h"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace shell::dock::pinned_apps {

  // A pinned entry of the form `folder:<path>` shows a directory instead of an app.
  inline constexpr std::string_view kFolderPrefix = "folder:";

  bool isFolderId(std::string_view pinnedId);
  // Directory named by a `folder:<path>` pin with `~` and environment variables expanded.
  std::filesystem::path folderPath(std::string_view pinnedId);
  bool isFolderEntry(const DesktopEntry& entry);

  bool matchesEntry(const DesktopEntry& entry, std::string_view pinnedId);
  bool containsEntry(const std::vector<std::string>& pinned, const DesktopEntry& entry);
  void removeEntry(std::vector<std::string>& pinned, const DesktopEntry& entry);
  std::vector<DesktopEntry> resolveEntries(const std::vector<std::string>& pinned);

} // namespace shell::dock::pinned_apps
