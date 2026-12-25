#pragma once

#include "shell/tray/tray_identifier.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <unordered_map>
#include <vector>

namespace tray {

  struct RankedItem {
    const TrayItemInfo* item;
    std::size_t pin;
  };

  // Keep aliases together so a match always refers to the original config slot.
  inline std::vector<RankedItem>
  orderedItems(const std::vector<TrayItemInfo>& items, const std::vector<std::string>& pins) {
    std::unordered_map<std::string, std::size_t> ranks;
    for (std::size_t i = 0; i < pins.size(); ++i) {
      for (const auto& variant : identifierVariants(pins[i])) {
        if (!looksGenericStatusItemName(variant) && !isTransientUniqueIdentifier(variant)) {
          ranks.try_emplace(StringUtils::toLower(variant), i);
        }
      }
    }

    std::vector<RankedItem> result;
    result.reserve(items.size());
    for (const auto& item : items) {
      auto pin = pins.size();
      if (!ranks.empty()) {
        for (const auto& candidate : pinMatchCandidates(item)) {
          if (const auto it = ranks.find(candidate); it != ranks.end()) {
            pin = std::min(pin, it->second);
          }
        }
      }
      result.push_back({&item, pin});
    }
    if (!ranks.empty()) {
      std::ranges::stable_sort(result, {}, &RankedItem::pin);
    }
    return result;
  }

  // Move the original entry, including across pins whose apps are not currently running.
  inline void movePin(std::vector<std::string>& pins, std::size_t from, std::size_t to) {
    if (from == to || from >= pins.size() || to >= pins.size()) {
      return;
    }
    auto source = pins.begin() + static_cast<std::ptrdiff_t>(from);
    auto target = pins.begin() + static_cast<std::ptrdiff_t>(to);
    if (from < to) {
      std::rotate(source, source + 1, target + 1);
    } else {
      std::rotate(target, source, source + 1);
    }
  }

} // namespace tray
