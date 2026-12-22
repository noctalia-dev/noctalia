#pragma once

#include "shell/tray/tray_identifier.h"
#include "util/string_utils.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>

namespace tray {

  // Lower rank wins, then first claim: exact keys beat derived forms (tail-stripped, case/separator-folded),
  // and an entry's own keys beat its launcher's exec name (Steam games vs Steam).
  enum IconKeyRank : std::uint8_t { OwnExact, ExecExact, OwnDerived, ExecDerived };

  struct IconIndex {
    std::unordered_map<std::string, std::string> icons;
    std::unordered_map<std::string, IconKeyRank> ranks;

    void add(std::string_view key, std::string_view icon, bool exec) {
      if (key.empty() || icon.empty()) {
        return;
      }
      const std::string lower = StringUtils::toLower(key);
      for (const auto& variant : identifierVariants(key)) {
        const bool exact = variant == key || variant == lower;
        const IconKeyRank rank = exec ? (exact ? ExecExact : ExecDerived) : (exact ? OwnExact : OwnDerived);
        if (const auto it = ranks.find(variant); it != ranks.end() && it->second <= rank) {
          continue;
        }
        ranks.insert_or_assign(variant, rank);
        icons.insert_or_assign(variant, std::string(icon));
      }
    }
  };

} // namespace tray
