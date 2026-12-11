#include "shell/bar/widgets/battery_widget.h"

#include "dbus/upower/upower_service.h"
#include "i18n/i18n.h"
#include "render/scene/input_area.h"
#include "time/time_format.h"
#include "ui/builders.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <optional>
#include <sstream>
#include <string>
#include <utility>

namespace {

  // Upright body for vertical bars; horizontal bars use a slightly larger body so a Caption-size number stays legible.
  constexpr float kGraphicBodyWidth = 22.0F;
  constexpr float kGraphicBodyHeight = 14.0F;
  constexpr float kGraphicHorizontalBodyWidth = 25.0F;
  constexpr float kGraphicHorizontalBodyHeight = 15.0F;
  constexpr float kGraphicTerminalWidth = 2.5F;
  constexpr float kGraphicTerminalHeight = 7.0F;
  constexpr float kGraphicCornerRadius = 4.0F;

  // The bar updates once a minute unless a widget renders seconds, so a shorter
  // interval would never be honoured. The second of slack keeps an update that
  // lands just short of a full minute from pushing the refresh out to two.
  constexpr auto kTooltipForceRefreshInterval = std::chrono::seconds(59);

  const char* batteryStateGlyph(BatteryState state, bool powerSupply) {
    if (state == BatteryState::Charging) {
      return "bolt-filled";
    }
    if (state == BatteryState::PendingCharge || (state == BatteryState::FullyCharged && powerSupply)) {
      return "plug-filled";
    }
    return nullptr;
  }

  std::string formatCompactDuration(std::int64_t seconds) {
    const auto hours = seconds / 3600;
    const auto minutes = (seconds % 3600) / 60;
    std::string hourText = i18n::tr("time.units.hour-compact", "count", hours);
    std::string minuteText = i18n::tr("time.units.minute-compact", "count", minutes);
    if (hours > 0 && minutes > 0) {
      return i18n::tr("time.duration.two-parts", "first", hourText, "second", minuteText);
    }
    if (hours > 0) {
      return hourText;
    }
    if (minutes > 0) {
      return minuteText;
    }
    return i18n::tr("time.duration.less-than-minute");
  }

  // The graphic body has room for about four narrow characters, so durations of an hour or more use a clock-style
  // "2:54" instead of "2h 54m"; shorter ones keep the compact "53m" form.
  std::string formatGraphicDuration(std::int64_t seconds) {
    if (seconds < 3600) {
      return formatCompactDuration(seconds);
    }
    return std::format("{}:{:02}", seconds / 3600, (seconds % 3600) / 60);
  }

} // namespace

BatteryWidget::BatteryWidget(UPowerService* upower, Options options)
    : m_upower(upower), m_deviceSelector(std::move(options.deviceSelector)),
      m_warningThreshold(options.warningThreshold), m_warningColor(options.warningColor),
      m_displayMode(options.displayMode), m_labelContent(options.labelContent), m_showLabel(options.showLabel),
      m_hideWhenPlugged(options.hideWhenPlugged), m_hideWhenFull(options.hideWhenFull),
      m_glyphPosition(options.glyphPosition) {
  // Peek only exists for the glyph + label layout; graphic and label-only modes have no separate glyph.
  setPeek(options.peek && options.displayMode == BatteryDisplayMode::Glyph, options.peekDelayMs);
}

// Vertical bars are too narrow for time or rate text, so they always show the bare percentage; the
// tooltip carries the full detail. Time and rate are only known while the battery is actively charging
// or discharging, and the percentage stands in whenever the selected content has no value to show.
std::string BatteryWidget::buildLabelText(int pct, const UPowerState& state) const {
  if (m_isVertical) {
    return std::to_string(pct);
  }

  switch (m_labelContent) {
  case BatteryLabelContent::Time: {
    const bool graphic = m_displayMode == BatteryDisplayMode::Graphic;
    if (state.state == BatteryState::Discharging && state.timeToEmpty > 0) {
      return graphic ? formatGraphicDuration(state.timeToEmpty) : formatCompactDuration(state.timeToEmpty);
    }
    if (state.state == BatteryState::Charging && state.timeToFull > 0) {
      return graphic ? formatGraphicDuration(state.timeToFull) : formatCompactDuration(state.timeToFull);
    }
    break;
  }
  case BatteryLabelContent::Rate:
    if (state.energyRate > 0.0) {
      if (m_displayMode == BatteryDisplayMode::Graphic) {
        return state.energyRate < 1.0 ? "<1W" : std::format("{:.0F}W", state.energyRate);
      }
      return std::format("{:.1F} W", state.energyRate);
    }
    break;
  case BatteryLabelContent::Percent:
    break;
  }
  return m_displayMode == BatteryDisplayMode::Graphic ? std::to_string(pct) : std::format("{}%", pct);
}

