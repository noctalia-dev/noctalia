#pragma once

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <vector>

struct PowerProfileEntry {
  std::string id;
  std::string label;
  std::string shortLabel;
  std::string description;
  std::string icon;
  std::string osdLabel;
  std::string osdIcon;
  bool visible = true;
  bool cycle = true;
  int position = 0;

  bool operator==(const PowerProfileEntry&) const = default;
};

struct PowerProfileConfig {
  std::string backend = "ppd";
  std::string osdFormat = "{label}";
  bool externalOsd = true;
  std::vector<PowerProfileEntry> ppd;
  std::vector<PowerProfileEntry> tuned;

  bool operator==(const PowerProfileConfig&) const = default;

  const PowerProfileEntry& entry(std::string_view provider, std::string_view id) const {
    static const PowerProfileEntry defaults;
    const auto& entries = provider == "tuned" ? tuned : ppd;
    const auto it = std::ranges::find(entries, id, &PowerProfileEntry::id);
    return it == entries.end() ? defaults : *it;
  }

  std::vector<std::string> ordered(
      std::string_view provider, const std::vector<std::string>& available, bool includeHidden = false,
      bool cycling = false
  ) const {
    std::vector<std::string> result;
    const auto append = [&](const std::string& id) {
      const auto& item = entry(provider, id);
      if (!id.empty()
          && (includeHidden || item.visible)
          && (!cycling || item.cycle)
          && !std::ranges::contains(result, id)) {
        result.push_back(id);
      }
    };
    if (provider == "ppd") {
      for (const auto* id : {"power-saver", "balanced", "performance"}) {
        if (std::ranges::contains(available, id)) {
          append(id);
        }
      }
    }
    for (const auto& id : available) {
      append(id);
    }
    std::ranges::stable_sort(result, {}, [&](const auto& id) { return entry(provider, id).position; });
    return result;
  }
};

namespace power {
  inline std::string nextProfile(const std::vector<std::string>& ids, std::string_view active, int direction) {
    if (ids.empty()) {
      return {};
    }
    const auto it = std::ranges::find(ids, active);
    if (it == ids.end()) {
      return direction < 0 ? ids.back() : ids.front();
    }
    const auto index = static_cast<std::size_t>(it - ids.begin());
    return ids[(index + (direction < 0 ? ids.size() - 1 : 1)) % ids.size()];
  }

  struct Presentation {
    std::string label;
    std::string shortLabel;
    std::string description;
    std::string icon;

    std::string format(std::string_view pattern, std::string_view id, std::string_view backend) const {
      std::string result;
      while (!pattern.empty()) {
        const auto start = pattern.find('{');
        result.append(pattern.substr(0, start));
        if (start == pattern.npos) {
          break;
        }
        pattern.remove_prefix(start);
        const auto end = pattern.find('}');
        if (end == pattern.npos) {
          result.append(pattern);
          break;
        }
        const auto token = pattern.substr(0, end + 1);
        if (token == "{label}") {
          result += label;
        } else if (token == "{short_label}") {
          result += shortLabel;
        } else if (token == "{description}") {
          result += description;
        } else if (token == "{profile}") {
          result += id;
        } else if (token == "{backend}") {
          result += backend;
        } else {
          result += token;
        }
        pattern.remove_prefix(end + 1);
      }
      return result;
    }
  };

  inline Presentation customize(Presentation value, const PowerProfileEntry& item, bool osd) {
    if (!item.label.empty()) {
      value.label = item.label;
    }
    value.shortLabel = item.shortLabel.empty() ? value.label : item.shortLabel;
    if (!item.description.empty()) {
      value.description = item.description;
    }
    if (!item.icon.empty()) {
      value.icon = item.icon;
    }
    if (osd && !item.osdLabel.empty()) {
      value.label = item.osdLabel;
    }
    if (osd && !item.osdIcon.empty()) {
      value.icon = item.osdIcon;
    }
    return value;
  }
} // namespace power
