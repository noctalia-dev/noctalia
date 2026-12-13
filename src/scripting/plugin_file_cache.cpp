#include "scripting/plugin_file_cache.h"

#include "config/config_types.h"
#include "core/deferred_call.h"
#include "core/log.h"
#include "scripting/plugin_git.h"
#include "scripting/plugin_id.h"
#include "scripting/plugin_source_paths.h"
#include "util/file_utils.h"

#include <filesystem>
#include <fstream>
#include <string_view>
#include <system_error>
#include <thread>

namespace scripting {

  namespace {
    const Logger kLog{"plugins.files"};

    bool fileExists(const std::filesystem::path& path) {
      std::error_code ec;
      const bool exists = std::filesystem::exists(path, ec);
      if (ec) {
        kLog.warn("cannot access plugin file '{}': {}", path.string(), ec.message());
      }
      return exists;
    }

    // Keyed by revision too: a miss at one commit says nothing about a later one.
    std::string cacheKey(
        const std::string& sourceName, const std::string& revision, const std::string& pluginId,
        const std::string& filename
    ) {
      return sourceName + "/" + revision + "/" + pluginId + "/" + filename;
    }

    // A file inside the plugin directory, spelled as normalized '/'-separated components, so it can
    // neither escape the plugin directory nor the on-disk cache.
    bool isPluginRelativeFile(std::string_view filename) {
      if (filename.empty()) {
        return false;
      }
      std::size_t start = 0;
      while (true) {
        const std::size_t end = filename.find('/', start);
        const std::string_view part = filename.substr(start, end == std::string_view::npos ? end : end - start);
        if (part.empty() || part == "." || part == ".." || part.contains('\0')) {
          return false;
        }
        if (end == std::string_view::npos) {
          return true;
        }
        start = end + 1;
      }
    }
  } // namespace

  std::string PluginFileCache::cacheFilePath(
      const std::string& sourceName, const std::string& pluginSubdir, const std::string& filename
  ) {
    const std::string base = FileUtils::stateDir();
    if (base.empty()) {
      return {};
    }
    return base + "/plugin-cache/" + sourceName + "/" + pluginSubdir + "/" + filename;
  }

  void PluginFileCache::setOnReady(ReadyCallback cb) { m_onReady = std::move(cb); }

  void PluginFileCache::invalidateSource(const std::string& sourceName) {
    {
      std::scoped_lock lock(m_mutex);
      std::erase_if(m_missing, [&](const std::string& key) { return key.starts_with(sourceName + "/"); });
      std::erase_if(m_inFlight, [&](const std::string& key) { return key.starts_with(sourceName + "/"); });
    }

    // Drop the git-fetched on-disk copies too: cacheFilePath() is keyed only by source
    // name and filename, not revision, so a source that advanced HEAD would keep serving
    // its previous thumbnail/README until the cache file is removed.
    const std::string base = FileUtils::stateDir();
    if (!base.empty()) {
      const std::filesystem::path cacheRoot = std::filesystem::path(base) / "plugin-cache";
      plugin_paths::removeTreeUnder(cacheRoot / sourceName, cacheRoot);
    }
  }

  std::string PluginFileCache::resolve(
      const std::string& pluginId, const PluginSourceConfig& source, const std::string& revision,
      const std::string& filename
  ) {
    const auto subdir = pluginSubdirFromId(pluginId);
    if (!subdir.has_value() || !isPluginRelativeFile(filename)) {
      return {};
    }
    const std::string key = cacheKey(source.name, revision, pluginId, filename);

    {
      std::scoped_lock lock(m_mutex);
      if (m_missing.contains(key)) {
        return {};
      }
    }

    // Materialized plugins: the file is already on disk.
    if (source.kind == PluginSourceKind::Git) {
      const auto materializedRoot = plugin_paths::gitMaterializedRoot(source);
      if (!materializedRoot.empty()) {
        const auto materialized = materializedRoot / *subdir / filename;
        if (fileExists(materialized)) {
          return materialized.string();
        }
      }
    }

    // Path sources: read directly from the source directory. Don't record misses — the
    // exists() check is cheap and a file added to the directory later (with no restart)
    // must resolve on the next lookup.
    if (source.kind == PluginSourceKind::Path) {
      const auto root = plugin_paths::registryRoot(source);
      if (root.empty()) {
        return {};
      }
      const auto path = root / *subdir / filename;
      if (fileExists(path)) {
        return path.string();
      }
      return {};
    }

    // Git sources: check cache, then background-fetch.
    std::string cached = cacheFilePath(source.name, *subdir, filename);
    if (!cached.empty() && fileExists(cached)) {
      return cached;
    }

    {
      std::scoped_lock lock(m_mutex);
      if (m_inFlight.contains(key)) {
        return {};
      }
      m_inFlight.insert(key);
    }

    const auto repoRoot = plugin_paths::gitRepoRoot(source);
    std::thread([this, pluginId, key, repoPath = *subdir + "/" + filename, repoRoot, revision, cached, filename] {
      const auto result = plugin_git::showFile(repoRoot, repoPath, revision);
      if (!result.ok || result.out.empty()) {
        std::scoped_lock lock(m_mutex);
        m_inFlight.erase(key);
        m_missing.insert(key);
        return;
      }

      std::error_code ec;
      std::filesystem::create_directories(std::filesystem::path(cached).parent_path(), ec);
      if (!ec) {
        std::ofstream out(cached, std::ios::binary);
        out.write(result.out.data(), static_cast<std::streamsize>(result.out.size()));
      }

      const std::string resolvedPath = (!ec && fileExists(cached)) ? cached : std::string{};

      DeferredCall::callLater([this, pluginId, filename, resolvedPath, key] {
        {
          std::scoped_lock lock(m_mutex);
          m_inFlight.erase(key);
        }
        if (!resolvedPath.empty() && m_onReady) {
          m_onReady(pluginId, filename, resolvedPath);
        }
      });
    }).detach();

    return {};
  }

} // namespace scripting
