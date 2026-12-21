#include "shell/auth/auth_prompt_header.h"

#include "render/core/renderer.h"
#include "shell/panel/panel_manager.h"
#include "ui/builders.h"
#include "ui/controls/box.h"
#include "ui/controls/flex.h"
#include "ui/controls/glyph.h"
#include "ui/controls/image.h"
#include "ui/controls/label.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <cmath>

namespace {

  using auth_prompt::BadgeState;

  // A ring in the card's colour around the emblem, so it stands out of the badge.
  constexpr float kEmblemRing = 2.0F;

  ColorRole badgeFill(BadgeState state) {
    switch (state) {
    case BadgeState::Waiting:
      return ColorRole::Primary;
    case BadgeState::Error:
      return ColorRole::ErrorContainer;
    case BadgeState::Neutral:
      break;
    }
    return ColorRole::PrimaryContainer;
  }

  ColorRole badgeInk(BadgeState state) {
    switch (state) {
    case BadgeState::Waiting:
      return ColorRole::OnPrimary;
    case BadgeState::Error:
      return ColorRole::OnErrorContainer;
    case BadgeState::Neutral:
      break;
    }
    return ColorRole::OnPrimaryContainer;
  }

} // namespace

std::unique_ptr<Flex> AuthPromptHeader::create(float scale) {
  m_scale = scale;
  const float badgeSize = auth_prompt::kBadgeSize * scale;
  const float emblemSize = auth_prompt::kEmblemSize * scale;
  const float ringSize = emblemSize + 2.0F * kEmblemRing * scale;

  auto badgeContainer = ui::node(
      {.out = &m_badgeContainer, .width = badgeSize, .height = badgeSize},
      ui::box({
          .out = &m_badge,
          .fill = colorSpecFromRole(badgeFill(m_state)),
          .radius = badgeSize * 0.5F,
          .width = badgeSize,
          .height = badgeSize,
      }),
      ui::glyph({
          .out = &m_glyph,
          .glyph = m_glyphName,
          .glyphSize = badgeSize * auth_prompt::kBadgeGlyphRatio,
          .color = colorSpecFromRole(badgeInk(m_state)),
      }),
      ui::box({
          .out = &m_emblemRing,
          .fill = colorSpecFromRole(ColorRole::Surface),
          .radius = ringSize * 0.5F,
          .width = ringSize,
          .height = ringSize,
          .visible = false,
      }),
      ui::image({
          .out = &m_emblem,
          .fit = ImageFit::Contain,
          .width = emblemSize,
          .height = emblemSize,
          .visible = false,
          .configure = [this](Image& image) {
            image.setAsyncReadyCallback([this, &image] {
              // An icon that can't be decoded leaves the badge alone.
              if (image.loadState() == ImageLoadState::Failed) {
                showEmblem(false);
              }
              PanelManager::instance().requestLayout();
            });
          },
      })
  );

  auto header = ui::column(
      {.align = FlexAlign::Stretch, .gap = Style::spaceXs * scale},
      ui::row(
          {
              .align = FlexAlign::Center,
              .justify = FlexJustify::Center,
              .paddingV = Style::spaceSm * scale,
              .fillWidth = true,
          },
          std::move(badgeContainer)
      ),
      ui::label({
          .out = &m_title,
          .fontSize = Style::fontSizeTitle * scale,
          .fontWeight = FontWeight::Bold,
          .color = colorSpecFromRole(ColorRole::OnSurface),
          .maxLines = 2,
          .textAlign = TextAlign::Center,
      }),
      ui::label({
          .out = &m_details,
          .fontSize = Style::fontSizeBody * scale,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          .maxLines = 6,
          .textAlign = TextAlign::Center,
          .visible = false,
      }),
      ui::label({
          .out = &m_status,
          .fontSize = Style::fontSizeBody * scale,
          .fontWeight = FontWeight::Medium,
          .color = colorSpecFromRole(ColorRole::Primary),
          .maxLines = 3,
          .textAlign = TextAlign::Center,
          .visible = false,
      })
  );
  return header;
}

