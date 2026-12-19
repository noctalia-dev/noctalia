#pragma once

// Inset and base corner radius in logical px that an app icon is drawn with inside its square. The radius is scaled by
// the shell corner radius scale like other style radii (Image::setStyleRadius, Style::scaledRadius).
struct AppIconShape {
  float padding = 0.0F;
  float radius = 0.0F;

  bool operator==(const AppIconShape&) const = default;
};

// Outline for a raw toplevel icon whose pixels fill their whole square (an X11 _NET_WM_ICON from Wine, for example):
// inset and rounded like a themed app icon, which keeps its body in roughly the inner 5/6 of its canvas.
inline AppIconShape opaqueAppIconShape(float iconSize) {
  const float padding = iconSize / 12.0F;
  return {.padding = padding, .radius = (iconSize - 2.0F * padding) * 0.2F};
}
