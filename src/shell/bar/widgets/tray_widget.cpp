#include "shell/bar/widgets/tray_widget.h"

#include "config/config_service.h"
#include "core/deferred_call.h"
#include "core/log.h"
#include "core/ui_phase.h"
#include "dbus/tray/tray_service.h"
#include "render/animation/animation_manager.h"
#include "render/core/texture_manager.h"
#include "render/scene/input_area.h"
#include "render/scene/node.h"
#include "render/text/glyph_registry.h"
#include "shell/app_icon_colorization_settings.h"
#include "shell/tray/tray_order.h"
#include "shell/tray/tray_settings.h"
#include "shell/tray/tray_theme_path_index.h"
#include "system/desktop_entry.h"
#include "ui/builders.h"
#include "ui/controls/image.h"
#include "ui/palette.h"
#include "ui/style.h"
#include "util/string_utils.h"

#include <algorithm>
#include <cmath>
#include <linux/input-event-codes.h>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace {

  constexpr Logger kLog("tray");

  using tray::identifierVariants;

  void addIconAlias(std::unordered_map<std::string, std::string>& index, std::string_view key, std::string_view icon) {
    if (key.empty() || icon.empty()) {
      return;
    }

    for (const auto& variant : identifierVariants(key)) {
      index.try_emplace(variant, std::string(icon));
    }
  }

  std::string execBasename(std::string_view exec) {
    if (exec.empty()) {
      return {};
    }

    std::string token;
    bool inSingle = false;
    bool inDouble = false;
    for (char c : exec) {
      if (c == '\'' && !inDouble) {
        inSingle = !inSingle;
        continue;
      }
      if (c == '"' && !inSingle) {
        inDouble = !inDouble;
        continue;
      }
      if (c == ' ' && !inSingle && !inDouble) {
        break;
      }
      token.push_back(c);
    }

    if (token.empty()) {
      return {};
    }
    if (const auto slash = token.find_last_of('/'); slash != std::string::npos && slash + 1 < token.size()) {
      token = token.substr(slash + 1);
    }
    return token;
  }

  bool isSymbolicIconName(std::string_view name) {
    return name.contains("symbolic") || name.ends_with("-panel") || name.ends_with("_panel");
  }

  bool isSymbolicIconPath(std::string_view path) { return path.contains("symbolic") || path.contains("/status/"); }

  bool isSvgPath(std::string_view path) { return path.ends_with(".svg") || path.ends_with(".SVG"); }

  std::pair<std::int32_t, std::int32_t> trayPointerCoords(const InputArea& area, const InputArea::PointerData& data) {
    float absX = 0.0F;
    float absY = 0.0F;
    Node::absolutePosition(&area, absX, absY);
    return {
        static_cast<std::int32_t>(std::lround(absX + data.localX)),
        static_cast<std::int32_t>(std::lround(absY + data.localY)),
    };
  }

  bool isUniqueBusName(std::string_view value) { return !value.empty() && value.front() == ':'; }

} // namespace

TrayWidget::TrayWidget(ConfigService& config, TrayService* tray, Options options)
    : m_config(config), m_tray(tray), m_hiddenItems(std::move(options.hiddenItems)),
      m_pinnedItems(std::move(options.pinnedItems)), m_hidePassive(options.hidePassive),
      m_colorizeIcons(options.colorizeIcons), m_drawerMode(options.drawerMode), m_glyph(std::move(options.glyph)),
      m_glyphPosition(options.glyphPosition), m_itemActivated(std::move(options.itemActivated)),
      m_barPosition(std::move(options.barPosition)), m_panelGridMode(options.panelGridMode),
      m_panelGridColumns(std::clamp<std::size_t>(options.panelGridColumns, 1U, 5U)),
      m_inlineEntryGap(std::max(0.0F, options.inlineEntryGap)), m_matchAdjacentSpacing(options.matchAdjacentSpacing),
      m_customItemSize(options.customItemSize), m_iconOverrideBlacklist(std::move(options.iconOverrideBlacklist)),
      m_iconType(options.iconType) {
  setPeek(options.peek && !m_drawerMode && !m_panelGridMode, options.peekDelayMs);
  auto normalizeTokens = [](std::vector<std::string>& tokens) {
    std::vector<std::string> normalized;
    normalized.reserve(tokens.size());
    for (const auto& token : tokens) {
      for (const auto& variant : identifierVariants(token)) {
        if (!std::ranges::contains(normalized, variant)) {
          normalized.push_back(variant);
        }
      }
    }
    tokens = std::move(normalized);
  };
  normalizeTokens(m_hiddenItems);
  buildDesktopIconIndex();
  m_themePathIndexListener = tray::ThemePathIconStore::instance().addListener([this] {
    // Paths resolved while the scan was in flight fell back to the system theme and
    // were cached; drop them so the app's own IconThemePath icon takes precedence.
    m_preferredIconPaths.clear();
    m_rebuildPending = true;
    requestUpdate();
  });
}

std::string TrayWidget::resolveDesktopIconPath(const TrayItemInfo& item) {
  const float logicalSize = m_customItemSize.value_or(Style::baseGlyphSize) * m_contentScale;
  const int rasterSize = std::max(32, static_cast<int>(std::round(logicalSize * 2.0F)));

  for (const auto& candidate : tray::pinMatchCandidates(item)) {
    if (const auto it = m_appIcons.find(candidate); it != m_appIcons.end()) {
      if (const auto path = m_iconResolver.resolve(it->second, rasterSize); !path.empty()) {
        return path;
      }
    }
  }
  return {};
}

std::string TrayWidget::resolveSymbolicIconPath(const TrayItemInfo& item) {
  const float logicalSize = m_customItemSize.value_or(Style::baseGlyphSize) * m_contentScale;
  const int rasterSize = std::max(32, static_cast<int>(std::round(logicalSize * 2.0F)));

  for (const auto& candidate : tray::pinMatchCandidates(item)) {
    if (const auto it = m_appIcons.find(candidate); it != m_appIcons.end()) {
      if (const auto icon = m_iconResolver.resolveSymbolicPreferred(it->second, rasterSize);
          icon.symbolic && !icon.path.empty()) {
        return icon.path;
      }
    }
  }
  return {};
}

