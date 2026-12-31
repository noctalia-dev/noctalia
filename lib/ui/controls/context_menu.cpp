#include "ui/controls/context_menu.h"

#include "core/ui_phase.h"
#include "render/scene/input_area.h"
#include "render/scene/input_dispatcher.h"
#include "ui/builders.h"
#include "ui/controls/box.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <algorithm>
#include <cmath>
#include <linux/input-event-codes.h>
#include <ranges>

namespace {

  constexpr float kMenuPadding = 6.0F;
  constexpr float kItemHeight = Style::controlHeightSm;
  constexpr float kSeparatorHeight = 10.0F;
  constexpr float kItemGap = 0.0F;
  constexpr float kCompactMenuPadding = 4.0F;
  constexpr float kCompactItemHeight = 28.0F;
  constexpr float kCompactSeparatorHeight = 6.0F;
  float menuFontSize(bool bodyText) noexcept { return bodyText ? Style::fontSizeBody : Style::fontSizeCaption; }
  float menuGlyphSize(bool bodyText) noexcept { return menuFontSize(bodyText) - 1.0F; }
  // Leading check/radio and glyph columns: the glyph plus a small gap before the label (or leading visual).
  float toggleSlotWidth(bool bodyText) noexcept { return menuGlyphSize(bodyText) + Style::spaceXs; }

  float safeScale(float scale) noexcept { return std::max(0.1F, scale); }

  struct MenuMetrics {
    float padding;
    float itemHeight;
    float separatorHeight;
  };

  MenuMetrics menuMetrics(bool compact, float scale) noexcept {
    if (compact) {
      return {kCompactMenuPadding * scale, kCompactItemHeight * scale, kCompactSeparatorHeight * scale};
    }
    return {kMenuPadding * scale, kItemHeight * scale, kSeparatorHeight * scale};
  }

  ColorSpec enabledItemColor(bool destructive = false) {
    return colorSpecFromRole(destructive ? ColorRole::Error : ColorRole::OnSurface);
  }

  ColorSpec disabledItemColor(bool destructive = false) {
    return colorSpecFromRole(destructive ? ColorRole::Error : ColorRole::OnSurface, 0.55F);
  }

  bool hasShortcut(const ContextMenuControlEntry& entry) { return entry.shortcut && !entry.shortcut->empty(); }

  // Shortcut text is the row's foreground, dimmed.
  ColorSpec shortcutColor(ColorSpec foreground, bool enabled, bool highlighted) {
    foreground.alpha = highlighted ? 0.65F : (enabled ? 0.5F : 0.3F);
    return foreground;
  }

  float submenuSlot(const ContextMenuControlEntry& entry, float scale) {
    return entry.hasSubmenu ? (14.0F + (hasShortcut(entry) ? Style::spaceSm : 0.0F)) * scale : 0.0F;
  }

  float shortcutWidth(Renderer& renderer, const ContextMenuControlEntry& entry, float fontSize) {
    return hasShortcut(entry) ? std::ceil(renderer.measureText(*entry.shortcut, fontSize).width) : 0.0F;
  }

  bool isInteractive(const ContextMenuControlEntry& entry) {
    return entry.enabled && !entry.separator && !entry.header;
  }
  float entryIndent(const ContextMenuControlEntry& entry, float scale) {
    return static_cast<float>(entry.indentLevel) * Style::spaceMd * scale;
  }

  // Horizontal space the entry's leading indicator dot / swatch strip occupies, including its
  // trailing gap. The strip's metrics are font-derived, so this is layout-independent.
  float leadingVisualSlot(const ContextMenuControlEntry& entry, float scale, float fontSize) {
    if (!entry.swatchPreview.empty()) {
      ColorSwatchPreviewStrip strip;
      strip.setMetricsFromFontSize(fontSize);
      strip.setPreview(entry.swatchPreview);
      return strip.preferredWidth() + Style::spaceSm * scale;
    }
    if (entry.indicatorColor.has_value()) {
      return std::round(fontSize) + Style::spaceSm * scale;
    }
    return 0.0F;
  }

  std::string_view toggleGlyphName(const ContextMenuControlEntry& entry) {
    if (!entry.hasToggle()) {
      return "";
    }
    if (entry.toggleState == 2) {
      return "minus";
    }
    if (entry.radio) {
      return entry.toggleState == 1 ? "circle-dot" : "circle";
    }
    return entry.toggleState == 1 ? "check" : "";
  }

