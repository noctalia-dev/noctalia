// Hovering a dragged item over a taskbar tile focuses its window once, and keeps an auto-hidden bar on screen
// meanwhile.

#include "compositors/compositor_platform.h"
#include "config/config_service.h"
#include "core/timer_manager.h"
#include "render/scene/input_area.h"
#include "shell/bar/bar.h"
#include "shell/bar/bar_instance.h"
#include "shell/bar/widget.h"
#include "shell/bar/widgets/taskbar_widget.h"
#include "tests/test_check.h"
#include "wayland/wayland_connection.h"
#include "wayland/wayland_seat.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

class TaskbarWidgetTestAccess {
public:
  // Lays out one 10x10 tile per app group, left to right, the way a rebuild replaces the strip.
  static void rebuild(TaskbarWidget& widget, const std::vector<std::string>& groups) {
    invalidateModel(widget);
    widget.m_tasks.clear();
    widget.m_taskTiles.clear();
    s_areas.clear();
    for (const std::string& group : groups) {
      auto area = std::make_unique<InputArea>();
      area->setFrameSize(10.0F, 10.0F);
      area->setPosition(static_cast<float>(s_areas.size()) * 10.0F, 0.0F);
      const TaskbarWidget::TaskRef ref{.index = widget.m_tasks.size(), .generation = widget.m_taskGeneration};
      widget.m_tasks.push_back({});
      widget.m_taskTiles.push_back({
          .taskIndex = ref.index,
          .generation = ref.generation,
          .area = area.get(),
          .cycleCandidates = {ref, ref, ref},
          .cycleKey = group,
          .dragHoverKey = group,
      });
      s_areas.push_back(std::move(area));
    }
  }

  // A neighboring widget resized: the tiles move without being rebuilt.
  static void shiftTiles(float dx) {
    for (const auto& area : s_areas) {
      area->setPosition(area->x() + dx, area->y());
    }
  }

  // The window list changed, but the strip has not been laid out again yet.
  static void invalidateModel(TaskbarWidget& widget) { ++widget.m_taskGeneration; }

  // Each activation of a group advances its cycle cursor by one of three windows.
  static std::size_t activations(TaskbarWidget& widget, const std::string& group) {
    return widget.m_groupedAppCycleCursor[group];
  }

private:
  static inline std::vector<std::unique_ptr<InputArea>> s_areas;
};

namespace {

  class DragProbeWidget final : public Widget {
  public:
    explicit DragProbeWidget(bool wantsDrag) : m_wantsDrag(wantsDrag) {}

    void create() override {}
    void onDragEvent(const DragEvent& event) override { events.push_back(event.type); }
    bool wantsDragHover() const noexcept override { return m_wantsDrag; }

    std::vector<DragEvent::Type> events;

  protected:
    void doLayout(Renderer&, float, float) override {}

  private:
    bool m_wantsDrag;
  };

} // namespace

class BarDragHoverTestAccess {
public:
  static BarInstance& addAutoHideBar(Bar& bar, wl_surface* surface, bool wantsDrag, DragProbeWidget*& probe) {
    auto instance = std::make_unique<BarInstance>();
    instance->barConfig.autoHide = true;
    instance->barConfig.autoHideDelayMs = 60000;
    auto widget = std::make_unique<DragProbeWidget>(wantsDrag);
    probe = widget.get();
    instance->startWidgets.push_back(std::move(widget));
    BarInstance& ref = *instance;
    bar.m_surfaceMap[surface] = &ref;
    bar.m_instances.push_back(std::move(instance));
    return ref;
  }

  static void syncRestingDrag(BarInstance& instance) { Bar::syncRestingDrag(instance); }
};

namespace {

  constexpr int kDelayMs = 100;

  void elapse(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    TimerManager::instance().tick();
  }

  void dwell() { elapse(kDelayMs + 20); }

  void drag(TaskbarWidget& widget, DragEvent::Type type, double x) {
    widget.onDragEvent(DragEvent{.type = type, .sx = x, .sy = 5.0});
  }

