#include "launcher/fuzzy_match.h"

#include "fzy/match.h"
#include "util/string_utils.h"

#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace FuzzyMatch {
  namespace {

    // fzy's hard input limit, enforced by match() and match_positions().
    constexpr std::size_t kMatchMaxLen = MATCH_MAX_LEN;

    unsigned char asciiLower(unsigned char c) {
      return c >= 'A' && c <= 'Z' ? static_cast<unsigned char>(c - 'A' + 'a') : c;
    }

  } // namespace

  double score(std::string_view pattern, std::string_view text) {
    if (pattern.empty()) {
      return 0.0;
    }
    if (text.empty()) {
      return noMatchScore;
    }

    // fzy's has_match only widens lowercase needle chars to match either case, so an
    // uppercase query char would fail to match lowercase text. Lowercase the needle to
    // keep matching fully case-insensitive (the scorer lowercases the haystack itself).
    const std::string needle = StringUtils::toLower(pattern);
    const std::string haystack(text);
    if (has_match(needle.c_str(), haystack.c_str()) == 0) {
      return noMatchScore;
    }

    const score_t rawScore = match(needle.c_str(), haystack.c_str());
    if (rawScore == SCORE_MAX) {
      return 1024.0;
    }
    if (rawScore == SCORE_MIN || !std::isfinite(rawScore)) {
      return noMatchScore;
    }
    return rawScore;
  }

  std::vector<MatchRange> matchRanges(std::string_view pattern, std::string_view text) {
    if (pattern.empty() || text.empty()) {
      return {};
    }

    const std::string needle = StringUtils::toLower(pattern);
    const std::string haystack(text);
    // fzy scans both strings as C strings; use the same bounds here so the
    // literal scan and the scorer never disagree about the input.
    const std::size_t needleLength = std::strlen(needle.c_str());
    const std::size_t haystackLength = std::strlen(haystack.c_str());
    if (needleLength == 0 || haystackLength == 0 || needleLength > haystackLength) {
      return {};
    }
    if (needleLength > kMatchMaxLen || haystackLength > kMatchMaxLen) {
      return {};
    }
    if (has_match(needle.c_str(), haystack.c_str()) == 0) {
      return {};
    }

    // A position is a character boundary at the ends of the string or on a byte
    // that does not continue a sequence.
    const auto isCharBoundary = [&](std::size_t pos) {
      return pos == 0 || pos >= haystackLength || (static_cast<unsigned char>(haystack[pos]) & 0xC0U) != 0x80U;
    };

    // An exact (ASCII case-insensitive) occurrence is the strongest possible
    // fuzzy match, so highlight every occurrence instead of only the single
    // path the optimum picks (e.g. both "2" in "S02E02"). Overlapping
    // occurrences merge into their union.
    std::vector<MatchRange> literalRanges;
    std::size_t literalPos = 0;
    while (literalPos + needleLength <= haystackLength) {
      bool found = true;
      for (std::size_t k = 0; k < needleLength; ++k) {
        if (asciiLower(static_cast<unsigned char>(haystack[literalPos + k])) != static_cast<unsigned char>(needle[k])) {
          found = false;
          break;
        }
      }
      if (!found) {
        ++literalPos;
        continue;
      }
      const std::size_t end = literalPos + needleLength;
      // Invalid UTF-8 in the pattern can hit bytes inside a multi-byte
      // character; skip it so a literal range never cuts one.
      if (!isCharBoundary(literalPos) || !isCharBoundary(end)) {
        ++literalPos;
        continue;
      }
      if (!literalRanges.empty() && literalPos <= literalRanges.back().endByte) {
        literalRanges.back().endByte = end;
      } else {
        literalRanges.push_back(MatchRange{.startByte = literalPos, .endByte = end});
      }
      ++literalPos;
    }
    if (!literalRanges.empty()) {
      return literalRanges;
    }

    // fzy returns both the score and the positions of the optimal path, so the
    // highlighted characters are exactly the ones that produced the score.
    std::vector<std::size_t> positions(needleLength, haystackLength);
    const score_t result = match_positions(needle.c_str(), haystack.c_str(), positions.data());
    if (!(result > SCORE_MIN)) {
      return {};
    }

    std::vector<bool> matched(haystackLength, false);
    for (const std::size_t position : positions) {
      if (position >= haystackLength) {
        return {};
      }
      matched[position] = true;
    }

    const auto utf8Length = [&](std::size_t pos) {
      const auto lead = static_cast<unsigned char>(haystack[pos]);
      std::size_t length = 1;
      if ((lead & 0xE0U) == 0xC0U) {
        length = 2;
      } else if ((lead & 0xF0U) == 0xE0U) {
        length = 3;
      } else if ((lead & 0xF8U) == 0xF0U) {
        length = 4;
      }
      if (pos + length > haystackLength) {
        return std::size_t{1};
      }
      for (std::size_t k = 1; k < length; ++k) {
        if ((static_cast<unsigned char>(haystack[pos + k]) & 0xC0U) != 0x80U) {
          return std::size_t{1};
        }
      }
      return length;
    };

    std::vector<MatchRange> ranges;
    std::size_t pos = 0;
    while (pos < haystackLength) {
      const std::size_t length = utf8Length(pos);
      bool charMatched = false;
      for (std::size_t k = 0; k < length; ++k) {
        charMatched = charMatched || matched[pos + k];
      }
      if (charMatched) {
        const std::size_t end = pos + length;
        if (!ranges.empty() && ranges.back().endByte == pos) {
          ranges.back().endByte = end;
        } else {
          ranges.push_back(MatchRange{.startByte = pos, .endByte = end});
        }
      }
      pos += length;
    }
    return ranges;
  }

} // namespace FuzzyMatch