  bool hasGlyph(const ContextMenuControlEntry& entry) { return !entry.glyph.empty(); }

  bool anyGlyph(const std::vector<ContextMenuControlEntry>& entries) {
    return std::ranges::any_of(entries, [](const ContextMenuControlEntry& entry) {
      return !entry.separator && hasGlyph(entry);
    });
  }

  float glyphSlot(bool reserve, float scale, bool bodyText) {
    return reserve ? toggleSlotWidth(bodyText) * scale : 0.0F;
  }

  float leadingIconStart(const ContextMenuControlEntry& entry, float scale, float toggleSlot) {
    return 8.0F * scale + entryIndent(entry, scale) + toggleSlot;
  }

} // namespace

ContextMenuControl::ContextMenuControl() : Node(NodeType::Base) {
  m_focusRingConn = Style::focusRingWidthChanged().connect([this] {
    applyHighlightVisuals();
    if (m_redrawCallback) {
      m_redrawCallback();
    }
  });
}

void ContextMenuControl::setEntries(std::vector<ContextMenuControlEntry> entries) {
  m_entries = std::move(entries);
  m_highlightedIndex = firstInteractiveIndex();
  m_needsRebuild = true;
  markLayoutDirty();
}

void ContextMenuControl::setReserveToggleSpace(bool reserve) {
  if (m_reserveToggleSpace == reserve) {
    return;
  }
  m_reserveToggleSpace = reserve;
  m_needsRebuild = true;
  markLayoutDirty();
}

void ContextMenuControl::setMaxVisible(std::size_t maxVisible) {
  m_maxVisible = std::max<std::size_t>(1, maxVisible);
  m_needsRebuild = true;
  markLayoutDirty();
}

void ContextMenuControl::setMenuWidth(float width) {
  m_menuWidth = std::max(1.0F, width);
  m_needsRebuild = true;
  markLayoutDirty();
}

void ContextMenuControl::setContentScale(float scale) {
  const float clamped = safeScale(scale);
  if (m_contentScale == clamped) {
    return;
  }
  m_contentScale = clamped;
  m_needsRebuild = true;
  markLayoutDirty();
}

void ContextMenuControl::setCompact(bool compact) {
  if (m_compact == compact) {
    return;
  }
  m_compact = compact;
  m_needsRebuild = true;
  markLayoutDirty();
}

void ContextMenuControl::setBodyText(bool bodyText) {
  if (m_bodyText == bodyText) {
    return;
  }
  m_bodyText = bodyText;
  m_needsRebuild = true;
  markLayoutDirty();
}

void ContextMenuControl::setSubmenuDirection(ContextSubmenuDirection direction) {
  m_submenuDirection = direction;
  m_needsRebuild = true;
  markLayoutDirty();
}

void ContextMenuControl::setClearHighlightOnLeave(bool clear) { m_clearHighlightOnLeave = clear; }

void ContextMenuControl::setOnActivate(std::function<void(const ContextMenuControlEntry&)> onActivate) {
  m_onActivate = std::move(onActivate);
}

void ContextMenuControl::setOnSubmenuOpen(
    std::function<void(const ContextMenuControlEntry&, float rowCenterY)> onSubmenuOpen
) {
  m_onSubmenuOpen = std::move(onSubmenuOpen);
}

void ContextMenuControl::setRedrawCallback(std::function<void()> redrawCallback) {
  m_redrawCallback = std::move(redrawCallback);
}

std::size_t ContextMenuControl::firstInteractiveIndex() const noexcept {
  for (std::size_t i = 0; i < std::min(m_entries.size(), m_maxVisible); ++i) {
    if (isInteractive(m_entries[i])) {
      return i;
    }
  }
  return m_entries.size();
}

void ContextMenuControl::applyHighlightVisuals() {
  for (std::size_t i = 0; i < m_rows.size(); ++i) {
    if (m_rows[i].apply) {
      // Input modality decides the look, so a highlight restored on rebuild or seeded at open needs no origin.
      const bool focused = i == m_highlightedIndex && m_rows[i].interactive && InputDispatcher::keyboardModality();
      m_rows[i].apply(focused, m_hoveredIndex == i && m_rows[i].interactive);
    }
  }
}

