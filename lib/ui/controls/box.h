#pragma once

#include "render/core/render_styles.h"
#include "render/scene/node.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <optional>

class RectNode;

// A styled rectangle that keeps its internal RectNode sized to match itself.
// Use this anywhere you need a background or decorative shape in shell/widget
// code — not RectNode directly.
class Box : public Node {
public:
  Box();

  const RoundedRectStyle& style() const noexcept;
  void setStyle(const RoundedRectStyle& style);

  void setFill(const ColorSpec& color);
  // Explicit fixed color.
  void setFill(const Color& color);
  void clearFill();
  void setBorder(const ColorSpec& color, float width);
  void setBorder(const Color& color, float width);
  void clearBorder();
  // Bind the ordinary border to one of the shell's semantic outline opacities.
  void setBorderOpacityKind(Style::BorderKind kind);
  void setRadius(float radius);
  void setRadii(const Radii& radii);
  // Bind the radius to the live corner-radius scale until an explicit
  // setRadius/setRadii/setStyle takes over.
  void setStyleRadius(float baseRadius, float localScale = 1.0F);
  void setStyleRadii(const Radii& baseRadii, float localScale = 1.0F);
  void setCornerShapes(const CornerShapes& corners);
  void setLogicalInset(const RectInsets& inset);
  void setSoftness(float softness);
  void setNoAa(bool noAa);

  // Presets
  void setFlatStyle();
  // Section card background. The outline follows the [shell].card_borders
  // toggle unless a caller passes an explicit showBorder.
  void setCardStyle(float scale = 1.0F, float fillOpacity = 1.0F, bool showBorder = Style::cardBordersEnabled());
  void setPanelStyle(bool showBorder = true);
  // Dialog background. Dialogs always use an outline to separate them from
  // the same-colored parent surface beneath them.
  void setDialogStyle();

  void setSize(float width, float height) override;
  void setFrameSize(float width, float height);

private:
  void applyPalette();
  void applyStyleRadius();
  void syncStyle();

  RectNode* m_rect = nullptr;
  RoundedRectStyle m_style;
  ColorSpec m_fill = clearColorSpec();
  ColorSpec m_border = clearColorSpec();
  float m_borderWidth = 0.0F;
  bool m_resolveFill = true;
  bool m_resolveBorder = true;
  Signal<>::ScopedConnection m_paletteConn;
  Signal<>::ScopedConnection m_borderOpacityConn;
  Style::BorderKind m_borderOpacityKind = Style::BorderKind::Fixed;
  std::optional<Radii> m_styleRadii;
  std::optional<Signal<>::ScopedConnection> m_radiusConn;
  float m_styleRadiusScale = 1.0F;
};