void BatteryWidget::create() {
  auto container = ui::inputArea({});
  setRoot(std::move(container));

  if (m_displayMode == BatteryDisplayMode::Graphic) {
    createGraphicMode();
  } else if (m_displayMode == BatteryDisplayMode::Glyph) {
    createGlyphMode();
  } else {
    createLabelOnlyMode();
  }
}

void BatteryWidget::createGraphicMode() {
  auto* container = static_cast<InputArea*>(root());

  container->addChild(
      ui::box({
          .out = &m_bodyBg,
      })
  );

  // The fill is a body-shaped box clipped to the charge level, so both ends follow the body's rounded corners.
  auto fillClip = ui::box({.out = &m_fillClip});
  m_fillClip->clearFill();
  m_fillClip->setClipChildren(true);
  m_fillClip->addChild(ui::box({.out = &m_fillRect}));
  container->addChild(std::move(fillClip));

  container->addChild(
      ui::box({
          .out = &m_terminalNub,
      })
  );

  if (m_showLabel) {
    container->addChild(
        ui::label({
            .out = &m_overlayLabel,
            .fontWeight = labelFontWeight(),
            .fontFamily = labelFontFamily(),
            .color = widgetForegroundOr(colorSpecFromRole(ColorRole::OnSurface)),
            .textAlign = TextAlign::Center,
        })
    );
  }

  container->addChild(
      ui::glyph({
          .out = &m_overlayGlyph,
          .color = widgetForegroundOr(colorSpecFromRole(ColorRole::OnSurface)),
          .visible = false,
      })
  );

  syncPalette();
  m_paletteConn = paletteChanged().connect([this] {
    syncPalette();
    requestRedraw();
  });
}

void BatteryWidget::createGlyphMode() {
  auto* container = static_cast<InputArea*>(root());

  container->addChild(
      ui::glyph({
          .out = &m_glyph,
          .glyph = "battery-4",
          .glyphSize = Style::baseGlyphSize * m_contentScale,
          .color = widgetIconColorOr(colorSpecFromRole(ColorRole::OnSurface)),
      })
  );

  container->addChild(
      ui::label({
          .out = &m_label,
          .fontSize = Style::fontSizeBody * fontScale(),
          .fontWeight = labelFontWeight(),
          .fontFamily = labelFontFamily(),
          .visible = m_showLabel,
      })
  );
}

void BatteryWidget::createLabelOnlyMode() {
  auto* container = static_cast<InputArea*>(root());

  container->addChild(
      ui::label({
          .out = &m_label,
          .fontSize = Style::fontSizeBody * fontScale(),
          .fontWeight = labelFontWeight(),
          .fontFamily = labelFontFamily(),
          .visible = m_showLabel,
      })
  );
}

void BatteryWidget::doLayout(Renderer& renderer, float containerWidth, float containerHeight) {
  auto* rootNode = root();
  if (rootNode == nullptr) {
    return;
  }
  m_isVertical = containerHeight > containerWidth;
  syncState(renderer);

  if (m_displayMode == BatteryDisplayMode::Graphic) {
    layoutGraphicMode(renderer);
  } else if (m_displayMode == BatteryDisplayMode::Glyph) {
    layoutGlyphMode(renderer, containerWidth, containerHeight);
  } else {
    layoutLabelOnlyMode(renderer, containerWidth, containerHeight);
  }
}