void ContextMenuControl::setHighlightedIndex(std::size_t index) {
  if (m_entries.empty()) {
    m_highlightedIndex = 0;
    applyHighlightVisuals();
    return;
  }
  m_highlightedIndex = std::min(index, m_entries.size());
  if (m_highlightedIndex < m_entries.size() && !isInteractive(m_entries[m_highlightedIndex])) {
    const auto count = std::min(m_entries.size(), m_maxVisible);
    bool found = false;
    for (std::size_t step = 0; step < count; ++step) {
      m_highlightedIndex = (m_highlightedIndex + 1) % count;
      if (isInteractive(m_entries[m_highlightedIndex])) {
        found = true;
        break;
      }
    }
    if (!found) {
      m_highlightedIndex = m_entries.size();
    }
  }
  applyHighlightVisuals();
  if (m_redrawCallback) {
    m_redrawCallback();
  }
}

bool ContextMenuControl::moveHighlight(int delta) {
  if (m_rows.empty() || delta == 0) {
    return false;
  }
  const std::size_t count = m_rows.size();
  std::size_t idx = m_highlightedIndex < count ? m_highlightedIndex : (delta > 0 ? count - 1 : 0);
  for (std::size_t step = 0; step < count; ++step) {
    if (delta > 0) {
      idx = (idx + 1) % count;
    } else {
      idx = (idx + count - 1) % count;
    }
    if (m_rows[idx].interactive) {
      m_highlightedIndex = idx;
      applyHighlightVisuals();
      if (m_redrawCallback) {
        m_redrawCallback();
      }
      return true;
    }
  }
  return false;
}

bool ContextMenuControl::activateHighlighted() {
  if (m_highlightedIndex >= m_entries.size() || m_highlightedIndex >= m_rows.size()) {
    return false;
  }
  const ContextMenuControlEntry& entry = m_entries[m_highlightedIndex];
  if (!isInteractive(entry)) {
    return false;
  }
  if (entry.hasSubmenu) {
    if (m_onSubmenuOpen) {
      const float centerY = m_rows[m_highlightedIndex].y + m_rows[m_highlightedIndex].height * 0.5F;
      m_onSubmenuOpen(entry, centerY);
    }
    return true;
  }
  if (m_onActivate) {
    m_onActivate(entry);
  }
  return true;
}

float ContextMenuControl::rowTop(std::size_t index) const noexcept {
  return index < m_rows.size() ? m_rows[index].y : 0.0F;
}

float ContextMenuControl::rowBottom(std::size_t index) const noexcept {
  if (index >= m_rows.size()) {
    return 0.0F;
  }
  return m_rows[index].y + m_rows[index].height;
}

float ContextMenuControl::preferredHeight() const {
  return preferredHeight(m_entries, m_maxVisible, m_contentScale, m_compact);
}

float ContextMenuControl::preferredWidth(
    Renderer& renderer, const std::vector<ContextMenuControlEntry>& entries, float scale, bool reserveToggleSpace,
    bool compact, bool bodyText
) {
  scale = safeScale(scale);
  const bool reserveGlyph = anyGlyph(entries);
  const float fontSize = menuFontSize(bodyText) * scale;
  float maxRowWidth = 0.0F;
  for (const ContextMenuControlEntry& entry : entries) {
    if (entry.separator || entry.label.empty()) {
      continue;
    }
    const float toggleSlot = (reserveToggleSpace || entry.hasToggle()) ? toggleSlotWidth(bodyText) * scale : 0.0F;
    const float glyphSlotWidth = glyphSlot(reserveGlyph, scale, bodyText);
    const float leadingVisualWidth = leadingVisualSlot(entry, scale, fontSize);
    const FontWeight weight = entry.header ? FontWeight::Bold : FontWeight::Normal;
    const float textWidth = std::ceil(renderer.measureText(entry.label, fontSize, {weight}).width);
    const float acceleratorWidth = shortcutWidth(renderer, entry, fontSize);
    const float acceleratorGap = acceleratorWidth > 0.0F ? Style::spaceMd * scale : 0.0F;
    const float sidePadding = 16.0F * scale + submenuSlot(entry, scale);
    maxRowWidth = std::max(
        maxRowWidth,
        textWidth
            + entryIndent(entry, scale)
            + toggleSlot
            + glyphSlotWidth
            + leadingVisualWidth
            + sidePadding
            + acceleratorWidth
            + acceleratorGap
    );
  }
  return maxRowWidth + menuMetrics(compact, scale).padding * 2.0F;
}

