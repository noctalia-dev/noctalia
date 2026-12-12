#include "shell/switcher/window_switcher_tile.h"

#include "cursor-shape-v1-client-protocol.h"
#include "i18n/i18n.h"
#include "render/core/renderer.h"
#include "render/core/texture_manager.h"
#include "shell/wayland/wayland_toplevels.h"
#include "ui/builders.h"
#include "ui/controls/button.h"
#include "ui/controls/image.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <algorithm>
#include <cmath>
#include <linux/input-event-codes.h>

namespace {

  constexpr float kNearToneAlpha = Style::disabledOutlineAlpha * 0.25F;
  constexpr float kFarToneAlpha = Style::disabledOutlineAlpha * 0.5F;

} // namespace

WindowSwitcherTile::WindowSwitcherTile(float contentScale) : m_contentScale(contentScale) {
  setAcceptedButtons(InputArea::buttonMask(BTN_LEFT));
  setCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER);
  setOnClick([this](const InputArea::PointerData&) {
    if (m_onActivate) {
      m_onActivate();
    }
  });
  setOnEnter([this](const InputArea::PointerData&) { setPointerHovered(true); });
  setOnLeave([this] { setPointerHovered(false); });

  addChild(
      ui::box({
          .out = &m_shadow,
          .visible = false,
          .participatesInLayout = false,
      })
  );
  m_shadow->setZIndex(-1);

  addChild(
      ui::box({
          .out = &m_frame,
          .fill = colorSpecFromRole(ColorRole::Surface),
          .styleRadius = Style::radiusXl,
          .styleRadiusScale = m_contentScale,
          .participatesInLayout = false,
          .configure = [](Box& box) { box.setClipChildren(true); },
      })
  );
  m_frame->addChild(
      ui::box({
          .out = &m_previewHost,
          .fill = colorSpecFromRole(ColorRole::SurfaceContainer),
          .participatesInLayout = false,
          .configure = [](Box& box) { box.setClipChildren(true); },
      })
  );
  m_previewHost->addChild(
      ui::image({
          .out = &m_thumbnail,
          .fit = ImageFit::Contain,
          .visible = false,
          .participatesInLayout = false,
      })
  );
  m_previewHost->addChild(
      ui::box({
          .out = &m_toneOverlay,
          .fill = clearColorSpec(),
          .participatesInLayout = false,
      })
  );
  m_previewHost->addChild(
      ui::image({
          .out = &m_icon,
          .fit = ImageFit::Contain,
          .visible = false,
          .participatesInLayout = false,
      })
  );
  m_previewHost->addChild(
      ui::glyph({
          .out = &m_fallbackGlyph,
          .glyph = "app-window",
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          .participatesInLayout = false,
      })
  );
  m_previewHost->addChild(
      ui::button({
          .out = &m_close,
          .glyph = "close",
          .glyphSize = Style::fontSizeCaption * m_contentScale,
          .controlHeight = (Style::controlHeightSm - Style::spaceSm) * m_contentScale,
          .variant = ButtonVariant::Outline,
          .padding = 0.0F,
          .width = (Style::controlHeightSm - Style::spaceSm) * m_contentScale,
          .height = (Style::controlHeightSm - Style::spaceSm) * m_contentScale,
          .participatesInLayout = false,
          .onClick = [this] {
            if (m_onClose) {
              m_onClose();
            }
          },
      })
  );
  const float closeHitSlop = Style::spaceXs * m_contentScale;
  m_previewHost->addChild(
      ui::box({
          .out = &m_minimizeIndicator,
          .fill = colorSpecFromRole(ColorRole::Tertiary),
          .radius = Style::borderWidth * 2.0F * m_contentScale,
          .visible = false,
          .participatesInLayout = false,
      })
  );
  m_close->inputArea()->setHitTestOutset(
      HitTestOutset{
          .left = closeHitSlop,
          .top = closeHitSlop,
          .right = closeHitSlop,
          .bottom = closeHitSlop,
      }
  );
  m_close->setOnEnter([this] { setPointerHovered(true); });
  m_close->setOnLeave([this] { setPointerHovered(false); });

  auto captionBadge = ui::box({
      .out = &m_captionBadge,
      .fill = colorSpecFromRole(ColorRole::Surface),
      .border = scaleAlpha(colorSpecFromRole(ColorRole::OutlineVariant), Style::disabledOutlineAlpha),
      .borderWidth = Style::borderWidth,
      .styleRadius = Style::radiusXl,
      .styleRadiusScale = m_contentScale,
      .visible = false,
      .participatesInLayout = false,
  });
  captionBadge->addChild(
      ui::column(
          {
              .out = &m_caption,
              .align = FlexAlign::Stretch,
              .justify = FlexJustify::Center,
              .gap = Style::windowSwitcherCaptionLineGap * m_contentScale,
              .participatesInLayout = false,
          },
          ui::label({
              .out = &m_title,
              .fontSize = Style::fontSizeCaption * m_contentScale,
              .fontWeight = FontWeight::Bold,
              .color = colorSpecFromRole(ColorRole::OnSurface),
              .maxLines = 1,
              .textAlign = TextAlign::Center,
              .ellipsize = TextEllipsize::End,
          }),
          ui::label({
              .out = &m_subtitle,
              .fontSize = Style::fontSizeMini * m_contentScale,
              .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
              .maxLines = 1,
              .textAlign = TextAlign::Center,
              .ellipsize = TextEllipsize::End,
          })
      )
  );
  captionBadge->setZIndex(2);
  addChild(std::move(captionBadge));

  m_icon->setAsyncReadyCallback([this] {
    if (!m_showAppIcon || m_icon == nullptr || m_fallbackGlyph == nullptr || !m_icon->hasImage()) {
      return;
    }
    m_icon->setVisible(true);
    m_fallbackGlyph->setVisible(false);
    markLayoutDirty();
    if (m_onInvalidate) {
      m_onInvalidate();
    }
  });

  applyPreviewRadius();
  m_radiusConn = Style::cornerRadiusChanged().connect([this] { applyPreviewRadius(); });
}

