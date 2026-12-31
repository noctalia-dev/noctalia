#include "ui/controls/scroll_view.h"

#include "render/animation/animation_manager.h"
#include "render/core/render_styles.h"
#include "render/scene/input_area.h"
#include "render/scene/rect_node.h"
#include "ui/controls/scrollbar.h"
#include "ui/palette.h"
#include "ui/scroll_into_view.h"
#include "ui/style.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <linux/input-event-codes.h>
#include <memory>
#include <utility>
#include <wayland-client-protocol.h>

namespace {

  constexpr float kDefaultWidth = 260.0F;
  constexpr float kMinFlingVelocity = 0.12F;
  constexpr float kFlingDeceleration = 0.003F;
  constexpr float kMinScrollAnimDurationMs = 50.0F;
  constexpr float kMaxScrollAnimDurationMs = 900.0F;
  constexpr float kScrollAnimMsPerPx = 0.45F;
  constexpr float kFlingAnimMsPerPx = 0.55F;

  float primaryPosition(const InputArea::PointerData& data, ScrollOrientation orientation) {
    return orientation == ScrollOrientation::Horizontal ? data.localX : data.localY;
  }

  std::uint32_t scrollAxis(ScrollOrientation orientation) {
    return orientation == ScrollOrientation::Horizontal ? WL_POINTER_AXIS_HORIZONTAL_SCROLL
                                                        : WL_POINTER_AXIS_VERTICAL_SCROLL;
  }

  bool subtreeContains(const Node& root, const Node* target) {
    if (&root == target) {
      return true;
    }
    return std::ranges::any_of(root.children(), [target](const auto& child) {
      return subtreeContains(*child, target);
    });
  }

} // namespace

ScrollView::ScrollView() {
  m_paletteConn = paletteChanged().connect([this] { applyPalette(); });
  setClipChildren(true);

  auto background = std::make_unique<RectNode>();
  m_background = static_cast<RectNode*>(addChild(std::move(background)));
  m_background->setStyle(
      RoundedRectStyle{
          .fill = clearColor(),
          .border = clearColor(),
          .fillMode = FillMode::Solid,
          .radius = Style::scaledRadiusMd(),
          .softness = 1.0F,
          .borderWidth = 0,
      }
  );

  auto viewportArea = std::make_unique<InputArea>();
  viewportArea->setOnPress([this](const InputArea::PointerData& data) {
    if (data.button != BTN_LEFT || !scrollable()) {
      return;
    }
    if (data.pressed) {
      stopScrollAnimation();
      m_dragging = true;
      m_dragStartPosition = primaryPosition(data, m_orientation);
      m_dragStartOffset = m_scrollOffset;
      m_lastDragPosition = m_dragStartPosition;
      m_lastDragSampleAt = std::chrono::steady_clock::now();
      m_dragVelocity = 0.0F;
      return;
    }
    if (m_dragging) {
      m_dragging = false;
      startFling();
    }
  });
  viewportArea->setOnLeave([this] {
    if (!m_dragging) {
      return;
    }
    m_dragging = false;
    startFling();
  });
  viewportArea->setOnMotion([this](const InputArea::PointerData& data) {
    if (m_viewportArea == nullptr || !m_viewportArea->pressed() || !scrollable()) {
      return;
    }
    const auto now = std::chrono::steady_clock::now();
    const float dtMs = std::chrono::duration<float, std::milli>(now - m_lastDragSampleAt).count();
    if (dtMs > 0.0F && dtMs < 80.0F) {
      const float position = primaryPosition(data, m_orientation);
      m_dragVelocity = (position - m_lastDragPosition) / dtMs;
    }
    const float position = primaryPosition(data, m_orientation);
    m_lastDragPosition = position;
    m_lastDragSampleAt = now;

    const float delta = position - m_dragStartPosition;
    applyScrollOffsetValue(clampOffset(m_dragStartOffset - delta));
  });
  viewportArea->setOnAxisHandler([this](const InputArea::PointerData& data) {
    if (!scrollable() || data.axis != scrollAxis(m_orientation)) {
      return false;
    }

    // GTK's detent distance grows with the viewport so long pages do not crawl; the minimum keeps
    // small views and tall grid rows usable.
    const float extent =
        m_orientation == ScrollOrientation::Horizontal ? contentViewportWidth() : contentViewportHeight();
    const float delta = data.scrollDelta(std::max(m_minScrollWheelStep, std::pow(extent, 2.0F / 3.0F)));
    if (data.axisSource == WL_POINTER_AXIS_SOURCE_FINGER) {
      setScrollOffset(m_scrollOffset + delta);
    } else {
      scrollBy(delta);
    }
    return true;
  });
  m_viewportArea = static_cast<InputArea*>(addChild(std::move(viewportArea)));
  // Keep scrolled content from painting over the border stroke.
  m_viewportArea->setClipChildren(true);

  auto content = std::make_unique<Flex>();
  content->setDirection(FlexDirection::Vertical);
  content->setAlign(FlexAlign::Start);
  m_content = static_cast<Flex*>(m_viewportArea->addChild(std::move(content)));
  m_content->setPaintContained(true);

  auto scrollbar = std::make_unique<Scrollbar>();
  scrollbar->setOnScrollChanged([this](float offset) { setScrollOffset(offset); });
  m_scrollbar = static_cast<Scrollbar*>(addChild(std::move(scrollbar)));

  applyPalette();
}

