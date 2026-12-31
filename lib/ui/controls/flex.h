#pragma once

#include "render/core/render_styles.h"
#include "render/scene/node.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <optional>
#include <unordered_set>

class Renderer;
class RectNode;

enum class FlexDirection : std::uint8_t {
  Horizontal,
  Vertical,
};

enum class FlexAlign : std::uint8_t {
  Start,
  Center,
  End,
  Stretch,
};

enum class FlexJustify : std::uint8_t {
  Start,
  Center,
  End,
  SpaceBetween,
};

enum class FlexSizePolicy : std::uint8_t {
  Content,
  Fill,
};

class Flex : public Node {
public:
  Flex();

  void setDirection(FlexDirection direction);
  // When enabled, children that exceed the main-axis extent flow onto a new line
  // (cross-axis spacing reuses the gap). Only engages when the main extent is known.
  void setWrap(bool wrap);
  void setGap(float gap);
  void setAlign(FlexAlign align);
  void setJustify(FlexJustify justify);
  void setPadding(float top, float right, float bottom, float left);
  void setPadding(float all);
  void setPadding(float vertical, float horizontal);
  void setMirrorInRtl(bool mirror);

  void setFill(const ColorSpec& color);
  // Explicit fixed color.
  void setFill(const Color& color);
  void clearFill();
  void setRadius(float radius);
  void clearRadius();
  void setRadii(const Radii& radii);
  // Bind the background radius to the live corner-radius scale. The stored base
  // radius (times the local surface scale) is reapplied whenever the global
  // scale changes, until an explicit setRadius/setRadii takes over again.
  void setStyleRadius(float baseRadius, float localScale = 1.0F);
  void setStyleRadii(const Radii& baseRadii, float localScale = 1.0F);
  void setBorder(const ColorSpec& color, float width);
  // Explicit fixed color.
  void setBorder(const Color& color, float width);
  void clearBorder();
  // Bind the ordinary border to one of the shell's semantic outline opacities.
  void setBorderOpacityKind(Style::BorderKind kind);
  void setSoftness(float softness);

  // Default app card chrome: filled surface variant with a soft outline.
  // Section card background. The outline follows the [shell].card_borders
  // toggle unless a caller passes an explicit showBorder.
  void setCardStyle(float scale = 1.0F, float fillOpacity = 1.0F, bool showBorder = Style::cardBordersEnabled());

  void setMinWidth(float minWidth);
  void setMinHeight(float minHeight);
  void setMaxWidth(float maxWidth);
  void setMaxHeight(float maxHeight);
  void setWidthPolicy(FlexSizePolicy policy);
  void setHeightPolicy(FlexSizePolicy policy);
  void setFillWidth(bool fill);
  void setFillHeight(bool fill);

  void setRowLayout();
  void setChildGapExcluded(Node* child, bool excluded);

  // Keep the gap-excluded set in sync with the child list so a freed-then-reused Node address never inherits
  // a stale exclusion (which would collapse the gap around it).
  Node* addChild(std::unique_ptr<Node> child) override;
  Node* insertChildAt(std::size_t index, std::unique_ptr<Node> child) override;
  std::unique_ptr<Node> removeChild(Node* child) override;

  FlexDirection direction() const noexcept { return m_direction; }
  bool wrap() const noexcept { return m_wrap; }
  float gap() const noexcept { return m_gap; }
  FlexAlign align() const noexcept { return m_align; }
  FlexJustify justify() const noexcept { return m_justify; }
  bool mirrorInRtl() const noexcept { return m_mirrorInRtl; }
  FlexSizePolicy widthPolicy() const noexcept { return m_widthPolicy; }
  FlexSizePolicy heightPolicy() const noexcept { return m_heightPolicy; }
  float minWidth() const noexcept { return m_minWidth; }
  float minHeight() const noexcept { return m_minHeight; }
  float maxWidth() const noexcept { return m_maxWidth; }
  float maxHeight() const noexcept { return m_maxHeight; }
  float paddingTop() const noexcept { return m_paddingTop; }
  float paddingRight() const noexcept { return m_paddingRight; }
  float paddingBottom() const noexcept { return m_paddingBottom; }
  float paddingLeft() const noexcept { return m_paddingLeft; }

  void setSize(float width, float height) override;
  void setFrameSize(float width, float height);

protected:
  void doLayout(Renderer& renderer) override;
  LayoutSize doMeasure(Renderer& renderer, const LayoutConstraints& constraints) override;
  void doArrange(Renderer& renderer, const LayoutRect& rect) override;
  LayoutSize measureByLayout(Renderer& renderer, const LayoutConstraints& constraints);
  void arrangeByLayout(Renderer& renderer, const LayoutRect& rect);
  // Set the node size as part of a layout pass without marking it as an explicit (caller-pinned)
  // size. Subclasses must use this — not setSize() — for sizes they compute inside doLayout, so a
  // later measure can still re-derive the size from content/min instead of being pinned to a stale
  // value.
  void setSizeFromLayout(float width, float height);

public:
  struct ChildLayout;

private:
  void ensureBackground();
  void applyPalette();
  void applyStyleRadius();
  LayoutSize runLayout(Renderer& renderer, const LayoutConstraints& constraints, bool arrangeChildren);

  RectNode* m_background = nullptr;
  ColorSpec m_fill = clearColorSpec();
  ColorSpec m_border = clearColorSpec();
  Signal<>::ScopedConnection m_paletteConn;
  Signal<>::ScopedConnection m_borderOpacityConn;
  Style::BorderKind m_borderOpacityKind = Style::BorderKind::Fixed;
  std::optional<Radii> m_styleRadii;
  std::optional<Signal<>::ScopedConnection> m_radiusConn;
  float m_styleRadiusScale = 1.0F;
  FlexDirection m_direction = FlexDirection::Horizontal;
  bool m_wrap = false;
  bool m_mirrorInRtl = true;
  FlexAlign m_align = FlexAlign::Center;
  FlexJustify m_justify = FlexJustify::Start;
  FlexSizePolicy m_widthPolicy = FlexSizePolicy::Content;
  FlexSizePolicy m_heightPolicy = FlexSizePolicy::Content;
  float m_gap = 0.0F;
  float m_paddingTop = 0.0F;
  float m_paddingRight = 0.0F;
  float m_paddingBottom = 0.0F;
  float m_paddingLeft = 0.0F;
  float m_minWidth = 0.0F;
  float m_minHeight = 0.0F;
  float m_maxWidth = 0.0F;
  float m_maxHeight = 0.0F;
  bool m_sizingFromLayout = false;
  bool m_explicitWidth = false;
  bool m_explicitHeight = false;
  std::unordered_set<const Node*> m_gapExcludedChildren;
};
