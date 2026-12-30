#include "launcher/fuzzy_match.h"
#include "tests/test_check.h"

#include <string>
#include <string_view>

namespace {

  struct Golden {
    std::string_view pattern;
    std::string_view text;
    double expected;
  };

  // Plugins see these values through noctalia.fuzzyScore and launcher ranking adds constants to them.
  constexpr Golden kGolden[] = {
      {.pattern = "fb", .text = "foo/bar", .expected = 1.7600000000000002},
      {.pattern = "fb", .text = "foo-bar", .expected = 1.6600000000000001},
      {.pattern = "fb", .text = "fooBar", .expected = 1.5700000000000003},
      {.pattern = "fb", .text = "foo.bar", .expected = 1.4600000000000002},
      {.pattern = "fb", .text = "foobar", .expected = 0.87},
      {.pattern = "abc", .text = "abc-xyz", .expected = 2.8800000000000003},
      {.pattern = "ab", .text = "xxab", .expected = 0.99},
      {.pattern = "term", .text = "gnome-terminal", .expected = 3.7500000000000004},
      {.pattern = "FF", .text = "Firefox Web Browser", .expected = 0.7999999999999999},
      {.pattern = "vsc", .text = "visual studio code", .expected = 2.365},
      {.pattern = "é", .text = "café", .expected = 0.985},
      {.pattern = "a1", .text = "Album 1", .expected = 1.65},
      {.pattern = "gc", .text = "google-chrome", .expected = 1.6150000000000007},
      {.pattern = "gc", .text = "magic", .expected = -0.02},
  };

} // namespace

int main() {
  for (const Golden& golden : kGolden) {
    TEST_NEAR(FuzzyMatch::score(golden.pattern, golden.text), golden.expected, 1e-12);
  }

  TEST_CHECK(FuzzyMatch::score("FiReFoX", "firefox") == 1024.0);
  TEST_CHECK(FuzzyMatch::score("", "anything") == 0.0);
  TEST_CHECK(!FuzzyMatch::isMatch(FuzzyMatch::score("abc", "")));
  TEST_CHECK(!FuzzyMatch::isMatch(FuzzyMatch::score("abd", "abc")));

  const std::string longText = std::string(2000, 'x') + "abc";
  TEST_CHECK(FuzzyMatch::isMatch(FuzzyMatch::score("abc", longText)));
  return 0;
}
