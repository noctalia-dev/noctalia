#pragma once

#include "ui/signal.h"

struct Color;
struct Radii;

namespace Style {

  inline constexpr int barThicknessDefault = 34;

  inline constexpr int animFast = 100;
  inline constexpr int animNormal = 200;
  inline constexpr int animSlow = 400;

  inline constexpr float radiusSm = 3.0F;
  inline constexpr float radiusMd = 6.0F;
  inline constexpr float radiusLg = 9.0F;
  inline constexpr float radiusXl = 12.0F;

  inline constexpr float borderWidth = 1.0F;
  inline constexpr float emphasizedBorderWidth = 3.0F;
  inline constexpr float focusRingWidth = 2.0F;
  inline constexpr float progressMarkerWidth = 2.0F;
  inline constexpr float disabledOutlineAlpha = 0.5F;
  inline constexpr float disabledAlpha = 0.55F;

  inline constexpr float spaceXs = 4.0F;
  inline constexpr float spaceSm = 8.0F;
  inline constexpr float spaceMd = 12.0F;
  inline constexpr float spaceLg = 16.0F;

  inline constexpr float cardPadding = 14.0F;
  inline constexpr float panelPadding = 14.0F;

  // Default inner inset for capsules (logical px, before content scaling).
  inline constexpr float barCapsulePadding = 6.0F;
  inline constexpr float baseGlyphSize = 16.0F;

  // Reference text sizes at a 14 px body. The renderer multiplies all text by the surface's text scale
  // (RenderTarget::setTextScale, else RenderContext::setTextScale; 1 unless the app sets one).
  inline constexpr float fontSizeMini = 11.0F;
  inline constexpr float fontSizeCaption = 13.0F;
  inline constexpr float fontSizeBody = 14.0F;
  inline constexpr float fontSizeTitle = 16.0F;
  inline constexpr float fontSizeHeader = 20.0F;

  inline constexpr float controlHeightSm = 32.0F;
  inline constexpr float controlHeight = 38.0F;
  inline constexpr float controlHeightLg = 44.0F;
  inline constexpr float scrollWheelStep = 56.0F;
  // Pointer distance in logical px before an armed drag becomes active.
  inline constexpr float dragStartThreshold = 6.0F;

  // Base scrollbar thickness at rest, and while the pointer is over it (libadwaita's overlay
  // indicator: 3px slider at rest, 8px on hover). The bar overlays the content as it expands, so
  // hovering never reflows the scroll view.
  inline constexpr float scrollbarWidth = 3.0F;
  inline constexpr float scrollbarHoverWidth = 8.0F;
  inline constexpr float scrollbarGap = spaceSm;
  // Shortest the thumb gets on a long document; it must stay a usable drag target and read as a
  // bar rather than a lozenge next to the hovered thickness.
  inline constexpr float scrollbarMinThumbHeight = 32.0F;
  // Pointer margin on the content side of the bar, so a thin bar stays an easy grab target.
  inline constexpr float scrollbarHitSlop = 6.0F;

  // Text drop shadow offset (logical px, not content-scaled).
  inline constexpr float textShadowOffsetX = 1.0F;
  inline constexpr float textShadowOffsetY = 2.0F;

  // Growth cap (logical px, before content scale) for menus/dropdowns that size to their content.
  inline constexpr float menuAutoMaxWidth = 420.0F;

