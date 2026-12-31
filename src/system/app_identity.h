#pragma once

#include "system/desktop_entry.h"

#include <cstdint>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace app_identity {

  struct ResolvedRunningApp {
    std::string runningAppId;
    std::string runningLower;
    DesktopEntry entry;
  };

  bool matchesLower(
      std::string_view valueLower, std::string_view idLower, std::string_view startupWmClassLower,
      std::string_view nameLower
  );

  bool desktopEntryMatchesLower(const DesktopEntry& entry, std::string_view valueLower);

  // Best-effort lookup by app id, StartupWMClass, and unambiguous application-tail tokens. Operates on
  // the parsed desktop-entry list, which already excludes hidden/NoDisplay/wrong-desktop entries.
  std::optional<DesktopEntry> findDesktopEntry(
      std::string_view appKey, std::span<const DesktopEntry> allEntries,
      std::span<const DesktopEntry> priorityEntries = {}
  );

  // Exact lookup only: desktop-entry id or StartupWMClass (verbatim, or ignoring case and . - _),
  // then display name. Skips the id-tail and shared-token heuristics of findDesktopEntry.
  std::optional<DesktopEntry> findDesktopEntryExact(std::string_view appKey, std::span<const DesktopEntry> allEntries);

  std::optional<std::uint32_t> steamAppIdFromEnvironment(std::istream& environment);

  DesktopEntry resolveRunningDesktopEntry(std::string_view runningAppId, std::span<const DesktopEntry> allEntries);

  std::vector<ResolvedRunningApp> resolveRunningApps(
      std::span<const std::string> runningAppIds, std::span<const DesktopEntry> allEntries,
      std::span<const DesktopEntry> priorityEntries = {}
  );

} // namespace app_identity
