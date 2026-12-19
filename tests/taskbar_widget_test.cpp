#include "render/animation/animation_manager.h"
#include "shell/bar/widgets/taskbar_widget.h"
#include "tests/test_check.h"
#include "ui/controls/box.h"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

class TaskbarWidgetTestAccess {
public:
  static std::string workspaceGroupLabel(
      const Workspace& workspace, std::string_view displayKey, TaskbarLabelSource source, std::size_t index = 0
  ) {
    return TaskbarWidget::workspaceGroupLabel(workspace, index, displayKey, source);
  }

  static std::pair<bool, bool>
  compare(std::uintptr_t previousHandle, std::uintptr_t nextHandle, std::string previousTitle, std::string nextTitle) {
    const TaskbarWidget::TaskModel previous{
        .handleKey = previousHandle,
        .title = std::move(previousTitle),
    };
    const TaskbarWidget::TaskModel next{
        .handleKey = nextHandle,
        .title = std::move(nextTitle),
    };
    const auto comparison = TaskbarWidget::compareModels(false, {previous}, {}, {next}, {});
    return {comparison.layoutEqual, comparison.titlesChanged};
  }
  static std::pair<bool, bool> activeFlip(bool groupByWorkspace) {
    const TaskbarWidget::TaskModel previous{
        .handleKey = 11,
        .active = false,
    };
    const TaskbarWidget::TaskModel next{
        .handleKey = 11,
        .active = true,
    };
    const auto comparison = TaskbarWidget::compareModels(groupByWorkspace, {previous}, {}, {next}, {});
    return {comparison.layoutEqual, comparison.activesChanged};
  }

  // Resolves a retained tile's task reference the way the live tile callbacks do.
  static std::optional<std::string> resolvedTitle(
      const std::vector<TaskbarWidget::TaskModel>& tasks, std::size_t index, std::uint64_t referenceGeneration,
      std::uint64_t currentGeneration
  ) {
    const auto* current =
        TaskbarWidget::resolveTask(tasks, {.index = index, .generation = referenceGeneration}, currentGeneration);
    return current != nullptr ? std::optional<std::string>(current->title) : std::nullopt;
  }

  static bool iconPixelsChangeKeepsLayout(
      const std::shared_ptr<const ToplevelIconPixels>& previousPixels,
      const std::shared_ptr<const ToplevelIconPixels>& nextPixels
  ) {
    TaskbarWidget::TaskModel previous{
        .handleKey = 11,
        .title = "Game",
        .icon = ResolvedIcon{.path = "/usr/share/icons/fallback.png"},
        .iconPixels = previousPixels,
    };
    TaskbarWidget::TaskModel next{
        .handleKey = 11,
        .title = "Game",
        .icon = ResolvedIcon{.path = "/usr/share/icons/fallback.png"},
        .iconPixels = nextPixels,
    };
    return TaskbarWidget::compareModels(false, {previous}, {}, {next}, {}).layoutEqual;
  }

  static TaskbarWidget::TaskModel task(std::uintptr_t handleKey, std::string title) {
    return {
        .handleKey = handleKey,
        .title = std::move(title),
    };
  }

  static void dropUnpinned(std::vector<TaskbarWidget::TaskModel>& tasks, bool showRunning) {
    TaskbarWidget::dropUnpinnedTasks(tasks, showRunning);
  }
  static std::string displayTitle(std::string title, std::string displayName, std::string appId) {
    const TaskbarWidget::TaskModel task{
        .appId = std::move(appId),
        .title = std::move(title),
        .displayName = std::move(displayName),
    };
    return TaskbarWidget::displayTitle(task);
  }

  static std::pair<bool, bool> compareDisplayNames(std::string previousName, std::string nextName) {
    const TaskbarWidget::TaskModel previous{
        .handleKey = 11,
        .displayName = std::move(previousName),
    };
    const TaskbarWidget::TaskModel next{
        .handleKey = 11,
        .displayName = std::move(nextName),
    };
    const auto comparison = TaskbarWidget::compareModels(false, {previous}, {}, {next}, {});
    return {comparison.layoutEqual, comparison.titlesChanged};
  }

  static std::string bindingWindowId(std::string workspaceWindowId, std::string exactId) {
    return std::string(
        TaskbarWidget::workspaceBindingWindowId(
            TaskbarWidget::TaskModel{
                .workspaceWindowId = std::move(workspaceWindowId),
                .exactWindowId = std::move(exactId),
            }
        )
    );
  }