float ContextMenuControl::preferredHeight(
    const std::vector<ContextMenuControlEntry>& entries, std::size_t maxVisible, float scale, bool compact
) {
  scale = safeScale(scale);
  const auto [menuPadding, itemHeight, separatorHeight] = menuMetrics(compact, scale);
  const std::size_t visibleEntries = std::min(entries.size(), std::max<std::size_t>(1, maxVisible));
  if (visibleEntries == 0) {
    return menuPadding * 2.0F;
  }

  float contentHeight = 0.0F;
  for (std::size_t i = 0; i < visibleEntries; ++i) {
    contentHeight += entries[i].separator ? separatorHeight : itemHeight;
  }
  return menuPadding * 2.0F + contentHeight + kItemGap * scale * static_cast<float>(visibleEntries - 1);
}

void ContextMenuControl::doLayout(Renderer& renderer) {
  if (m_needsRebuild) {
    rebuild(renderer);
  }
  Node::doLayout(renderer);
}

void ContextMenuControl::rebuild(Renderer& renderer) {
  uiAssertNotRendering("ContextMenuControl::rebuild");
  while (!children().empty()) {
    removeChild(children().back().get());
  }

  setSize(m_menuWidth, preferredHeight());

  // No background here: the control is scrolled content, so the rounded popup card is drawn by
  // the host at the fixed viewport rect (popup_chrome::addCardBackground), otherwise the card's
  // corners scroll away with the rows.
  rebuildRows(renderer);
  m_needsRebuild = false;
}