float TrayWidget::resolvedInlineEntryGap() const {
  if (!m_matchAdjacentSpacing) {
    return m_inlineEntryGap;
  }
  const auto& cap = barCapsuleSpec();
  const float pad = cap.enabled ? cap.padding * m_contentScale : 0.0F;
  return m_inlineEntryGap + 2.0F * pad;
}

void TrayWidget::setColorizeIcons(bool enabled) {
  if (m_colorizeIcons == enabled) {
    return;
  }
  m_colorizeIcons = enabled;
  m_appIconColorizeDirty = true;
  requestUpdate();
}

std::optional<ColorSpec> TrayWidget::currentAppIconColorizeTint() const {
  return effectiveShellAppIconColorizationTint(m_config.config().shell, m_colorizeIcons);
}

void TrayWidget::refreshAppIconColorization(Renderer& renderer) {
  (void)renderer;
  const auto tint = currentAppIconColorizeTint();
  for (Image* image : m_colorizedAppIcons) {
    if (image != nullptr) {
      image->setAppIconColorization(tint);
    }
  }
}

void TrayWidget::create() {
  m_paletteConn = paletteChanged().connect([this] {
    m_appIconColorizeDirty = true;
    requestUpdate();
  });
  m_appIconColorizeConn = shellAppIconColorizationChanged().connect([this] {
    m_rebuildPending = true;
    requestUpdate();
  });

  auto container = ui::flex(
      m_panelGridMode ? FlexDirection::Vertical : FlexDirection::Horizontal,
      {
          .out = &m_container,
          .align = m_panelGridMode ? FlexAlign::Start : FlexAlign::Center,
          .justify = m_panelGridMode ? std::optional<FlexJustify>{} : std::optional<FlexJustify>{FlexJustify::Start},
          .gap = resolvedInlineEntryGap(),
      }
  );

  if (peekEnabled()) {
    auto area = ui::inputArea({});
    area->setAcceptedButtons(0);
    area->addChild(
        ui::glyph({
            .out = &m_peekGlyph,
            .glyph = std::string(resolvedGlyph()),
            .glyphSize = Style::baseGlyphSize * m_contentScale,
            .color = widgetIconColorOr(colorSpecFromRole(ColorRole::OnSurface)),
        })
    );
    area->addChild(std::move(container));
    setRoot(std::move(area));
  } else {
    setRoot(std::move(container));
  }
}

void TrayWidget::doLayout(Renderer& renderer, float containerWidth, float containerHeight) {
  if (m_container == nullptr) {
    return;
  }
  if (m_panelGridMode) {
    syncState(renderer);
    if (m_rebuildPending) {
      rebuild(renderer);
      m_rebuildPending = false;
    }
    m_container->setGap(resolvedInlineEntryGap());
    m_container->layout(renderer);
    layoutHoverOverlays();
    return;
  }
  const bool vertical = containerHeight > containerWidth;
  if (vertical != m_isVertical) {
    m_isVertical = vertical;
    m_container->setDirection(m_isVertical ? FlexDirection::Vertical : FlexDirection::Horizontal);
  }
  syncState(renderer);
  if (containerHeight > 0.0F && std::abs(containerHeight - m_contentHeight) > 0.5F) {
    m_contentHeight = containerHeight;
    m_rebuildPending = true;
  }
  if (m_rebuildPending) {
    rebuild(renderer);
    m_rebuildPending = false;
  }
  if (m_appIconColorizeDirty) {
    refreshAppIconColorization(renderer);
    m_appIconColorizeDirty = false;
  }

  m_container->setGap(resolvedInlineEntryGap());
  m_container->layout(renderer);
  if (m_peekGlyph != nullptr) {
    m_peekGlyph->setGlyph(resolvedGlyph());
    m_peekGlyph->setGlyphSize(m_customItemSize.value_or(Style::baseGlyphSize) * m_contentScale);
    m_peekGlyph->setColor(widgetIconColorOr(colorSpecFromRole(ColorRole::OnSurface)));
    m_peekGlyph->measure(renderer);
    m_peekGlyph->setVisible(m_container->visible());
    root()->setVisible(m_container->visible());
    layoutGlyphValue({
        .glyph = m_peekGlyph,
        .value = m_container,
        .glyphPosition = m_glyphPosition,
        .vertical = m_isVertical,
        .horizontalGap = resolvedInlineEntryGap(),
        .verticalGap = resolvedInlineEntryGap(),
    });
  }
  layoutHoverOverlays();
  if (m_drag.active || m_pendingDrop) {
    previewPinDrag();
  }
}

void TrayWidget::doUpdate(Renderer& renderer) {
  syncState(renderer);
  if (m_rebuildPending) {
    rebuild(renderer);
    m_rebuildPending = false;
  }
  if (m_appIconColorizeDirty) {
    refreshAppIconColorization(renderer);
    m_appIconColorizeDirty = false;
  }
}