void WindowSwitcherTile::applyPreviewRadius() {
  const float radius = std::max(0.0F, Style::scaledRadiusXl(m_contentScale) - Style::spaceXs * m_contentScale);
  if (m_previewHost != nullptr) {
    m_previewHost->setRadius(radius);
  }
  if (m_thumbnail != nullptr) {
    m_thumbnail->setRadius(radius);
  }
  if (m_toneOverlay != nullptr) {
    m_toneOverlay->setRadius(radius);
  }
}

void WindowSwitcherTile::setCardSize(float width, float height) {
  m_cardWidth = std::max(0.0F, width);
  m_cardHeight = std::max(0.0F, height);
  setSize(m_cardWidth, m_cardHeight);
  markLayoutDirty();
}

void WindowSwitcherTile::setShadowStyle(const RoundedRectStyle& style) {
  m_shadowStyle = style;
  m_shadowConfigured = true;
  if (m_shadow != nullptr) {
    m_shadow->setStyle(style);
  }
  applyVisualState();
}

void WindowSwitcherTile::setShowCaption(bool show) {
  m_showCaption = show;
  applyVisualState();
  markLayoutDirty();
}

void WindowSwitcherTile::setShowAppIcon(bool show) {
  m_showAppIcon = show;
  if (!show) {
    m_icon->setVisible(false);
    m_fallbackGlyph->setVisible(false);
  }
  markLayoutDirty();
}

void WindowSwitcherTile::setIntegratedCaption(bool integrated) {
  m_integratedCaption = integrated;
  m_previewHost->setFill(integrated ? clearColorSpec() : colorSpecFromRole(ColorRole::SurfaceContainer));
  m_captionBadge->setFill(integrated ? clearColorSpec() : colorSpecFromRole(ColorRole::Surface));
  m_captionBadge->setBorder(
      integrated ? clearColorSpec()
                 : scaleAlpha(colorSpecFromRole(ColorRole::OutlineVariant), Style::disabledOutlineAlpha),
      integrated ? 0.0F : Style::borderWidth
  );
  markLayoutDirty();
}

void WindowSwitcherTile::setShowPreview(bool show) {
  m_showPreview = show;
  if (!show) {
    m_thumbnail->setVisible(false);
    m_toneOverlay->setVisible(false);
  }
  markLayoutDirty();
}

