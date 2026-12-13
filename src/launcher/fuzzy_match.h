#pragma once

#include <cstddef>
#include <limits>
#include <string_view>
#include <vector>

namespace FuzzyMatch {

  inline constexpr double noMatchScore = -std::numeric_limits<double>::infinity();

  inline bool isMatch(double value) noexcept { return value > noMatchScore; }

  // Byte range [startByte, endByte) of one contiguous highlighted run.
  struct MatchRange {
    std::size_t startByte = 0;
    std::size_t endByte = 0;

    bool operator==(const MatchRange&) const = default;
  };

  double score(std::string_view pattern, std::string_view text);

  // Matched character ranges for highlighting. A literal pattern (ASCII
  // case-insensitive) highlights every occurrence, merging overlaps; otherwise
  // the ranges come from the same matcher as score(). Empty when there is no
  // match. Ranges are contiguous and always start and end on UTF-8 boundaries.
  std::vector<MatchRange> matchRanges(std::string_view pattern, std::string_view text);

} // namespace FuzzyMatch
