#pragma once

#include "config/toml.h"

#include <algorithm>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scripting {

  // A plugin.toml table as seen by the manifest parser. With a `problems` sink (lint only) it
  // remembers every key the parser looks up, so the keys a manifest may use are exactly the ones
  // the parser reads, and it collects mistakes the runtime tolerates silently. Without a sink it
  // is a plain lookup. Looked-up keys are kept as views: pass string literals.
  class ManifestTable {
  public:
    ManifestTable(const toml::table& table, std::vector<std::string>* problems)
        : m_table(table), m_problems(problems) {}

    toml::node_view<const toml::node> operator[](std::string_view key) const {
      markRead(key);
      return m_table[key];
    }

    bool contains(std::string_view key) const {
      markRead(key);
      return m_table.contains(key);
    }

    template <typename... Args> void setContext(std::format_string<Args...> fmt, Args&&... args) {
      if (m_problems != nullptr) {
        m_context = std::format(fmt, std::forward<Args>(args)...);
      }
    }

    const std::string& context() const noexcept { return m_context; }
    std::vector<std::string>* problems() const noexcept { return m_problems; }

    // Records "<context>: <message>". A no-op outside lint.
    template <typename... Args> void problem(std::format_string<Args...> fmt, Args&&... args) const {
      if (m_problems != nullptr) {
        std::string message = std::format(fmt, std::forward<Args>(args)...);
        m_problems->push_back(m_context.empty() ? std::move(message) : std::format("{}: {}", m_context, message));
      }
    }

    // Records every key the parser never looked up. Call once the table is fully parsed.
    void reportUnknownKeys() const {
      if (m_problems == nullptr) {
        return;
      }
      for (const auto& [key, node] : m_table) {
        if (!std::ranges::contains(m_read, key.str())) {
          problem("unknown key '{}'", key.str());
        }
      }
    }

  private:
    void markRead(std::string_view key) const {
      if (m_problems != nullptr) {
        m_read.push_back(key);
      }
    }

    const toml::table& m_table;
    std::vector<std::string>* m_problems;
    std::string m_context;
    mutable std::vector<std::string_view> m_read;
  };

} // namespace scripting