void TrayWidget::syncState(Renderer& renderer) {
  (void)renderer;
  const auto desktopVersion = desktopEntriesVersion();
  const bool desktopEntriesChanged = desktopVersion != m_desktopEntriesVersion;
  if (desktopEntriesChanged) {
    buildDesktopIconIndex();
    m_preferredIconPaths.clear();
  }

  const auto next_items = (m_tray != nullptr) ? m_tray->items() : std::vector<TrayItemInfo>{};
  if (!desktopEntriesChanged && next_items == m_items) {
    return;
  }

  std::unordered_map<std::string, const TrayItemInfo*> previousById;
  previousById.reserve(m_items.size());
  for (const auto& oldItem : m_items) {
    previousById[oldItem.id] = &oldItem;
  }

  std::unordered_map<std::string, bool> stillPresent;
  stillPresent.reserve(next_items.size());
  for (const auto& item : next_items) {
    stillPresent[item.id] = true;

    auto hashVec = [](const std::vector<std::uint8_t>& vec) -> std::size_t {
      if (vec.empty()) {
        return 0;
      }
      return std::hash<std::string_view>{}(std::string_view(reinterpret_cast<const char*>(vec.data()), vec.size()));
    };
    const std::size_t currentHash = hashVec(item.iconArgb32) ^ (hashVec(item.attentionArgb32) << 1);

    if (!m_initialPixmaps.contains(item.id)) {
      m_initialPixmaps[item.id] = currentHash;
    } else if (m_initialPixmaps[item.id] != currentHash) {
      m_preferPixmap[item.id] = true;
    }

    const auto prevIt = previousById.find(item.id);
    if (prevIt == previousById.end() || prevIt->second == nullptr) {
      continue;
    }
    const TrayItemInfo& prev = *prevIt->second;

    // Resolved icon path cache is keyed by item id. Invalidate when icon-relevant
    // metadata changes, or we can keep showing stale paths after icon switches.
    if (prev.iconName != item.iconName
        || prev.overlayIconName != item.overlayIconName
        || prev.attentionIconName != item.attentionIconName
        || prev.iconThemePath != item.iconThemePath
        || prev.needsAttention != item.needsAttention
        || prev.status != item.status
        || prev.overlayWidth != item.overlayWidth
        || prev.overlayHeight != item.overlayHeight
        || prev.overlayArgb32 != item.overlayArgb32
        || prev.iconWidth != item.iconWidth
        || prev.iconHeight != item.iconHeight
        || prev.iconArgb32 != item.iconArgb32
        || prev.attentionWidth != item.attentionWidth
        || prev.attentionHeight != item.attentionHeight
        || prev.attentionArgb32 != item.attentionArgb32) {
      m_preferredIconPaths.erase(item.id);
    }
  }
  for (auto it = m_preferredIconPaths.begin(); it != m_preferredIconPaths.end();) {
    if (!stillPresent.contains(it->first)) {
      it = m_preferredIconPaths.erase(it);
    } else {
      ++it;
    }
  }
  for (auto it = m_initialPixmaps.begin(); it != m_initialPixmaps.end();) {
    if (!stillPresent.contains(it->first)) {
      it = m_initialPixmaps.erase(it);
    } else {
      ++it;
    }
  }
  for (auto it = m_preferPixmap.begin(); it != m_preferPixmap.end();) {
    if (!stillPresent.contains(it->first)) {
      it = m_preferPixmap.erase(it);
    } else {
      ++it;
    }
  }

  m_items = next_items;
  m_rebuildPending = true;
  if (root() != nullptr) {
    root()->markLayoutDirty();
  }
  requestRedraw();
}

