#include "shell/screen_corners/screen_corner.h"

#include "shell/render/screen_corner_node.h"

#include <memory>

ScreenCorner::ScreenCorner() {
  auto corner = std::make_unique<ScreenCornerNode>();
  m_corner = static_cast<ScreenCornerNode*>(addChild(std::move(corner)));
}

void ScreenCorner::setColor(const Color& color) { m_corner->setColor(color); }

void ScreenCorner::setCorner(ScreenCornerPosition position) { m_corner->setCorner(position); }

void ScreenCorner::setExponent(float exponent) { m_corner->setExponent(exponent); }

void ScreenCorner::setExtent(float extent) { m_corner->setExtent(extent); }

void ScreenCorner::setEdgeBiasPx(float edgeBiasPx) { m_corner->setEdgeBiasPx(edgeBiasPx); }

void ScreenCorner::setSize(float width, float height) {
  Node::setSize(width, height);
  m_corner->setFrameSize(width, height);
}

void ScreenCorner::setFrameSize(float width, float height) {
  Node::setFrameSize(width, height);
  m_corner->setFrameSize(width, height);
}