void AuthPromptHeader::reset() {
  m_badgeContainer = nullptr;
  m_badge = nullptr;
  m_glyph = nullptr;
  m_emblemRing = nullptr;
  m_emblem = nullptr;
  m_title = nullptr;
  m_details = nullptr;
  m_status = nullptr;
  m_glyphName = "shield-lock";
  m_state = auth_prompt::BadgeState::Neutral;
}

bool AuthPromptHeader::ready() const noexcept {
  return m_badgeContainer != nullptr
      && m_badge != nullptr
      && m_glyph != nullptr
      && m_emblemRing != nullptr
      && m_emblem != nullptr
      && m_title != nullptr
      && m_details != nullptr
      && m_status != nullptr;
}

void AuthPromptHeader::setGlyph(std::string_view glyph) {
  if (m_glyphName == glyph) {
    return;
  }
  m_glyphName = std::string(glyph);
  applyBadge();
}

void AuthPromptHeader::setState(auth_prompt::BadgeState state) {
  if (m_state == state) {
    return;
  }
  m_state = state;
  applyBadge();
}

void AuthPromptHeader::applyBadge() {
  if (m_badge == nullptr || m_glyph == nullptr) {
    return;
  }
  m_badge->setFill(colorSpecFromRole(badgeFill(m_state)));
  // An error says so in the badge too; the glyph comes back with the next answer.
  m_glyph->setGlyph(m_state == BadgeState::Error ? "alert-circle" : m_glyphName);
  m_glyph->setColor(colorSpecFromRole(badgeInk(m_state)));
  PanelManager::instance().requestLayout();
}

void AuthPromptHeader::setTitle(const std::string& title) {
  if (m_title != nullptr) {
    m_title->setText(title);
  }
}

void AuthPromptHeader::setDetails(const std::string& details) {
  if (m_details != nullptr) {
    m_details->setText(details);
    m_details->setVisible(!details.empty());
  }
}

void AuthPromptHeader::setStatus(const std::string& status, bool isError) {
  if (m_status != nullptr) {
    m_status->setText(status);
    m_status->setVisible(!status.empty());
    m_status->setColor(colorSpecFromRole(isError ? ColorRole::Error : ColorRole::Primary));
  }
}

void AuthPromptHeader::setEmblem(Renderer& renderer, const std::string& path) {
  if (m_emblem == nullptr) {
    return;
  }
  const float emblemSize = auth_prompt::kEmblemSize * m_scale;
  m_emblem->setSize(emblemSize, emblemSize);
  m_emblem->setSourceFile(renderer, path, {.targetSize = static_cast<int>(std::round(emblemSize)), .mipmap = true});
  showEmblem(m_emblem->loadState() != ImageLoadState::Failed);
}

void AuthPromptHeader::clearEmblem(Renderer& renderer) {
  if (m_emblem != nullptr) {
    m_emblem->clear(renderer);
  }
  showEmblem(false);
}

void AuthPromptHeader::showEmblem(bool shown) {
  if (m_emblem != nullptr) {
    m_emblem->setVisible(shown);
  }
  if (m_emblemRing != nullptr) {
    m_emblemRing->setVisible(shown);
  }
}

void AuthPromptHeader::layoutOverlay() {
  if (!ready()) {
    return;
  }
  const float badgeSize = m_badgeContainer->width();
  m_badge->setSize(badgeSize, badgeSize);
  m_badge->setPosition(0.0F, 0.0F);
  m_glyph->setPosition(
      std::round((badgeSize - m_glyph->width()) * 0.5F), std::round((badgeSize - m_glyph->height()) * 0.5F)
  );
  // The emblem's centre on the badge's circle, at its lower right.
  const float ringSize = m_emblemRing->width();
  const float corner = std::round(badgeSize * 0.5F * (1.0F + std::sqrt(0.5F)) - ringSize * 0.5F);
  m_emblemRing->setPosition(corner, corner);
  const float inset = std::round((ringSize - m_emblem->width()) * 0.5F);
  m_emblem->setPosition(corner + inset, corner + inset);
}