void BatteryWidget::layoutGraphicMode(Renderer& renderer) {
  auto* rootNode = root();
  if (m_bodyBg == nullptr || m_fillRect == nullptr || m_terminalNub == nullptr || rootNode == nullptr) {
    return;
  }

  const float scale = (Style::fontSizeBody / 14.0F) * m_contentScale;
  const float bodyW = std::round((m_isVertical ? kGraphicBodyWidth : kGraphicHorizontalBodyWidth) * scale);
  const float bodyH = std::round((m_isVertical ? kGraphicBodyHeight : kGraphicHorizontalBodyHeight) * scale);
  const float termW = std::round(kGraphicTerminalWidth * scale);
  const float termH = std::round(kGraphicTerminalHeight * scale);
  const float cornerR = std::round(kGraphicCornerRadius * scale);
  const float labelPadding = std::round(Style::spaceXs * 0.5F * m_contentScale);
  const float stateGap = std::round(Style::spaceXs * 0.5F * m_contentScale);
  const bool showLabel = m_overlayLabel != nullptr && m_overlayLabel->visible();
  const bool showStateGlyph = m_overlayGlyph != nullptr && m_overlayGlyph->visible();

  // Labels use a small, heavy face. Horizontal bars keep the body at its unlabelled size, so the label shrinks to fit
  // it instead; vertical bars are too narrow for that and size the body to a two-digit reference so it keeps one width
  // between 5% and 99%.
  float labelW = 0.0F;
  if (showLabel) {
    float fontSize = (m_isVertical ? Style::fontSizeMini : Style::fontSizeCaption) * fontScale();
    const FontWeight fontWeight = std::max(labelFontWeight(), FontWeight::SemiBold);
    m_overlayLabel->setFontWeight(fontWeight);
    m_overlayLabel->setMinWidth(0.0F);
    m_overlayLabel->setFontSize(fontSize);
    m_overlayLabel->measure(renderer);
    const float available = bodyW - 2.0F * labelPadding;
    if (!m_isVertical && m_overlayLabel->width() > available) {
      fontSize *= available / m_overlayLabel->width();
      m_overlayLabel->setFontSize(fontSize);
      m_overlayLabel->measure(renderer);
    }
    labelW = m_overlayLabel->width();
    if (m_isVertical) {
      labelW = std::max(labelW, std::ceil(renderer.measureText("00", fontSize, m_overlayLabel->font()).width));
    }
  }
  if (showStateGlyph) {
    m_overlayGlyph->setGlyphSize(Style::fontSizeCaption * m_contentScale);
    m_overlayGlyph->measure(renderer);
  }

  const float actualLabelW = showLabel ? m_overlayLabel->width() : 0.0F;
  const float labelH = showLabel ? m_overlayLabel->height() : 0.0F;
  const float stateW = showStateGlyph ? m_overlayGlyph->width() : 0.0F;
  const float stateH = showStateGlyph ? m_overlayGlyph->height() : 0.0F;
  const float bandPadding = showLabel ? labelPadding : 0.0F;
  const float batteryW = m_isVertical ? std::max(bodyH, labelW + 2.0F * bandPadding) : bodyW;
  const float batteryH = m_isVertical ? std::max({bodyW, std::round(batteryW * 1.3F), labelH + bandPadding}) : bodyH;
  const float rootW =
      m_isVertical ? std::max(batteryW, stateW) : batteryW + termW + (showStateGlyph ? stateGap + stateW : 0.0F);
  const float rootH =
      m_isVertical ? batteryH + termW + (showStateGlyph ? stateGap + stateH : 0.0F) : std::max(batteryH, stateH);
  const float bodyX = m_isVertical ? std::round((rootW - batteryW) * 0.5F) : 0.0F;
  const float bodyY = m_isVertical ? termW : std::round((rootH - batteryH) * 0.5F);

  m_bodyBg->setRadius(cornerR);
  m_bodyBg->setPosition(bodyX, bodyY);
  m_bodyBg->setSize(batteryW, batteryH);

  // Square where the nub meets the body so it seats flush; only the outer corners round.
  const float nubR = cornerR * 0.5F;
  if (m_isVertical) {
    m_terminalNub->setRadii(Radii{nubR, nubR, 0.0F, 0.0F});
    m_terminalNub->setPosition(bodyX + std::round((batteryW - termH) * 0.5F), 0.0F);
    m_terminalNub->setSize(termH, termW);
  } else {
    m_terminalNub->setRadii(Radii{0.0F, nubR, nubR, 0.0F});
    m_terminalNub->setPosition(batteryW, bodyY + std::round((batteryH - termH) * 0.5F));
    m_terminalNub->setSize(termW, termH);
  }

  m_fillRect->setRadius(cornerR);
  m_fillRect->setSize(batteryW, batteryH);
  updateFillGeometry();

  if (showLabel) {
    m_overlayLabel->setPosition(bodyX + (batteryW - actualLabelW) * 0.5F, bodyY + (batteryH - labelH) * 0.5F);
  }
  if (showStateGlyph) {
    if (m_isVertical) {
      m_overlayGlyph->setPosition((rootW - stateW) * 0.5F, termW + batteryH + stateGap);
    } else {
      m_overlayGlyph->setPosition(batteryW + termW + stateGap, (rootH - stateH) * 0.5F);
    }
  }

  rootNode->setSize(rootW, rootH);
}