void WindowSwitcherTile::bind(
    Renderer& renderer, const WindowSwitcherEntry& entry, bool thumbnailPending, WindowSwitcherTileDepth depth,
    bool showCaption, bool wideCaption, WindowSwitcherHorizontalPlacement iconPlacement,
    WindowSwitcherHorizontalPlacement closePlacement
) {
  m_hasEntry = true;
  m_thumbnailPending = thumbnailPending;
  m_depth = depth;
  m_selected = depth == WindowSwitcherTileDepth::Selected;
  m_captionVisible = showCaption;
  m_wideCaption = wideCaption;
  m_iconPlacement = iconPlacement;
  m_closePlacement = closePlacement;
  m_title->setText(entry.title.empty() ? entry.appLabel : entry.title);
  m_subtitle->setText(entry.appLabel.empty() ? entry.appId : entry.appLabel);
  const bool minimized = entry.minimizeState.has_value() && entry.minimizeState->minimized;
  m_minimizeIndicator->setVisible(minimized);
  if (minimized) {
    const auto appLabel = entry.appLabel.empty() ? entry.appId : entry.appLabel;
    m_subtitle->setText(
        appLabel.empty() ? i18n::tr("common.minimized") : appLabel + " · " + i18n::tr("common.minimized")
    );
  }

  const auto sameIconPixels = [](const std::shared_ptr<const ToplevelIconPixels>& a,
                                 const std::shared_ptr<const ToplevelIconPixels>& b) {
    if (a == b) {
      return true;
    }
    return a != nullptr && b != nullptr && a->serial == b->serial;
  };
  if (entry.iconPath != m_iconPath || !sameIconPixels(entry.iconPixels, m_iconPixels)) {
    m_iconPath = entry.iconPath;
    m_iconPixels = entry.iconPixels;
    m_uploadedIconPixels.reset();
    m_iconTargetSize = 0;
    m_icon->clear(renderer);
  }
  if (m_showPreview && entry.thumbnail != m_thumbnailImage) {
    m_thumbnailImage = entry.thumbnail;
    m_thumbnail->clear(renderer);
    bool loaded = false;
    if (m_thumbnailImage != nullptr
        && m_thumbnailImage->width > 0
        && m_thumbnailImage->height > 0
        && !m_thumbnailImage->rgba.empty()) {
      loaded = m_thumbnail->setSourceRaw(
          renderer, m_thumbnailImage->rgba.data(), m_thumbnailImage->rgba.size(), m_thumbnailImage->width,
          m_thumbnailImage->height, m_thumbnailImage->width * 4, PixmapFormat::RGBA, true
      );
    }
    m_thumbnail->setVisible(loaded);
  }
  applyVisualState();
  markLayoutDirty();
}

void WindowSwitcherTile::setPointerHovered(bool hovered) {
  if (m_pointerHovered == hovered) {
    return;
  }
  m_pointerHovered = hovered;
  applyVisualState();

  if (m_onInvalidate) {
    m_onInvalidate();
  }
}

bool WindowSwitcherTile::refreshIcon(Renderer& renderer) {
  if (!m_showAppIcon) {
    m_icon->setVisible(false);
    m_fallbackGlyph->setVisible(false);
    return false;
  }
  const bool hasRawPixels =
      m_iconPixels != nullptr && m_iconPixels->width > 0 && m_iconPixels->height > 0 && !m_iconPixels->rgba.empty();
  if (!m_hasEntry || (!hasRawPixels && m_iconPath.empty())) {
    m_icon->setVisible(false);
    m_fallbackGlyph->setVisible(true);
    return false;
  }
  m_icon->setAppIconColorization(m_appIconColorizeTint);
  bool ready = false;
  if (hasRawPixels) {
    const bool alreadyUploaded = m_icon->hasImage()
        && m_uploadedIconPixels != nullptr
        && (m_uploadedIconPixels == m_iconPixels || m_uploadedIconPixels->serial == m_iconPixels->serial);
    if (alreadyUploaded) {
      ready = true;
    } else {
      ready = m_icon->setSourceRaw(
          renderer, m_iconPixels->rgba.data(), m_iconPixels->rgba.size(), m_iconPixels->width, m_iconPixels->height, 0,
          PixmapFormat::RGBA, true
      );
      m_uploadedIconPixels = ready ? m_iconPixels : nullptr;
    }
  } else {
    m_uploadedIconPixels.reset();
    ready = m_icon->setSourceFile(renderer, m_iconPath, {.targetSize = m_iconTargetSize, .mipmap = true});
  }
  m_icon->setVisible(ready);
  m_fallbackGlyph->setVisible(!ready);
  return ready;
}

