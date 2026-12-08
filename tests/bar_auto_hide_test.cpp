#include "shell/bar/bar_auto_hide.h"
#include "tests/test_check.h"

#include <vector>

namespace {

  void testInputRegionWhenAutoShowEnabled() {
    BarConfig cfg;
    cfg.autoHide = true;
    cfg.autoShow = true;

    cfg.position = "top";
    TEST_CHECK(
        (barAutoHideSurfaceInputRegion(cfg, 1920, 44, false)
         == std::vector<InputRect>{InputRect{0, 0, 1920, kBarAutoHideTriggerPx}})
    );

    cfg.position = "bottom";
    TEST_CHECK(
        (barAutoHideSurfaceInputRegion(cfg, 1920, 44, false)
         == std::vector<InputRect>{InputRect{0, 44 - kBarAutoHideTriggerPx, 1920, kBarAutoHideTriggerPx}})
    );

    cfg.position = "left";
    TEST_CHECK(
        (barAutoHideSurfaceInputRegion(cfg, 44, 1080, false)
         == std::vector<InputRect>{InputRect{0, 0, kBarAutoHideTriggerPx, 1080}})
    );

    cfg.position = "right";
    TEST_CHECK(
        (barAutoHideSurfaceInputRegion(cfg, 44, 1080, false)
         == std::vector<InputRect>{InputRect{44 - kBarAutoHideTriggerPx, 0, kBarAutoHideTriggerPx, 1080}})
    );

    TEST_CHECK(
        (barAutoHideSurfaceInputRegion(cfg, 1920, 44, true) == std::vector<InputRect>{InputRect{0, 0, 1920, 44}})
    );
  }

  void testInputRegionEmptyWhenAutoShowDisabledAndHidden() {
    BarConfig cfg;
    cfg.autoHide = true;
    cfg.autoShow = false;

    for (const char* pos : {"top", "bottom", "left", "right"}) {
      cfg.position = pos;
      TEST_CHECK(barAutoHideSurfaceInputRegion(cfg, 1920, 44, false).empty());
      TEST_CHECK(
          (barAutoHideSurfaceInputRegion(cfg, 1920, 44, true) == std::vector<InputRect>{InputRect{0, 0, 1920, 44}})
      );
    }
  }

  void testPointerEnterActionRespectsAutoShow() {
    BarConfig cfg;
    cfg.autoHide = true;

    cfg.autoShow = true;
    TEST_CHECK(barAutoHidePointerEnterAction(cfg, 0.0F) == BarAutoHidePointerEnterAction::Reveal);
    TEST_CHECK(barAutoHidePointerEnterAction(cfg, 0.5F) == BarAutoHidePointerEnterAction::Reveal);
    TEST_CHECK(barAutoHidePointerEnterAction(cfg, 1.0F) == BarAutoHidePointerEnterAction::Reveal);

    cfg.autoShow = false;
    TEST_CHECK(barAutoHidePointerEnterAction(cfg, 0.0F) == BarAutoHidePointerEnterAction::None);
    TEST_CHECK(barAutoHidePointerEnterAction(cfg, 0.5F) == BarAutoHidePointerEnterAction::None);
    TEST_CHECK(barAutoHidePointerEnterAction(cfg, 1.0F) == BarAutoHidePointerEnterAction::StopHideDelay);
  }

} // namespace

int main() {
  testInputRegionWhenAutoShowEnabled();
  testInputRegionEmptyWhenAutoShowDisabledAndHidden();
  testPointerEnterActionRespectsAutoShow();
  return 0;
}