  void testTaskbar(CompositorPlatform& platform, ConfigService& config) {
    using Access = TaskbarWidgetTestAccess;
    using Type = DragEvent::Type;
    const auto makeWidget = [&] {
      auto widget = std::make_unique<TaskbarWidget>(
          platform, config, nullptr, TaskbarWidgetOptions{.dragHoverDelayMs = kDelayMs}, TaskbarWidgetContext{}
      );
      Access::rebuild(*widget, {"a", "b"});
      return widget;
    };

    {
      // One activation per visit, however often the strip is rebuilt or the pointer jitters.
      const auto widget = makeWidget();
      drag(*widget, Type::Enter, 5.0);
      TEST_CHECK(Access::activations(*widget, "a") == 0);
      dwell();
      TEST_CHECK(Access::activations(*widget, "a") == 1);
      for (int i = 0; i < 2; ++i) {
        Access::rebuild(*widget, {"a", "b"});
        drag(*widget, Type::Motion, 5.0);
        drag(*widget, Type::Motion, 6.0);
        dwell();
        TEST_CHECK(Access::activations(*widget, "a") == 1);
      }

      // Leaving the tile and coming back is a new visit.
      drag(*widget, Type::Motion, 15.0);
      drag(*widget, Type::Motion, 5.0);
      dwell();
      TEST_CHECK(Access::activations(*widget, "a") == 2);
      TEST_CHECK(Access::activations(*widget, "b") == 0);
    }
    {
      // An activation that reshuffles the strip does not activate the tile that lands under the pointer.
      const auto widget = makeWidget();
      drag(*widget, Type::Enter, 5.0);
      dwell();
      Access::rebuild(*widget, {"b", "a"});
      drag(*widget, Type::Motion, 5.0);
      drag(*widget, Type::Motion, 6.0);
      dwell();
      TEST_CHECK(Access::activations(*widget, "b") == 0);
      drag(*widget, Type::Motion, 15.0);
      dwell();
      TEST_CHECK(Access::activations(*widget, "a") == 2);
    }
    {
      // The same holds when the tiles only shift.
      const auto widget = makeWidget();
      drag(*widget, Type::Enter, 15.0);
      dwell();
      TEST_CHECK(Access::activations(*widget, "b") == 1);
      Access::shiftTiles(10.0F);
      drag(*widget, Type::Motion, 15.0);
      drag(*widget, Type::Motion, 16.0);
      dwell();
      TEST_CHECK(Access::activations(*widget, "a") == 0);
    }
    {
      // A rebuild does not lose or restart the dwell of a motionless drag.
      const auto widget = makeWidget();
      drag(*widget, Type::Enter, 5.0);
      elapse(kDelayMs / 2);
      Access::rebuild(*widget, {"a", "b"});
      drag(*widget, Type::Motion, 5.0);
      elapse(kDelayMs / 2 + 10);
      TEST_CHECK(Access::activations(*widget, "a") == 1);
    }
    {
      // A dwell that ends between a model change and its rebuild runs again on the new strip.
      const auto widget = makeWidget();
      drag(*widget, Type::Enter, 5.0);
      Access::invalidateModel(*widget);
      dwell();
      TEST_CHECK(Access::activations(*widget, "a") == 0);
      Access::rebuild(*widget, {"a", "b"});
      drag(*widget, Type::Motion, 5.0);
      dwell();
      TEST_CHECK(Access::activations(*widget, "a") == 1);
    }
    for (const Type end : {Type::Leave, Type::Drop}) {
      const auto widget = makeWidget();
      drag(*widget, Type::Enter, 5.0);
      drag(*widget, end, 0.0);
      dwell();
      TEST_CHECK(Access::activations(*widget, "a") == 0);
    }
  }

  void testAutoHideBar() {
    using Type = DragEvent::Type;
    int surfaceStorage[3]{};
    const auto surface = [&](int i) { return reinterpret_cast<wl_surface*>(&surfaceStorage[i]); };
    Bar bar;
    DragProbeWidget* probe = nullptr;
    DragProbeWidget* otherProbe = nullptr;
    DragProbeWidget* indifferentProbe = nullptr;
    BarInstance& instance = BarDragHoverTestAccess::addAutoHideBar(bar, surface(0), true, probe);
    BarInstance& other = BarDragHoverTestAccess::addAutoHideBar(bar, surface(1), true, otherProbe);
    BarInstance& indifferent = BarDragHoverTestAccess::addAutoHideBar(bar, surface(2), false, indifferentProbe);

    // A bar with nothing to offer the drag stays hidden.
    bar.onDragEvent({.type = Type::Enter, .surface = surface(2)});
    TEST_CHECK(!indifferent.dragInside);
    TEST_CHECK(indifferentProbe->events.empty());

    // The bar is held on screen while the drag is over it.
    bar.onDragEvent({.type = Type::Enter, .surface = surface(0), .sx = 5.0, .sy = 5.0});
    TEST_CHECK(instance.dragInside);
    bar.reevaluateAutoHide();
    TEST_CHECK(!instance.autoHideDelayTimer.active());
    TEST_CHECK(other.autoHideDelayTimer.active());

    // A layout pass reports the resting position again.
    probe->events.clear();
    BarDragHoverTestAccess::syncRestingDrag(instance);
    TEST_CHECK(probe->events == std::vector{Type::Motion});

    // Moving to another bar releases the first one.
    bar.onDragEvent({.type = Type::Enter, .surface = surface(1)});
    TEST_CHECK(!instance.dragInside);
    TEST_CHECK(instance.autoHideDelayTimer.active());
    TEST_CHECK(probe->events.back() == Type::Leave);
    TEST_CHECK(other.dragInside);

    // Dropping releases it too, and nothing is reported afterwards.
    other.autoHideDelayTimer.stop();
    bar.onDragEvent({.type = Type::Drop, .surface = surface(1)});
    TEST_CHECK(!other.dragInside);
    TEST_CHECK(other.autoHideDelayTimer.active());
    TEST_CHECK(otherProbe->events.back() == Type::Drop);
    otherProbe->events.clear();
    BarDragHoverTestAccess::syncRestingDrag(other);
    TEST_CHECK(otherProbe->events.empty());

    bar.closeAllInstances();
  }

} // namespace

int main() {
  const auto root = std::filesystem::temp_directory_path() / ("noctalia-drag-hover-" + std::to_string(::getpid()));
  std::filesystem::create_directories(root / "config");
  std::filesystem::create_directories(root / "state");
  ::setenv("NOCTALIA_CONFIG_HOME", (root / "config").c_str(), 1);
  ::setenv("XDG_STATE_HOME", (root / "state").c_str(), 1);
  {
    WaylandConnection wayland;
    CompositorPlatform platform(wayland);
    ConfigService config;
    testTaskbar(platform, config);
    testAutoHideBar();
  }
  std::filesystem::remove_all(root);
  return 0;
}