void ScrollView::setOrientation(ScrollOrientation orientation) {
  if (m_orientation == orientation) {
    return;
  }
  stopScrollAnimation();
  m_orientation = orientation;
  m_scrollOffset = 0.0F;
  m_targetScrollOffset = 0.0F;
  if (m_scrollbar != nullptr) {
    m_scrollbar->setOrientation(orientation);
  }
  markLayoutDirty();
  updateTouchScrollAxis();
}

void ScrollView::updateTouchScrollAxis() {
  m_viewportArea->setTouchScrollAxis(
      scrollable() ? (m_orientation == ScrollOrientation::Horizontal ? InputArea::TouchScrollAxis::Horizontal
                                                                     : InputArea::TouchScrollAxis::Vertical)
                   : InputArea::TouchScrollAxis::None
  );
}

void ScrollView::setScrollOffset(float offset) {
  stopScrollAnimation();
  applyScrollOffsetValue(clampOffset(offset));
}

void ScrollView::scrollBy(float delta) {
  if (delta == 0.0F) {
    return;
  }
  const float base = m_scrollAnimId != 0 ? m_targetScrollOffset : m_scrollOffset;
  animateScrollTo(clampOffset(base + delta));
}

void ScrollView::stopScrollAnimation() {
  if (m_scrollAnimId != 0 && animationManager() != nullptr) {
    animationManager()->cancel(m_scrollAnimId);
    m_scrollAnimId = 0;
  }
  m_targetScrollOffset = m_scrollOffset;
}

void ScrollView::animateScrollTo(float target, float durationMs) {
  const float clampedTarget = clampOffset(target);

  if (animationManager() == nullptr) {
    applyScrollOffsetValue(clampedTarget);
    return;
  }

  stopScrollAnimation();
  m_targetScrollOffset = clampedTarget;

  if (std::abs(clampedTarget - m_scrollOffset) < 0.5F) {
    applyScrollOffsetValue(clampedTarget);
    return;
  }

  const float distance = std::abs(clampedTarget - m_scrollOffset);
  const float resolvedDuration = durationMs > 0.0F
      ? durationMs
      : std::clamp(distance * kScrollAnimMsPerPx, kMinScrollAnimDurationMs, static_cast<float>(Style::animNormal));

  m_scrollAnimId = animationManager()->animate(
      m_scrollOffset, clampedTarget, resolvedDuration, Easing::EaseOutCubic,
      [this](float value) { applyScrollOffsetValue(value); }, [this] { m_scrollAnimId = 0; }, this
  );
  markPaintDirty();
}

void ScrollView::startFling() {
  if (animationManager() == nullptr) {
    return;
  }

  const float offsetVelocity = -m_dragVelocity;
  if (std::abs(offsetVelocity) < kMinFlingVelocity) {
    return;
  }

  const float flingDistance = (offsetVelocity * std::abs(offsetVelocity)) / (2.0F * kFlingDeceleration);
  const float target = clampOffset(m_scrollOffset + flingDistance);
  if (std::abs(target - m_scrollOffset) < 1.0F) {
    return;
  }

  const float duration =
      std::clamp(std::abs(flingDistance) * kFlingAnimMsPerPx, kMinScrollAnimDurationMs, kMaxScrollAnimDurationMs);
  animateScrollTo(target, duration);
}

