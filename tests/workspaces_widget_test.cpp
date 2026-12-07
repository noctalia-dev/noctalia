#include "shell/bar/widgets/workspaces_widget.h"
#include "tests/test_check.h"

#include <string>
#include <string_view>
#include <utility>

class WorkspacesWidgetTestAccess {
public:
  static std::string tooltip(std::string name, const std::string& label, bool showLabel) {
    return WorkspacesWidget::workspaceTooltipText(Workspace{.name = std::move(name)}, label, showLabel);
  }
};

int main() {
  // A name cut short by max_label_chars is recoverable on hover.
  TEST_CHECK(WorkspacesWidgetTestAccess::tooltip("client portal", "cli", true) == "client portal");
  // A pill that already spells out the whole name has nothing to add.
  TEST_CHECK(WorkspacesWidgetTestAccess::tooltip("web", "web", true).empty());
  // label_source = "id" labels a named workspace by number, so the name is only reachable on hover.
  TEST_CHECK(WorkspacesWidgetTestAccess::tooltip("client portal", "3", true) == "client portal");
  // A hidden label shows nothing, even when its text would have matched the name.
  TEST_CHECK(WorkspacesWidgetTestAccess::tooltip("web", "web", false) == "web");
  // Unnamed workspaces have no tooltip, never an empty one.
  TEST_CHECK(WorkspacesWidgetTestAccess::tooltip("", "3", true).empty());
  TEST_CHECK(WorkspacesWidgetTestAccess::tooltip("", "", false).empty());

  // An i3-style "<num>:<name>" drops the number that matches the workspace's own index.
  TEST_CHECK(workspaceDisplayName(Workspace{.name = "5:foobar", .index = 5}) == "foobar");
  TEST_CHECK(workspaceDisplayName(Workspace{.name = "1: web", .index = 1}) == "web");
  // Nothing remains after the colon, so only the index stays.
  TEST_CHECK(workspaceDisplayName(Workspace{.name = "5:", .index = 5}) == "5");
  TEST_CHECK(workspaceDisplayName(Workspace{.name = "5:   ", .index = 5}) == "5");
  TEST_CHECK(workspaceDisplayName(Workspace{.name = "4:", .index = 4}) == "4");
  TEST_CHECK(workspaceDisplayName(Workspace{.name = "4: ", .index = 4}) == "4");
  TEST_CHECK(workspaceDisplayName(Workspace{.name = "10:", .index = 10}) == "10");
  // Index 0 is valid (e.g. Sway workspace 0) and is stripped only when the index is present.
  TEST_CHECK(workspaceDisplayName(Workspace{.name = "0:foo", .index = 0}) == "foo");
  TEST_CHECK(workspaceDisplayName(Workspace{.name = "0: foo", .index = 0}) == "foo");
  TEST_CHECK(workspaceDisplayName(Workspace{.name = "0:", .index = 0}) == "0");
  TEST_CHECK(workspaceDisplayName(Workspace{.name = "0:   ", .index = 0}) == "0");
  TEST_CHECK(workspaceDisplayName(Workspace{.name = "0:foo"}) == "0:foo");
  // The number must be followed by a colon.
  TEST_CHECK(workspaceDisplayName(Workspace{.name = "5foo", .index = 5}) == "5foo");
  // The number must be exactly the index.
  TEST_CHECK(workspaceDisplayName(Workspace{.name = "3:foo", .index = 5}) == "3:foo");
  TEST_CHECK(workspaceDisplayName(Workspace{.name = "15:foo", .index = 1}) == "15:foo");
  TEST_CHECK(workspaceDisplayName(Workspace{.name = "05:foo", .index = 5}) == "05:foo");
  // Without an index there is no number to match.
  TEST_CHECK(workspaceDisplayName(Workspace{.name = "5:foo"}) == "5:foo");
  TEST_CHECK(workspaceDisplayName(Workspace{.index = 5}).empty());

  return 0;
}