  // Window switcher carousel geometry and depth treatment.
  inline constexpr float windowSwitcherDimOpacity = 0.3F;
  inline constexpr float windowSwitcherSelectedCardWidth = 500.0F;
  inline constexpr float windowSwitcherNearCardWidth = 380.0F;
  inline constexpr float windowSwitcherFarCardWidth = 280.0F;
  inline constexpr float windowSwitcherCompactCardWidth = 220.0F;
  inline constexpr float windowSwitcherIconCardSize = 72.0F;
  inline constexpr float windowSwitcherIconScale = 0.75F;
  inline constexpr float windowSwitcherPreviewAspect = 1.6F;
  inline constexpr float windowSwitcherCardOverlap = controlHeightLg + spaceLg;
  inline constexpr float windowSwitcherNarrowLayoutThreshold = 0.72F;
  inline constexpr float windowSwitcherPreviewIconScale = 0.12F;
  inline constexpr float windowSwitcherFallbackIconScale = 0.28F;
  inline constexpr float windowSwitcherCaptionHeight = controlHeightLg;
  inline constexpr float windowSwitcherCaptionLineGap = -spaceXs;
  inline constexpr float windowSwitcherIncomingCardScale = 0.9F;
  inline constexpr float windowSwitcherIncomingCardSlide = 0.25F;
  inline constexpr float windowSwitcherOutgoingCardSlide = 0.3F;
  inline constexpr float windowSwitcherRevealScale = 0.95F;

  // Toggle preset geometry. Track height = thumb + 2 * inset; track width = thumb + 2 * inset + travel.
  inline constexpr float toggleThumbSizeSm = 14.0F;
  inline constexpr float toggleInsetSm = 2.0F;
  inline constexpr float toggleTravelSm = 12.0F;
  inline constexpr float toggleThumbSizeMd = 18.0F;
  inline constexpr float toggleInsetMd = 3.0F;
  inline constexpr float toggleTravelMd = 16.0F;
  inline constexpr float toggleThumbSizeLg = 22.0F;
  inline constexpr float toggleInsetLg = 4.0F;
  inline constexpr float toggleTravelLg = 20.0F;

  // Slider geometry.
  inline constexpr float sliderDefaultWidth = 180.0F;
  inline constexpr float sliderTrackHeight = 8.0F;
  inline constexpr float sliderThumbSize = 18.0F;
  inline constexpr float sliderHorizontalPadding = 2.0F;

  float cornerRadiusScale() noexcept;
  // Emits only when the effective scale actually changes, so widgets can rescale
  // their live corner radii without rebuilding.
  void setCornerRadiusScale(float scale);
  Signal<>& cornerRadiusChanged();

  // Semantic outline kinds. Fixed borders (including focus, selection and error chrome)
  // are intentionally not affected by the user's ordinary-outline opacity.
  enum class BorderKind { Fixed, Button, Input, Card, Popup };
  float borderOpacity(BorderKind kind) noexcept;
  void setBorderOpacity(BorderKind kind, float opacity);
  Signal<>& borderOpacityChanged(BorderKind kind);
  Color applyBorderOpacity(Color color, BorderKind kind) noexcept;

  bool buttonBordersEnabled() noexcept;
  void setButtonBordersEnabled(bool enabled);
  Signal<>& buttonBordersChanged();

  bool inputBordersEnabled() noexcept;
  void setInputBordersEnabled(bool enabled);
  Signal<>& inputBordersChanged();

  bool popupBordersEnabled() noexcept;
  void setPopupBordersEnabled(bool enabled);

  bool rtl() noexcept;
  void setRtl(bool rtl) noexcept;

  bool cardBordersEnabled() noexcept;
  void setCardBordersEnabled(bool enabled);

  bool popupShadowsEnabled() noexcept;
  void setPopupShadowsEnabled(bool enabled);

  bool closeButtonsEnabled() noexcept;
  // Emits only when the setting actually changes, so close buttons already in the scene can
  // appear or disappear without a rebuild.
  void setCloseButtonsEnabled(bool enabled);
  Signal<>& closeButtonsChanged();

  float scaledRadius(float radius, float localScale = 1.0F) noexcept;
  Radii scaledRadii(const Radii& radii, float localScale = 1.0F) noexcept;
  float scaledRadiusSm(float localScale = 1.0F) noexcept;
  float scaledRadiusMd(float localScale = 1.0F) noexcept;
  float scaledRadiusLg(float localScale = 1.0F) noexcept;
  float scaledRadiusXl(float localScale = 1.0F) noexcept;

} // namespace Style
