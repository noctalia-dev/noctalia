#include "config/power_profiles.h"
#include "test_check.h"

int main() {
  using Ids = std::vector<std::string>;
  PowerProfileConfig config;
  const Ids ppd{"performance", "balanced", "power-saver"};
  const Ids canonical{"power-saver", "balanced", "performance"};
  TEST_CHECK(config.ordered("ppd", ppd) == canonical);
  TEST_CHECK(power::nextProfile(canonical, "performance", 1) == "power-saver");
  TEST_CHECK(power::nextProfile(canonical, "power-saver", -1) == "performance");
  TEST_CHECK(power::nextProfile({}, "balanced", 1).empty());
  TEST_CHECK(config.ordered("ppd", {"custom", "balanced", "custom", ""}) == Ids({"balanced", "custom"}));

  Ids available{"desktop", "balanced", "studio", "lab.2"};
  config.tuned = {
      {.id = "desktop", .visible = false},
      {.id = "balanced", .cycle = false},
      {.id = "studio",
       .label = "Studio",
       .shortLabel = "Mix",
       .icon = "music",
       .osdLabel = "Audio",
       .osdIcon = "headphones",
       .position = -1},
      {.id = "removed", .position = -2}
  };
  TEST_CHECK(config.ordered("ppd", ppd) == canonical);
  TEST_CHECK(config.ordered("tuned", available) == Ids({"studio", "balanced", "lab.2"}));
  TEST_CHECK(config.ordered("tuned", available, true) == Ids({"studio", "desktop", "balanced", "lab.2"}));
  const auto cycle = config.ordered("tuned", available, false, true);
  TEST_CHECK(cycle == Ids({"studio", "lab.2"}));
  TEST_CHECK(power::nextProfile(cycle, "desktop", 1) == "studio");
  TEST_CHECK(power::nextProfile(cycle, "balanced", -1) == "lab.2");
  TEST_CHECK(power::nextProfile(cycle, "studio", 1) == "lab.2");
  const auto& item = config.entry("tuned", "studio");
  const auto normal = power::customize({.description = "{label}"}, item, false);
  TEST_CHECK(normal.icon == "music");
  TEST_CHECK(
      normal.format("{label}/{short_label}/{profile}/{backend}/{description}", "studio", "tuned")
      == "Studio/Mix/studio/tuned/{label}"
  );
  const auto popup = power::customize({}, item, true);
  TEST_CHECK(popup.icon == "headphones" && popup.label == "Audio");
  TEST_CHECK(popup.format("{unknown} {", "studio", "tuned") == "{unknown} {");
  TEST_CHECK(config.ordered("tuned", {"desktop"}).empty());
  config.tuned.clear();
  TEST_CHECK(config.ordered("tuned", available) == available);
  for (int i = 0; i < 100; ++i) {
    available.push_back("user-" + std::to_string(i));
  }
  TEST_CHECK(config.ordered("tuned", available) == available);
}