void ScrollView::applyScrollOffsetValue(float offset) {
  const float clamped = clampOffset(offset);
  if (std::abs(clamped - m_scrollOffset) < 0.001F) {
    return;
  }
  m_scrollOffset = clamped;
  if (m_boundState != nullptr) {
    m_boundState->offset = m_scrollOffset;
  }
  applyScrollOffset();
  markPaintDirty();
  if (m_onScrollChanged) {
    m_onScrollChanged(m_scrollOffset);
  }
}

void ScrollView::setScrollbarVisible(bool visible) {
  if (m_showScrollbar == visible) {
    return;
  }
  m_showScrollbar = visible;
  markLayoutDirty();
}

void ScrollView::setReserveScrollbarGutter(bool reserve) {
  if (m_reserveScrollbarGutter == reserve) {
    return;
  }
  m_reserveScrollbarGutter = reserve;
  markLayoutDirty();
}

void ScrollView::setScrollbarInsetV(float inset) {
  if (m_scrollbar != nullptr) {
    m_scrollbar->setTrackInset(inset);
  }
  markLayoutDirty();
}

void ScrollView::setFill(const ColorSpec& fill) {
  m_backgroundFill = fill;
  bindStyleRadius();
  applyPalette();
}

void ScrollView::setFill(const Color& fill) { setFill(fixedColorSpec(fill)); }

void ScrollView::clearFill() {
  m_backgroundFill = clearColorSpec();
  applyPalette();
}

void ScrollView::setBorder(const ColorSpec& border, float width) {
  // The border width feeds doLayout's clip box and content insets.
  if (m_backgroundBorderWidth != width) {
    markLayoutDirty();
  }
  m_backgroundBorder = border;
  m_backgroundBorderWidth = width;
  bindStyleRadius();
  applyPalette();
}

void ScrollView::setBorder(const Color& border, float width) { setBorder(fixedColorSpec(border), width); }

void ScrollView::setBorderOpacityKind(Style::BorderKind kind) {
  if (m_borderOpacityKind == kind) {
    return;
  }
  m_borderOpacityKind = kind;
  m_borderOpacityConn.disconnect();
  if (kind != Style::BorderKind::Fixed) {
    m_borderOpacityConn = Style::borderOpacityChanged(kind).connect([this] { applyPalette(); });
  }
  applyPalette();
}

void ScrollView::clearBorder() {
  if (m_backgroundBorderWidth != 0.0F) {
    markLayoutDirty();
  }
  m_backgroundBorder = clearColorSpec();
  m_backgroundBorderWidth = 0.0F;
  applyPalette();
}

void ScrollView::setRadius(float radius) {
  m_backgroundRadiusBase.reset();
  m_radiusConn.reset();
  m_backgroundRadius = radius;
  applyPalette();
}

void ScrollView::setStyleRadius(float baseRadius, float localScale) {
  m_backgroundRadiusBase = std::max(0.0F, baseRadius);
  m_backgroundRadiusScale = localScale;
  bindStyleRadius();
  applyStyleRadius();
}

void ScrollView::bindStyleRadius() {
  if (!m_backgroundRadiusBase || m_radiusConn) {
    return;
  }
  m_radiusConn = Style::cornerRadiusChanged().connect([this] { applyStyleRadius(); });
  m_backgroundRadius = Style::scaledRadius(*m_backgroundRadiusBase, m_backgroundRadiusScale);
}

void ScrollView::applyStyleRadius() {
  if (!m_backgroundRadiusBase) {
    return;
  }
  m_backgroundRadius = Style::scaledRadius(*m_backgroundRadiusBase, m_backgroundRadiusScale);
  applyPalette();
}

void ScrollView::setSoftness(float softness) {
  m_backgroundSoftness = softness;
  applyPalette();
}

void ScrollView::setCardStyle(float scale, float fillOpacity, bool showBorder) {
  setBorderOpacityKind(Style::BorderKind::Card);
  setFill(colorSpecFromRole(ColorRole::SurfaceContainer, fillOpacity));
  if (showBorder) {
    setBorder(colorSpecFromRole(ColorRole::OutlineVariant), Style::borderWidth);
  } else {
    clearBorder();
  }
  setStyleRadius(Style::radiusXl, scale);
  setViewportPaddingH(Style::cardPadding * scale);
  setViewportPaddingV(Style::cardPadding * scale);
}

void ScrollView::bindState(ScrollViewState* state) {
  m_boundState = state;
  if (m_boundState != nullptr) {
    m_scrollOffset = m_boundState->offset;
    m_targetScrollOffset = m_scrollOffset;
  }
  markLayoutDirty();
}

void ScrollView::setOnScrollChanged(std::function<void(float)> callback) { m_onScrollChanged = std::move(callback); }