void WindowSwitcherTile::applyVisualState() {
  // The selected tile is the keyboard cursor: a click activates the window.
  m_frame->setFill(colorSpecFromRole(ColorRole::Surface));
  if (m_selected || m_pointerHovered) {
    m_frame->setBorder(itemStateBorder(false, m_selected, m_pointerHovered), Style::emphasizedBorderWidth);
  } else {
    m_frame->setBorder(
        scaleAlpha(colorSpecFromRole(ColorRole::OutlineVariant), Style::disabledOutlineAlpha), Style::borderWidth
    );
  }
  m_previewHost->setFill(m_integratedCaption ? clearColorSpec() : colorSpecFromRole(ColorRole::SurfaceContainer));
  if (m_toneOverlay != nullptr) {
    const float tone = m_depth == WindowSwitcherTileDepth::Far
        ? kFarToneAlpha
        : (m_depth == WindowSwitcherTileDepth::Near ? kNearToneAlpha : 0.0F);
    m_toneOverlay->setFill(scaleAlpha(colorSpecFromRole(ColorRole::Scrim), tone));
  }
  if (m_captionBadge != nullptr) {
    m_captionBadge->setVisible(m_captionVisible && m_showCaption);
  }
  if (m_shadow != nullptr) {
    m_shadow->setVisible(m_selected && m_shadowConfigured);
  }
  const bool showClose = m_pointerHovered && m_showPreview;
  m_close->setVisible(showClose);
  m_close->setEnabled(showClose);
}

