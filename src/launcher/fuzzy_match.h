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

  // Matched character ranges for highlighting. When the pattern occurs literally
  // (ASCII case-insensitive), every occurrence is returned and overlapping
  // occurrences are merged; otherwise the ranges come from the same dynamic
  // program as score(). Empty when the pattern is empty or does not match.
  // Contiguous characters are merged and ranges always start and end on UTF-8
  // character boundaries.
  std::vector<MatchRange> matchRanges(std::string_view pattern, std::string_view text);

} // namespace FuzzyMatch
