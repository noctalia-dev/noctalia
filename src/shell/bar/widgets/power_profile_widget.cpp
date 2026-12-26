#include "shell/bar/widgets/power_profile_widget.h"

#include "dbus/power/power_profiles_service.h"
#include "render/scene/input_area.h"
#include "render/scene/node.h"
#include "ui/builders.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <memory>

PowerProfileWidget::PowerProfileWidget(PowerProfilesService* powerProfiles, Options options)
    : m_powerProfiles(powerProfiles), m_options(std::move(options)) {}

void PowerProfileWidget::create() {
  auto area = ui::inputArea({});
  m_area = area.get();

  area->addChild(
      ui::glyph({
          .out = &m_glyph,
          .glyph = "balanced",
          .glyphSize = Style::baseGlyphSize * m_contentScale,
          .color = widgetIconColorOr(colorSpecFromRole(ColorRole::OnSurface)),
      })
  );

  m_glyph->setVisible(m_options.showGlyph);
  area->addChild(
      ui::label(
          {.out = &m_label,
           .fontSize = Style::fontSizeBody * fontScale(),
           .fontWeight = labelFontWeight(),
           .fontFamily = labelFontFamily(),
           .color = widgetForegroundOr(colorSpecFromRole(ColorRole::OnSurface)),
           .maxWidth = 180.0F * m_contentScale,
           .ellipsize = TextEllipsize::End,
           .visible = m_options.showLabel}
      )
  );
  setRoot(std::move(area));
}

void PowerProfileWidget::doLayout(Renderer& renderer, float containerWidth, float containerHeight) {
  auto* rootNode = root();
  if (m_glyph == nullptr || rootNode == nullptr) {
    return;
  }
  syncState(renderer);

  m_glyph->setGlyphSize(Style::baseGlyphSize * m_contentScale);
  m_glyph->setColor(
      m_available ? widgetIconColorOr(colorSpecFromRole(ColorRole::OnSurface))
                  : colorSpecFromRole(ColorRole::OnSurfaceVariant)
  );
  m_glyph->measure(renderer);
  const bool vertical = containerHeight > containerWidth;
  if (m_options.showLabel) {
    m_label->setMaxWidth(vertical ? containerWidth : 180.0F * m_contentScale);
    m_label->measure(renderer);
  }
  layoutGlyphValue({.glyph = m_glyph, .value = m_label, .vertical = vertical, .horizontalGap = Style::spaceXs});
}

void PowerProfileWidget::doUpdate(Renderer& renderer) { syncState(renderer); }

void PowerProfileWidget::syncState(Renderer& renderer) {
  if (m_glyph == nullptr || m_area == nullptr) {
    return;
  }

  const std::string profile = m_powerProfiles != nullptr ? m_powerProfiles->activeProfile() : std::string{};
  const bool available = m_powerProfiles != nullptr && (!profile.empty() || !m_powerProfiles->profiles().empty());

  const auto revision = m_powerProfiles ? m_powerProfiles->revision() : 0;
  if (profile == m_lastProfile && available == m_available && revision == m_revision) {
    return;
  }

  m_available = available;
  m_lastProfile = profile;

  m_revision = revision;
  if (m_powerProfiles && available) {
    const auto view = m_powerProfiles->presentation(profile);
    m_glyph->setGlyph(view.icon);
    m_area->setTooltip(view.description.empty() ? view.label : view.label + "\n" + view.description);
    if (m_options.showLabel) {
      m_label->setText(view.format(m_options.format, profile, m_powerProfiles->state().backend));
    }
  } else {
    m_area->clearTooltip();
    m_glyph->setGlyph("balanced");
    m_label->setText("");
  }
  m_glyph->setColor(
      m_available ? widgetIconColorOr(colorSpecFromRole(ColorRole::OnSurface))
                  : colorSpecFromRole(ColorRole::OnSurfaceVariant)
  );
  m_glyph->measure(renderer);
  m_area->setEnabled(m_available);
  if (auto* rootNode = root(); rootNode != nullptr) {
    rootNode->setOpacity(m_available ? 1.0F : 0.55F);
  }
  requestRedraw();
}
