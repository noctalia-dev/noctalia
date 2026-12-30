#include "tests/test_check.h"
#include "ui/style.h"

#include <limits>

int main() {
  TEST_CHECK(Style::focusRingWidth() == 2.0F);
  int changes = 0;
  auto connection = Style::focusRingWidthChanged().connect([&changes] { ++changes; });

  Style::setFocusRingWidth(1.0F);
  TEST_CHECK(Style::focusRingWidth() == 1.0F && changes == 1);
  Style::setFocusRingWidth(0.0F);
  TEST_CHECK(Style::focusRingWidth() == 1.0F && changes == 1);

  Style::setFocusRingWidth(9.0F);
  TEST_CHECK(Style::focusRingWidth() == 4.0F && changes == 2);
  Style::setFocusRingWidth(std::numeric_limits<float>::quiet_NaN());
  TEST_CHECK(Style::focusRingWidth() == 4.0F && changes == 2);

  Style::setFocusRingWidth(2.0F);
  TEST_CHECK(Style::focusRingWidth() == 2.0F && changes == 3);
  TEST_CHECK(Style::borderWidth == 1.0F);
  TEST_CHECK(Style::dragHighlightWidth == 2.0F);
  return 0;
}