void ContextMenuControl::rebuildRows(Renderer& renderer) {
  const float scale = m_contentScale;
  const auto [menuPadding, itemHeight, separatorHeight] = menuMetrics(m_compact, scale);
  const float itemGap = kItemGap * scale;
  const std::size_t visibleItems = std::min(m_entries.size(), m_maxVisible);
  const float rowWidth = width() - menuPadding * 2.0F;
  const bool reserveGlyph = anyGlyph(m_entries);
  const float fontSize = menuFontSize(m_bodyText) * scale;
  const float glyphSize = menuGlyphSize(m_bodyText) * scale;
  // Concentric with the container: the highlight is inset by menuPadding, so its
  // radius tracks the container radius minus that inset at any corner roundness.
  const float highlightRadius = std::max(0.0F, Style::scaledRadiusLg(scale) - menuPadding);
  float currentY = menuPadding;
  m_rows.clear();
  m_hoveredIndex.reset();
  m_rows.reserve(visibleItems);

  for (std::size_t i = 0; i < visibleItems; ++i) {
    const ContextMenuControlEntry& entry = m_entries[i];
    const bool interactive = isInteractive(entry);
    const bool separator = entry.separator;
    const float rowHeight = separator ? separatorHeight : itemHeight;

    auto row = std::make_unique<InputArea>();
    row->setFrameSize(rowWidth, rowHeight);
    row->setPosition(menuPadding, currentY);
    row->setEnabled(interactive);

    Box* rowBgPtr = nullptr;
    Label* labelPtr = nullptr;
    Label* shortcutPtr = nullptr;
    Glyph* togglePtr = nullptr;
    Glyph* iconPtr = nullptr;
    Glyph* chevronPtr = nullptr;

    const float rowCenterY = currentY + rowHeight * 0.5F;
    row->setOnClick([this, entry, rowCenterY](const InputArea::PointerData& data) {
      if (!isInteractive(entry) || data.button != BTN_LEFT) {
        return;
      }
      if (entry.hasSubmenu) {
        if (m_onSubmenuOpen) {
          m_onSubmenuOpen(entry, rowCenterY);
        }
      } else {
        if (m_onActivate) {
          m_onActivate(entry);
        }
      }
    });

    if (!entry.separator) {
      row->addChild(
          ui::box({
              .out = &rowBgPtr,
              .fill = clearColorSpec(),
              .radius = highlightRadius,
              .width = rowWidth,
              .height = rowHeight,
          })
      );

      const float toggleSlot = (m_reserveToggleSpace || entry.hasToggle()) ? toggleSlotWidth(m_bodyText) * scale : 0.0F;
      const float glyphSlotWidth = glyphSlot(reserveGlyph, scale, m_bodyText);
      const float indent = entryIndent(entry, scale);
      const std::string_view toggleGlyph = toggleGlyphName(entry);
      if (!toggleGlyph.empty()) {
        auto glyph = ui::glyph({
            .out = &togglePtr,
            .glyph = std::string(toggleGlyph),
            .glyphSize = glyphSize,
            .color = entry.enabled ? enabledItemColor(entry.destructive) : disabledItemColor(entry.destructive),
        });
        glyph->measure(renderer);
        glyph->setPosition(8.0F * scale + indent, (rowHeight - glyph->height()) * 0.5F);
        row->addChild(std::move(glyph));
      }

      if (hasGlyph(entry)) {
        auto icon = ui::glyph({
            .out = &iconPtr,
            .glyph = entry.glyph,
            .glyphSize = glyphSize,
            .color = entry.enabled ? enabledItemColor(entry.destructive) : disabledItemColor(entry.destructive),
        });
        icon->measure(renderer);
        icon->setPosition(leadingIconStart(entry, scale, toggleSlot), (rowHeight - icon->height()) * 0.5F);
        row->addChild(std::move(icon));
      }

      const float leadingSlot = leadingVisualSlot(entry, scale, fontSize);
      if (!entry.swatchPreview.empty()) {
        auto strip = std::make_unique<ColorSwatchPreviewStrip>();
        strip->setMetricsFromFontSize(fontSize);
        strip->setPreview(entry.swatchPreview);
        strip->setPosition(
            8.0F * scale + indent + toggleSlot + glyphSlotWidth,
            std::round((rowHeight - strip->preferredHeight()) * 0.5F)
        );
        row->addChild(std::move(strip));
      } else if (entry.indicatorColor.has_value()) {
        const float dotSize = std::round(fontSize);
        auto dot = std::make_unique<Box>();
        dot->setFill(*entry.indicatorColor);
        dot->setBorder(colorSpecFromRole(ColorRole::OutlineVariant), 1.5F);
        dot->setFrameSize(dotSize, dotSize);
        dot->setRadius(dotSize * 0.5F);
        dot->setPosition(8.0F * scale + indent + toggleSlot + glyphSlotWidth, std::round((rowHeight - dotSize) * 0.5F));
        row->addChild(std::move(dot));
      }

      const float chevronSlot = submenuSlot(entry, scale);
      const float available =
          std::max(0.0F, rowWidth - 16.0F * scale - indent - toggleSlot - glyphSlotWidth - leadingSlot - chevronSlot);
      const float naturalLabelWidth = std::ceil(
          renderer.measureText(entry.label, fontSize, {entry.header ? FontWeight::Bold : FontWeight::Normal}).width
      );
      const float naturalGap = hasShortcut(entry) ? Style::spaceMd * scale : 0.0F;
      const float acceleratorBudget = available > naturalGap
          ? std::max((available - naturalGap) * 0.45F, available - naturalLabelWidth - naturalGap)
          : 0.0F;
      const float acceleratorWidth = std::min(acceleratorBudget, shortcutWidth(renderer, entry, fontSize));
      const float acceleratorGap = acceleratorWidth > 0.0F ? Style::spaceMd * scale : 0.0F;
      const float labelWidth = std::max(0.0F, available - acceleratorWidth - acceleratorGap);
      auto label = ui::label({
          .out = &labelPtr,
          .text = entry.label,
          .fontSize = fontSize,
          .fontWeight = entry.header ? FontWeight::Bold : FontWeight::Normal,
          .color = entry.header ? colorSpecFromRole(ColorRole::OnSurfaceVariant)
              : entry.enabled   ? enabledItemColor(entry.destructive)
                                : disabledItemColor(entry.destructive),
          .maxWidth = labelWidth,
          .maxLines = 1,
          .ellipsize = entry.ellipsize,
      });
      label->setVisible(labelWidth > 0.0F);
      label->measure(renderer);
      label->setPosition(
          8.0F * scale + indent + toggleSlot + glyphSlotWidth + leadingSlot, (rowHeight - label->height()) * 0.5F
      );
      row->addChild(std::move(label));

      if (acceleratorWidth > 0.0F) {
        auto shortcut = ui::label({
            .out = &shortcutPtr,
            .text = entry.shortcut,
            .fontSize = fontSize,
            .color = shortcutColor(enabledItemColor(entry.destructive), entry.enabled, false),
            .maxWidth = acceleratorWidth,
            .maxLines = 1,
            .textAlign = TextAlign::End,
        });
        shortcut->measure(renderer);
        shortcut->setPosition(
            rowWidth - 8.0F * scale - chevronSlot - shortcut->width(), (rowHeight - shortcut->height()) * 0.5F
        );
        row->addChild(std::move(shortcut));
      }

      if (entry.hasSubmenu) {
        auto chevron = ui::glyph({
            .out = &chevronPtr,
            .glyph = m_submenuDirection == ContextSubmenuDirection::Right ? "chevron-right" : "chevron-left",
            .glyphSize = glyphSize,
            .color = entry.enabled ? enabledItemColor(entry.destructive) : disabledItemColor(entry.destructive),
        });
        chevron->measure(renderer);
        chevron->setPosition(rowWidth - 8.0F * scale - chevron->width(), (rowHeight - chevron->height()) * 0.5F);
        row->addChild(std::move(chevron));
      }
    } else {
      row->addChild(
          ui::box({
              .out = &rowBgPtr,
              .fill = clearColorSpec(),
              .radius = highlightRadius,
              .width = rowWidth,
              .height = rowHeight,
          })
      );

      row->addChild(
          ui::label({
              .out = &labelPtr,
              .text = "",
              .fontSize = fontSize,
              .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          })
      );

      const float separatorThickness = std::max(1.0F, scale);

      row->addChild(
          ui::separator({
              .orientation = SeparatorOrientation::HorizontalRule,
              .width = rowWidth,
              .height = separatorThickness,
              .configure = [rowHeight, separatorThickness](Separator& sep) {
                sep.setThickness(separatorThickness);
                sep.setPosition(0.0F, (rowHeight - separatorThickness) * 0.5F);
              },
          })
      );
    }

    RowVisual visual{
        .y = currentY,
        .height = rowHeight,
        .interactive = interactive,
    };
    if (rowBgPtr != nullptr && labelPtr != nullptr) {
      visual.apply = [rowBgPtr, labelPtr, shortcutPtr, togglePtr, iconPtr, chevronPtr, interactive, separator,
                      header = entry.header, destructive = entry.destructive](bool focused, bool hovered) {
        const ItemStateColors rest{
            .fill = clearColorSpec(),
            .label = interactive ? enabledItemColor(destructive) : disabledItemColor(destructive),
        };
        // Destructive rows take the error container pair so their content stays legible on the fill.
        const ItemStateColors state = destructive && (focused || hovered)
            ? ItemStateColors{colorSpecFromRole(ColorRole::ErrorContainer), colorSpecFromRole(ColorRole::OnErrorContainer)}
            : focused ? highlightedItemColors()
                      : itemStateColors(false, hovered, rest);
        rowBgPtr->setFill(state.fill);
        if (focused) {
          rowBgPtr->setBorder(focusRingColorSpec(), Style::focusRingWidth());
        } else {
          rowBgPtr->clearBorder();
        }
        const auto foreground = state.label;
        if (separator || header) {
          labelPtr->setColor(colorSpecFromRole(ColorRole::OnSurfaceVariant));
        } else {
          labelPtr->setColor(foreground);
        }
        if (shortcutPtr != nullptr) {
          shortcutPtr->setColor(shortcutColor(foreground, interactive, focused || hovered));
        }
        if (togglePtr != nullptr) {
          togglePtr->setColor(foreground);
        }
        if (iconPtr != nullptr) {
          iconPtr->setColor(foreground);
        }
        if (chevronPtr != nullptr) {
          chevronPtr->setColor(foreground);
        }
      };

      row->setOnEnter([this, i](const InputArea::PointerData& /*data*/) {
        m_hoveredIndex = i;
        setHighlightedIndex(i);
      });
      row->setOnLeave([this, i] {
        if (m_hoveredIndex == i) {
          m_hoveredIndex.reset();
        }
        if (m_clearHighlightOnLeave) {
          setHighlightedIndex(m_entries.size());
          return;
        }
        applyHighlightVisuals();
        if (m_redrawCallback) {
          m_redrawCallback();
        }
      });
      row->setOnPress([this, i, interactive](const InputArea::PointerData& /*data*/) {
        if (!interactive) {
          return;
        }
        setHighlightedIndex(i);
      });
    }
    m_rows.push_back(std::move(visual));

    addChild(std::move(row));
    currentY += rowHeight + itemGap;
  }

  if (m_highlightedIndex != m_entries.size() && m_highlightedIndex >= m_rows.size()) {
    m_highlightedIndex = firstInteractiveIndex();
  }
  applyHighlightVisuals();
}