  static std::pair<std::string, std::string> rebindWorkspaceWindow(std::string exactId, std::string assignedWindowId) {
    TaskbarWidget::TaskModel task{
        .workspaceWindowId = exactId,
        .exactWindowId = std::move(exactId),
    };
    // Simulate reconciliation overwriting workspaceWindowId.
    task.workspaceWindowId = std::move(assignedWindowId);
    return {task.workspaceWindowId, task.exactWindowId};
  }

  static bool exactWindowIdChangeKeepsLayout(bool groupByWorkspace, std::string previousExact, std::string nextExact) {
    const TaskbarWidget::TaskModel previous{
        .handleKey = 11,
        .workspaceWindowId = "41",
        .exactWindowId = std::move(previousExact),
    };
    const TaskbarWidget::TaskModel next{
        .handleKey = 11,
        .workspaceWindowId = "41",
        .exactWindowId = std::move(nextExact),
    };
    return TaskbarWidget::compareModels(groupByWorkspace, {previous}, {}, {next}, {}).layoutEqual;
  }

  static std::pair<bool, bool> compareMinimizeStates(
      bool groupByWorkspace, std::optional<WindowMinimizeState> previousState,
      std::optional<WindowMinimizeState> nextState, std::size_t previousCount, std::size_t nextCount
  ) {
    const TaskbarWidget::TaskModel previous{
        .handleKey = 11,
        .instanceCount = 2,
        .minimizeState = previousState,
        .minimizedCount = previousCount,
    };
    const TaskbarWidget::TaskModel next{
        .handleKey = 11,
        .instanceCount = 2,
        .minimizeState = nextState,
        .minimizedCount = nextCount,
    };
    const auto comparison = TaskbarWidget::compareModels(groupByWorkspace, {previous}, {}, {next}, {});
    return {comparison.layoutEqual, comparison.minimizeStatesChanged};
  }

  static void
  startLaunchFeedback(Node* iconHost, AnimationManager* animations, LaunchAnimationStyle style, int& frameCalls) {
    TaskbarWidget::startLaunchFeedbackAnimation(iconHost, animations, style, [&frameCalls] { ++frameCalls; });
  }
};