void ScrollView::setStickToBottom(bool enabled) { m_stickToBottom = enabled; }

void ScrollView::requestScrollToOffset(float offset) {
  stopScrollAnimation();
  m_pendingScrollOffset = offset;
  m_pendingScrollToBottom = false;
  markLayoutDirty();
}

void ScrollView::requestScrollToBottom() {
  stopScrollAnimation();
  m_pendingScrollOffset.reset();
  m_pendingScrollToBottom = true;
  markLayoutDirty();
}

void ScrollView::requestScrollIntoView(const Node* target) {
  m_pendingScrollIntoView = target;
  markLayoutDirty();
}

void ScrollView::setContentScale(float scale) {
  const float clamped = std::max(0.1F, scale);
  if (m_contentScale == clamped) {
    return;
  }
  m_contentScale = clamped;
  if (m_scrollbar != nullptr) {
    m_scrollbar->setContentScale(clamped);
  }
  markLayoutDirty();
}

void ScrollView::setViewportPaddingH(float padding) {
  m_viewportPaddingH = padding;
  markLayoutDirty();
}

void ScrollView::setViewportPaddingV(float padding) {
  m_viewportPaddingV = padding;
  markLayoutDirty();
}

float ScrollView::scrollbarGutter() const noexcept {
  return (Style::scrollbarWidth + Style::scrollbarGap) * m_contentScale;
}

float ScrollView::contentViewportWidth(bool reserveScrollbarGutter) const noexcept {
  const float gutter = m_orientation == ScrollOrientation::Vertical
          && (m_scrollbarShown || m_reserveScrollbarGutter || reserveScrollbarGutter)
      ? scrollbarGutter()
      : 0.0F;
  return std::max(0.0F, width() - (m_viewportPaddingH + m_backgroundBorderWidth) * 2.0F - gutter);
}

float ScrollView::contentViewportHeight() const noexcept {
  const float gutter = m_orientation == ScrollOrientation::Horizontal && m_scrollbarShown ? scrollbarGutter() : 0.0F;
  return std::max(0.0F, height() - (m_viewportPaddingV + m_backgroundBorderWidth) * 2.0F - gutter);
}

LayoutRect ScrollView::contentViewportRect() const noexcept {
  if (m_viewportArea == nullptr) {
    return {};
  }
  const float gutter = m_orientation == ScrollOrientation::Vertical
          && m_horizontalWidth <= 0.0F
          && Style::rtl()
          && (m_scrollbarShown || m_reserveScrollbarGutter)
      ? scrollbarGutter()
      : 0.0F;
  const float left = m_viewportPaddingH + gutter;
  const float top = m_viewportPaddingV;
  const float right = left + contentViewportWidth();
  const float bottom = top + contentViewportHeight();
  const std::array<std::pair<float, float>, 4> corners{{{left, top}, {right, top}, {left, bottom}, {right, bottom}}};
  float minX = 0, minY = 0, maxX = 0, maxY = 0;
  for (std::size_t i = 0; i < corners.size(); ++i) {
    float x = 0, y = 0;
    Node::mapToScene(m_viewportArea, corners[i].first, corners[i].second, x, y);
    if (i == 0) {
      minX = maxX = x;
      minY = maxY = y;
    } else {
      minX = std::min(minX, x);
      maxX = std::max(maxX, x);
      minY = std::min(minY, y);
      maxY = std::max(maxY, y);
    }
  }
  return {minX, minY, maxX - minX, maxY - minY};
}

void ScrollView::applyPalette() {
  if (m_background != nullptr) {
    m_background->setStyle(
        RoundedRectStyle{
            .fill = resolveColorSpec(m_backgroundFill),
            .border = Style::applyBorderOpacity(resolveColorSpec(m_backgroundBorder), m_borderOpacityKind),
            .fillMode = FillMode::Solid,
            .radius = m_backgroundRadius,
            .softness = m_backgroundSoftness,
            .borderWidth = m_backgroundBorderWidth,
        }
    );
  }
}