void TrayWidget::rebuild(Renderer& renderer) {
  uiAssertNotRendering("TrayWidget::rebuild");
  if (m_container == nullptr) {
    return;
  }

  for (auto* image : m_loadedImages) {
    if (image != nullptr) {
      image->clear(renderer);
    }
  }
  m_loadedImages.clear();
  m_colorizedAppIcons.clear();

  clearHoverOverlays();

  // Keep each item's InputArea across rebuilds: animated icons rebuild faster than a click, and fresh
  // areas would drop hover and press capture.
  std::unordered_map<std::string, std::unique_ptr<Node>> reusableAreas;
  for (auto& [id, area] : m_itemAreas) {
    if (area->parent() != nullptr) {
      reusableAreas.emplace(id, area->parent()->removeChild(area));
    }
  }
  m_itemAreas.clear();
  m_pinSlots.clear();
  std::unique_ptr<Node> reusableTrigger;
  if (m_drawerTrigger != nullptr && m_drawerTrigger->parent() != nullptr) {
    reusableTrigger = m_drawerTrigger->parent()->removeChild(m_drawerTrigger);
  }

  while (!m_container->children().empty()) {
    m_container->removeChild(m_container->children().back().get());
  }

  auto attachHover = [this](InputArea& area, float size) {
    if (!barCapsuleSpec().hoverHighlight) {
      return;
    }

    Box* hoverBoxPtr = nullptr;
    ColorSpec hoverFill = widgetForegroundOr(colorSpecFromRole(ColorRole::OnSurface));
    hoverFill.alpha = area.hovered() ? 0.1F : 0.0F;
    const float padding = barCapsuleSpec().padding * m_contentScale;
    const float boxSize = size + padding * 2.0F;

    auto hoverBox = ui::box({
        .out = &hoverBoxPtr,
        .fill = hoverFill,
        .radius = resolvedBarCapsuleRadius(boxSize, boxSize),
        .width = boxSize,
        .height = boxSize,
        .configure = [](Box& box) {
          box.setZIndex(-1);
          box.setHitTestVisible(false);
        },
    });

    // Peek clips item highlights together with the icons.
    if (m_hoverOverlayParent != nullptr && !peekEnabled()) {
      m_hoverOverlayParent->addChild(std::move(hoverBox));
      m_hoverOverlays.push_back({.area = &area, .box = hoverBoxPtr, .padding = padding});
    } else {
      hoverBoxPtr->setPosition(-padding, -padding);
      area.addChild(std::move(hoverBox));
    }

    auto progress = std::make_shared<float>(area.hovered() ? 1.0F : 0.0F);
    area.setOnEnter([this, hoverBoxPtr, progress](const InputArea::PointerData&) {
      if (m_animations == nullptr) {
        return;
      }
      m_animations->cancelForOwner(hoverBoxPtr);
      const ColorSpec fill = widgetForegroundOr(colorSpecFromRole(ColorRole::OnSurface));
      m_animations->animate(
          *progress, 1.0F, Style::animFast, Easing::EaseOutCubic,
          [this, hoverBoxPtr, fill, progress](float p) {
            *progress = p;
            hoverBoxPtr->setVisible(p > 0.001F);
            ColorSpec c = fill;
            c.alpha = 0.1F * p;
            hoverBoxPtr->setFill(c);
            requestRedraw();
          },
          {}, hoverBoxPtr
      );
      requestFrameTick();
    });

    area.setOnLeave([this, hoverBoxPtr, progress] {
      if (m_animations == nullptr) {
        return;
      }
      m_animations->cancelForOwner(hoverBoxPtr);
      const ColorSpec fill = widgetForegroundOr(colorSpecFromRole(ColorRole::OnSurface));
      m_animations->animate(
          *progress, 0.0F, Style::animFast, Easing::EaseOutCubic,
          [this, hoverBoxPtr, fill, progress](float p) {
            *progress = p;
            hoverBoxPtr->setVisible(p > 0.001F);
            ColorSpec c = fill;
            c.alpha = 0.1F * p;
            hoverBoxPtr->setFill(c);
            requestRedraw();
          },
          {}, hoverBoxPtr
      );
      requestFrameTick();
    });
  };

  std::unique_ptr<Node> triggerArea;
  auto entries = tray::orderedItems(m_items, m_pinnedItems);
  bool hasDrawerItems = false;
  std::erase_if(entries, [this, &hasDrawerItems](const tray::RankedItem& entry) {
    const auto& item = *entry.item;
    if ((m_hidePassive && tray::isPassiveStatus(item)) || isHiddenItem(item)) {
      return true;
    }
    const bool pinned = entry.pin < m_pinnedItems.size();
    if (m_drawerMode && !pinned) {
      hasDrawerItems = true;
      return true;
    }
    return m_panelGridMode && pinned;
  });

  if (m_drawerMode) {
    m_drawerTrigger = nullptr;
    if (hasDrawerItems) {
      const float itemSize = m_customItemSize.value_or(Style::baseGlyphSize) * m_contentScale;
      // Keep the trigger's InputArea across rebuilds so hover and press capture survive icon updates.
      InputArea* triggerPtr = nullptr;
      if (reusableTrigger != nullptr) {
        triggerArea = std::move(reusableTrigger);
        triggerPtr = static_cast<InputArea*>(triggerArea.get());
        while (!triggerPtr->children().empty()) {
          triggerPtr->removeChild(triggerPtr->children().back().get());
        }
      } else {
        auto fresh = ui::inputArea({});
        triggerPtr = fresh.get();
        triggerArea = std::move(fresh);
      }
      m_drawerTrigger = triggerPtr;
      triggerPtr->setSize(itemSize, itemSize);
      triggerPtr->setOnClick([this, triggerPtr](const InputArea::PointerData& data) {
        if (data.button == BTN_LEFT) {
          float ax = 0.0F;
          float ay = 0.0F;
          Node::absolutePosition(triggerPtr, ax, ay);
          // Open below / away from the bar edge relative to the tray button center.
          const float centerX = ax + triggerPtr->width() * 0.5F;
          const float centerY = ay + triggerPtr->height() * 0.5F;
          float anchorX = centerX;
          float anchorY = centerY;
          if (m_barPosition == "top") {
            anchorY += triggerPtr->height() * 0.5F + Style::spaceXs * m_contentScale;
          } else if (m_barPosition == "bottom") {
            anchorY -= triggerPtr->height() * 0.5F + Style::spaceXs * m_contentScale;
          } else if (m_barPosition == "left") {
            anchorX += triggerPtr->width() * 0.5F + Style::spaceXs * m_contentScale;
          } else if (m_barPosition == "right") {
            anchorX -= triggerPtr->width() * 0.5F + Style::spaceXs * m_contentScale;
          }
          requestPanelToggle("tray-drawer", configName(), anchorX, anchorY);
        }
      });
      auto glyph = ui::glyph({
          .glyph = std::string(resolvedGlyph()),
          .glyphSize = itemSize,
          .color = widgetIconColorOr(colorSpecFromRole(ColorRole::OnSurface)),
      });
      glyph->measure(renderer);
      glyph->setPosition(
          std::round((itemSize - glyph->width()) * 0.5F), std::round((itemSize - glyph->height()) * 0.5F)
      );
      triggerArea->addChild(std::move(glyph));
      attachHover(*triggerPtr, itemSize);
      if (m_glyphPosition == GlyphPosition::Before) {
        m_container->addChild(std::move(triggerArea));
      }
    }
  }

  // A file icon still loading counts as shown; if its decode fails, the next rebuild settles it as Failed right away
  // and falls back to the pixmap or glyph.
  const auto rebuildOnFailedLoad = [this](Image& image) {
    image.setAsyncReadyCallback([this, imagePtr = &image] {
      if (imagePtr->loadState() == ImageLoadState::Failed) {
        m_rebuildPending = true;
        if (root() != nullptr) {
          root()->markLayoutDirty();
        }
      }
      requestRedraw();
    });
  };

  Flex* gridRow = nullptr;
  std::size_t gridCol = 0;
  for (const auto& entry : entries) {
    const auto& item = *entry.item;
    const std::string iconPath = resolveIconPath(item);
    const float itemSize = m_customItemSize.value_or(Style::baseGlyphSize) * m_contentScale;
    const float iconSize = itemSize;
    const int iconResolveSize = std::max(32, static_cast<int>(std::round(iconSize * 2.0F)));

    std::unique_ptr<Node> iconNode;
    float iconW = iconSize;
    float iconH = iconSize;

    if (!iconPath.empty()) {
      auto image = ui::image({
          .fit = ImageFit::Contain,
          .width = iconSize,
          .height = iconSize,
      });
      const bool symbolicPath = isSymbolicIconPath(iconPath);
      const auto appIconTint = currentAppIconColorizeTint();
      if (!symbolicPath && appIconTint.has_value()) {
        image->setAppIconColorization(appIconTint);
      }
      const Color symbolicColor = resolveColorSpec(widgetIconColorOr(colorSpecFromRole(ColorRole::OnSurface)));
      const bool symbolicSvg = symbolicPath && isSvgPath(iconPath);
      image->setSourceFile(
          renderer, iconPath,
          {
              .targetSize = static_cast<int>(std::round(iconSize)),
              .mipmap = true,
              .symbolicColor = symbolicSvg ? std::optional<Color>(symbolicColor) : std::nullopt,
          }
      );

      if (image->loadState() != ImageLoadState::Failed) {
        if (symbolicPath && !symbolicSvg) {
          image->setTint(symbolicColor);
        }
        if (image->loadState() == ImageLoadState::Loading) {
          rebuildOnFailedLoad(*image);
        }
        iconW = iconSize;
        iconH = iconSize;
        m_loadedImages.push_back(image.get());
        if (appIconTint.has_value() && !symbolicPath) {
          m_colorizedAppIcons.push_back(image.get());
        }
        iconNode = std::move(image);
      } else {
        kLog.debug("tray widget icon id={} source=file path={} failed-to-load", item.id, iconPath);
      }
    }

    if (iconNode == nullptr) {
      const auto& pixmap =
          item.needsAttention && !item.attentionArgb32.empty() ? item.attentionArgb32 : item.iconArgb32;
      const std::int32_t pixmapW =
          item.needsAttention && !item.attentionArgb32.empty() ? item.attentionWidth : item.iconWidth;
      const std::int32_t pixmapH =
          item.needsAttention && !item.attentionArgb32.empty() ? item.attentionHeight : item.iconHeight;

      if (!pixmap.empty() && pixmapW > 0 && pixmapH > 0) {
        auto image = ui::image({
            .fit = ImageFit::Contain,
            .width = iconSize,
            .height = iconSize,
        });
        const auto pixmapTint = currentAppIconColorizeTint();
        if (pixmapTint.has_value()) {
          image->setAppIconColorization(pixmapTint);
        }
        if (image->setSourceRaw(
                renderer, pixmap.data(), pixmap.size(), pixmapW, pixmapH, 0, PixmapFormat::ARGB, true
            )) {
          iconW = iconSize;
          iconH = iconSize;
          m_loadedImages.push_back(image.get());
          if (pixmapTint.has_value()) {
            m_colorizedAppIcons.push_back(image.get());
          }
          iconNode = std::move(image);
        } else {
          kLog.debug("tray widget icon id={} source=pixmap size={}x{} failed-to-load", item.id, pixmapW, pixmapH);
        }
      }
    }

    std::unique_ptr<Node> overlayNode;
    float overlayW = iconSize;
    float overlayH = iconSize;
    if (!item.needsAttention) {
      auto resolveOverlayPath = [this, &item, iconResolveSize](const std::string& overlayName) -> std::string {
        if (overlayName.empty()) {
          return {};
        }
        if (const auto themed = tray::ThemePathIconStore::instance().resolve(item.iconThemePath, overlayName);
            !themed.empty()) {
          return themed;
        }
        if (const auto direct = m_iconResolver.resolve(overlayName, iconResolveSize); !direct.empty()) {
          return direct;
        }
        if (const auto it = m_appIcons.find(overlayName); it != m_appIcons.end()) {
          return m_iconResolver.resolve(it->second, iconResolveSize);
        }
        const std::string lower = StringUtils::toLower(overlayName);
        if (const auto it = m_appIcons.find(lower); it != m_appIcons.end()) {
          return m_iconResolver.resolve(it->second, iconResolveSize);
        }
        return {};
      };

      const std::string overlayPath = resolveOverlayPath(item.overlayIconName);
      if (!overlayPath.empty()) {
        auto overlayImage = ui::image({
            .fit = ImageFit::Contain,
            .width = iconSize,
            .height = iconSize,
        });
        overlayImage->setSourceFile(
            renderer, overlayPath, {.targetSize = static_cast<int>(std::round(iconSize)), .mipmap = true}
        );
        if (overlayImage->loadState() != ImageLoadState::Failed) {
          if (overlayImage->loadState() == ImageLoadState::Loading) {
            rebuildOnFailedLoad(*overlayImage);
          }
          overlayW = iconSize;
          overlayH = iconSize;
          m_loadedImages.push_back(overlayImage.get());
          overlayNode = std::move(overlayImage);
        }
      }

      if (overlayNode == nullptr && !item.overlayArgb32.empty() && item.overlayWidth > 0 && item.overlayHeight > 0) {
        auto overlayImage = ui::image({
            .fit = ImageFit::Contain,
            .width = iconSize,
            .height = iconSize,
        });
        if (overlayImage->setSourceRaw(
                renderer, item.overlayArgb32.data(), item.overlayArgb32.size(), item.overlayWidth, item.overlayHeight,
                0, PixmapFormat::ARGB, true
            )) {
          overlayW = iconSize;
          overlayH = iconSize;
          m_loadedImages.push_back(overlayImage.get());
          overlayNode = std::move(overlayImage);
        }
      }
    }

    if (iconNode == nullptr) {
      const std::string fallback = iconForItem(item);
      auto glyph = ui::glyph({
          .glyph = fallback,
          .glyphSize = iconSize,
          .color = item.needsAttention ? colorSpecFromRole(ColorRole::Error)
                                       : widgetIconColorOr(colorSpecFromRole(ColorRole::OnSurface)),
      });
      glyph->measure(renderer);
      iconW = glyph->width();
      iconH = glyph->height();
      iconNode = std::move(glyph);
    }

    if (overlayNode != nullptr && iconNode != nullptr) {
      auto stack = ui::node({});
      stack->setSize(itemSize, itemSize);
      iconNode->setPosition(std::round((itemSize - iconW) * 0.5F), std::round((itemSize - iconH) * 0.5F));
      overlayNode->setPosition(std::round((itemSize - overlayW) * 0.5F), std::round((itemSize - overlayH) * 0.5F));
      stack->addChild(std::move(iconNode));
      stack->addChild(std::move(overlayNode));
      iconNode = std::move(stack);
      iconW = itemSize;
      iconH = itemSize;
    }

    // Wrap icon in InputArea for click handling
    std::unique_ptr<Node> areaNode;
    InputArea* areaPtr = nullptr;
    if (auto reusable = reusableAreas.find(item.id); reusable != reusableAreas.end()) {
      areaNode = std::move(reusable->second);
      reusableAreas.erase(reusable);
      areaPtr = static_cast<InputArea*>(areaNode.get());
      while (!areaPtr->children().empty()) {
        areaPtr->removeChild(areaPtr->children().back().get());
      }
    } else {
      auto fresh = ui::inputArea({});
      areaPtr = fresh.get();
      areaNode = std::move(fresh);
    }
    m_itemAreas[item.id] = areaPtr;
    areaPtr->setSize(itemSize, itemSize);
    iconNode->setPosition(std::round((itemSize - iconW) * 0.5F), std::round((itemSize - iconH) * 0.5F));
    auto itemId = item.id;
    areaPtr->setAcceptedButtons(InputArea::buttonMask({BTN_LEFT, BTN_RIGHT}));
    if (entry.pin < m_pinnedItems.size()) {
      m_pinSlots.push_back({areaPtr, iconNode.get(), entry.pin, iconNode->x(), iconNode->y()});
    }
    bindPinDrag(*areaPtr, entry.pin);
    areaPtr->setOnClick([this, itemId, areaPtr](const InputArea::PointerData& data) {
      if (m_tray == nullptr || m_drag.active || (data.button == BTN_LEFT && m_suppressClick)) {
        return;
      }
      const auto [x, y] = trayPointerCoords(*areaPtr, data);
      if (data.button == BTN_LEFT) {
        // Items without Activate (e.g. libayatana-appindicator) answer UnknownMethod and only
        // offer a menu, so open it. Close the drawer only after the reply, because the menu
        // anchors to the surface under the pointer and the deferred activation token minting
        // still needs the drawer surface alive.
        const bool usesMenu = m_tray->itemUsesDBusMenu(itemId);
        auto onReply = [tray = m_tray, itemId, usesMenu, itemActivated = m_itemActivated](bool unknownMethod) {
          if (unknownMethod && usesMenu) {
            tray->requestMenuToggle(itemId);
          } else if (itemActivated) {
            itemActivated();
          }
        };
        if (m_tray->activateItem(itemId, x, y, data.serial, std::move(onReply))) {
          return;
        }
        if (m_itemActivated) {
          m_itemActivated();
        }
      } else if (data.button == BTN_RIGHT) {
        if (m_tray->itemUsesDBusMenu(itemId)) {
          m_tray->requestMenuToggle(itemId);
        } else {
          (void)m_tray->openContextMenu(itemId, x, y);
        }
      }
    });
    areaPtr->addChild(std::move(iconNode));

    attachHover(*areaPtr, itemSize);

    if (m_panelGridMode) {
      if (gridRow == nullptr || gridCol >= m_panelGridColumns) {
        gridRow = static_cast<Flex*>(m_container->addChild(
            ui::row({
                .align = FlexAlign::Center,
                .gap = resolvedInlineEntryGap(),
            })
        ));
        gridCol = 0;
      }
      gridRow->addChild(std::move(areaNode));
      ++gridCol;
    } else {
      m_container->addChild(std::move(areaNode));
    }

    // Touch the tooltip only when its text changed, and only once the area is back in the scene:
    // a change notification re-anchors the shown tooltip, and a detached area has no on-screen position.
    const std::string tooltipText = tray::formatTrayItemTooltip(item);
    const TooltipContent currentTooltip = areaPtr->tooltipContent();
    const auto* currentText = std::get_if<std::string>(&currentTooltip);
    if (tooltipText.empty()) {
      if (areaPtr->hasTooltip()) {
        areaPtr->clearTooltip();
      }
    } else if (currentText == nullptr || *currentText != tooltipText) {
      areaPtr->setTooltip(tooltipText);
    }
  }

  if (m_drag.area && std::ranges::none_of(m_pinSlots, [this](const PinSlot& slot) {
        return slot.area == m_drag.area && slot.index == m_drag.source;
      })) {
    finishPinDrag(false);
  }

  if (triggerArea != nullptr) {
    m_container->addChild(std::move(triggerArea));
  }

  m_container->setVisible(!m_container->children().empty());
}