int main() {
  const Workspace namedWorkspace{.id = "42", .name = "10-project", .index = 10};
  TEST_CHECK(
      TaskbarWidgetTestAccess::workspaceGroupLabel(namedWorkspace, "10-project", TaskbarLabelSource::Id) == "10"
  );
  TEST_CHECK(
      TaskbarWidgetTestAccess::workspaceGroupLabel(namedWorkspace, "10-project", TaskbarLabelSource::Name)
      == "10-project"
  );
  TEST_CHECK(TaskbarWidgetTestAccess::workspaceGroupLabel(Workspace{.index = 6}, "6", TaskbarLabelSource::Name) == "6");
  TEST_CHECK(
      TaskbarWidgetTestAccess::workspaceGroupLabel(
          Workspace{.id = "12", .name = "project"}, "project", TaskbarLabelSource::Id
      )
      == "12"
  );
  TEST_CHECK(TaskbarWidgetTestAccess::workspaceGroupLabel({}, "", TaskbarLabelSource::Id, 2) == "3");
  TEST_CHECK(
      TaskbarWidgetTestAccess::workspaceGroupLabel(Workspace{.name = "project"}, "", TaskbarLabelSource::Name)
      == "project"
  );

  const Workspace kdeWorkspace{
      .id = "42b3940c-7656-4c29-bf76-98f534b42472",
      .name = "10-project",
      .index = 3,
  };
  TEST_CHECK(TaskbarWidgetTestAccess::workspaceGroupLabel(kdeWorkspace, "", TaskbarLabelSource::Name) == "10-project");
  TEST_CHECK(TaskbarWidgetTestAccess::workspaceGroupLabel(kdeWorkspace, "", TaskbarLabelSource::Id) == "3");
  TEST_CHECK(
      TaskbarWidgetTestAccess::workspaceGroupLabel(
          Workspace{.id = "a2b3940c-7656-4c29-bf76-98f534b42472", .name = "project", .index = 3}, "",
          TaskbarLabelSource::Name
      )
      == "project"
  );

  // Title changes are patched into retained labels and tooltips, never treated as structural.
  TEST_CHECK(TaskbarWidgetTestAccess::compare(11, 11, "old", "new") == std::pair(true, true));
  TEST_CHECK(TaskbarWidgetTestAccess::compare(11, 11, "same", "same") == std::pair(true, false));
  // Task identity changes rebuild regardless of the title.
  TEST_CHECK(!TaskbarWidgetTestAccess::compare(11, 12, "old", "new").first);
  // Flat tiles patch active visuals in place; grouped summaries still rebuild.
  TEST_CHECK(TaskbarWidgetTestAccess::activeFlip(false) == std::pair(true, true));
  TEST_CHECK(!TaskbarWidgetTestAccess::activeFlip(true).first);

  const WindowMinimizeState restored{.minimized = false, .minimizable = true};
  const WindowMinimizeState minimized{.minimized = true, .minimizable = true};
  TEST_CHECK(TaskbarWidgetTestAccess::compareMinimizeStates(false, restored, minimized, 0, 1) == std::pair(true, true));
  // A different member can change a pinned app's status without changing its representative.
  TEST_CHECK(TaskbarWidgetTestAccess::compareMinimizeStates(false, restored, restored, 0, 1) == std::pair(true, true));
  TEST_CHECK(TaskbarWidgetTestAccess::compareMinimizeStates(false, restored, restored, 1, 1) == std::pair(true, false));
  TEST_CHECK(
      TaskbarWidgetTestAccess::compareMinimizeStates(false, std::nullopt, restored, 0, 0) == std::pair(true, true)
  );
  TEST_CHECK(!TaskbarWidgetTestAccess::compareMinimizeStates(true, restored, minimized, 0, 1).first);
  TEST_CHECK(
      TaskbarWidgetTestAccess::compareMinimizeStates(
          false, restored, WindowMinimizeState{.minimized = false, .minimizable = false}, 0, 0
      )
      == std::pair(true, true)
  );

  auto tasks = std::vector{
      TaskbarWidgetTestAccess::task(11, "first"),
      TaskbarWidgetTestAccess::task(12, "second"),
  };
  TEST_CHECK(TaskbarWidgetTestAccess::resolvedTitle(tasks, 0, 7, 7) == std::optional<std::string>("first"));
  // Retained references read the current model, not the model they were built from.
  tasks[0].title = "retitled";
  TEST_CHECK(TaskbarWidgetTestAccess::resolvedTitle(tasks, 0, 7, 7) == std::optional<std::string>("retitled"));
  TEST_CHECK(!TaskbarWidgetTestAccess::resolvedTitle(tasks, 2, 7, 7).has_value());
  TEST_CHECK(!TaskbarWidgetTestAccess::resolvedTitle(tasks, 0, 7, 8).has_value());

  // A window with a blank title shows its desktop entry name, or the app id when no entry matches.
  TEST_CHECK(TaskbarWidgetTestAccess::displayTitle("Document", "Editor", "org.example.editor") == "Document");
  TEST_CHECK(TaskbarWidgetTestAccess::displayTitle("", "Editor", "org.example.editor") == "Editor");
  TEST_CHECK(TaskbarWidgetTestAccess::displayTitle(" ", "Editor", "org.example.editor") == "Editor");
  TEST_CHECK(TaskbarWidgetTestAccess::displayTitle("", "", "org.example.editor") == "org.example.editor");
  TEST_CHECK(TaskbarWidgetTestAccess::displayTitle("", "", "").empty());
  // A display name change patches the retained label like a title change.
  TEST_CHECK(TaskbarWidgetTestAccess::compareDisplayNames("Editor", "Editor (Beta)") == std::pair(true, true));
  TEST_CHECK(TaskbarWidgetTestAccess::compareDisplayNames("Editor", "Editor") == std::pair(true, false));

  // Workspace placement can be rebound while the authoritative exact identity
  // remains intact for focus/close actions.
  TEST_CHECK(
      TaskbarWidgetTestAccess::rebindWorkspaceWindow("41", "42") == std::pair(std::string("42"), std::string("41"))
  );
  // workspaceBindingWindowId prefers the authoritative exact identity when set.
  TEST_CHECK(TaskbarWidgetTestAccess::bindingWindowId("42", "41") == "41");
  TEST_CHECK(TaskbarWidgetTestAccess::bindingWindowId("42", "") == "42");
  // Binding changes are event-time data in flat mode and structure in grouped mode.
  TEST_CHECK(TaskbarWidgetTestAccess::exactWindowIdChangeKeepsLayout(false, "", "41"));
  TEST_CHECK(!TaskbarWidgetTestAccess::exactWindowIdChangeKeepsLayout(true, "", "41"));
  TEST_CHECK(TaskbarWidgetTestAccess::exactWindowIdChangeKeepsLayout(true, "41", "41"));

  // show_running = false keeps only pinned tiles; the default keeps the whole strip.
  auto strip = std::vector{
      TaskbarWidgetTestAccess::task(11, "pinned-app"),
      TaskbarWidgetTestAccess::task(12, "running-window"),
  };
  strip[0].pinned = true;
  auto defaultStrip = strip;
  TaskbarWidgetTestAccess::dropUnpinned(strip, false);
  TEST_CHECK(strip.size() == 1);
  TEST_CHECK(strip[0].title == "pinned-app");

  TaskbarWidgetTestAccess::dropUnpinned(defaultStrip, true);
  TEST_CHECK(defaultStrip.size() == 2);

  // No pins with show_running = false leaves an empty strip.
  auto noPins = std::vector{TaskbarWidgetTestAccess::task(11, "running-window")};
  TaskbarWidgetTestAccess::dropUnpinned(noPins, false);
  TEST_CHECK(noPins.empty());

  // Pixel-only icon arrival, replacement, and clearing must invalidate the retained tile even when
  // the fallback icon path is unchanged.
  auto pixelsV1 = std::make_shared<ToplevelIconPixels>(ToplevelIconPixels{
      .rgba = {255, 0, 0, 255},
      .width = 1,
      .height = 1,
      .serial = 1,
  });
  auto pixelsV1Copy = std::make_shared<ToplevelIconPixels>(ToplevelIconPixels{
      .rgba = {255, 0, 0, 255},
      .width = 1,
      .height = 1,
      .serial = 1,
  });
  auto pixelsV2 = std::make_shared<ToplevelIconPixels>(ToplevelIconPixels{
      .rgba = {0, 255, 0, 255},
      .width = 1,
      .height = 1,
      .serial = 2,
  });
  TEST_CHECK(!TaskbarWidgetTestAccess::iconPixelsChangeKeepsLayout(nullptr, pixelsV1));
  TEST_CHECK(TaskbarWidgetTestAccess::iconPixelsChangeKeepsLayout(pixelsV1, pixelsV1));
  TEST_CHECK(TaskbarWidgetTestAccess::iconPixelsChangeKeepsLayout(pixelsV1, pixelsV1Copy));
  TEST_CHECK(!TaskbarWidgetTestAccess::iconPixelsChangeKeepsLayout(pixelsV1, pixelsV2));
  TEST_CHECK(!TaskbarWidgetTestAccess::iconPixelsChangeKeepsLayout(pixelsV2, nullptr));
  TEST_CHECK(TaskbarWidgetTestAccess::iconPixelsChangeKeepsLayout(nullptr, nullptr));

  {
    AnimationManager animations;
    Box iconHost;
    int frameCalls = 0;

    TaskbarWidgetTestAccess::startLaunchFeedback(nullptr, &animations, LaunchAnimationStyle::Bounce, frameCalls);
    TEST_CHECK(!animations.hasActive());
    TEST_CHECK(frameCalls == 0);

    for (const LaunchAnimationStyle style :
         {LaunchAnimationStyle::Bounce, LaunchAnimationStyle::Pop, LaunchAnimationStyle::Pulse}) {
      frameCalls = 0;
      TaskbarWidgetTestAccess::startLaunchFeedback(&iconHost, &animations, style, frameCalls);
      TEST_CHECK(animations.hasActive());

      animations.reduceMotion();
      animations.tick(0.0F);
      TEST_CHECK(frameCalls > 0);
      if (style == LaunchAnimationStyle::Bounce) {
        TEST_CHECK(iconHost.scaleX() < 1.0F);
      } else {
        TEST_CHECK(iconHost.scaleX() > 1.0F);
      }
      TEST_CHECK(animations.hasActive());

      // cap iterations so a broken sequence fails instead of spinning
      for (int i = 0; i < 8 && animations.hasActive(); ++i) {
        animations.reduceMotion();
        animations.tick(0.0F);
      }
      TEST_CHECK(!animations.hasActive());
      TEST_CHECK(iconHost.scaleX() == 1.0F);
      TEST_CHECK(iconHost.scaleY() == 1.0F);
    }

    TaskbarWidgetTestAccess::startLaunchFeedback(&iconHost, &animations, LaunchAnimationStyle::Bounce, frameCalls);
    TEST_CHECK(animations.hasActive());
    animations.cancelForOwner(&iconHost);
    TEST_CHECK(!animations.hasActive());

    const TaskbarWidgetOptions defaults{};
    TEST_CHECK(defaults.launchAnimation);
    TEST_CHECK(defaults.launchAnimationStyle == LaunchAnimationStyle::Bounce);
  }
  return 0;
}
