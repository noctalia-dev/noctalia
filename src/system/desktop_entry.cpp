#include "system/desktop_entry.h"

#include "core/inotify/inotify.h"
#include "core/log.h"
#include "i18n/language_tag.h"
#include "system/freedesktop_key_file.h"
#include "util/file_utils.h"
#include "util/string_utils.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

namespace fs = std::filesystem;

namespace {

  constexpr Logger kLog("desktop_entry");

  bool isUserDesktopEntry(const fs::path& filepath) {
    fs::path dataHome;
    if (const char* configured = std::getenv("XDG_DATA_HOME"); configured != nullptr && configured[0] != '\0') {
      dataHome = configured;
    } else if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
      dataHome = fs::path(home) / ".local/share";
    } else {
      return false;
    }

    const fs::path applications = (dataHome / "applications").lexically_normal();
    const fs::path normalized = filepath.lexically_normal();
    const auto mismatch = std::ranges::mismatch(applications, normalized);
    return mismatch.in1 == applications.end();
  }

  bool isExecutableFile(const fs::path& path) {
    std::error_code ec;
    return ::access(path.c_str(), X_OK) == 0 && fs::is_regular_file(path, ec) && !ec;
  }

  fs::path resolveExecutable(std::string_view executable) {
    fs::path path(executable);
    if (path.has_parent_path()) {
      return path;
    }

    const char* pathEnv = std::getenv("PATH");
    if (pathEnv == nullptr || pathEnv[0] == '\0') {
      return {};
    }

    const std::string_view searchPath(pathEnv);
    std::size_t start = 0;
    while (start <= searchPath.size()) {
      const std::size_t end = searchPath.find(':', start);
      const std::string_view directory =
          end == std::string_view::npos ? searchPath.substr(start) : searchPath.substr(start, end - start);
      const fs::path candidate = directory.empty() ? path : fs::path(directory) / path;
      if (isExecutableFile(candidate)) {
        return candidate;
      }
      if (end == std::string_view::npos) {
        break;
      }
      start = end + 1;
    }
    return {};
  }

  bool tryExecAvailable(std::string_view tryExec) {
    if (tryExec.empty()) {
      return true;
    }
    const fs::path path(tryExec);
    if (path.has_parent_path()) {
      return isExecutableFile(path);
    }
    return !resolveExecutable(tryExec).empty();
  }

  // Returns the next whitespace-separated Exec token, honoring double-quoted arguments.
  std::string_view nextExecToken(std::string_view exec, std::size_t& cursor) {
    const auto start = exec.find_first_not_of(" \t", cursor);
    if (start == std::string_view::npos) {
      cursor = exec.size();
      return {};
    }
    if (exec[start] == '"') {
      const auto end = exec.find('"', start + 1);
      cursor = end == std::string_view::npos ? exec.size() : end + 1;
      return exec.substr(start + 1, (end == std::string_view::npos ? exec.size() : end) - start - 1);
    }
    const auto end = exec.find_first_of(" \t", start);
    cursor = end == std::string_view::npos ? exec.size() : end;
    return exec.substr(start, cursor - start);
  }

  // Returns the program an Exec line runs, looking through an `env VAR=value ...` prefix.
  std::string_view execProgram(std::string_view exec) {
    std::size_t cursor = 0;
    std::string_view token = nextExecToken(exec, cursor);
    if (fs::path(token).filename() != "env") {
      return token;
    }
    do {
      token = nextExecToken(exec, cursor);
    } while (token.contains('='));
    return token;
  }

  bool programIsAppImage(std::string_view program, bool resolveFromPath) {
    if (program.empty()) {
      return false;
    }
    const fs::path executable(program);
    if (StringUtils::toLower(executable.extension().string()) == ".appimage") {
      return true;
    }

    const fs::path resolved = executable.has_parent_path()
        ? executable
        : (resolveFromPath ? resolveExecutable(executable.string()) : fs::path{});
    std::ifstream file(resolved, std::ios::binary);
    std::array<char, 10> header{};
    if (!file.read(header.data(), static_cast<std::streamsize>(header.size()))) {
      return false;
    }
    // AppImage reserves these two ELF identification bytes for its format marker.
    return header[0] == '\x7F'
        && header[1] == 'E'
        && header[2] == 'L'
        && header[3] == 'F'
        && header[8] == 'A'
        && header[9] == 'I';
  }

  DesktopEntryOrigin detectOrigin(const fs::path& filepath, bool appImage) {
    const std::string path = filepath.lexically_normal().string();
    if (path.contains("/flatpak/") && path.contains("/exports/share/applications/")) {
      return DesktopEntryOrigin::Flatpak;
    }
    if (path.contains("/snap/") || path.contains("/snapd/desktop/applications/")) {
      return DesktopEntryOrigin::Snap;
    }
    if (path.contains("/nix/store/")) {
      return DesktopEntryOrigin::Nix;
    }
    if (appImage) {
      return DesktopEntryOrigin::AppImage;
    }
    if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
      const std::string userApplications = std::string(home) + "/.local/share/applications/";
      if (path.starts_with(userApplications)) {
        return DesktopEntryOrigin::User;
      }
    }
    return DesktopEntryOrigin::System;
  }

  bool parseDesktopBool(std::string_view value) {
    const std::string lower = StringUtils::toLower(value);
    return lower == "true" || lower == "1" || lower == "yes";
  }

  void splitMultipleDesktopStrings(std::vector<std::string>& parsedValues, std::string_view fullValue) {
    std::size_t start = 0;
    while (start < fullValue.size()) {
      const auto delimiter = fullValue.find(';', start);
      const auto token =
          (delimiter == std::string_view::npos) ? fullValue.substr(start) : fullValue.substr(start, delimiter - start);
      if (!token.empty()) {
        parsedValues.emplace_back(token);
      }
      if (delimiter == std::string_view::npos) {
        break;
      }
      start = delimiter + 1;
    }
  }

  bool
  shouldShowOnCurrentDesktop(const std::vector<std::string>& onlyShowIn, const std::vector<std::string>& notShowIn) {
    const auto visibleByDefault = onlyShowIn.empty();
    const char* currentDesktop = std::getenv("XDG_CURRENT_DESKTOP");
    if (currentDesktop == nullptr || currentDesktop[0] == '\0') {
      return visibleByDefault;
    }
    std::string_view desktops(currentDesktop);
    std::size_t start = 0;
    while (start <= desktops.size()) {
      const auto delimiter = desktops.find(':', start);
      const auto token =
          (delimiter == std::string_view::npos) ? desktops.substr(start) : desktops.substr(start, delimiter - start);
      if (!token.empty()) {
        if (std::ranges::find(onlyShowIn, token) != onlyShowIn.end()) {
          return true;
        }

        if (std::ranges::find(notShowIn, token) != notShowIn.end()) {
          return false;
        }
      }
      if (delimiter == std::string_view::npos) {
        break;
      }
      start = delimiter + 1;
    }
    return visibleByDefault;
  }

  using LocalizedValues = std::unordered_map<std::string, std::string>;

  struct LocalizedAssignment {
    std::string_view key;
    std::string locale;
    std::string_view value;
  };

  std::string normalizeDesktopLocale(std::string_view rawLocale) {
    const auto modifierStart = rawLocale.find('@');
    const std::string_view base = rawLocale.substr(0, modifierStart);
    std::string locale = i18n::detail::normalizeLanguageTag(base);
    if (locale.empty() || modifierStart == std::string_view::npos) {
      return locale;
    }

    const std::string_view modifier = rawLocale.substr(modifierStart + 1);
    if (modifier.empty()) {
      return {};
    }
    locale += '@';
    for (const char character : modifier) {
      locale += static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    }
    return locale;
  }

  std::optional<LocalizedAssignment> parseLocalizedAssignment(std::string_view line) {
    const auto equals = line.find('=');
    if (equals == std::string_view::npos) {
      return std::nullopt;
    }

    const std::string_view fullKey = line.substr(0, equals);
    const auto bracket = fullKey.find('[');
    if (bracket == std::string_view::npos || bracket == 0 || fullKey.back() != ']') {
      return std::nullopt;
    }

    const std::string_view rawLocale = fullKey.substr(bracket + 1, fullKey.size() - bracket - 2);
    std::string locale = normalizeDesktopLocale(rawLocale);
    if (locale.empty()) {
      return std::nullopt;
    }

    return LocalizedAssignment{
        .key = fullKey.substr(0, bracket),
        .locale = std::move(locale),
        .value = line.substr(equals + 1),
    };
  }

  std::string localizedValue(std::string_view language, const LocalizedValues& values, std::string_view defaultValue) {
    for (const std::string& candidate : i18n::detail::catalogLanguageCandidates(language)) {
      if (const auto it = values.find(candidate); it != values.end()) {
        return it->second;
      }
    }
    return std::string(defaultValue);
  }

  void parseDesktopFile(const fs::path& filepath, std::string_view language, std::vector<DesktopEntry>& entries) {
    std::ifstream file(filepath);
    if (!file.is_open()) {
      kLog.debug("failed to open desktop entry file '{}'", filepath.string());
      return;
    }

    DesktopEntry entry;
    entry.path = filepath.string();
    entry.id = filepath.stem().string();

    bool inDesktopEntry = false;
    bool inAction = false;
    LocalizedValues localizedNames;
    LocalizedValues localizedGenericNames;
    LocalizedValues localizedComments;
    LocalizedValues localizedKeywords;
    std::string type;
    bool hasAppImageVersion = false;
    bool appImageIntegrationDisabled = false;
    std::string tryExec;

    // Desktop-environment visibility lists (OnlyShowIn/NotShowIn)
    std::vector<std::string> onlyShowIn;
    std::vector<std::string> notShowIn;

    // Action parsing state
    std::vector<std::string> actionOrder;
    struct ActionData {
      std::string name;
      std::string exec;
      LocalizedValues localizedNames;
    };
    std::unordered_map<std::string, ActionData> actionMap;
    std::string currentActionId;
    ActionData currentActionData;

    auto flushCurrentAction = [&] {
      if (!currentActionId.empty()) {
        currentActionData.name = localizedValue(language, currentActionData.localizedNames, currentActionData.name);
        if (!currentActionData.name.empty() && !currentActionData.exec.empty()) {
          actionMap[currentActionId] = currentActionData;
        }
        currentActionId.clear();
        currentActionData = {};
      }
    };

    std::string line;
    while (std::getline(file, line)) {
      // Strip trailing whitespace/carriage return
      while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
        line.pop_back();
      }

      if (line.empty() || line[0] == '#') {
        continue;
      }

      if (line[0] == '[') {
        flushCurrentAction();
        inDesktopEntry = false;
        inAction = false;

        if (line == "[Desktop Entry]") {
          inDesktopEntry = true;
        } else if (line.size() > 17 && line.starts_with("[Desktop Action ") && line.back() == ']') {
          currentActionId = line.substr(16, line.size() - 17);
          if (!currentActionId.empty()) {
            inAction = true;
          }
        }
        continue;
      }

      if (inAction) {
        if (const auto localized = parseLocalizedAssignment(line); localized && localized->key == "Name") {
          currentActionData.localizedNames.insert_or_assign(localized->locale, localized->value);
          continue;
        }
        auto eq = line.find('=');
        if (eq == std::string::npos) {
          continue;
        }
        std::string_view key(line.data(), eq);
        std::string_view value(line.data() + eq + 1, line.size() - eq - 1);
        if (key == "Name") {
          currentActionData.name = std::string(value);
        } else if (key == "Exec") {
          currentActionData.exec = std::string(value);
        }
        continue;
      }

      if (!inDesktopEntry) {
        continue;
      }

      if (const auto localized = parseLocalizedAssignment(line)) {
        LocalizedValues* values = nullptr;
        if (localized->key == "Name") {
          values = &localizedNames;
        } else if (localized->key == "GenericName") {
          values = &localizedGenericNames;
        } else if (localized->key == "Comment") {
          values = &localizedComments;
        } else if (localized->key == "Keywords") {
          values = &localizedKeywords;
        }
        if (values != nullptr) {
          values->insert_or_assign(localized->locale, localized->value);
        }
        continue;
      }

      auto eq = line.find('=');
      if (eq == std::string::npos) {
        continue;
      }

      std::string_view key(line.data(), eq);
      std::string_view value(line.data() + eq + 1, line.size() - eq - 1);

      if (key == "Type") {
        type = std::string(value);
      } else if (key == "Name") {
        entry.name = std::string(value);
      } else if (key == "GenericName") {
        entry.genericName = std::string(value);
      } else if (key == "Comment") {
        entry.comment = std::string(value);
      } else if (key == "Exec") {
        entry.exec = std::string(value);
      } else if (key == "TryExec") {
        tryExec = freedesktop::unescapeValue(value);
      } else if (key == "Icon") {
        entry.icon = std::string(value);
      } else if (key == "Categories") {
        entry.categories = std::string(value);
      } else if (key == "Keywords") {
        entry.keywords = std::string(value);
      } else if (key == "StartupWMClass") {
        entry.startupWmClass = std::string(value);
      } else if (key == "NoDisplay") {
        entry.noDisplay = parseDesktopBool(value);
      } else if (key == "Hidden") {
        entry.hidden = parseDesktopBool(value);
      } else if (key == "Path") {
        entry.workingDir = std::string(value);
      } else if (key == "Terminal") {
        entry.terminal = parseDesktopBool(value);
      } else if (key == "DBusActivatable") {
        entry.dbusActivatable = parseDesktopBool(value);
      } else if (key == "OnlyShowIn") {
        splitMultipleDesktopStrings(onlyShowIn, value);
      } else if (key == "NotShowIn") {
        splitMultipleDesktopStrings(notShowIn, value);
      } else if (key == "Actions") {
        splitMultipleDesktopStrings(actionOrder, value);
      } else if (key == "X-AppImage-Integrate") {
        appImageIntegrationDisabled = !parseDesktopBool(value);
      } else if (key == "X-AppImage-Version") {
        hasAppImageVersion = !value.empty();
      }
    }

    // Flush any trailing action section.
    flushCurrentAction();

    if (type != "Application"
        || entry.noDisplay
        || entry.hidden
        || entry.name.empty()
        || !shouldShowOnCurrentDesktop(onlyShowIn, notShowIn)
        || !tryExecAvailable(tryExec)) {
      return;
    }

    const std::string defaultName = entry.name;
    entry.name = localizedValue(language, localizedNames, entry.name);
    entry.genericName = localizedValue(language, localizedGenericNames, entry.genericName);
    entry.comment = localizedValue(language, localizedComments, entry.comment);
    entry.keywords = localizedValue(language, localizedKeywords, entry.keywords);

    // Two alias tiers: localizedNamesLower holds names a user of the active language
    // could plausibly be typing (untranslated default + active-language fallback chain
    // + English), scored like the displayed name. otherLocalizedNamesLower holds every
    // remaining translation - still searchable (e.g. a multilingual user typing an
    // app's name in a language they know, unrelated to the active UI language), but
    // scored far lower by the caller so a coincidental match in an unrelated,
    // irrelevant translation can't outrank a real match elsewhere (see
    // noctalia-dev/noctalia#5428: a short query only needs to be a subsequence of ONE
    // of a few dozen translations to spuriously out-rank a genuinely relevant result).
    // Pre-lowercase for matching
    entry.nameLower = StringUtils::toLower(entry.name);
    entry.localizedNamesLower.reserve(4);
    std::vector<std::string> primaryLocales = i18n::detail::catalogLanguageCandidates(language);
    primaryLocales.emplace_back("en");

    auto appendAlias = [&](std::vector<std::string>& target, std::string_view name) {
      const std::string lower = StringUtils::toLower(name);
      if (!lower.empty()
          && lower != entry.nameLower
          && !std::ranges::contains(entry.localizedNamesLower, lower)
          && !std::ranges::contains(entry.otherLocalizedNamesLower, lower)) {
        target.push_back(lower);
      }
    };
    appendAlias(entry.localizedNamesLower, defaultName);
    // Two passes so a primary-locale name always claims the high-score tier before any
    // other-locale name with an identical string can claim it instead; localizedNames is
    // an unordered_map, so iterating it in a single pass would let hash order decide which
    // locale's name wins the dedupe in appendAlias (see noctalia-dev/noctalia#5556 review).
    for (const auto& [locale, name] : localizedNames) {
      if (std::ranges::contains(primaryLocales, locale)) {
        appendAlias(entry.localizedNamesLower, name);
      }
    }
    for (const auto& [locale, name] : localizedNames) {
      if (!std::ranges::contains(primaryLocales, locale)) {
        appendAlias(entry.otherLocalizedNamesLower, name);
      }
    }
    entry.genericNameLower = StringUtils::toLower(entry.genericName);
    entry.keywordsLower = StringUtils::toLower(entry.keywords);
    entry.categoriesLower = StringUtils::toLower(entry.categories);
    entry.startupWmClassLower = StringUtils::toLower(entry.startupWmClass);
    entry.idLower = StringUtils::toLower(entry.id);
    entry.execLower = StringUtils::toLower(entry.exec);
    const bool resolveFromPath = isUserDesktopEntry(filepath);
    const bool appImage = !appImageIntegrationDisabled
        && (hasAppImageVersion
            || programIsAppImage(tryExec, resolveFromPath)
            || programIsAppImage(execProgram(entry.exec), resolveFromPath));
    entry.origin = detectOrigin(filepath, appImage);

    // Build actions in the declared order.
    for (const auto& id : actionOrder) {
      auto it = actionMap.find(id);
      if (it != actionMap.end()) {
        entry.actions.push_back(
            DesktopAction{
                .id = it->first,
                .appName = entry.name,
                .name = it->second.name,
                .exec = it->second.exec,
                .nameLower = StringUtils::toLower(it->second.name),
                .execLower = StringUtils::toLower(it->second.exec),
            }
        );
      }
    }

    entries.push_back(std::move(entry));
  }

  std::vector<std::string> xdgDataDirs() {
    std::vector<std::string> dirs;
    std::unordered_set<std::string> seen;

    auto appendDir = [&](std::string dir) {
      if (dir.empty()) {
        return;
      }
      if (seen.insert(dir).second) {
        dirs.push_back(std::move(dir));
      }
    };

    const char* home = std::getenv("XDG_DATA_HOME");
    if (home != nullptr && home[0] != '\0') {
      appendDir(home);
    } else {
      const char* userHome = std::getenv("HOME");
      if (userHome != nullptr) {
        appendDir(std::string(userHome) + "/.local/share");
      }
    }

    const char* dataDirs = std::getenv("XDG_DATA_DIRS");
    if (dataDirs != nullptr && dataDirs[0] != '\0') {
      std::string_view sv(dataDirs);
      std::size_t start = 0;
      while (start < sv.size()) {
        auto colon = sv.find(':', start);
        if (colon == std::string_view::npos) {
          appendDir(std::string(sv.substr(start)));
          break;
        }
        appendDir(std::string(sv.substr(start, colon - start)));
        start = colon + 1;
      }
    }

    // Keep canonical system directories as a safety net for partial env setups.
    appendDir("/usr/local/share");
    appendDir("/usr/share");

    return dirs;
  }

  // Scans every applications directory. When `visitedDirs` is set, it receives each real directory the scan walked,
  // so the cache watches exactly what was scanned.
  std::vector<DesktopEntry> scanApplicationDirectories(std::string_view language, std::vector<fs::path>* visitedDirs) {
    std::vector<DesktopEntry> entries;

    // Track seen IDs to deduplicate (first occurrence wins per XDG spec).
    // Hidden/NoDisplay files still claim their ID so user-local overrides can
    // suppress lower-priority system entries.
    std::unordered_set<std::string> seenIds;

    for (const auto& dataDir : xdgDataDirs()) {
      const fs::path appDir = fs::path(dataDir) / "applications";
      std::error_code ec;
      if (!fs::is_directory(appDir, ec)) {
        continue;
      }

      if (visitedDirs != nullptr) {
        visitedDirs->push_back(appDir);
      }

      FileUtils::walkDirectoryTree(
          appDir,
          [visitedDirs](const fs::directory_entry& dir) {
            if (visitedDirs != nullptr) {
              visitedDirs->push_back(dir.path());
            }
            return true;
          },
          [&](const fs::directory_entry& file) {
            std::error_code typeEc;
            if (!file.is_regular_file(typeEc) || typeEc || file.path().extension() != ".desktop") {
              return;
            }
            if (!seenIds.insert(file.path().stem().string()).second) {
              return;
            }
            parseDesktopFile(file.path(), language, entries);
          }
      );
    }

    // Collate lowercased names so ordering follows LC_COLLATE and stays case-insensitive under the C locale.
    std::ranges::sort(entries, [](const DesktopEntry& a, const DesktopEntry& b) {
      return std::strcoll(a.nameLower.c_str(), b.nameLower.c_str()) < 0;
    });

    return entries;
  }

  class DesktopEntryCache {
  public:
    DesktopEntryCache() = default;

    ~DesktopEntryCache() { clearWatches(); }

    const std::vector<DesktopEntry>& entries() {
      refreshIfNeeded();
      return *m_entries;
    }

    // Worker-thread-safe shared snapshot. Deliberately non-refreshing:
    // freshness stays driven by the main thread's poll/reload path; this only
    // synchronizes against the reload swap.
    std::shared_ptr<const std::vector<DesktopEntry>> entriesSnapshot() const {
      std::scoped_lock lock(m_entriesMutex);
      return m_entries;
    }

    std::uint64_t version() {
      refreshIfNeeded();
      return m_version;
    }

    int watchFd() const noexcept { return m_inotify.fd(); }

    void checkSourcesChanged() {
      if (computeSourceSignature() != m_sourceSignature) {
        kLog.debug("desktop entry source signature changed; marking cache dirty");
        m_dirty = true;
      }
    }

    void checkReload() {
      if (m_inotify.fd() < 0) {
        return;
      }

      bool changed = false;
      m_inotify.drain([this, &changed](const inotify_event* event) {
        if ((event->mask & IN_IGNORED) != 0) {
          m_watches.erase(event->wd);
        } else {
          changed = true;
        }
      });

      if (changed) {
        kLog.debug("desktop entry inotify detected filesystem changes; marking cache dirty");
        m_dirty = true;
      }
    }

    void setLanguage(std::string_view language) {
      const std::string normalized = i18n::detail::normalizeLanguageTag(language);
      if (normalized == m_language) {
        return;
      }
      m_language = normalized;
      m_dirty = true;
    }

  private:
    void refreshIfNeeded() {
      if (!m_dirty) {
        return;
      }

      // Snapshot sources before scanning; a change during the scan keeps the cache dirty.
      m_sourceSignature = computeSourceSignature();

      std::vector<fs::path> scannedDirs;
      auto scanned =
          std::make_shared<const std::vector<DesktopEntry>>(scanApplicationDirectories(m_language, &scannedDirs));
      {
        std::scoped_lock lock(m_entriesMutex);
        m_entries = std::move(scanned);
      }
      rebuildWatches(scannedDirs);
      m_dirty = computeSourceSignature() != m_sourceSignature;
      ++m_version;
      kLog.debug("refreshed desktop entries: {} apps (version {})", m_entries->size(), m_version);
    }

    // Signature of the resolved application source directories: canonical path
    // plus device/inode/mtime. The canonical path and inode change when a Nix
    // profile generation is swapped; the directory mtime changes when entries
    // are added or removed in place.
    std::string computeSourceSignature() const {
      std::string sig;
      const char* currentDesktop = std::getenv("XDG_CURRENT_DESKTOP");
      sig += "xdg_current_desktop=";
      sig += (currentDesktop != nullptr && currentDesktop[0] != '\0') ? currentDesktop : "<unset>";
      sig += '\n';

      for (const auto& dataDir : xdgDataDirs()) {
        const fs::path appDir = fs::path(dataDir) / "applications";
        std::error_code ec;
        const fs::path resolved = fs::weakly_canonical(appDir, ec);
        const std::string path = ec ? appDir.string() : resolved.string();

        sig += path;
        struct ::stat st{};
        if (::stat(path.c_str(), &st) == 0) {
          sig += ':';
          sig += std::to_string(static_cast<unsigned long long>(st.st_dev));
          sig += ':';
          sig += std::to_string(static_cast<unsigned long long>(st.st_ino));
          sig += ':';
          sig += std::to_string(static_cast<long long>(st.st_mtim.tv_sec));
          sig += ':';
          sig += std::to_string(static_cast<long long>(st.st_mtim.tv_nsec));
        } else {
          sig += ":missing";
        }
        sig += '\n';
      }
      return sig;
    }

    void clearWatches() {
      if (m_inotify.fd() >= 0) {
        for (const auto& [wd, _] : m_watches) {
          m_inotify.unwatch(wd);
        }
      }
      m_watches.clear();
    }

    // Re-adding a watched directory keeps its descriptor and queues nothing. Only directories the scan no longer
    // visited are unwatched, so the IN_IGNORED events a refresh queues scale with what changed, not with the tree.
    void rebuildWatches(const std::vector<fs::path>& dirs) {
      if (m_inotify.fd() < 0) {
        return;
      }

      std::unordered_map<int, std::string> watches;
      for (const auto& dir : dirs) {
        if (const auto wd = addWatch(dir)) {
          watches[*wd] = dir.string();
        }
      }
      for (const auto& [wd, _] : m_watches) {
        if (!watches.contains(wd)) {
          m_inotify.unwatch(wd);
        }
      }
      m_watches = std::move(watches);
    }

    std::optional<int> addWatch(const fs::path& path) {
      constexpr std::uint32_t kMask = IN_CREATE
          | IN_DELETE
          | IN_MOVED_FROM
          | IN_MOVED_TO
          | IN_CLOSE_WRITE
          | IN_DELETE_SELF
          | IN_MOVE_SELF
          | IN_ATTRIB;
      const auto wd = m_inotify.watch(path, kMask);
      if (!wd.has_value()) {
        kLog.warn("failed to watch desktop entry directory '{}'", path.string());
      }
      return wd;
    }

    std::shared_ptr<const std::vector<DesktopEntry>> m_entries = std::make_shared<std::vector<DesktopEntry>>();
    mutable std::mutex m_entriesMutex; // guards the m_entries swap against entriesSnapshot() readers
    std::uint64_t m_version = 0;
    Inotify m_inotify;
    bool m_dirty = true;
    std::unordered_map<int, std::string> m_watches;
    std::string m_sourceSignature;
    std::string m_language;
  };

  DesktopEntryCache& cache() {
    static DesktopEntryCache instance;
    return instance;
  }

} // namespace

std::vector<DesktopEntry> scanDesktopEntries(std::string_view language) {
  return scanApplicationDirectories(language, nullptr);
}

const std::vector<DesktopEntry>& desktopEntries() { return cache().entries(); }

std::shared_ptr<const std::vector<DesktopEntry>> desktopEntriesSnapshot() { return cache().entriesSnapshot(); }

std::uint64_t desktopEntriesVersion() { return cache().version(); }

void setDesktopEntryLanguage(std::string_view language) { cache().setLanguage(language); }

int desktopEntryWatchFd() noexcept { return cache().watchFd(); }

void checkDesktopEntryReload() { cache().checkReload(); }

void refreshDesktopEntriesIfSourcesChanged() { cache().checkSourcesChanged(); }