std::string_view TrayWidget::resolvedGlyph() const {
  if (!m_glyph.empty()) {
    return m_glyph;
  }
  if (m_drawerMode) {
    if (m_barPosition == "bottom") {
      return "chevron-up";
    }
    if (m_barPosition == "left") {
      return "chevron-right";
    }
    if (m_barPosition == "right") {
      return "chevron-left";
    }
    return "chevron-down";
  }
  if (m_isVertical) {
    return m_glyphPosition == GlyphPosition::After ? "chevron-up" : "chevron-down";
  }
  return m_glyphPosition == GlyphPosition::After ? "chevron-left" : "chevron-right";
}

bool TrayWidget::isHiddenItem(const TrayItemInfo& item) const {
  if (m_hiddenItems.empty()) {
    return false;
  }
  return std::ranges::any_of(m_hiddenItems, [&](const auto& needle) {
    return tray::hiddenTokenMatchesItem(needle, item);
  });
}

void TrayWidget::bindPinDrag(InputArea& area, std::size_t index) {
  area.setOnPress([this, &area, index](const InputArea::PointerData& data) {
    if (data.button != BTN_LEFT || m_pendingDrop) {
      return;
    }
    if (data.pressed) {
      finishPinDrag(false);
      m_suppressClick = false;
      if (index < m_pinnedItems.size() && m_pinSlots.front().index != m_pinSlots.back().index) {
        m_drag = {&area, index, index, m_isVertical ? data.localY : data.localX};
      }
    } else if (m_drag.area == &area) {
      updatePinDrag(area, data.localX, data.localY);
      finishPinDrag(true);
    }
  });
  area.setOnMotion([this, &area](const InputArea::PointerData& data) {
    if (m_drag.area == &area) {
      updatePinDrag(area, data.localX, data.localY);
    }
  });
  area.setOnCancel([this, &area] {
    if (m_drag.area == &area) {
      finishPinDrag(false);
    }
  });
}

