#include "i18n/i18n_service.h"

#include "core/files/resource_paths.h"
#include "core/log.h"
#include "i18n/language_tag.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>

namespace i18n {

  namespace {

    constexpr Logger kLog("i18n");

    void flatten(const nlohmann::json& node, const std::string& prefix, Catalog& out) {
      for (auto it = node.begin(); it != node.end(); ++it) {
        std::string path = prefix.empty() ? it.key() : prefix + "." + it.key();
        if (it->is_object()) {
          flatten(*it, path, out);
        } else if (it->is_string()) {
          out.insert_or_assign(std::move(path), it->get<std::string>());
        }
      }
    }

    // Reads $LC_ALL / $LC_MESSAGES / $LANG. Returns empty string if unset.
    std::string detectSystemLanguage() {
      for (const char* var : {"LC_ALL", "LC_MESSAGES", "LANG"}) {
        const char* value = std::getenv(var);
        if (value != nullptr && value[0] != '\0') {
          return detail::normalizeLanguageTag(value);
        }
      }
      return {};
    }

    std::string resolveRequestedLanguage(std::string_view preferredLang) {
      return preferredLang.empty() ? detectSystemLanguage() : detail::normalizeLanguageTag(preferredLang);
    }

  } // namespace

  Service& Service::instance() {
    // Background workers can still translate errors during process teardown.
    static auto* s_instance = new Service;
    return *s_instance;
  }

  bool Service::loadCatalog(std::string_view lang, Catalog& out) const {
    const std::filesystem::path path = paths::assetPath("translations/" + std::string(lang) + ".json");
    std::ifstream file(path);
    if (!file.is_open()) {
      return false;
    }
    try {
      auto json = nlohmann::json::parse(file);
      if (!json.is_object()) {
        kLog.warn("catalog {} is not a JSON object", path.string());
        return false;
      }
      Catalog fresh;
      flatten(json, {}, fresh);
      out = std::move(fresh);
      return true;
    } catch (const std::exception& e) {
      kLog.error("failed to parse {}: {}", path.string(), e.what());
      return false;
    }
  }

  void Service::init(std::string_view preferredLang) {
    const std::string candidate = resolveRequestedLanguage(preferredLang);
    m_requestedLanguage = candidate;

    // English lives only in the fallback catalog; an English UI leaves m_active empty and
    // lookup() falls through to it.
    if (!loadCatalog("en", m_fallback)) {
      kLog.warn("could not load English fallback catalog");
    }

    if (candidate.empty() || candidate == "en") {
      m_active.clear();
      std::scoped_lock lock(m_languageMutex);
      m_language = "en";
      m_rtl = false;
      kLog.info("language: en");
      return;
    }

    for (const std::string& lang : detail::catalogLanguageCandidates(candidate)) {
      if (loadCatalog(lang, m_active)) {
        std::scoped_lock lock(m_languageMutex);
        m_language = lang;
        m_rtl = detail::isRtlLanguage(m_language);
        if (lang == candidate) {
          kLog.info("language: {}", m_language);
        } else {
          kLog.info("language: {} (from {})", m_language, candidate);
        }
        return;
      }
    }

    kLog.warn("no catalog for '{}', falling back to English", candidate);
    m_active.clear();
    std::scoped_lock lock(m_languageMutex);
    m_language = "en";
    m_rtl = false;
  }

  void Service::setLanguage(std::string_view lang) {
    // Compare the resolved request, not the loaded catalog: an empty (auto) or regional tag
    // resolves to a different catalog name and would otherwise reload on every config reload.
    if (resolveRequestedLanguage(lang) == m_requestedLanguage) {
      return;
    }
    init(lang);
  }

  std::string Service::language() const {
    std::scoped_lock lock(m_languageMutex);
    return m_language;
  }

  std::string_view Service::lookup(std::string_view dottedKey) const {
    if (auto it = m_active.find(dottedKey); it != m_active.end()) {
      return it->second;
    }
    if (auto it = m_fallback.find(dottedKey); it != m_fallback.end()) {
      return it->second;
    }
    return {};
  }

} // namespace i18n
