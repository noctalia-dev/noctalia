#pragma once

#include "render/scene/custom_draw_node.h"
#include "ui/palette.h"

#include <vector>

namespace settings {

  // The fingerprint as five ridges that light up along their length, from the core outward, as
  // enrollment progresses: the drawing is the progress, with no ring or bar around it. The ridges
  // are the strokes of the Tabler "fingerprint" icon (MIT), the same glyph the polkit panel and the
  // lock screen show, on its 24-unit grid, stroked two units wide like the icon and scaled to the
  // largest square centred in the node's bounds.
  class FingerprintFill final : public CustomDrawNode {
  public:
    FingerprintFill();

    void setProgress(float progress); // 0.0–1.0 of the total ridge length
    void setLit(ColorSpec color);
    void setTrack(ColorSpec color);

    float progress() const noexcept { return m_progress; }

    void draw(RenderBackend& backend, const CustomDrawContext& context) const override;

    // A ridge flattened into a polyline on the 24-unit grid, with the length up to each point.
    struct Ridge {
      std::vector<float> xs;
      std::vector<float> ys;
      std::vector<float> lengths; // cumulative; lengths.back() is the ridge's length
    };
    static const std::vector<Ridge>& ridges();
    static float totalLength();

  private:
    float m_progress = 0.0F;
    ColorSpec m_lit = colorSpecFromRole(ColorRole::Primary);
    ColorSpec m_track = colorSpecFromRole(ColorRole::OutlineVariant);
  };

} // namespace settings
