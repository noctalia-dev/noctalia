#include "launcher/fuzzy_match.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <vector>

namespace FuzzyMatch {

  namespace {

    constexpr double kExactMatchScore = 1024.0;
    constexpr double kLeadingGap = -0.005;
    constexpr double kTrailingGap = -0.005;
    constexpr double kInnerGap = -0.01;
    constexpr double kRunBonus = 1.0;
    constexpr double kAfterSlashBonus = 0.9;
    constexpr double kAfterSeparatorBonus = 0.8;
    constexpr double kCamelCaseBonus = 0.7;
    constexpr double kAfterDotBonus = 0.6;

    // Texts up to this length reuse per-thread scratch; longer ones use a temporary buffer.
    constexpr std::size_t kRetainedColumns = 4096;

    constexpr bool isUpper(unsigned char c) { return c >= 'A' && c <= 'Z'; }
    constexpr bool isLower(unsigned char c) { return c >= 'a' && c <= 'z'; }
    constexpr bool isDigit(unsigned char c) { return c >= '0' && c <= '9'; }

    constexpr unsigned char foldAscii(unsigned char c) {
      return isUpper(c) ? static_cast<unsigned char>(c + ('a' - 'A')) : c;
    }

    constexpr double boundaryBonus(unsigned char previous, unsigned char current) {
      const bool upper = isUpper(current);
      if (!upper && !isLower(current) && !isDigit(current)) {
        return 0.0;
      }
      if (previous == '/') {
        return kAfterSlashBonus;
      }
      if (previous == '-' || previous == '_' || previous == ' ') {
        return kAfterSeparatorBonus;
      }
      if (previous == '.') {
        return kAfterDotBonus;
      }
      if (upper && isLower(previous)) {
        return kCamelCaseBonus;
      }
      return 0.0;
    }

    struct Cell {
      double placed;
      double best;
    };

    struct Scratch {
      std::vector<Cell> rows;
      std::vector<std::size_t> bounds;
    };

    template <typename T> void growTo(std::vector<T>& values, std::size_t size) {
      if (values.size() < size) {
        values.resize(size);
      }
    }

    unsigned char byteAt(std::string_view s, std::size_t i) { return static_cast<unsigned char>(s[i]); }

    // Index of the first byte at or after `from` that folds to `folded`, or text.size().
    std::size_t findFolded(std::string_view text, std::size_t from, unsigned char folded) {
      const char* start = text.data() + from;
      std::size_t span = text.size() - from;
      const auto* hit = static_cast<const char*>(std::memchr(start, folded, span));
      if (isLower(folded)) {
        if (hit != nullptr) {
          span = static_cast<std::size_t>(hit - start);
        }
        const auto* upperHit = static_cast<const char*>(std::memchr(start, folded - ('a' - 'A'), span));
        if (upperHit != nullptr) {
          hit = upperHit;
        }
      }
      return hit == nullptr ? text.size() : static_cast<std::size_t>(hit - text.data());
    }

  } // namespace

  // Scores the pattern as a case-insensitive subsequence of the text: matches at word starts,
  // camel-case humps and in runs earn bonuses, skipped text costs a small gap penalty.
  double score(std::string_view pattern, std::string_view text) {
    const std::size_t n = pattern.size();
    const std::size_t m = text.size();
    if (n == 0) {
      return 0.0;
    }
    if (n > m) {
      return noMatchScore;
    }

    static thread_local Scratch threadScratch;
    Scratch localScratch;
    Scratch& scratch = m <= kRetainedColumns ? threadScratch : localScratch;

    growTo(scratch.bounds, 2 * n);
    std::size_t* first = scratch.bounds.data();
    std::size_t* last = first + n;

    std::size_t j = 0;
    for (std::size_t i = 0; i < n; ++i) {
      j = findFolded(text, j, foldAscii(byteAt(pattern, i)));
      if (j == m) {
        return noMatchScore;
      }
      first[i] = j++;
    }

    if (n == m) {
      return kExactMatchScore;
    }

    std::size_t k = m;
    for (std::size_t i = n - 1; i > 0; --i) {
      const unsigned char c = foldAscii(byteAt(pattern, i));
      do {
        --k;
      } while (foldAscii(byteAt(text, k)) != c);
      last[i] = k;
    }

    growTo(scratch.rows, 2 * m);
    Cell* rows = scratch.rows.data();

    // Row i only spans first[i]..last[i + 1] - 1: earlier cells are unreachable, later ones
    // hold no occurrence of pattern[i], so every prev[j - 1] read was written by the last row.
    double running = noMatchScore;
    for (std::size_t i = 0; i < n; ++i) {
      Cell* cur = rows + ((i % 2) * m);
      const Cell* prev = rows + (((i + 1) % 2) * m);
      const unsigned char c = foldAscii(byteAt(pattern, i));
      const bool lastRow = i + 1 == n;
      const double gap = lastRow ? kTrailingGap : kInnerGap;
      const std::size_t end = lastRow ? m - 1 : last[i + 1] - 1;

      running = noMatchScore;
      for (j = first[i]; j <= end; ++j) {
        double placed = noMatchScore;
        if (foldAscii(byteAt(text, j)) == c) {
          const double bonus = boundaryBonus(j == 0 ? '/' : byteAt(text, j - 1), byteAt(text, j));
          placed = i == 0 ? (static_cast<double>(j) * kLeadingGap) + bonus
                          : std::max(prev[j - 1].best + bonus, prev[j - 1].placed + kRunBonus);
        }
        running = std::max(placed, running + gap);
        cur[j] = Cell{.placed = placed, .best = running};
      }
    }
    return running;
  }

} // namespace FuzzyMatch
