#include "launcher/fuzzy_match.h"
#include "tests/test_check.h"

#include <string>
#include <string_view>
#include <vector>

namespace {

  using FuzzyMatch::MatchRange;

  void expectRanges(std::string_view pattern, std::string_view text, const std::vector<MatchRange>& expected) {
    TEST_CHECK(FuzzyMatch::matchRanges(pattern, text) == expected);
  }

} // namespace

int main() {
  // Empty and non-matching patterns highlight nothing.
  expectRanges("", "alpha", {});
  expectRanges("zz", "alpha", {});
  expectRanges("abc", "", {});

  // fzy reads C strings, so a NUL truncates the input.
  expectRanges(std::string_view("a\0b", 3), "abc", {MatchRange{.startByte = 0, .endByte = 1}});
  expectRanges(std::string_view("a\0b", 3), std::string_view("a\0b", 3), {MatchRange{.startByte = 0, .endByte = 1}});

  // Equal lengths are a full match; matching is ASCII case-insensitive.
  expectRanges("abc", "abc", {MatchRange{.startByte = 0, .endByte = 3}});
  expectRanges("AB", "ab", {MatchRange{.startByte = 0, .endByte = 2}});

  // Candidates over MATCH_MAX_LEN are rejected, literal or not.
  const std::string longText(1025, 'a');
  expectRanges(longText, longText, {});

  // Non-contiguous matches become separate runs.
  expectRanges("ac", "abc", {MatchRange{.startByte = 0, .endByte = 1}, MatchRange{.startByte = 2, .endByte = 3}});

  // The gap stays in the plain text; only "a" and "b" are highlighted.
  expectRanges("ab", "a b", {MatchRange{.startByte = 0, .endByte = 1}, MatchRange{.startByte = 2, .endByte = 3}});

  // Multi-byte UTF-8 characters are highlighted as a whole, never split.
  expectRanges("é", "café", {MatchRange{.startByte = 3, .endByte = 5}});
  expectRanges("caf", "café", {MatchRange{.startByte = 0, .endByte = 3}});

  // Invalid UTF-8 hits inside a character are skipped; the fuzzy path widens
  // to whole characters.
  expectRanges(std::string_view("\xA9", 1), "é", {MatchRange{.startByte = 0, .endByte = 2}});
  expectRanges(std::string_view("\xC3", 1), "é", {MatchRange{.startByte = 0, .endByte = 2}});

  // A literal pattern highlights every occurrence, not only the fuzzy optimum.
  expectRanges("2", "Hotel Inhumans Season 2 - 09", {MatchRange{.startByte = 22, .endByte = 23}});
  expectRanges(
      "2", "Ao no Hako - S02E02",
      {MatchRange{.startByte = 15, .endByte = 16}, MatchRange{.startByte = 18, .endByte = 19}}
  );
  expectRanges(
      "a", "banana",
      {MatchRange{.startByte = 1, .endByte = 2}, MatchRange{.startByte = 3, .endByte = 4},
       MatchRange{.startByte = 5, .endByte = 6}}
  );
  // Adjacent occurrences merge into one run.
  expectRanges("aa", "aaaa", {MatchRange{.startByte = 0, .endByte = 4}});
  // Overlapping occurrences merge into their union.
  expectRanges("aba", "ababa", {MatchRange{.startByte = 0, .endByte = 5}});

  // A match on the first character keeps the leading slash bonus.
  expectRanges("hotel", "Hotel Inhumans", {MatchRange{.startByte = 0, .endByte = 5}});
  expectRanges("otel", "Hotel Inhumans", {MatchRange{.startByte = 1, .endByte = 5}});
  expectRanges(
      "hin", "Hotel Inhumans", {MatchRange{.startByte = 0, .endByte = 1}, MatchRange{.startByte = 6, .endByte = 8}}
  );

  // Non-literal patterns use fzy's position backtrace.
  expectRanges(
      "mc", "myCamelCase", {MatchRange{.startByte = 0, .endByte = 1}, MatchRange{.startByte = 2, .endByte = 3}}
  );
  expectRanges(
      "fb", "foo_bar-baz.qux", {MatchRange{.startByte = 0, .endByte = 1}, MatchRange{.startByte = 4, .endByte = 5}}
  );
  // Duplicate haystack characters: the optimum keeps the earlier one.
  expectRanges("s2", "S02E02", {MatchRange{.startByte = 0, .endByte = 1}, MatchRange{.startByte = 2, .endByte = 3}});
  // fzy gives no word bonus to a multi-byte character after a separator.
  expectRanges("aé", "a é", {MatchRange{.startByte = 0, .endByte = 1}, MatchRange{.startByte = 2, .endByte = 4}});

  // A scored match must always yield at least one highlighted range.
  constexpr std::string_view kTexts[] = {
      "Hotel Inhumans",
      "Ao no Hako - S02E02",
      "myCamelCase",
      "foo_bar-baz.qux",
      "a/b/c",
      "S02E01",
      "café",
      "Ω omega",
      "hello world",
      "ab",
      "a b",
  };
  constexpr std::string_view kPatterns[] = {
      "h", "hotel", "hin", "2", "mc", "fb", "abc", "s02", "é", "caf", "o", "e0",
  };
  for (const std::string_view text : kTexts) {
    for (const std::string_view pattern : kPatterns) {
      if (FuzzyMatch::isMatch(FuzzyMatch::score(pattern, text))) {
        TEST_CHECK(!FuzzyMatch::matchRanges(pattern, text).empty());
      }
    }
  }

  return 0;
}