void BatteryWidget::layoutGlyphMode(Renderer& renderer, float /*containerWidth*/, float /*containerHeight*/) {
  auto* rootNode = root();
  if (m_glyph == nullptr || rootNode == nullptr) {
    return;
  }

  m_glyph->measure(renderer);

  const bool showLabel = m_label != nullptr && m_showLabel;
  if (showLabel) {
    m_label->measure(renderer);
  }
  layoutGlyphValue({
      .glyph = m_glyph,
      .value = showLabel ? m_label : nullptr,
      .glyphPosition = m_glyphPosition,
      .vertical = m_isVertical,
      .horizontalGap = Style::spaceXs,
  });
}

void BatteryWidget::layoutLabelOnlyMode(Renderer& renderer, float /*containerWidth*/, float /*containerHeight*/) {
  auto* rootNode = root();
  if (m_label == nullptr || rootNode == nullptr) {
    return;
  }

  m_label->setFontSize((m_isVertical ? Style::fontSizeCaption : Style::fontSizeBody) * fontScale());
  m_label->measure(renderer);
  rootNode->setSize(m_label->width(), m_label->height());
}

void BatteryWidget::updateFillGeometry() {
  if (m_fillClip == nullptr || m_fillRect == nullptr || m_bodyBg == nullptr) {
    return;
  }

  const float fraction = std::clamp(m_animatedPct / 100.0F, 0.0F, 1.0F);
  const float bodyW = m_bodyBg->width();
  const float bodyH = m_bodyBg->height();

  if (m_isVertical) {
    const float fillH = bodyH * fraction;
    m_fillClip->setPosition(m_bodyBg->x(), m_bodyBg->y() + bodyH - fillH);
    m_fillClip->setSize(bodyW, fillH);
    m_fillRect->setPosition(0.0F, fillH - bodyH);
  } else {
    m_fillClip->setPosition(m_bodyBg->x(), m_bodyBg->y());
    m_fillClip->setSize(bodyW * fraction, bodyH);
    m_fillRect->setPosition(0.0F, 0.0F);
  }
}

void BatteryWidget::syncPalette() {
  const ColorSpec normalFg = widgetForegroundOr(colorSpecFromRole(ColorRole::OnSurface));
  const bool isWarning = m_warningThreshold > 0
      && m_lastPct >= 0.0
      && std::round(m_lastPct) <= m_warningThreshold
      && !batteryStatePlugged(m_lastState, m_lastPowerSupply).value_or(false);
  const ColorSpec foreground = isWarning ? m_warningColor : normalFg;
  // A full battery lights the nub too, so 100% reads distinct from 99%.
  const bool full = std::round(m_lastPct) >= 100.0;

  if (m_showLabel) {
    // Same light-on-dark body as the unlabelled battery, so it matches neighbouring glyphs. The track stays opaque and
    // light enough that surface-colored text reads on both sides of the moving fill boundary.
    const Color fg = resolveColorSpec(foreground);
    const Color track = lerpColor(fg, colorForRole(ColorRole::Surface), 0.35F);
    m_bodyBg->setFill(track);
    m_fillRect->setFill(foreground);
    m_terminalNub->setFill(full ? fg : track);
    m_overlayLabel->setColor(colorSpecFromRole(ColorRole::Surface));
  } else {
    m_bodyBg->setFill(scaleAlpha(foreground, 0.3F));
    m_fillRect->setFill(foreground);
    m_terminalNub->setFill(full ? foreground : scaleAlpha(foreground, 0.3F));
  }
  m_overlayGlyph->setColor(foreground);
}

