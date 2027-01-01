#pragma once

#include "render/animation/animation_manager.h"
#include "render/core/color.h"
#include "render/core/mat3.h"
#include "render/scene/input_area.h"
#include "render/scene/text_node.h"
#include "ui/controls/gradient.h"
#include "ui/palette.h"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

class Renderer;

enum class LabelBaselineMode : std::uint8_t {
  // Normal text: cap band centered from the baseline, box from per-string metrics.
  Text,
  // Center the current glyph's ink.
  InkCentered,
  // Cap-band centering like Text, but the box height comes from the primary
  // font's line extent (measureFont) instead of the per-string metrics. Prevents
  // fallback fonts for unusual Unicode characters from inflating the label height,
  // which is useful in lists with unpredictable content.
  TextFixedHeight,
  // Centers a cap-height band anchored at the glyph's ink top instead of the
  // baseline. For pictographic script/icon fonts (e.g. bongocat poses) the ink top
  // is the fixed part of the art and lower ink moves per glyph: this keeps the art
  // vertically put (no bob, unlike InkCentered) and centered (cap-band-from-baseline
  // sits it too high). Degrades to cap-band centering for normal text.
  Pictographic,
};

// Map a baseline token ("text", "textFixedHeight", "inkCentered",
// "pictographic") to a mode. Returns nullopt for an unknown token.
std::optional<LabelBaselineMode> labelBaselineModeFromToken(std::string_view token);

class Label : public InputArea {
public:
  Label();

  bool setText(std::string_view text);
  void setFontSize(float size);
  void setFontFamily(std::string family);
  void setFontFeatures(std::string features);
  void setColor(const ColorSpec& color);
  // Explicit fixed color.
  void setColor(const Color& color);
  void setMinWidth(float minWidth);
  void setMaxWidth(float maxWidth);
  void setMaxLines(int maxLines);
  void setFontWeight(FontWeight fontWeight);
  void setTextAlign(TextAlign align);
  // Which end of an overflowing single line gets the ellipsis (Start keeps the tail, e.g. file paths).
  void setEllipsize(TextEllipsize ellipsize);
  void setUseMarkup(bool markup);
  // Text uses the resolved font line box; InkCentered centers the current glyph ink.
  void setBaselineMode(LabelBaselineMode mode);
  void setShadow(const ColorSpec& color, float offsetX, float offsetY);
  void setShadow(const Color& color, float offsetX, float offsetY);
  void clearShadow();
  // Single-line horizontal marquee when the line is wider than the laid-out width.
  // Constrain width with parent layout and/or setMaxWidth(); Flex ignores preset setSize().
  // Requires an AnimationManager on the scene (via setAnimationManager).
  void setAutoScroll(bool enabled);
  void setAutoScrollSpeed(float pixelsPerSecond);
  // When true (with auto-scroll), marquee runs only while the pointer is over the label.
  void setAutoScrollOnlyWhenHovered(bool enabled);
  bool autoScroll() const noexcept { return m_autoScroll; }
  float autoScrollSpeed() const noexcept { return m_scrollSpeedPxPerSec; }
  bool autoScrollOnlyWhenHovered() const noexcept { return m_autoScrollHoverOnly; }

  // Gradient text paint. Stops stay unresolved ColorSpecs so a palette swap
  // re-resolves role stops in place, exactly like the Gradient control. None of
  // these touch layout — a moving offset must not re-measure the text.
  void setGradient(float angleDeg, const std::array<GradientColorStop, 4>& stops);
  void clearGradient();
  void setGradientOffset(float offset);
  void setGradientGlowRadius(float radius);
  // durationMs is one trip (half a ping-pong cycle). Equal endpoints, a
  // non-positive or non-finite duration, or non-finite endpoints all mean a
  // static gradient. Re-applying the identical configuration keeps the running
  // trip and its phase.
  void setGradientMotion(GradientMotion motion, float durationMs, float from, float to);
  // Node::setVisible is non-virtual, so the reconciler hands visibility over
  // explicitly after applying the common `visible` prop.
  void setGradientMotionVisible(bool visible);
  void setAnimationManager(AnimationManager* manager) override;

  [[nodiscard]] const TextGradientStyle& gradientStyle() const noexcept;
  [[nodiscard]] float gradientOffset() const noexcept { return m_gradientOffset; }

  const std::string& text() const noexcept;
  float fontSize() const noexcept;
  const Color& color() const noexcept;
  float maxWidth() const noexcept;
  const TextFont& font() const noexcept;
  FontWeight fontWeight() const noexcept { return m_textNode->fontWeight(); }
  TextAlign textAlign() const noexcept;
  TextEllipsize ellipsize() const noexcept;
  LabelBaselineMode baselineMode() const noexcept { return m_baselineMode; }
  float baselineOffset() const noexcept { return m_baselineOffset; }
  float textOriginX() const noexcept { return m_textNode->x(); }
  bool useMarkup() const noexcept { return m_textNode->useMarkup(); }
  int textMaxLines() const noexcept { return m_textNode->maxLines(); }
  float textWrapWidth() const noexcept { return m_textNode->maxWidth(); }

