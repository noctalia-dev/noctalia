#include "launcher/fuzzy_match.h"

#include "fzy/match.h"
#include "util/string_utils.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace FuzzyMatch {
  namespace {

    // fzy's scorer constants. matchRanges() mirrors its recurrence so the
    // highlighted path is the one that produced the score.
    constexpr score_t kGapLeading = -0.005;
    constexpr score_t kGapTrailing = -0.005;
    constexpr score_t kGapInner = -0.01;
    constexpr score_t kMatchConsecutive = 1.0;
    constexpr score_t kMatchSlash = 0.9;
    constexpr score_t kMatchWord = 0.8;
    constexpr score_t kMatchCapital = 0.7;
    constexpr score_t kMatchDot = 0.6;
    constexpr std::size_t kMatchMaxLen = 1024;

    unsigned char asciiLower(unsigned char c) {
      return c >= 'A' && c <= 'Z' ? static_cast<unsigned char>(c - 'A' + 'a') : c;
    }

    bool isAsciiLower(unsigned char c) { return c >= 'a' && c <= 'z'; }

    bool isAsciiUpper(unsigned char c) { return c >= 'A' && c <= 'Z'; }

    bool isAsciiAlnum(unsigned char c) { return isAsciiLower(c) || isAsciiUpper(c) || (c >= '0' && c <= '9'); }

    score_t bonusFor(unsigned char previous, unsigned char current) {
      // fzy indexes the bonus by the current byte (bonus_index): only ASCII
      // letters and digits can receive one, punctuation and non-ASCII get 0.
      if (!isAsciiAlnum(current)) {
        return 0.0;
      }
      switch (previous) {
      case '/':
        return kMatchSlash;
      case '-':
      case '_':
      case ' ':
        return kMatchWord;
      case '.':
        return kMatchDot;
      default:
        break;
      }
      if (isAsciiLower(previous) && isAsciiUpper(current)) {
        return kMatchCapital;
      }
      return 0.0;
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
    const std::size_t needleLength = needle.size();
    const std::size_t haystackLength = std::strlen(haystack.c_str());
    if (needleLength == 0 || haystackLength == 0 || needleLength > haystackLength) {
      return {};
    }
    if (has_match(needle.c_str(), haystack.c_str()) == 0) {
      return {};
    }
    if (needleLength == haystackLength) {
      return {MatchRange{.startByte = 0, .endByte = haystackLength}};
    }
    if (needleLength > kMatchMaxLen || haystackLength > kMatchMaxLen) {
      return {};
    }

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

    std::vector<score_t> bonus(haystackLength, 0.0);
    auto previous = static_cast<unsigned char>('/');
    for (std::size_t j = 0; j < haystackLength; ++j) {
      const auto current = static_cast<unsigned char>(haystack[j]);
      bonus[j] = bonusFor(previous, current);
      previous = current;
    }

    // Parent bits per cell: which branch of the fzy recurrence won. They are
    // all backtracking needs, so the score matrices stay rolling rows.
    constexpr std::uint8_t kMFromGap = 1U;
    constexpr std::uint8_t kDFromConsecutive = 2U;
    std::vector<std::uint8_t> parents(needleLength * haystackLength, 0);
    std::vector<score_t> lastD(haystackLength, SCORE_MIN);
    std::vector<score_t> lastM(haystackLength, SCORE_MIN);
    std::vector<score_t> currentD(haystackLength, SCORE_MIN);
    std::vector<score_t> currentM(haystackLength, SCORE_MIN);

    for (std::size_t i = 0; i < needleLength; ++i) {
      const score_t gap = i + 1 == needleLength ? kGapTrailing : kGapInner;
      score_t previousM = SCORE_MIN;
      for (std::size_t j = 0; j < haystackLength; ++j) {
        score_t matchScore = SCORE_MIN;
        std::uint8_t flags = 0;
        if (asciiLower(static_cast<unsigned char>(needle[i])) == asciiLower(static_cast<unsigned char>(haystack[j]))) {
          if (i == 0) {
            matchScore = static_cast<score_t>(j) * kGapLeading + bonus[j];
          } else if (j > 0) {
            const score_t fromM = lastM[j - 1] + bonus[j];
            const score_t fromD = lastD[j - 1] + kMatchConsecutive;
            if (fromD >= fromM) {
              matchScore = fromD;
              flags |= kDFromConsecutive;
            } else {
              matchScore = fromM;
            }
          }
        }
        currentD[j] = matchScore;
        const score_t gapScore = previousM + gap;
        if (matchScore > gapScore) {
          currentM[j] = matchScore;
        } else {
          currentM[j] = gapScore;
          flags |= kMFromGap;
        }
        previousM = currentM[j];
        parents[i * haystackLength + j] = flags;
      }
      std::swap(lastD, currentD);
      std::swap(lastM, currentM);
    }

    if (!(lastM[haystackLength - 1] > SCORE_MIN)) {
      return {};
    }

    // Guard against drifting from the vendored scorer: only highlight a path
    // whose optimum is exactly the score fzy reports for this pair. A mismatch
    // (e.g. an unexpected scorer revision) degrades to no highlight instead of
    // emphasizing characters the ranking did not pick.
    constexpr double kScoreTolerance = 1e-6;
    const score_t reference = match(needle.c_str(), haystack.c_str());
    if (reference == SCORE_MIN
        || reference == SCORE_MAX
        || !std::isfinite(reference)
        || std::fabs(static_cast<double>(lastM[haystackLength - 1]) - static_cast<double>(reference))
            > kScoreTolerance) {
      return {};
    }

    // Walk the winning optimum back through the M (best within a prefix) and D
    // (needle[i] matched exactly at j) states, marking every matched column.
    std::vector<bool> matched(haystackLength, false);
    std::ptrdiff_t row = static_cast<std::ptrdiff_t>(needleLength) - 1;
    std::ptrdiff_t column = static_cast<std::ptrdiff_t>(haystackLength) - 1;
    bool inMatch = false;
    while (row >= 0 && column >= 0) {
      const std::uint8_t flags =
          parents[static_cast<std::size_t>(row) * haystackLength + static_cast<std::size_t>(column)];
      if (!inMatch) {
        if ((flags & kMFromGap) != 0U) {
          if (column == 0) {
            return {};
          }
          --column;
          continue;
        }
        inMatch = true;
        continue;
      }
      matched[static_cast<std::size_t>(column)] = true;
      if (row == 0) {
        break;
      }
      // A consecutive D came from D at (row-1, column-1); otherwise it came from
      // M at that cell, which may have skipped haystack bytes before matching.
      inMatch = (flags & kDFromConsecutive) != 0U;
      --row;
      if (column == 0) {
        return {};
      }
      --column;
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