void ScrollView::doLayout(Renderer& renderer) {
  if (m_background == nullptr || m_viewportArea == nullptr || m_content == nullptr || m_scrollbar == nullptr) {
    return;
  }

  const float w = width() > 0.0F ? width() : kDefaultWidth;
  const float clipInset = m_backgroundBorderWidth;
  const float clipW = std::max(0.0F, w - clipInset * 2.0F);
  const float insetH = m_viewportPaddingH + m_backgroundBorderWidth;
  const float insetV = m_viewportPaddingV + m_backgroundBorderWidth;
  const float availableW = std::max(0.0F, w - insetH * 2.0F);

  // Capture before the orientation branches recompute m_maxScrollOffset:
  // stick-to-bottom must compare against the extents of the previous pass.
  const bool wasAtBottom = m_scrollOffset >= m_maxScrollOffset - 1.0F;

  m_content->setPosition(0.0F, 0.0F);

  if (m_orientation == ScrollOrientation::Horizontal) {
    LayoutSize contentSize = m_content->measure(renderer, {});
    m_scrollbarShown = m_showScrollbar && contentSize.width > availableW + 0.5F;
    const float gutter = m_scrollbarShown ? scrollbarGutter() : 0.0F;
    const float contentWidth = std::max(availableW, contentSize.width);

    LayoutConstraints contentConstraints;
    contentConstraints.setExactWidth(contentWidth);
    contentSize = m_content->measure(renderer, contentConstraints);
    m_content->arrange(
        renderer,
        LayoutRect{
            .x = m_viewportPaddingH, .y = m_viewportPaddingV, .width = contentWidth, .height = contentSize.height
        }
    );

    const float naturalH = contentSize.height + insetV * 2.0F + gutter;
    const float h = height() > 0.0F ? height() : naturalH;
    const float viewportH = std::max(0.0F, h - insetV * 2.0F - gutter);
    m_viewportWidth = availableW;
    m_viewportHeight = viewportH;
    setSizeFromLayout(w, h);
    const float clipH = std::max(0.0F, h - clipInset * 2.0F);

    m_background->setPosition(0.0F, 0.0F);
    m_background->setFrameSize(w, h);
    m_viewportArea->setPosition(clipInset, clipInset);
    m_viewportArea->setFrameSize(clipW, clipH);

    m_maxScrollOffset = std::max(0.0F, contentWidth - availableW);
    updateTouchScrollAxis();
    if (!m_measuring) {
      m_scrollbar->setPosition(insetH, insetV + viewportH + Style::scrollbarGap * m_contentScale);
      m_scrollbar->setVisible(m_showScrollbar);
      m_scrollbar->update(availableW, contentWidth, m_scrollOffset);
    }
  } else {
    LayoutConstraints contentConstraints;
    contentConstraints.setExactWidth(std::max(availableW, m_horizontalWidth));
    LayoutSize contentSize = m_content->measure(renderer, contentConstraints);
    m_content->arrange(
        renderer,
        LayoutRect{
            .x = m_viewportPaddingH,
            .y = m_viewportPaddingV,
            .width = std::max(availableW, m_horizontalWidth),
            .height = contentSize.height
        }
    );

    const float naturalH = contentSize.height + insetV * 2.0F;
    const float h = height() > 0.0F ? height() : naturalH;
    const float viewportH = std::max(0.0F, h - insetV * 2.0F);
    m_viewportHeight = viewportH;
    m_viewportWidth = availableW;
    setSizeFromLayout(w, h);
    const float clipH = std::max(0.0F, h - clipInset * 2.0F);

    m_background->setPosition(0.0F, 0.0F);
    m_background->setFrameSize(w, h);
    m_viewportArea->setPosition(clipInset, clipInset);
    m_viewportArea->setFrameSize(clipW, clipH);

    m_scrollbarShown = m_showScrollbar && m_content->height() > viewportH + 0.5F;
    const float gutter = m_scrollbarShown || m_reserveScrollbarGutter ? scrollbarGutter() : 0.0F;
    const float contentWidth = std::max({m_horizontalWidth, 0.0F, availableW - gutter});
    if (std::abs(m_content->width() - contentWidth) >= 0.5F) {
      contentConstraints = {};
      contentConstraints.setExactWidth(contentWidth);
      contentSize = m_content->measure(renderer, contentConstraints);
      m_content->arrange(
          renderer, LayoutRect{.x = 0.0F, .y = 0.0F, .width = contentWidth, .height = contentSize.height}
      );
    }

    if (m_horizontalWidth > 0.0F) {
      m_viewportArea->setPosition(clipInset + (Style::rtl() ? gutter : 0.0F), clipInset);
      m_viewportArea->setFrameSize(std::max(0.0F, clipW - gutter), clipH);
    }
    const float contentHeight = m_content->height();
    m_maxScrollOffset = std::max(0.0F, contentHeight - viewportH);
    updateTouchScrollAxis();
    if (!m_measuring) {
      const float scrollbarX = Style::rtl() ? insetH : insetH + m_viewportWidth - m_scrollbar->reservedThickness();
      m_scrollbar->setPosition(scrollbarX, insetV);
      m_scrollbar->setVisible(m_showScrollbar);
      m_scrollbar->update(viewportH, contentHeight, m_scrollOffset);
    }
  }

  // Measurement leaves offsets and pending jumps for the allocated viewport.
  if (m_measuring) {
    return;
  }
  if (m_boundState != nullptr) {
    m_scrollOffset = clampOffset(m_boundState->offset);
    m_boundState->offset = m_scrollOffset;
  } else {
    m_scrollOffset = clampOffset(m_scrollOffset);
  }
  if (m_scrollAnimId != 0) {
    m_targetScrollOffset = clampOffset(m_targetScrollOffset);
  } else {
    m_targetScrollOffset = m_scrollOffset;
  }
  // Pending jumps consume their flags even when the requested position is
  // already current, so they cannot fire again on an unrelated layout pass.
  const std::optional<float> requestedOffset = std::exchange(m_pendingScrollOffset, std::nullopt);
  const bool jumpToBottom = std::exchange(m_pendingScrollToBottom, false);
  std::optional<float> nextOffset;
  if (requestedOffset.has_value()) {
    nextOffset = clampOffset(*requestedOffset);
  } else if ((jumpToBottom || (m_stickToBottom && wasAtBottom)) && m_scrollOffset < m_maxScrollOffset) {
    nextOffset = m_maxScrollOffset;
  }
  if (nextOffset.has_value() && std::abs(*nextOffset - m_scrollOffset) >= 0.001F) {
    m_scrollOffset = *nextOffset;
    m_targetScrollOffset = *nextOffset;
    if (m_boundState != nullptr) {
      m_boundState->offset = *nextOffset;
    }
    if (m_onScrollChanged) {
      m_onScrollChanged(m_scrollOffset);
    }
  }

  applyScrollOffset();

  const Node* target = std::exchange(m_pendingScrollIntoView, nullptr);
  if (target != nullptr && subtreeContains(*m_content, target)) {
    scrollNodeIntoScrollView(*this, m_boundState, *target, 0.0F);
  }
}