  void measure(Renderer& renderer);

private:
  // Labels opt out of hit-testing by default; a tooltip needs hits to reach the label.
  void onTooltipChanged() override { syncHoverInteraction(); }
  void doLayout(Renderer& renderer) override;
  LayoutSize doMeasure(Renderer& renderer, const LayoutConstraints& constraints) override;
  void doArrange(Renderer& renderer, const LayoutRect& rect) override;
  void applyPalette();
  void applyGradient();
  void startGradientTrip();
  void stopGradientTrip();
  LayoutSize measureWithConstraints(Renderer& renderer, const LayoutConstraints& constraints, bool fromArrange = false);
  void syncTextNodeConstraints();
  void restartScrollIfNeeded();
  void stopMarqueeAnimation();
  void stopSnapAnimation();
  void stopScrollAnimations();
  void startMarqueeLoop();
  void startSnapToZero();
  void applyScrollPosition();
  void syncHoverInteraction();

  // Guard token for deferred callbacks that run on the next main-loop tick.
  // Callbacks capture a weak_ptr so they can detect destruction without
  // relying on a raw this pointer staying valid.
  std::shared_ptr<void> m_aliveGuard = std::make_shared<int>(0);

  TextNode* m_textNode = nullptr;
  float m_minWidth = 0.0F;
  float m_baselineOffset = 0.0F;
  ColorSpec m_color = colorSpecFromRole(ColorRole::OnSurface);
  Signal<>::ScopedConnection m_paletteConn;
  std::optional<ColorSpec> m_shadowColor;

  // Gradient paint + motion state. Mirrors Gradient's members one for one so the
  // lifetime rules stay comparable at a glance.
  std::array<GradientColorStop, 4> m_gradientStops{};
  Signal<bool>::ScopedConnection m_gradientMotionConn;
  float m_gradientAngleDeg = 0.0F;
  float m_gradientOffset = 0.0F;
  float m_gradientGlowRadius = 0.0F;
  float m_gradientMotionDurationMs = 0.0F;
  float m_gradientMotionFrom = 0.0F;
  float m_gradientMotionTo = 0.0F;
  GradientMotion m_gradientMotion = GradientMotion::None;
  bool m_gradientEnabled = false;
  bool m_gradientOutbound = true;
  bool m_gradientMotionVisible = true;
  AnimationManager::Id m_gradientMotionId = 0;

  float m_shadowOffsetX = 0.0F;
  float m_shadowOffsetY = 0.0F;

  // User-visible text (wire text may duplicate for seamless marquee).
  std::string m_plainText;

  // Memoized measure() inputs: lets repeated layout passes with identical
  // text skip the Pango/fontconfig path entirely.
  std::string m_cachedText;
  float m_cachedFontSize = 0.0F;
  float m_cachedMaxWidth = 0.0F;
  float m_cachedMinWidth = 0.0F;
  float m_cachedConstraintMinWidth = 0.0F;
  float m_cachedConstraintMaxWidth = 0.0F;
  float m_cachedRenderScale = 0.0F;
  std::uint64_t m_cachedTextMetricsGeneration = 0;
  int m_cachedMaxLines = 0;
  TextAlign m_cachedTextAlign = TextAlign::Start;
  LabelBaselineMode m_cachedBaselineMode = LabelBaselineMode::Text;
  TextFont m_cachedFont;
  bool m_cachedAutoScroll = false;
  bool m_cachedHasConstraintMaxWidth = false;
  bool m_measureCached = false;
  LabelBaselineMode m_baselineMode = LabelBaselineMode::Text;

  // Line count from the last measure pass; the arrange re-measure must agree
  // (line breaking is decided once, on measure). -1 until first measure.
  int m_measuredLineCount = -1;

  float m_userMaxWidth = 0.0F;
  int m_userMaxLines = 0;
  bool m_autoScroll = false;
  bool m_autoScrollHoverOnly = false;
  // True while syncHoverInteraction owns enter/leave for hover-only marquee.
  bool m_ownsHoverHandlers = false;
  float m_scrollSpeedPxPerSec = 48.0F;
  float m_scrollOffset = 0.0F;
  float m_fullTextWidth = 0.0F;
  float m_marqueeLoopPeriod = 0.0F;
  Vec2 m_marqueeBufferScale{1.0F, 1.0F};
  float m_textBaseX = 0.0F;
  std::uint32_t m_marqueeAnimId = 0;
  std::uint32_t m_snapAnimId = 0;

  // Last-applied marquee inputs. restartScrollIfNeeded() resets the scroll
  // offset to 0 and re-arms the animation, so we must avoid calling it on
  // every measure pass. Flex layout calls Label::measureWithConstraints()
  // multiple times per layout (measure → arrange → next pass) with slightly
  // different constraints, each of which is a measure-cache miss.
  bool m_marqueeStateValid = false;
  bool m_marqueeStateAutoScroll = false;
  bool m_marqueeStateHoverOnly = false;
  bool m_marqueeStateHovered = false;
  float m_marqueeStateWidth = 0.0F;
  float m_marqueeStateFullTextWidth = 0.0F;
  float m_marqueeStateLoopPeriod = 0.0F;
  float m_marqueeStateSpeed = 0.0F;
};
