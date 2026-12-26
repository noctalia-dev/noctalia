#include "shell/tray/tray_icon_index.h"
#include "tests/test_check.h"

#include <string>

namespace {

  std::string lookup(const tray::IconIndex& index, const std::string& key) {
    const auto it = index.icons.find(key);
    return it == index.icons.end() ? std::string{} : it->second;
  }

  // An entry's own keys, as the tray widget adds them.
  void own(tray::IconIndex& index, const std::string& key, const std::string& icon) { index.add(key, icon, false); }

  void exec(tray::IconIndex& index, const std::string& key, const std::string& icon) { index.add(key, icon, true); }

} // namespace

int main() {
  // A derived form of an earlier entry must not take another entry's exact key, whatever the order.
  {
    tray::IconIndex index;
    own(index, "foo-client", "foo-client-icon");
    own(index, "foo", "foo-icon");
    TEST_CHECK(lookup(index, "foo") == "foo-icon");
    TEST_CHECK(lookup(index, "foo-client") == "foo-client-icon");
  }
  {
    tray::IconIndex index;
    own(index, "bar", "bar-icon");
    own(index, "bar-client", "bar-client-icon");
    TEST_CHECK(lookup(index, "bar") == "bar-icon");
    TEST_CHECK(lookup(index, "bar-client") == "bar-client-icon");
  }

  // Suffix variants: -tray, -indicator, _panel and a numeric tail.
  {
    tray::IconIndex index;
    own(index, "baz-tray", "baz-tray-icon");
    own(index, "qux_panel", "qux-panel-icon");
    own(index, "quux-indicator", "quux-indicator-icon");
    own(index, "baz", "baz-icon");
    own(index, "qux", "qux-icon");
    own(index, "quux", "quux-icon");
    TEST_CHECK(lookup(index, "baz") == "baz-icon");
    TEST_CHECK(lookup(index, "qux") == "qux-icon");
    TEST_CHECK(lookup(index, "quux") == "quux-icon");
  }

  // With no exact claimant, the derived form still resolves.
  {
    tray::IconIndex index;
    own(index, "lonely-client", "lonely-icon");
    TEST_CHECK(lookup(index, "lonely") == "lonely-icon");
  }

  // Launcher games (Exec=steam steam://...) must not take the launcher's own key.
  {
    tray::IconIndex index;
    own(index, "aaa-game", "game-icon");
    exec(index, "steam", "game-icon");
    own(index, "steam", "steam-icon");
    exec(index, "steam", "steam-icon");
    TEST_CHECK(lookup(index, "steam") == "steam-icon");
    TEST_CHECK(lookup(index, "aaa-game") == "game-icon");
  }

  // An exec name is a fallback: it fills a key nobody owns, but yields to any own exact key.
  {
    tray::IconIndex index;
    exec(index, "tool", "tool-exec-icon");
    TEST_CHECK(lookup(index, "tool") == "tool-exec-icon");
    own(index, "tool", "tool-own-icon");
    TEST_CHECK(lookup(index, "tool") == "tool-own-icon");
  }

  // Exact exec names beat derived own keys.
  {
    tray::IconIndex index;
    own(index, "widget-tray", "derived-icon");
    exec(index, "widget", "exec-icon");
    TEST_CHECK(lookup(index, "widget") == "exec-icon");
    TEST_CHECK(lookup(index, "widget-tray") == "derived-icon");
  }

  // Equal rank keeps the first claim.
  {
    tray::IconIndex index;
    exec(index, "wrapper", "first-icon");
    exec(index, "wrapper", "second-icon");
    own(index, "twin", "first-icon");
    own(index, "twin", "second-icon");
    TEST_CHECK(lookup(index, "wrapper") == "first-icon");
    TEST_CHECK(lookup(index, "twin") == "first-icon");
  }

  // The lowercase form of a key is exact; "Foo" and "foo" are the same claim.
  {
    tray::IconIndex index;
    own(index, "Foo-Client", "client-icon");
    own(index, "Foo", "foo-icon");
    TEST_CHECK(lookup(index, "foo") == "foo-icon");
    TEST_CHECK(lookup(index, "Foo") == "foo-icon");
  }

  // Empty keys and icons are ignored.
  {
    tray::IconIndex index;
    own(index, "", "icon");
    own(index, "key", "");
    TEST_CHECK(index.icons.empty());
  }
}