void TrayWidget::updatePinDrag(InputArea& area, float x, float y) {
  const float main = m_isVertical ? y : x;
  if (!m_drag.active && std::abs(main - m_drag.start) < Style::dragStartThreshold * m_contentScale) {
    return;
  }
  m_drag.active = true;
  m_suppressClick = true;
  const float pos = main + (m_isVertical ? area.y() : area.x());
  const float cross = m_isVertical ? x : y;
  const auto start = [this](const PinSlot& slot) { return m_isVertical ? slot.area->y() : slot.area->x(); };
  const float size = area.width();
  m_drag.target = m_drag.source;
  if (cross >= -size * 0.5F
      && cross <= size * 1.5F
      && pos >= start(m_pinSlots.front())
      && pos <= start(m_pinSlots.back()) + size) {
    const auto nearest = std::ranges::min_element(m_pinSlots, {}, [&](const PinSlot& slot) {
      return std::abs(start(slot) + size * 0.5F - pos);
    });
    m_drag.target = nearest->index;
  }
  previewPinDrag();
  requestRedraw();
}

void TrayWidget::previewPinDrag() {
  // Keep hit areas stationary during capture. Icons sharing a pin move together.
  auto order = m_pinSlots;
  if (m_drag.target != m_drag.source) {
    auto first = std::ranges::equal_range(order, m_drag.source, {}, &PinSlot::index);
    auto last = std::ranges::equal_range(order, m_drag.target, {}, &PinSlot::index);
    if (m_drag.source < m_drag.target) {
      std::rotate(first.begin(), first.end(), last.end());
    } else {
      std::rotate(last.begin(), first.begin(), first.end());
    }
  }
  for (std::size_t i = 0; i < order.size(); ++i) {
    const auto& slot = order[i];
    const auto* dest = m_pinSlots[i].area;
    slot.icon->setPosition(slot.iconX + (dest->x() - slot.area->x()), slot.iconY + (dest->y() - slot.area->y()));
    slot.icon->setOpacity(m_drag.active && slot.index == m_drag.source ? 0.65F : 1.0F);
  }
}

