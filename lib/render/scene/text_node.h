#pragma once

#include "render/core/color.h"
#include "render/core/render_styles.h"
#include "render/core/renderer.h"
#include "render/scene/node.h"

#include <string>

class TextNode : public Node {
public:
  TextNode() : Node(NodeType::Text) {}

  const std::string& text() const noexcept { return m_text; }
  float fontSize() const noexcept { return m_fontSize; }
  const Color& color() const noexcept { return m_color; }
  float maxWidth() const noexcept { return m_maxWidth; }
  int maxLines() const noexcept { return m_maxLines; }
  const TextFont& font() const noexcept { return m_font; }
  FontWeight fontWeight() const noexcept { return m_font.weight; }
  const std::string& fontFamily() const noexcept { return m_font.family; }
  const std::string& fontFeatures() const noexcept { return m_font.features; }
  const TextGradientStyle& gradientStyle() const noexcept { return m_gradient; }

  // Gradient paint never changes the shaped text, so none of these touch layout:
  // the raster cache is keyed by text and solid colour, not by gradient, which is
  // what lets an animated offset repaint without re-shaping a single glyph.
  void setGradientStyle(const TextGradientStyle& gradient) {
    if (m_gradient == gradient) {
      return;
    }
    m_gradient = gradient;
    markPaintDirty();
  }

  void clearGradientStyle() {
    if (!m_gradient.enabled) {
      return;
    }
    m_gradient = TextGradientStyle{};
    markPaintDirty();
  }

  void setText(std::string text) {
    if (m_text == text) {
      return;
    }
    m_text = std::move(text);
    markLayoutDirty();
  }

  void setFontSize(float size) {
    if (m_fontSize == size) {
      return;
    }
    m_fontSize = size;
    markLayoutDirty();
  }

  void setColor(const Color& color) {
    if (m_color == color) {
      return;
    }
    m_color = color;
    markPaintDirty();
  }

  void setMaxWidth(float maxWidth) {
    if (m_maxWidth == maxWidth) {
      return;
    }
    m_maxWidth = maxWidth;
    markLayoutDirty();
  }

  void setMaxLines(int maxLines) {
    if (m_maxLines == maxLines) {
      return;
    }
    m_maxLines = maxLines;
    markLayoutDirty();
  }

  void setFontWeight(FontWeight fontWeight) {
    if (m_font.weight == fontWeight) {
      return;
    }
    m_font.weight = fontWeight;
    markLayoutDirty();
  }

  void setFontFamily(std::string family) {
    if (m_font.family == family) {
      return;
    }
    m_font.family = std::move(family);
    markLayoutDirty();
  }

  void setFontFeatures(std::string features) {
    if (m_font.features == features) {
      return;
    }
    m_font.features = std::move(features);
    markLayoutDirty();
  }

  TextAlign textAlign() const noexcept { return m_textAlign; }

  void setTextAlign(TextAlign align) {
    if (m_textAlign == align) {
      return;
    }
    m_textAlign = align;
    markLayoutDirty();
  }

  TextEllipsize ellipsize() const noexcept { return m_ellipsize; }

  void setEllipsize(TextEllipsize ellipsize) {
    if (m_ellipsize == ellipsize) {
      return;
    }
    m_ellipsize = ellipsize;
    markLayoutDirty();
  }

  bool useMarkup() const noexcept { return m_useMarkup; }

  void setUseMarkup(bool markup) {
    if (m_useMarkup == markup) {
      return;
    }
    m_useMarkup = markup;
    markLayoutDirty();
  }

  bool hasShadow() const noexcept { return m_hasShadow; }
  const Color& shadowColor() const noexcept { return m_shadowColor; }
  float shadowOffsetX() const noexcept { return m_shadowOffsetX; }
  float shadowOffsetY() const noexcept { return m_shadowOffsetY; }

  void setShadow(const Color& color, float offsetX, float offsetY) {
    m_hasShadow = true;
    m_shadowColor = color;
    m_shadowOffsetX = offsetX;
    m_shadowOffsetY = offsetY;
    markPaintDirty();
  }

  void clearShadow() {
    if (!m_hasShadow) {
      return;
    }
    m_hasShadow = false;
    markPaintDirty();
  }

private:
  TextGradientStyle m_gradient{};
  std::string m_text;
  TextFont m_font;
  float m_fontSize = 14.0F;
  float m_maxWidth = 0.0F;
  int m_maxLines = 0;
  Color m_color;
  TextAlign m_textAlign = TextAlign::Start;
  TextEllipsize m_ellipsize = TextEllipsize::End;
  bool m_useMarkup = false;
  bool m_hasShadow = false;
  Color m_shadowColor;
  float m_shadowOffsetX = 0.0F;
  float m_shadowOffsetY = 0.0F;
};