void WindowSwitcherTile::layoutContent(Renderer& renderer) {
  const float contentScale = m_showPreview ? m_contentScale : m_cardWidth / Style::windowSwitcherIconCardSize;
  const float outerPad = Style::spaceXs * contentScale;
  const float innerW = std::max(0.0F, m_cardWidth - outerPad * 2.0F);
  const float captionH = m_captionVisible && m_showCaption
      ? std::min(Style::windowSwitcherCaptionHeight * contentScale, m_cardHeight)
      : 0.0F;
  const float captionGap = captionH > 0.0F && !m_integratedCaption ? Style::spaceMd * contentScale : 0.0F;
  const float previewFrameH = std::max(0.0F, m_cardHeight - captionGap - captionH);
  const float frameH = m_integratedCaption ? m_cardHeight : previewFrameH;
  const float previewH = std::max(0.0F, previewFrameH - outerPad * 2.0F);

  if (m_shadow != nullptr) {
    m_shadow->setPosition(m_shadowStyle.shadowCutoutOffsetX, m_shadowStyle.shadowCutoutOffsetY);
    m_shadow->setFrameSize(m_cardWidth, frameH);
  }
  m_frame->setPosition(0.0F, 0.0F);
  m_frame->setFrameSize(m_cardWidth, frameH);
  m_previewHost->setPosition(outerPad, outerPad);
  m_previewHost->setFrameSize(innerW, previewH);
  m_thumbnail->setPosition(0.0F, 0.0F);
  m_thumbnail->setSize(innerW, previewH);
  m_toneOverlay->setPosition(0.0F, 0.0F);
  m_toneOverlay->setFrameSize(innerW, previewH);
  const float indicatorWidth = Style::spaceMd * contentScale;
  const float indicatorHeight = Style::borderWidth * 3.0F * contentScale;
  m_minimizeIndicator->setFrameSize(indicatorWidth, indicatorHeight);
  m_minimizeIndicator->setPosition(
      std::round((innerW - indicatorWidth) * 0.5F),
      std::round(std::max(0.0F, previewH - indicatorHeight - Style::spaceSm * contentScale))
  );

  const bool previewOverlay = m_showPreview && (m_thumbnail->visible() || m_thumbnailPending);
  const float iconScale = !m_showPreview
      ? Style::windowSwitcherIconScale
      : (previewOverlay ? Style::windowSwitcherPreviewIconScale : Style::windowSwitcherFallbackIconScale);

  // Grid previews have equal areas but different shapes. Use the nominal
  // square placeholder size so icons do not shrink with a window's short edge.
  const float iconReferenceSize = m_integratedCaption ? (Style::windowSwitcherCompactCardWidth - Style::spaceXs * 2.0F)
          / std::sqrt(Style::windowSwitcherPreviewAspect)
          * contentScale
                                                      : std::min(innerW, previewH);
  const float iconSize = iconReferenceSize * iconScale;
  const int targetSize = std::max(
      static_cast<int>(std::round(Style::baseGlyphSize * contentScale)), static_cast<int>(std::round(iconSize))
  );
  if (m_showAppIcon && targetSize != m_iconTargetSize) {
    m_iconTargetSize = targetSize;
    refreshIcon(renderer);
  } else if (m_showAppIcon && m_hasEntry && (!m_iconPath.empty() || m_iconPixels != nullptr)) {
    refreshIcon(renderer);
  } else if (!m_showAppIcon) {
    m_icon->setVisible(false);
    m_fallbackGlyph->setVisible(false);
  }
  const float overlayInset = Style::spaceSm * contentScale;
  float iconX = (innerW - iconSize) * 0.5F;
  if (previewOverlay && m_iconPlacement == WindowSwitcherHorizontalPlacement::Left) {
    iconX = overlayInset;
  } else if (previewOverlay && m_iconPlacement == WindowSwitcherHorizontalPlacement::Right) {
    iconX = innerW - iconSize - overlayInset;
  }
  const float iconY = previewOverlay ? previewH - iconSize - overlayInset : (previewH - iconSize) * 0.5F;
  m_icon->setSize(iconSize, iconSize);
  m_icon->setPosition(std::round(iconX), std::round(iconY));
  m_fallbackGlyph->setGlyphSize(iconSize);
  m_fallbackGlyph->measure(renderer);
  m_fallbackGlyph->setPosition(
      std::round(iconX + (iconSize - m_fallbackGlyph->width()) * 0.5F),
      std::round(iconY + (iconSize - m_fallbackGlyph->height()) * 0.5F)
  );

  const float closeSize = (Style::controlHeightSm - Style::spaceSm) * contentScale;
  const float closeInset = Style::spaceXs * contentScale;
  const float closeX =
      m_closePlacement == WindowSwitcherHorizontalPlacement::Left ? closeInset : innerW - closeSize - closeInset;
  m_close->setPosition(std::round(closeX), std::round(closeInset));
  m_close->setSize(closeSize, closeSize);

  if (m_captionBadge != nullptr && m_captionVisible && m_showCaption) {
    const float captionPad = Style::spaceLg * contentScale;
    const float captionMargin = m_wideCaption ? 0.0F : Style::spaceLg * contentScale;
    const float maxCaptionW = std::max(0.0F, m_cardWidth - captionMargin * 2.0F);
    m_title->setMaxWidth(std::max(0.0F, maxCaptionW - captionPad * 2.0F));
    m_subtitle->setMaxWidth(std::max(0.0F, maxCaptionW - captionPad * 2.0F));
    m_title->measure(renderer);
    m_subtitle->measure(renderer);
    const float contentCaptionW = std::max(m_title->width(), m_subtitle->width()) + captionPad * 2.0F;
    const float captionW = m_wideCaption ? maxCaptionW : std::min(maxCaptionW, contentCaptionW);
    const float captionX = (m_cardWidth - captionW) * 0.5F;
    const float captionY = previewFrameH + captionGap;
    m_captionBadge->setPosition(captionX, captionY);
    m_captionBadge->setFrameSize(captionW, captionH);
    m_caption->setPosition(captionPad, 0.0F);
    m_caption->setFrameSize(std::max(0.0F, captionW - captionPad * 2.0F), captionH);
  }
}

void WindowSwitcherTile::doLayout(Renderer& renderer) {
  layoutContent(renderer);
  InputArea::doLayout(renderer);
}