void TrayWidget::finishPinDrag(bool save) {
  if (!m_drag.active) {
    m_drag = {};
    return;
  }

  // Keep the drop position until the deferred config write rebuilds the bar.
  // Clearing the preview on release would paint the old order for one frame.
  m_drag.area = nullptr;
  m_drag.active = false;
  if (!save || m_drag.source == m_drag.target || configName().empty()) {
    m_drag = {};
  } else {
    m_pendingDrop = std::make_shared<int>(0);
    DeferredCall::callLater([this, pending = std::weak_ptr<void>(m_pendingDrop), config = &m_config,
                             name = std::string(configName()), pins = m_pinnedItems, from = m_drag.source,
                             to = m_drag.target] mutable {
      if (tray::resolvedTrayOptions(*config, {}, name).options.pinnedItems == pins) {
        tray::movePin(pins, from, to);
        config->setOverride({"widget", name, "pinned"}, std::move(pins));
      }
      // A successful reload normally destroys this widget. Restore only a surviving preview.
      if (!pending.expired()) {
        m_pendingDrop.reset();
        m_drag = {};
        previewPinDrag();
        requestRedraw();
      }
    });
  }
  previewPinDrag();
  requestRedraw();
}

bool TrayWidget::isIconOverrideBlacklisted(const TrayItemInfo& item) const {
  if (m_iconOverrideBlacklist.empty()) {
    return false;
  }
  return std::ranges::any_of(m_iconOverrideBlacklist, [&](const auto& needle) {
    return tray::hiddenTokenMatchesItem(needle, item);
  });
}

void TrayWidget::buildDesktopIconIndex() {
  m_appIcons.clear();
  const auto& entries = desktopEntries();
  for (const auto& entry : entries) {
    if (entry.id.empty()) {
      continue;
    }

    if (!entry.icon.empty()) {
      addIconAlias(m_appIcons, entry.id, entry.icon);
      addIconAlias(m_appIcons, entry.name, entry.icon);
      addIconAlias(m_appIcons, entry.nameLower, entry.icon);
      addIconAlias(m_appIcons, entry.icon, entry.icon);
      addIconAlias(m_appIcons, execBasename(entry.exec), entry.icon);
      addIconAlias(m_appIcons, entry.startupWmClass, entry.icon);
    }
  }
  m_desktopEntriesVersion = desktopEntriesVersion();
}