void BatteryWidget::doUpdate(Renderer& renderer) { syncState(renderer); }

void BatteryWidget::onFrameTick(float /*deltaMs*/) { requestRedraw(); }

bool BatteryWidget::needsFrameTick() const { return m_displayMode == BatteryDisplayMode::Graphic && m_fillAnim != 0; }

void BatteryWidget::syncState(Renderer& renderer) {
  if (m_upower == nullptr) {
    return;
  }

  const auto s = m_upower->stateForDevice(m_deviceSelector);

  const auto now = std::chrono::steady_clock::now();
  const bool forceTimeRefresh = (m_lastTooltipRefreshTime == std::chrono::steady_clock::time_point{})
      || (now - m_lastTooltipRefreshTime >= kTooltipForceRefreshInterval);

  if (s.percentage == m_lastPct
      && s.state == m_lastState
      && s.isPresent == m_lastPresent
      && s.powerSupply == m_lastPowerSupply
      && s.energyRate == m_lastEnergyRate
      && s.timeToEmpty == m_lastTimeToEmpty
      && m_isVertical == m_lastVertical
      && !forceTimeRefresh) {
    return;
  }

  m_lastPct = s.percentage;
  m_lastState = s.state;
  m_lastPresent = s.isPresent;
  m_lastPowerSupply = s.powerSupply;
  m_lastEnergyRate = s.energyRate;
  m_lastTimeToEmpty = s.timeToEmpty;
  m_lastVertical = m_isVertical;
  m_lastTooltipRefreshTime = now;

  const bool isPluggedIn = batteryStatePlugged(s.state, s.powerSupply).value_or(false);

  const bool hasVisibleContent = m_displayMode != BatteryDisplayMode::None || m_showLabel;

  const bool showWidget = s.isPresent
      && hasVisibleContent
      && !(m_hideWhenPlugged && isPluggedIn)
      && (!m_hideWhenFull || (s.state != BatteryState::FullyCharged && s.state != BatteryState::PendingCharge));

  auto* rootNode = root();
  if (rootNode != nullptr) {
    rootNode->setVisible(showWidget);
    rootNode->setParticipatesInLayout(showWidget);
  }

  if (!showWidget) {
    return;
  }

  const int pct = static_cast<int>(std::round(s.percentage));
  const bool isWarning = m_warningThreshold > 0 && pct <= m_warningThreshold && !isPluggedIn;

  if (m_displayMode == BatteryDisplayMode::Graphic) {
    syncPalette();

    // Animate fill percentage
    const auto newPct = static_cast<float>(s.percentage);
    if (m_animations != nullptr && std::abs(m_animatedPct - newPct) > 0.5F) {
      m_animations->cancel(m_fillAnim);
      m_fillAnim = m_animations->animate(
          m_animatedPct, newPct, static_cast<float>(Style::animNormal), Easing::EaseOutCubic,
          [this](float v) {
            m_animatedPct = v;
            updateFillGeometry();
            requestRedraw();
          },
          [this] { m_fillAnim = 0; }, this
      );
      requestFrameTick();
    } else {
      m_animatedPct = newPct;
      updateFillGeometry();
    }

    // Graphic mode label
    if (m_overlayLabel != nullptr && m_showLabel) {
      m_overlayLabel->setText(buildLabelText(pct, s));
      m_overlayLabel->measure(renderer);
    }

    // State icon
    const char* stateGlyph = batteryStateGlyph(s.state, s.powerSupply);
    if (m_overlayGlyph != nullptr && stateGlyph != nullptr) {
      m_overlayGlyph->setGlyph(stateGlyph);
      m_overlayGlyph->measure(renderer);
    }

    // A full battery needs no number, and three digits would stretch the narrow vertical body.
    if (m_overlayLabel != nullptr) {
      m_overlayLabel->setVisible(m_showLabel && (!m_isVertical || pct < 100));
    }
    if (m_overlayGlyph != nullptr) {
      m_overlayGlyph->setVisible(stateGlyph != nullptr);
    }
  } else if (m_displayMode == BatteryDisplayMode::Glyph) {
    const ColorSpec iconColor = isWarning ? m_warningColor : widgetIconColorOr(colorSpecFromRole(ColorRole::OnSurface));
    const ColorSpec labelColor =
        isWarning ? m_warningColor : widgetForegroundOr(colorSpecFromRole(ColorRole::OnSurface));

    if (m_glyph != nullptr) {
      m_glyph->setGlyph(batteryGlyphName(s.percentage, s.state, s.powerSupply));
      m_glyph->setGlyphSize(Style::baseGlyphSize * m_contentScale);
      m_glyph->setColor(iconColor);
      m_glyph->measure(renderer);
    }

    if (m_label != nullptr && m_showLabel) {
      m_label->setFontSize((m_isVertical ? Style::fontSizeCaption : Style::fontSizeBody) * fontScale());
      m_label->setText(buildLabelText(pct, s));
      m_label->setColor(labelColor);
      m_label->measure(renderer);
    }
  } else if (m_displayMode == BatteryDisplayMode::None) {
    const ColorSpec normalFgColor = widgetForegroundOr(colorSpecFromRole(ColorRole::OnSurface));
    const ColorSpec fgColor = isWarning ? m_warningColor : normalFgColor;

    if (m_label != nullptr && m_showLabel) {
      m_label->setFontSize((m_isVertical ? Style::fontSizeCaption : Style::fontSizeBody) * fontScale());
      m_label->setText(buildLabelText(pct, s));
      m_label->setColor(fgColor);
      m_label->measure(renderer);
    }
  }

  // Tooltip (both modes)
  if (rootNode != nullptr) {
    auto devices = m_upower->batteryDevices();
    auto laptopEnd =
        std::ranges::stable_partition(devices, [](const UPowerDeviceInfo& d) { return d.isLaptopBattery(); }).begin();
    int laptopBatteryCount = static_cast<int>(laptopEnd - devices.begin());

    std::vector<TooltipRow> rows;
    int laptopBatteryIndex = 0;
    for (const auto& dev : devices) {
      std::string name;
      if (dev.isLaptopBattery()) {
        name = (laptopBatteryCount > 1)
            ? i18n::tr("power.battery.tooltip.device-numbered", "index", ++laptopBatteryIndex)
            : i18n::tr("power.battery.tooltip.device");
      } else {
        name = !dev.model.empty()
            ? dev.model
            : (!dev.nativePath.empty() ? dev.nativePath : i18n::tr("power.battery.tooltip.unknown-device"));
      }
      int dp = static_cast<int>(std::round(dev.state.percentage));
      rows.push_back({std::move(name), std::to_string(dp) + "%"});

      if (dev.isLaptopBattery()) {
        rows.push_back({i18n::tr("power.battery.tooltip.status"), batteryStateLabel(dev.state.state)});

        if (dev.state.timeToEmpty > 0) {
          auto dur = formatDuration(std::chrono::seconds(dev.state.timeToEmpty));
          rows.push_back({i18n::tr("power.battery.tooltip.time-left"), std::move(dur)});
        } else if (dev.state.timeToFull > 0) {
          auto dur = formatDuration(std::chrono::seconds(dev.state.timeToFull));
          rows.push_back({i18n::tr("power.battery.tooltip.time-to-full"), std::move(dur)});
        }

        if (dev.state.energyRate > 0.0) {
          std::ostringstream oss;
          oss << std::fixed;
          oss.precision(1);
          oss << dev.state.energyRate << " W";
          rows.push_back({i18n::tr("power.battery.tooltip.rate"), oss.str()});
        }

        if (const std::optional<double> health = dev.healthPercent()) {
          rows.push_back({i18n::tr("power.battery.tooltip.health"), std::format("{:.0F}%", *health)});
        }
      }
    }
    if (!rows.empty()) {
      static_cast<InputArea*>(rootNode)->setTooltip(std::move(rows));
    } else {
      static_cast<InputArea*>(rootNode)->clearTooltip();
    }
  }

  requestRedraw();
}
