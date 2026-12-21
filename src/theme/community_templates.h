#pragma once

#include "config/config_types.h"
#include "theme/builtin_templates.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

class HttpClient;

namespace noctalia::theme {

  class CommunityTemplateService {
  public:
    using ReadyCallback = std::function<void()>;

    explicit CommunityTemplateService(HttpClient& httpClient);

    void setReadyCallback(ReadyCallback callback);
    void sync(const ThemeConfig::TemplatesConfig& templates);

    static std::vector<AvailableTemplate> availableTemplates();

  private:
    // `outstanding` counts the downloads of one catalog refresh, shared by both syncs so the ready
    // callback fires once, after all of them; null when nobody is notified.
    void syncSelectedFromCatalog(
        const std::vector<std::string>& selectedIds, std::uint64_t generation,
        const std::shared_ptr<std::size_t>& outstanding
    );
    void syncCatalogManifests(
        const std::vector<std::string>& selectedIds, std::uint64_t generation,
        const std::shared_ptr<std::size_t>& outstanding
    );
    void notifyIfReady(std::uint64_t generation, const std::shared_ptr<std::size_t>& outstanding) const;

    HttpClient& m_httpClient;
    ReadyCallback m_readyCallback;
    std::uint64_t m_generation = 0;
  };

  std::filesystem::path communityTemplatesCacheDir();
  std::filesystem::path communityTemplateDir(std::string_view id);
  std::filesystem::path communityTemplateConfigPath(std::string_view id);
  // The checksums of a cached template's files: changes when a download adds or updates a file,
  // empty while nothing is cached.
  std::string communityTemplateCacheState(std::string_view id);
  bool isSafeCommunityTemplateId(std::string_view id);

} // namespace noctalia::theme