std::string TrayWidget::resolveIconPath(const TrayItemInfo& item) {
  if (!isIconOverrideBlacklisted(item)) {
    if (m_iconType == TrayIconType::Desktop) {
      if (const auto desktopIcon = resolveDesktopIconPath(item); !desktopIcon.empty()) {
        return desktopIcon;
      }
    }
    if (m_iconType == TrayIconType::Symbolic) {
      if (const auto symbolicIcon = resolveSymbolicIconPath(item); !symbolicIcon.empty()) {
        return symbolicIcon;
      }
    }
  }

  const bool hasNamedIcon = item.needsAttention ? !item.attentionIconName.empty() : !item.iconName.empty();
  // Some indicators publish pixmaps late (after startup) that are monochrome
  // or stale. Keep using named-icon resolution when available.
  if (const auto it = m_preferPixmap.find(item.id); it != m_preferPixmap.end() && it->second && !hasNamedIcon) {
    return {};
  }

  if (const auto it = m_preferredIconPaths.find(item.id); it != m_preferredIconPaths.end() && !it->second.empty()) {
    return it->second;
  }

  std::string preferred;
  if (item.needsAttention && !item.attentionIconName.empty()) {
    preferred = item.attentionIconName;
  } else if (item.needsAttention && !item.attentionArgb32.empty()) {
    preferred = "";
  } else {
    preferred = item.iconName;
  }
  if (const auto themed = tray::ThemePathIconStore::instance().resolve(item.iconThemePath, preferred);
      !themed.empty()) {
    m_preferredIconPaths[item.id] = themed;
    return themed;
  }

  if (tray::looksGenericStatusItemName(preferred)) {
    preferred.clear();
  }

  const float logicalSize = m_customItemSize.value_or(Style::baseGlyphSize) * m_contentScale;
  const int iconSize = std::max(1, static_cast<int>(std::round(logicalSize)));
  // Same raster theme size as the overlay lookup in rebuild.
  const int rasterSize = std::max(32, static_cast<int>(std::round(logicalSize * 2.0F)));
  auto resolveThemed = [this, iconSize, rasterSize](const std::string& name) {
    if (const auto vector = m_iconResolver.resolveStatusVector(name, iconSize); !vector.empty()) {
      return vector;
    }
    return m_iconResolver.resolve(name, rasterSize);
  };

  auto resolveMapped = [this, &resolveThemed](const std::string& name) -> std::string {
    if (name.empty()) {
      return {};
    }

    if (const auto it = m_appIcons.find(name); it != m_appIcons.end()) {
      if (const auto mapped = resolveThemed(it->second); !mapped.empty()) {
        return mapped;
      }
    }

    const std::string lower = StringUtils::toLower(name);
    if (const auto it = m_appIcons.find(lower); it != m_appIcons.end()) {
      if (const auto mapped = resolveThemed(it->second); !mapped.empty()) {
        return mapped;
      }
    }

    if (const auto dot = name.rfind('.'); dot != std::string::npos && dot + 1 < name.size()) {
      const auto tail = name.substr(dot + 1);
      if (const auto it = m_appIcons.find(tail); it != m_appIcons.end()) {
        if (const auto mapped = resolveThemed(it->second); !mapped.empty()) {
          return mapped;
        }
      }
      const std::string tailLower = StringUtils::toLower(tail);
      if (const auto it = m_appIcons.find(tailLower); it != m_appIcons.end()) {
        if (const auto mapped = resolveThemed(it->second); !mapped.empty()) {
          return mapped;
        }
      }
    }

    return {};
  };

  auto resolveDirect = [&resolveThemed](const std::string& name) -> std::string {
    if (name.empty()) {
      return {};
    }
    return resolveThemed(name);
  };

  std::string symbolicFallback;

  const std::string stableBusName = isUniqueBusName(item.busName) ? std::string{} : item.busName;
  const std::string stableItemId = (!item.id.empty() && !isUniqueBusName(item.id))
      ? item.id
      : (isUniqueBusName(item.busName) ? item.objectPath : item.id);

  std::vector<std::pair<const char*, const std::string*>> candidates;
  candidates.reserve(12);
  candidates.emplace_back("preferred", &preferred);
  // When an explicit tray IconName is provided, treat it as authoritative.
  // Falling back to generic app-id/title mappings can hide stateful icon
  // changes (e.g. indicator on/off variants) behind a constant app icon.
  const bool hasTargetPixmap = item.needsAttention ? !item.attentionArgb32.empty() : !item.iconArgb32.empty();
  if (preferred.empty() && !hasTargetPixmap) {
    candidates.emplace_back("itemName", &item.itemName);
    candidates.emplace_back("processName", &item.processName);
    candidates.emplace_back("title", &item.title);
    candidates.emplace_back("objectPath", &item.objectPath);
    candidates.emplace_back("busName", &stableBusName);
    candidates.emplace_back("id", &stableItemId);
  }

  for (const auto& [_, candidate] : candidates) {
    for (const auto& variant : identifierVariants(*candidate)) {
      if (tray::looksGenericStatusItemName(variant)) {
        continue;
      }

      if (const auto mapped = resolveMapped(variant); !mapped.empty()) {
        if (!isSymbolicIconPath(mapped)) {
          m_preferredIconPaths[item.id] = mapped;
          return mapped;
        }
        if (symbolicFallback.empty()) {
          symbolicFallback = mapped;
        }
      }

      if (const auto direct = resolveDirect(variant); !direct.empty()) {
        if (!isSymbolicIconName(variant) && !isSymbolicIconPath(direct)) {
          m_preferredIconPaths[item.id] = direct;
          return direct;
        }
        if (symbolicFallback.empty()) {
          symbolicFallback = direct;
        }
      }
    }
  }

  return symbolicFallback;
}

std::string TrayWidget::iconForItem(const TrayItemInfo& item) const {
  std::string preferred =
      item.needsAttention && !item.attentionIconName.empty() ? item.attentionIconName : item.iconName;
  if (!preferred.empty() && GlyphRegistry::contains(preferred)) {
    return preferred;
  }
  if (item.needsAttention) {
    return "warning";
  }
  return "menu-2";
}
void TrayWidget::layoutHoverOverlays() {
  if (m_hoverOverlayParent == nullptr || m_hoverOverlays.empty()) {
    return;
  }
  float underlayX = 0.0F;
  float underlayY = 0.0F;
  Node::absolutePosition(m_hoverOverlayParent, underlayX, underlayY);

  for (auto& entry : m_hoverOverlays) {
    if (entry.area == nullptr || entry.box == nullptr) {
      continue;
    }
    float areaX = 0.0F;
    float areaY = 0.0F;
    Node::absolutePosition(entry.area, areaX, areaY);

    const float mainExtent = m_isVertical ? entry.area->height() : entry.area->width();

    const float hoverW = m_isVertical ? m_capsuleCross : mainExtent + 2.0F * entry.padding;
    const float hoverH = m_isVertical ? mainExtent + 2.0F * entry.padding : m_capsuleCross;

    entry.box->setSize(hoverW, hoverH);
    entry.box->setRadius(resolvedBarCapsuleRadius(hoverW, hoverH));

    float boxX = areaX - underlayX;
    float boxY = areaY - underlayY;

    if (m_isVertical) {
      boxX += (entry.area->width() - m_capsuleCross) * 0.5F;
      boxY -= entry.padding;
    } else {
      boxX -= entry.padding;
      boxY += (entry.area->height() - m_capsuleCross) * 0.5F;
    }

    entry.box->setPosition(boxX, boxY);
  }
}

// The hover overlay boxes live in `m_hoverOverlayParent` (an external node that outlives us or is
// wiped by `attachWidgetsToSections` before the next widget batch), and the entries' `area`
// pointers are inside our own scene subtree, which the bar destroys *before* clearing the widget
// vector. Touching either from the destructor is redundant at best and a use-after-free at worst.
TrayWidget::~TrayWidget() { tray::ThemePathIconStore::instance().removeListener(m_themePathIndexListener); }

void TrayWidget::clearHoverOverlays() {
  if (m_hoverOverlayParent != nullptr) {
    for (auto& entry : m_hoverOverlays) {
      if (entry.area != nullptr) {
        entry.area->setOnEnter(nullptr);
        entry.area->setOnLeave(nullptr);
      }
      if (entry.box != nullptr) {
        m_hoverOverlayParent->removeChild(entry.box);
      }
    }
  }
  m_hoverOverlays.clear();
}