LayoutSize ScrollView::doMeasure(Renderer& renderer, const LayoutConstraints& constraints) {
  const float maxScrollOffset = m_maxScrollOffset;
  m_measuring = true;
  const LayoutSize measured = measureByLayout(renderer, constraints);
  m_measuring = false;
  m_maxScrollOffset = maxScrollOffset;
  return measured;
}

void ScrollView::doArrange(Renderer& renderer, const LayoutRect& rect) { arrangeByLayout(renderer, rect); }

void ScrollView::setHorizontalOverflow(float width, float offset) {
  width = std::max(0.0F, width);
  offset = std::max(0.0F, offset);
  if (width == m_horizontalWidth && offset == m_horizontalOffset) {
    return;
  }
  m_horizontalWidth = width;
  m_horizontalOffset = offset;
  markLayoutDirty();
}

void ScrollView::applyScrollOffset() {
  if (m_content != nullptr) {
    if (m_orientation == ScrollOrientation::Horizontal) {
      m_content->setPosition(m_viewportPaddingH - m_scrollOffset, m_viewportPaddingV);
    } else {
      const float gutter = Style::rtl() && (m_scrollbarShown || m_reserveScrollbarGutter) ? scrollbarGutter() : 0.0F;
      const float horizontalOffset =
          std::min(m_horizontalOffset, std::max(0.0F, m_horizontalWidth - contentViewportWidth()));
      m_content->setPosition(
          m_viewportPaddingH + (m_horizontalWidth > 0.0F ? -horizontalOffset : gutter),
          m_viewportPaddingV - m_scrollOffset
      );
    }
  }
  if (m_scrollbar != nullptr && m_scrollbarShown) {
    const float viewportExtent = m_orientation == ScrollOrientation::Horizontal ? m_viewportWidth : m_viewportHeight;
    const float contentExtent = m_content != nullptr
        ? (m_orientation == ScrollOrientation::Horizontal ? m_content->width() : m_content->height())
        : 0.0F;
    m_scrollbar->update(viewportExtent, contentExtent, m_scrollOffset);
  }
}

float ScrollView::clampOffset(float offset) const noexcept { return std::clamp(offset, 0.0F, m_maxScrollOffset); }
