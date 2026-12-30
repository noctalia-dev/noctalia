#pragma once

#include "ui/controls/flex.h"
#include "ui/controls/scrollbar.h"
#include "ui/palette.h"
#include "ui/signal.h"
#include "ui/style.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>

class InputArea;
class RectNode;

struct ScrollViewState {
  float offset = 0.0F;
};

class ScrollView : public Flex {
public:
  ScrollView();
  void setOrientation(ScrollOrientation orientation);

  Flex* content() noexcept { return m_content; }
  const Flex* content() const noexcept { return m_content; }

  void setScrollOffset(float offset);
  // Optional horizontal overflow for a vertical host. Its owner synchronizes
  // the cross-axis offset with any fixed header and horizontal scrollbar.
  void setHorizontalOverflow(float width, float offset);
  // Keep the view pinned to the bottom while content grows, as long as the user has not scrolled away from the bottom.
  void setStickToBottom(bool enabled);
  // One-shot absolute jump deferred until the next layout pass, after the
  // content extent and maxScrollOffset() have been computed.
  void requestScrollToOffset(float offset);
  // One-shot jump to the bottom under the same layout-time semantics.
  void requestScrollToBottom();
  // One-shot minimal scroll that brings a descendant of content() fully into the
  // viewport, under the same layout-time semantics. Ignored once the node has
  // left content(), so callers need not clear it when they drop the node.
  void requestScrollIntoView(const Node* target);
  void scrollBy(float delta);
  // Lower bound for the distance one wheel detent scrolls, in logical px. Defaults to Style::scrollWheelStep.
  void setMinScrollWheelStep(float step) noexcept { m_minScrollWheelStep = step; }
  void setScrollbarVisible(bool visible);
  void setReserveScrollbarGutter(bool reserve);
  // Vertical clearance at both track ends (e.g. the host card's corner radius).
  void setScrollbarInsetV(float inset);
  // Layout scale of the surface hosting this view (1.0 = base logical px). Scales the
  // scrollbar geometry the same way surfaces scale their own padding and radii.
  void setContentScale(float scale);
  void setViewportPaddingH(float padding);
  void setViewportPaddingV(float padding);
  void setFill(const ColorSpec& fill);
  void setFill(const Color& fill);
  void clearFill();
  void setBorder(const ColorSpec& border, float width);
  void setBorder(const Color& border, float width);
  void clearBorder();
  // Bind the ordinary border to one of the shell's semantic outline opacities.
  void setBorderOpacityKind(Style::BorderKind kind);
  void setRadius(float radius);
  // Bind the background radius to the live corner-radius scale until an
  // explicit setRadius/setCardStyle takes over. The default radiusMd binding
  // subscribes only once a fill or border makes the background visible.
  void setStyleRadius(float baseRadius, float localScale = 1.0F);
  void setSoftness(float softness);
  // Section card background. The outline follows the [shell].card_borders
  // toggle unless a caller passes an explicit showBorder.
  void setCardStyle(float scale = 1.0F, float fillOpacity = 1.0F, bool showBorder = Style::cardBordersEnabled());
  void bindState(ScrollViewState* state);
  void setOnScrollChanged(std::function<void(float)> callback);

  float scrollOffset() const noexcept { return m_scrollOffset; }
  float maxScrollOffset() const noexcept { return m_maxScrollOffset; }
  bool scrollable() const noexcept { return m_maxScrollOffset > 0.0F; }
  ScrollOrientation orientation() const noexcept { return m_orientation; }

  float contentViewportWidth(bool reserveScrollbarGutter = false) const noexcept;
  float contentViewportHeight() const noexcept;
  // Visible content rectangle in scene coordinates, excluding padding, borders and scrollbar lanes.
  LayoutRect contentViewportRect() const noexcept;
  float viewportPaddingH() const noexcept { return m_viewportPaddingH; }
  float viewportPaddingV() const noexcept { return m_viewportPaddingV; }
  bool reservesScrollbarGutter() const noexcept { return m_reserveScrollbarGutter; }
  // Width reserved for the vertical scrollbar plus its gap, at the current content scale.
  float scrollbarGutter() const noexcept;
  float contentScale() const noexcept { return m_contentScale; }

private:
  void doLayout(Renderer& renderer) override;
  LayoutSize doMeasure(Renderer& renderer, const LayoutConstraints& constraints) override;
  void doArrange(Renderer& renderer, const LayoutRect& rect) override;
  void applyPalette();
  void applyStyleRadius();
  void bindStyleRadius();
  void applyScrollOffset();
  void applyScrollOffsetValue(float offset);
  void stopScrollAnimation();
  void animateScrollTo(float target, float durationMs = -1.0F);
  void startFling();
  void updateTouchScrollAxis();
  float clampOffset(float offset) const noexcept;

  RectNode* m_background = nullptr;
  InputArea* m_viewportArea = nullptr;
  Flex* m_content = nullptr;
  Scrollbar* m_scrollbar = nullptr;

  ScrollViewState* m_boundState = nullptr;
  bool m_stickToBottom = false;
  bool m_measuring = false;
  bool m_pendingScrollToBottom = false;
  std::optional<float> m_pendingScrollOffset;
  // May dangle by layout time; located under content() before it is dereferenced.
  const Node* m_pendingScrollIntoView = nullptr;
  std::function<void(float)> m_onScrollChanged;
  ColorSpec m_backgroundFill = clearColorSpec();
  ColorSpec m_backgroundBorder = clearColorSpec();
  Signal<>::ScopedConnection m_paletteConn;
  Signal<>::ScopedConnection m_borderOpacityConn;
  Style::BorderKind m_borderOpacityKind = Style::BorderKind::Fixed;
  std::optional<float> m_backgroundRadiusBase = Style::radiusMd;
  std::optional<Signal<>::ScopedConnection> m_radiusConn;
  float m_backgroundRadiusScale = 1.0F;

  float m_viewportPaddingH = Style::spaceXs;
  float m_viewportPaddingV = Style::spaceSm;
  float m_scrollOffset = 0.0F;
  float m_horizontalWidth = 0.0F;
  float m_horizontalOffset = 0.0F;
  float m_targetScrollOffset = 0.0F;
  float m_maxScrollOffset = 0.0F;
  float m_contentScale = 1.0F;
  float m_minScrollWheelStep = Style::scrollWheelStep;
  float m_dragStartPosition = 0.0F;
  float m_dragStartOffset = 0.0F;
  float m_lastDragPosition = 0.0F;
  float m_dragVelocity = 0.0F;
  std::chrono::steady_clock::time_point m_lastDragSampleAt;
  std::uint32_t m_scrollAnimId = 0;
  float m_viewportHeight = 0.0F;
  float m_viewportWidth = 0.0F;
  float m_backgroundBorderWidth = 0.0F;
  float m_backgroundRadius = Style::scaledRadiusMd();
  float m_backgroundSoftness = 1.0F;
  bool m_scrollbarShown = false;
  bool m_showScrollbar = true;
  bool m_reserveScrollbarGutter = false;
  bool m_dragging = false;
  ScrollOrientation m_orientation = ScrollOrientation::Vertical;
};
