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

  // fzy reads both strings as C strings; a NUL truncates them, so the highlight
  // follows the scored prefix instead of the raw std::string length.
  expectRanges(std::string_view("a\0b", 3), "abc", {MatchRange{.startByte = 0, .endByte = 1}});
  expectRanges(std::string_view("a\0b", 3), std::string_view("a\0b", 3), {MatchRange{.startByte = 0, .endByte = 1}});

  // Equal lengths are a full match; matching is ASCII case-insensitive.
  expectRanges("abc", "abc", {MatchRange{.startByte = 0, .endByte = 3}});
  expectRanges("AB", "ab", {MatchRange{.startByte = 0, .endByte = 2}});

  // fzy rejects candidates beyond MATCH_MAX_LEN; the highlight must not invent
  // a full-length run for them, and the literal scan stays bounded.
  const std::string longText(1025, 'a');
  expectRanges(longText, longText, {});

  // Non-contiguous matches become separate runs.
  expectRanges("ac", "abc", {MatchRange{.startByte = 0, .endByte = 1}, MatchRange{.startByte = 2, .endByte = 3}});

  // The gap byte between runs is preserved in the plain text (the label keeps
  // rendering "a b"; only "a" and "b" are highlighted).
  expectRanges("ab", "a b", {MatchRange{.startByte = 0, .endByte = 1}, MatchRange{.startByte = 2, .endByte = 3}});

  // Multi-byte UTF-8 characters are highlighted as a whole, never split.
  expectRanges("é", "café", {MatchRange{.startByte = 3, .endByte = 5}});
  expectRanges("caf", "café", {MatchRange{.startByte = 0, .endByte = 3}});

  // An invalid UTF-8 pattern can hit bytes inside a multi-byte character; the
  // literal fast path must not cut it. The fuzzy path then widens to the whole
  // character.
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

  // A match on the label's first character (uppercase included) keeps the
  // leading slash bonus, so it must still be highlighted.
  expectRanges("hotel", "Hotel Inhumans", {MatchRange{.startByte = 0, .endByte = 5}});
  expectRanges("otel", "Hotel Inhumans", {MatchRange{.startByte = 1, .endByte = 5}});
  expectRanges(
      "hin", "Hotel Inhumans", {MatchRange{.startByte = 0, .endByte = 1}, MatchRange{.startByte = 6, .endByte = 8}}
  );

  // Non-literal patterns come from fzy's position backtrace; assert the chosen path.
  expectRanges(
      "mc", "myCamelCase", {MatchRange{.startByte = 0, .endByte = 1}, MatchRange{.startByte = 2, .endByte = 3}}
  );
  expectRanges(
      "fb", "foo_bar-baz.qux", {MatchRange{.startByte = 0, .endByte = 1}, MatchRange{.startByte = 4, .endByte = 5}}
  );
  // Duplicate haystack characters: the optimum keeps the earlier one.
  expectRanges("s2", "S02E02", {MatchRange{.startByte = 0, .endByte = 1}, MatchRange{.startByte = 2, .endByte = 3}});
  // A multi-byte character after a separator gets no word bonus, because fzy
  // only scores ASCII alphanumerics; the positions must agree with the score.
  expectRanges("aé", "a é", {MatchRange{.startByte = 0, .endByte = 1}, MatchRange{.startByte = 2, .endByte = 4}});

  // The highlight must never silently drop a match the scorer accepted. This
  // runs the position backtrace against the scorer over camelCase, separators,
  // digits, repeats and UTF-8.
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
