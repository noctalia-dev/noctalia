#include "shell/control_center/tabs/power_tab.h"

#include "core/ui_phase.h"
#include "dbus/power/power_profiles_service.h"
#include "dbus/upower/upower_service.h"
#include "i18n/i18n.h"
#include "render/core/renderer.h"
#include "time/time_format.h"
#include "ui/builders.h"
#include "ui/controls/toggle.h"
#include "ui/palette.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <string>

using namespace control_center;

namespace {

  // Fixed width for the right-aligned per-battery percent column: numeric strings do not
  // translate, so a constant box (the same one the audio card gives its percent) keeps the
  // % edges aligned across battery blocks regardless of name or state length.
  constexpr float kBatteryPctWidth = Style::controlHeightLg + Style::spaceLg;

  ColorRole healthRole(double health) {
    if (health >= 80.0) {
      return ColorRole::Primary;
    }
    if (health >= 50.0) {
      return ColorRole::Tertiary;
    }
    return ColorRole::Error;
  }

  std::string deviceDisplayName(const UPowerDeviceInfo& info) {
    if (!info.model.empty()) {
      return info.model;
    }
    if (!info.vendor.empty()) {
      return info.vendor;
    }
    return i18n::tr("control-center.power.unknown-device");
  }

  // Per-battery blocks must be told apart: two packs reporting the same model (or none at all) would
  // otherwise render identical rows. On a collision every battery of the set is numbered the way the
  // bar tooltip already numbers devices, so no single battery is singled out.
  std::string batteryDisplayName(const std::vector<UPowerDeviceInfo>& batteries, std::size_t index) {
    std::string name = deviceDisplayName(batteries[index]);
    if (batteries.size() < 2) {
      return name;
    }
    const auto identical = std::ranges::count_if(batteries, [&name](const UPowerDeviceInfo& battery) {
      return deviceDisplayName(battery) == name;
    });
    if (identical > 1) {
      name += " (" + std::to_string(index + 1) + ")";
    }
    return name;
  }

  std::string thresholdBehavior(const std::optional<std::uint32_t>& start, const std::optional<std::uint32_t>& end) {
    if (start.has_value() && end.has_value()) {
      return i18n::tr(
          "control-center.power.charging.starts-stops", "start", std::to_string(*start), "end", std::to_string(*end)
      );
    }
    if (start.has_value()) {
      return i18n::tr("control-center.power.charging.starts", "start", std::to_string(*start));
    }
    if (end.has_value()) {
      return i18n::tr("control-center.power.charging.stops", "end", std::to_string(*end));
    }
    return {};
  }

  bool sameThresholds(const UPowerChargeLimitState& state) {
    return state.configuredStart == state.effectiveStart && state.configuredEnd == state.effectiveEnd;
  }

  std::vector<UPowerDeviceInfo> laptopBatteries(const UPowerService& upower) {
    std::vector<UPowerDeviceInfo> batteries;
    for (auto& device : upower.batteryDevices()) {
      if (device.isLaptopBattery() && device.isPresent) {
        batteries.push_back(std::move(device));
      }
    }
    return batteries;
  }

  // Design-capacity-weighted health across several batteries; nullopt when none report a
  // usable capacity pair.
  std::optional<double> aggregateHealth(const std::vector<UPowerDeviceInfo>& batteries) {
    double design = 0.0;
    double full = 0.0;
    for (const auto& battery : batteries) {
      const std::optional<double> health = battery.healthPercent();
      if (!health.has_value() || battery.energyFullDesign <= 0.0) {
        continue;
      }
      design += battery.energyFullDesign;
      full += battery.energyFull;
    }
    if (design <= 0.0) {
      return std::nullopt;
    }
    return std::clamp(full / design * 100.0, 0.0, 100.0);
  }

} // namespace

PowerTab::ChargeLimitMode PowerTab::classifyChargeLimit(const UPowerChargeLimitState& state) noexcept {
  if (!state.requestPending && state.enabledAvailable && !state.enabled && state.hasRestrictiveThreshold()) {
    return ChargeLimitMode::ExternallyManaged;
  }

  const bool firmware = state.supportedSettings.has_value() && ((*state.supportedSettings & 4U) != 0U);
  const bool hasNumericThreshold = state.configuredStart.has_value()
      || state.configuredEnd.has_value()
      || state.effectiveStart.has_value()
      || state.effectiveEnd.has_value();
  const bool controllable = state.supported && state.methodAvailable && state.enabledAvailable;
  if (controllable) {
    if (!state.enabled) {
      return ChargeLimitMode::UPowerDisabled;
    }
    return firmware && !hasNumericThreshold ? ChargeLimitMode::FirmwareManaged : ChargeLimitMode::UPowerActive;
  }

  if (state.supported && firmware && !hasNumericThreshold) {
    return ChargeLimitMode::FirmwareManaged;
  }
  if (state.supported || hasNumericThreshold) {
    return ChargeLimitMode::ReadOnly;
  }
  return ChargeLimitMode::Unsupported;
}

PowerTab::ChargeLimitControlState PowerTab::chargeLimitControlState(const UPowerChargeLimitState& state) noexcept {
  const ChargeLimitMode mode = classifyChargeLimit(state);
  ChargeLimitControlState control;
  const bool controllable = state.supported && state.methodAvailable && state.enabledAvailable;
  control.visible = mode == ChargeLimitMode::ExternallyManaged
      || (controllable
          && (mode == ChargeLimitMode::UPowerActive
              || mode == ChargeLimitMode::UPowerDisabled
              || mode == ChargeLimitMode::FirmwareManaged));
  control.checked = mode == ChargeLimitMode::ExternallyManaged ? true : state.requestedEnabled.value_or(state.enabled);
  control.enabled = control.visible && mode != ChargeLimitMode::ExternallyManaged && !state.requestPending;
  return control;
}

bool PowerTab::shouldShowChargeLimit(const UPowerChargeLimitState& state) noexcept {
  const bool hasNumericThreshold = state.configuredStart.has_value()
      || state.configuredEnd.has_value()
      || state.effectiveStart.has_value()
      || state.effectiveEnd.has_value();
  const bool firmwareManaged = state.supportedSettings.has_value() && ((*state.supportedSettings & 4U) != 0U);
  return hasNumericThreshold || firmwareManaged || chargeLimitControlState(state).visible;
}

// Interprets the charge-limit state in one place so the charging card and the per-battery info line
// cannot drift apart: a configured UPower value is only a preset, a disabled preset charges to full,
// and a limit enforced without the UPower toggle (firmware, TLP) is described by what the kernel
// applies. Both consumers must reach the same reading — divergence here is what made the configured
// preset show up as live behaviour above a card claiming full charge.
PowerTab::ChargeLimitDisplay PowerTab::chargeLimitDisplay(const UPowerChargeLimitState& state) {
  ChargeLimitDisplay display;
  display.mode = classifyChargeLimit(state);
  display.control = chargeLimitControlState(state);
  display.configured = thresholdBehavior(state.configuredStart, state.configuredEnd);
  display.effective = thresholdBehavior(state.effectiveStart, state.effectiveEnd);
  display.restrictive = state.hasRestrictiveThreshold();
  display.permitsFullCharge = (state.enabledAvailable && !state.enabled && !state.hasRestrictiveThreshold())
      || (state.effectiveEnd == 100U && (!state.effectiveStart.has_value() || state.effectiveStart == 0U));
  display.toggleShown = display.control.visible && display.mode != ChargeLimitMode::ExternallyManaged;
  display.toggleOff = display.toggleShown && !display.control.checked;
  display.presetActive = display.toggleShown && display.control.checked;
  return display;
}

PowerTab::PowerTab(UPowerService* upower, PowerProfilesService* powerProfiles)
    : m_upower(upower), m_powerProfiles(powerProfiles) {}

std::unique_ptr<Flex> PowerTab::create() {
  const float scale = contentScale();

  auto tab = ui::column({
      .out = &m_root,
      .align = FlexAlign::Stretch,
      .gap = Style::spaceMd * scale,
  });

  auto scroll = ui::scrollView({
      .contentScale = scale,
      .scrollbarVisible = true,
      .flexGrow = 1.0F,
      .configure = [](ScrollView& scrollView) {
        scrollView.clearFill();
        scrollView.clearBorder();
      },
  });

  auto* content = scroll->content();
  content->setDirection(FlexDirection::Vertical);
  content->setAlign(FlexAlign::Stretch);
  content->setGap(Style::spaceMd * scale);

  buildStatusCard(*content, scale);
  buildProfilesCard(*content, scale);
  buildChargingCard(*content, scale);
  buildHealthCard(*content, scale);
  buildPeripheralsCard(*content, scale);

  m_root->addChild(std::move(scroll));

  return tab;
}

void PowerTab::buildChargingCard(Flex& root, float scale) {
  if (m_upower == nullptr) {
    return;
  }

  auto card = ui::column({
      .visible = false,
      .configure = [scale, opacity = panelCardOpacity()](Flex& section) {
        applySectionCardStyle(section, scale, opacity);
      },
  });
  m_chargingCard = card.get();
  card->addChild(makeCardHeaderRow(i18n::tr("control-center.power.charging.title"), scale));
  card->addChild(
      ui::column({
          .out = &m_chargingList,
          .align = FlexAlign::Stretch,
          .gap = Style::spaceMd * scale,
      })
  );
  root.addChild(std::move(card));
}

void PowerTab::buildStatusCard(Flex& root, float scale) {
  if (m_upower == nullptr) {
    return;
  }

  auto card = ui::column({
      .configure = [scale, opacity = panelCardOpacity()](Flex& section) {
        applySectionCardStyle(section, scale, opacity);
      },
  });
  m_statusCard = card.get();

  card->addChild(makeCardHeaderRow(i18n::tr("control-center.power.battery"), scale));

  auto topRow = ui::row(
      {.out = &m_topRow, .align = FlexAlign::Center, .gap = Style::spaceSm * scale},
      ui::glyph({
          .out = &m_statusGlyph,
          .glyph = batteryGlyphName(0.0, BatteryState::Unknown),
          .glyphSize = Style::fontSizeTitle * scale,
          .color = colorSpecFromRole(ColorRole::OnSurface),
      }),
      ui::label({
          .out = &m_percentLabel,
          .text = "--",
          .fontSize = Style::fontSizeTitle * scale,
          .fontWeight = FontWeight::Bold,
          .color = colorSpecFromRole(ColorRole::OnSurface),
      }),
      ui::label({
          .out = &m_stateLabel,
          .text = "",
          .fontSize = Style::fontSizeBody * scale,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          .flexGrow = 1.0F,
      })
  );
  card->addChild(std::move(topRow));

  card->addChild(
      ui::progressBar({
          .out = &m_levelBar,
          .fill = colorSpecFromRole(ColorRole::Primary),
          .track = colorSpecFromRole(ColorRole::Surface),
          .radius = Style::sliderTrackHeight * scale * 0.5F,
          .progress = 0.0F,
          .height = Style::sliderTrackHeight * scale,
      })
  );

  auto timeRow = ui::row(
      {.out = &m_timeRow, .align = FlexAlign::Center, .gap = Style::spaceXs * scale, .visible = false},
      ui::glyph({
          .glyph = "clock",
          .glyphSize = Style::fontSizeCaption * scale,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
      }),
      ui::label({
          .out = &m_timeLabel,
          .text = "",
          .fontSize = Style::fontSizeCaption * scale,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
      })
  );
  card->addChild(std::move(timeRow));

  auto rateRow = ui::row(
      {.out = &m_rateRow, .align = FlexAlign::Center, .gap = Style::spaceXs * scale, .visible = false},
      ui::glyph({
          .glyph = "bolt",
          .glyphSize = Style::fontSizeCaption * scale,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
      }),
      ui::label({
          .out = &m_rateLabel,
          .text = "",
          .fontSize = Style::fontSizeCaption * scale,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
      })
  );
  card->addChild(std::move(rateRow));

  card->addChild(
      ui::column({.out = &m_batteryList, .align = FlexAlign::Stretch, .gap = Style::spaceSm * scale, .visible = false})
  );

  root.addChild(std::move(card));
}

void PowerTab::buildProfilesCard(Flex& root, float scale) {
  if (m_powerProfiles == nullptr) {
    return;
  }

  m_profileOrder.clear();
  const auto& available = m_powerProfiles->profiles();
  for (const auto& candidate : powerProfileOrder()) {
    if (std::ranges::find(available, candidate) != available.end()) {
      m_profileOrder.emplace_back(candidate);
    }
  }
  if (m_profileOrder.empty()) {
    return;
  }

  auto card = ui::column({
      .configure = [scale, opacity = panelCardOpacity()](Flex& section) {
        applySectionCardStyle(section, scale, opacity);
      },
  });
  m_profilesCard = card.get();

  card->addChild(makeCardHeaderRow(i18n::tr("control-center.power.power-profile"), scale));

  std::vector<ui::SegmentedOption> options;
  options.reserve(m_profileOrder.size());
  for (const auto& profile : m_profileOrder) {
    options.push_back({.label = profileLabel(profile), .glyph = std::string(profileGlyphName(profile))});
  }

  card->addChild(
      ui::segmented({
          .out = &m_profiles,
          .options = std::move(options),
          .fontSize = Style::fontSizeCaption,
          .scale = scale,
          .surfaceOpacity = panelCardOpacity(),
          .surfaceRole = ColorRole::Surface,
          .equalSegmentWidths = true,
          .onChange = [this](std::size_t index) {
            if (m_syncingProfiles || m_powerProfiles == nullptr || index >= m_profileOrder.size()) {
              return;
            }
            (void)m_powerProfiles->setActiveProfile(m_profileOrder[index]);
          },
      })
  );

  auto inhibitedRow = ui::row(
      {.out = &m_inhibitedRow, .align = FlexAlign::Center, .gap = Style::spaceXs * scale, .visible = false},
      ui::glyph({
          .glyph = "alert-triangle",
          .glyphSize = Style::fontSizeCaption * scale,
          .color = colorSpecFromRole(ColorRole::Error),
      }),
      ui::label({
          .out = &m_inhibitedLabel,
          .text = i18n::tr("control-center.power.performance-inhibited"),
          .fontSize = Style::fontSizeCaption * scale,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          .flexGrow = 1.0F,
      })
  );
  card->addChild(std::move(inhibitedRow));

  root.addChild(std::move(card));
}

void PowerTab::buildHealthCard(Flex& root, float scale) {
  if (m_upower == nullptr) {
    return;
  }

  auto card = ui::column({
      .visible = false,
      .configure = [scale, opacity = panelCardOpacity()](Flex& section) {
        applySectionCardStyle(section, scale, opacity);
      },
  });
  m_healthCard = card.get();

  auto header = makeCardHeaderRow(i18n::tr("control-center.power.health"), scale);
  header->addChild(
      ui::label({
          .out = &m_healthLabel,
          .text = "--",
          .fontSize = Style::fontSizeBody * scale,
          .fontWeight = FontWeight::Bold,
          .color = colorSpecFromRole(ColorRole::OnSurface),
      })
  );
  card->addChild(std::move(header));

  card->addChild(
      ui::label({
          .out = &m_designCaption,
          .text = i18n::tr("control-center.power.design-capacity"),
          .fontSize = Style::fontSizeCaption * scale,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
      })
  );

  card->addChild(
      ui::progressBar({
          .out = &m_healthBar,
          .fill = colorSpecFromRole(ColorRole::Primary),
          .track = colorSpecFromRole(ColorRole::Surface),
          .radius = Style::sliderTrackHeight * scale * 0.5F,
          .progress = 0.0F,
          .height = Style::sliderTrackHeight * scale,
      })
  );

  card->addChild(
      ui::column({.out = &m_healthList, .align = FlexAlign::Stretch, .gap = Style::spaceSm * scale, .visible = false})
  );

  root.addChild(std::move(card));
}

void PowerTab::buildPeripheralsCard(Flex& root, float scale) {
  if (m_upower == nullptr) {
    return;
  }

  auto card = ui::column({
      .visible = false,
      .configure = [scale, opacity = panelCardOpacity()](Flex& section) {
        applySectionCardStyle(section, scale, opacity);
      },
  });
  m_peripheralsCard = card.get();

  card->addChild(makeCardHeaderRow(i18n::tr("control-center.power.peripherals"), scale));

  auto list = ui::column({.out = &m_peripheralsList, .align = FlexAlign::Stretch, .gap = Style::spaceSm * scale});
  card->addChild(std::move(list));

  root.addChild(std::move(card));
}

void PowerTab::onClose() {
  m_root = nullptr;
  m_statusCard = nullptr;
  m_topRow = nullptr;
  m_statusGlyph = nullptr;
  m_percentLabel = nullptr;
  m_stateLabel = nullptr;
  m_levelBar = nullptr;
  m_timeRow = nullptr;
  m_timeLabel = nullptr;
  m_rateRow = nullptr;
  m_rateLabel = nullptr;
  m_batteryList = nullptr;
  m_batteryRows.clear();
  m_lastBatteryKey.clear();
  m_chargingCard = nullptr;
  m_chargingList = nullptr;
  m_chargeLimitRows.clear();
  m_lastChargeLimitKey.clear();
  m_profilesCard = nullptr;
  m_profiles = nullptr;
  m_inhibitedRow = nullptr;
  m_inhibitedLabel = nullptr;
  m_healthCard = nullptr;
  m_healthLabel = nullptr;
  m_healthBar = nullptr;
  m_designCaption = nullptr;
  m_healthList = nullptr;
  m_healthRows.clear();
  m_lastHealthKey.clear();
  m_peripheralsCard = nullptr;
  m_peripheralsList = nullptr;
  m_peripheralRows.clear();
  m_lastPeripheralKey.clear();
}

void PowerTab::doLayout(Renderer& renderer, float contentWidth, float bodyHeight) {
  if (m_root == nullptr) {
    return;
  }
  rebuildPeripherals();
  rebuildBatteries();
  rebuildChargeLimits();
  m_root->setSize(contentWidth, bodyHeight);
  m_root->layout(renderer);
}

void PowerTab::doUpdate(Renderer& /*renderer*/) {
  syncBatteryStatus();
  rebuildBatteries();
  rebuildChargeLimits();
  syncPowerProfiles();
  syncBatteryHealth();
  rebuildPeripherals();
}

void PowerTab::rebuildChargeLimits() {
  uiAssertNotRendering("PowerTab::rebuildChargeLimits");
  if (m_chargingCard == nullptr || m_chargingList == nullptr || m_upower == nullptr) {
    return;
  }

  std::vector<UPowerDeviceInfo> batteries;
  for (auto& device : m_upower->batteryDevices()) {
    if (device.isLaptopBattery() && device.isPresent && shouldShowChargeLimit(device.chargeLimit)) {
      batteries.push_back(std::move(device));
    }
  }

  std::string key = std::to_string(batteries.size()) + ':';
  for (const auto& battery : batteries) {
    key += battery.path;
    key += ';';
  }

  if (key != m_lastChargeLimitKey) {
    m_lastChargeLimitKey = key;
    for (auto& entry : m_chargeLimitRows) {
      if (entry.row != nullptr) {
        m_chargingList->removeChild(entry.row);
      }
    }
    m_chargeLimitRows.clear();

    const float scale = contentScale();
    const bool showNames = batteries.size() > 1;
    for (std::size_t batteryIndex = 0; batteryIndex < batteries.size(); ++batteryIndex) {
      const auto& battery = batteries[batteryIndex];
      ChargeLimitRow entry;
      auto row = ui::column({
          .out = &entry.row,
          .align = FlexAlign::Stretch,
          .gap = Style::spaceXs * scale,
      });
      row->addChild(
          ui::label({
              .out = &entry.nameLabel,
              .text = batteryDisplayName(batteries, batteryIndex),
              .fontSize = Style::fontSizeBody * scale,
              .fontWeight = FontWeight::Bold,
              .color = colorSpecFromRole(ColorRole::OnSurface),
              .maxLines = 1,
              .ellipsize = TextEllipsize::End,
              .visible = showNames,
          })
      );
      row->addChild(
          ui::label({
              .out = &entry.behaviorLabel,
              .text = "",
              .fontSize = Style::fontSizeCaption * scale,
              .color = colorSpecFromRole(ColorRole::OnSurface),
          })
      );
      row->addChild(
          ui::label({
              .out = &entry.configuredLabel,
              .text = "",
              .fontSize = Style::fontSizeCaption * scale,
              .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
              .visible = false,
          })
      );
      row->addChild(
          ui::row(
              {.out = &entry.controlRow, .align = FlexAlign::Center, .gap = Style::spaceSm * scale, .visible = false},
              ui::label({
                  .out = &entry.controlLabel,
                  .text = i18n::tr("control-center.power.charging.use-thresholds"),
                  .fontSize = Style::fontSizeCaption * scale,
                  .color = colorSpecFromRole(ColorRole::OnSurface),
                  .flexGrow = 1.0F,
              }),
              ui::toggle({
                  .out = &entry.toggle,
                  .checkedImmediate = battery.chargeLimit.enabled,
                  .toggleSize = ToggleSize::Small,
                  .scale = scale,
                  .onChange = [this, path = battery.path](bool checked) {
                    if (m_upower != nullptr) {
                      (void)m_upower->enableChargeThreshold(path, checked);
                    }
                  },
              })
          )
      );
      row->addChild(
          ui::label({
              .out = &entry.managementLabel,
              .text = "",
              .fontSize = Style::fontSizeCaption * scale,
              .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
              .visible = false,
          })
      );
      row->addChild(
          ui::label({
              .out = &entry.errorLabel,
              .text = "",
              .fontSize = Style::fontSizeCaption * scale,
              .color = colorSpecFromRole(ColorRole::Error),
              .visible = false,
          })
      );
      m_chargingList->addChild(std::move(row));
      m_chargeLimitRows.push_back(entry);
    }
  }

  m_chargingCard->setVisible(!batteries.empty());
  for (std::size_t i = 0; i < batteries.size() && i < m_chargeLimitRows.size(); ++i) {
    const auto& state = batteries[i].chargeLimit;
    auto& row = m_chargeLimitRows[i];
    const ChargeLimitDisplay limit = chargeLimitDisplay(state);
    const ChargeLimitMode mode = limit.mode;
    const ChargeLimitControlState& control = limit.control;
    const std::string& effective = limit.effective;
    const std::string& configured = limit.configured;
    if (row.nameLabel != nullptr) {
      row.nameLabel->setText(batteryDisplayName(batteries, i));
    }
    const bool presentConfiguredAsPrimary = limit.presetActive && !configured.empty();
    std::string behavior;
    if (limit.toggleOff) {
      behavior = i18n::tr("control-center.power.charging.full-charge");
    } else if (presentConfiguredAsPrimary) {
      behavior = configured;
    } else if (limit.permitsFullCharge) {
      behavior = i18n::tr("control-center.power.charging.full-charge");
    } else {
      behavior = effective;
    }
    if (behavior.empty()) {
      if (mode == ChargeLimitMode::FirmwareManaged) {
        behavior = i18n::tr("control-center.power.charging.firmware-managed");
      } else {
        behavior = i18n::tr("control-center.power.charging.unreadable");
      }
    }
    row.behaviorLabel->setText(behavior);
    row.behaviorLabel->setColor(colorSpecFromRole(ColorRole::OnSurface));

    const bool showConfigured = (mode == ChargeLimitMode::ExternallyManaged || !control.visible)
        && !configured.empty()
        && !sameThresholds(state);
    row.configuredLabel->setVisible(showConfigured);
    if (showConfigured) {
      row.configuredLabel->setText(i18n::tr("control-center.power.charging.configured", "limits", configured));
    }

    std::string management;
    if (mode == ChargeLimitMode::ExternallyManaged) {
      management = i18n::tr("control-center.power.charging.externally-managed");
    } else if (mode == ChargeLimitMode::Unsupported) {
      management = i18n::tr("control-center.power.charging.unsupported");
    } else if (mode == ChargeLimitMode::ReadOnly || (mode == ChargeLimitMode::FirmwareManaged && !control.visible)) {
      management = i18n::tr("control-center.power.charging.display-only");
    }
    row.managementLabel->setVisible(!management.empty());
    if (!management.empty()) {
      row.managementLabel->setText(management);
      row.managementLabel->setColor(
          colorSpecFromRole(ColorRole::OnSurfaceVariant, mode == ChargeLimitMode::ExternallyManaged ? 0.55F : 1.0F)
      );
    }

    row.controlRow->setVisible(control.visible);
    if (control.visible) {
      row.controlLabel->setColor(
          mode == ChargeLimitMode::ExternallyManaged ? colorSpecFromRole(ColorRole::OnSurfaceVariant, 0.55F)
                                                     : colorSpecFromRole(ColorRole::OnSurface)
      );
      row.toggle->setCheckedImmediate(control.checked);
      row.toggle->setEnabled(control.enabled);
    }

    const bool hasError = state.operationError != ChargeLimitOperationError::None;
    row.errorLabel->setVisible(hasError);
    if (hasError) {
      row.errorLabel->setText(
          i18n::tr(
              state.operationError == ChargeLimitOperationError::PermissionDenied
                  ? "control-center.power.charging.error-denied"
                  : "control-center.power.charging.error-failed"
          )
      );
    }
  }
}

void PowerTab::syncBatteryStatus() {
  if (m_statusCard == nullptr || m_upower == nullptr) {
    return;
  }

  // A peripheral backing the default state is already listed under Connected Devices.
  const UPowerState& state = m_upower->state();
  const bool visible = state.isPresent && m_upower->statePeripheralPath().empty();
  m_statusCard->setVisible(visible);
  if (!visible) {
    return;
  }

  // With several batteries each gets its own full block below; the aggregate
  // numbers would only be a weighted blur on top of them.
  const bool multi = laptopBatteries(*m_upower).size() > 1;
  // With every aggregate row hidden the top row would be an empty strip still counting as a card
  // child, adding a gap the single-battery card never had; hide the row itself instead.
  if (m_topRow != nullptr) {
    m_topRow->setVisible(!multi);
  }
  if (m_statusGlyph != nullptr) {
    m_statusGlyph->setVisible(!multi);
  }
  if (m_percentLabel != nullptr) {
    m_percentLabel->setVisible(!multi);
    if (!multi) {
      m_percentLabel->setText(std::format("{:.0F}%", state.percentage));
    }
  }
  if (m_stateLabel != nullptr) {
    m_stateLabel->setVisible(!multi);
    if (!multi) {
      m_stateLabel->setText(batteryStateLabel(state.state));
    }
  }
  if (m_levelBar != nullptr) {
    m_levelBar->setVisible(!multi);
  }
  if (m_timeRow != nullptr) {
    m_timeRow->setVisible(false);
  }
  if (m_rateRow != nullptr) {
    m_rateRow->setVisible(false);
  }
  if (multi) {
    return;
  }

  if (m_statusGlyph != nullptr) {
    m_statusGlyph->setGlyph(batteryGlyphName(state.percentage, state.state));
  }
  if (m_levelBar != nullptr) {
    m_levelBar->setProgress(static_cast<float>(std::clamp(state.percentage / 100.0, 0.0, 1.0)));
    const bool low = state.state == BatteryState::Discharging && state.percentage <= 20.0;
    m_levelBar->setFill(colorSpecFromRole(low ? ColorRole::Error : ColorRole::Primary));
  }

  const bool charging = state.state == BatteryState::Charging || state.state == BatteryState::PendingCharge;
  const std::int64_t seconds = charging ? state.timeToFull : state.timeToEmpty;
  if (m_timeRow != nullptr) {
    const bool show = seconds > 0;
    m_timeRow->setVisible(show);
    if (show && m_timeLabel != nullptr) {
      const std::string duration = formatDuration(std::chrono::seconds{seconds});
      m_timeLabel->setText(
          i18n::tr(
              charging ? "control-center.power.time-to-full" : "control-center.power.time-to-empty", "time", duration
          )
      );
    }
  }

  if (m_rateRow != nullptr) {
    const bool show = state.energyRate > 0.0;
    m_rateRow->setVisible(show);
    if (show && m_rateLabel != nullptr) {
      m_rateLabel->setText(std::format("{:.1F} W", state.energyRate));
    }
  }
}

void PowerTab::rebuildBatteries() {
  uiAssertNotRendering("PowerTab::rebuildBatteries");
  if (m_batteryList == nullptr || m_upower == nullptr) {
    return;
  }

  std::vector<UPowerDeviceInfo> batteries = laptopBatteries(*m_upower);
  if (batteries.size() < 2) {
    // A single battery is already fully described by the aggregate card above.
    for (auto& entry : m_batteryRows) {
      if (entry.row != nullptr) {
        m_batteryList->removeChild(entry.row);
      }
      if (entry.separator != nullptr) {
        m_batteryList->removeChild(entry.separator);
      }
    }
    m_batteryRows.clear();
    m_lastBatteryKey.clear();
    // An empty list is still a card child and would reserve a gap above nothing; hiding it keeps the
    // single-battery card byte-identical to the layout it had before this change.
    m_batteryList->setVisible(false);
    return;
  }
  m_batteryList->setVisible(true);

  std::string key;
  for (const auto& battery : batteries) {
    key += battery.path;
    key += ';';
  }

  if (key != m_lastBatteryKey) {
    m_lastBatteryKey = key;
    for (auto& entry : m_batteryRows) {
      if (entry.row != nullptr) {
        m_batteryList->removeChild(entry.row);
      }
      if (entry.separator != nullptr) {
        m_batteryList->removeChild(entry.separator);
      }
    }
    m_batteryRows.clear();

    const float scale = contentScale();
    for (std::size_t batteryIndex = 0; batteryIndex < batteries.size(); ++batteryIndex) {
      BatteryStatusRow entry;
      auto row = ui::column(
          {.out = &entry.row, .align = FlexAlign::Stretch, .gap = Style::spaceXs * scale},
          ui::row(
              {.align = FlexAlign::Center, .gap = Style::spaceSm * scale},
              ui::label({
                  .out = &entry.nameLabel,
                  .text = batteryDisplayName(batteries, batteryIndex),
                  .fontSize = Style::fontSizeBody * scale,
                  .fontWeight = FontWeight::Bold,
                  .color = colorSpecFromRole(ColorRole::OnSurface),
                  .maxLines = 1,
                  .ellipsize = TextEllipsize::End,
                  .flexGrow = 1.0F,
              }),
              ui::label({
                  .out = &entry.stateLabel,
                  .text = "",
                  .fontSize = Style::fontSizeBody * scale,
                  .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
              }),
              // The percent closes the row in a fixed, right-aligned box so the numbers form a
              // scannable column across blocks; state widths vary, its right edge does not.
              ui::label({
                  .out = &entry.pctLabel,
                  .text = "--",
                  .fontSize = Style::fontSizeBody * scale,
                  .fontWeight = FontWeight::Bold,
                  .color = colorSpecFromRole(ColorRole::OnSurface),
                  .minWidth = kBatteryPctWidth * scale,
                  .textAlign = TextAlign::End,
              })
          ),
          ui::progressBar({
              .out = &entry.bar,
              .fill = colorSpecFromRole(ColorRole::Primary),
              .track = colorSpecFromRole(ColorRole::Surface),
              .radius = Style::sliderTrackHeight * scale * 0.5F,
              .progress = 0.0F,
              .height = Style::sliderTrackHeight * scale,
          }),
          ui::row(
              {.out = &entry.infoRow, .align = FlexAlign::Center, .gap = Style::spaceSm * scale, .visible = false},
              // Time before watts, the order the single-battery card and the docs use.
              ui::row(
                  {.out = &entry.timeGroup,
                   .align = FlexAlign::Center,
                   .gap = Style::spaceXs * scale,
                   .visible = false},
                  ui::glyph({
                      .glyph = "clock",
                      .glyphSize = Style::fontSizeCaption * scale,
                      .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
                  }),
                  ui::label({
                      .out = &entry.timeLabel,
                      .text = "",
                      .fontSize = Style::fontSizeCaption * scale,
                      .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
                  })
              ),
              ui::row(
                  {.out = &entry.rateGroup,
                   .align = FlexAlign::Center,
                   .gap = Style::spaceXs * scale,
                   .visible = false},
                  ui::glyph({
                      .glyph = "bolt",
                      .glyphSize = Style::fontSizeCaption * scale,
                      .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
                  }),
                  ui::label({
                      .out = &entry.rateLabel,
                      .text = "",
                      .fontSize = Style::fontSizeCaption * scale,
                      .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
                  })
              ),
              ui::row(
                  {.out = &entry.thresholdGroup,
                   .align = FlexAlign::Center,
                   .gap = Style::spaceXs * scale,
                   .visible = false},
                  ui::glyph({
                      .glyph = "plug-connected",
                      .glyphSize = Style::fontSizeCaption * scale,
                      .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
                  }),
                  ui::label({
                      .out = &entry.thresholdLabel,
                      .text = "",
                      .fontSize = Style::fontSizeCaption * scale,
                      .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
                  })
              )
          )
      );
      // Hairline rule between blocks: intra-block spacing stays tight while the blocks
      // themselves read as separate batteries (house pattern: weather forecast list).
      if (batteryIndex > 0) {
        m_batteryList->addChild(ui::separator({.out = &entry.separator, .thickness = std::max(1.0F, scale)}));
      }
      m_batteryList->addChild(std::move(row));
      m_batteryRows.push_back(std::move(entry));
    }
  }

  for (std::size_t i = 0; i < m_batteryRows.size() && i < batteries.size(); ++i) {
    const UPowerState& state = batteries[i].state;
    if (m_batteryRows[i].nameLabel != nullptr) {
      m_batteryRows[i].nameLabel->setText(batteryDisplayName(batteries, i));
    }
    if (m_batteryRows[i].pctLabel != nullptr) {
      m_batteryRows[i].pctLabel->setText(std::format("{:.0F}%", state.percentage));
    }
    if (m_batteryRows[i].stateLabel != nullptr) {
      m_batteryRows[i].stateLabel->setText(batteryStateLabel(state.state));
    }
    if (m_batteryRows[i].bar != nullptr) {
      m_batteryRows[i].bar->setProgress(static_cast<float>(std::clamp(state.percentage / 100.0, 0.0, 1.0)));
      const bool low = state.state == BatteryState::Discharging && state.percentage <= 20.0;
      m_batteryRows[i].bar->setFill(colorSpecFromRole(low ? ColorRole::Error : ColorRole::Primary));
    }
    const bool charging = state.state == BatteryState::Charging || state.state == BatteryState::PendingCharge;
    const std::int64_t seconds = charging ? state.timeToFull : state.timeToEmpty;
    const bool showRate = state.energyRate > 0.0;
    const bool showTime = seconds > 0;
    if (m_batteryRows[i].rateGroup != nullptr) {
      m_batteryRows[i].rateGroup->setVisible(showRate);
      if (showRate && m_batteryRows[i].rateLabel != nullptr) {
        m_batteryRows[i].rateLabel->setText(std::format("{:.1F} W", state.energyRate));
      }
    }
    if (m_batteryRows[i].timeGroup != nullptr) {
      m_batteryRows[i].timeGroup->setVisible(showTime);
      if (showTime && m_batteryRows[i].timeLabel != nullptr) {
        const std::string duration = formatDuration(std::chrono::seconds{seconds});
        m_batteryRows[i].timeLabel->setText(
            i18n::tr(
                charging ? "control-center.power.time-to-full" : "control-center.power.time-to-empty", "time", duration
            )
        );
      }
    }
    if (m_batteryRows[i].infoRow != nullptr) {
      const ChargeLimitDisplay limit = chargeLimitDisplay(batteries[i].chargeLimit);
      // Same reading of the state as the charging card (chargeLimitDisplay): the configured preset is
      // advertised only while its toggle is on; toggle off means the battery charges to full and this slot
      // stays empty instead of claiming stale limits; a limit enforced without the UPower toggle (firmware,
      // TLP) shows the thresholds the kernel currently applies.
      std::string thresholds;
      if (limit.presetActive) {
        thresholds = limit.configured;
        if (thresholds.empty() && limit.restrictive) {
          thresholds = limit.effective;
        }
      } else if (!limit.toggleShown && limit.restrictive) {
        thresholds = limit.effective;
      }
      // `charging` above includes PendingCharge so the time row reads "until full", but PendingCharge is a battery
      // waiting at its start threshold — the exact state this line exists to explain. Gate on the charging state
      // itself so the threshold behaviour is not hidden precisely when it is the answer the user is looking for.
      const bool showThresholds =
          state.state != BatteryState::Charging && !showRate && !showTime && !thresholds.empty();
      if (m_batteryRows[i].thresholdGroup != nullptr) {
        m_batteryRows[i].thresholdGroup->setVisible(showThresholds);
        if (showThresholds && m_batteryRows[i].thresholdLabel != nullptr) {
          m_batteryRows[i].thresholdLabel->setText(thresholds);
        }
      }
      m_batteryRows[i].infoRow->setVisible(showRate || showTime || showThresholds);
    }
  }
}

void PowerTab::syncPowerProfiles() {
  if (m_profiles == nullptr || m_powerProfiles == nullptr || m_profileOrder.empty()) {
    return;
  }

  const auto& active = m_powerProfiles->activeProfile();
  const auto it = std::ranges::find(m_profileOrder, active);
  if (it != m_profileOrder.end()) {
    const auto index = static_cast<std::size_t>(std::distance(m_profileOrder.begin(), it));
    if (index != m_profiles->selectedIndex()) {
      m_syncingProfiles = true;
      m_profiles->setSelectedIndex(index);
      m_syncingProfiles = false;
    }
  }

  if (m_inhibitedRow != nullptr) {
    m_inhibitedRow->setVisible(!m_powerProfiles->state().performanceInhibited.empty());
  }
}

void PowerTab::syncBatteryHealth() {
  if (m_healthCard == nullptr || m_upower == nullptr) {
    return;
  }

  const std::vector<UPowerDeviceInfo> batteries = laptopBatteries(*m_upower);
  const std::optional<double> health = aggregateHealth(batteries);
  m_healthCard->setVisible(health.has_value());
  if (!health) {
    return;
  }

  if (m_healthLabel != nullptr) {
    m_healthLabel->setVisible(batteries.size() <= 1);
    if (batteries.size() <= 1) {
      m_healthLabel->setText(std::format("{:.0F}%", *health));
    }
  }

  // The aggregate caption and bar only make sense for a single battery; with several,
  // the compact per-battery lines below carry the information.
  const bool multi = batteries.size() > 1;
  if (m_designCaption != nullptr) {
    m_designCaption->setVisible(!multi);
  }
  if (m_healthBar != nullptr) {
    m_healthBar->setVisible(!multi);
    if (!multi) {
      m_healthBar->setProgress(static_cast<float>(*health / 100.0));
      m_healthBar->setFill(colorSpecFromRole(healthRole(*health)));
    }
  }

  // Per-battery breakdown for machines with several batteries; rows are rendered per present battery
  // regardless of whether it reports a usable capacity pair (those show "--").
  if (m_healthList == nullptr) {
    return;
  }
  // Same reasoning as the status list: an empty but visible container would reserve a gap in the card.
  m_healthList->setVisible(multi);

  std::string key = std::to_string(batteries.size()) + ':';
  for (const auto& battery : batteries) {
    key += battery.path;
    key += ';';
  }

  if (key != m_lastHealthKey) {
    m_lastHealthKey = key;
    for (auto& entry : m_healthRows) {
      if (entry.row != nullptr) {
        m_healthList->removeChild(entry.row);
      }
    }
    m_healthRows.clear();

    if (batteries.size() > 1) {
      const float scale = contentScale();
      for (std::size_t batteryIndex = 0; batteryIndex < batteries.size(); ++batteryIndex) {
        HealthRow entry;
        auto row = ui::row(
            {.out = &entry.row, .align = FlexAlign::Center, .gap = Style::spaceSm * scale},
            ui::label({
                .out = &entry.nameLabel,
                .text = batteryDisplayName(batteries, batteryIndex),
                .fontSize = Style::fontSizeCaption * scale,
                .color = colorSpecFromRole(ColorRole::OnSurface),
                .maxLines = 1,
                .ellipsize = TextEllipsize::End,
                .flexGrow = 1.0F,
            }),
            ui::label({
                .out = &entry.pctLabel,
                .text = "",
                .fontSize = Style::fontSizeCaption * scale,
                .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
                .minWidth = Style::controlHeightSm * scale,
            })
        );
        m_healthList->addChild(std::move(row));
        m_healthRows.push_back(std::move(entry));
      }
    }
  }

  for (std::size_t i = 0; i < m_healthRows.size() && i < batteries.size(); ++i) {
    const std::optional<double> batteryHealth = batteries[i].healthPercent();
    if (m_healthRows[i].nameLabel != nullptr) {
      m_healthRows[i].nameLabel->setText(batteryDisplayName(batteries, i));
    }
    if (m_healthRows[i].pctLabel != nullptr) {
      m_healthRows[i].pctLabel->setText(batteryHealth.has_value() ? std::format("{:.0F}%", *batteryHealth) : "--");
      // A missing capacity pair is absent data, not a failing battery — painting it with the health/error
      // red reads as wear. Keep the placeholder in the row's own neutral colour instead.
      m_healthRows[i].pctLabel->setColor(
          colorSpecFromRole(batteryHealth.has_value() ? healthRole(*batteryHealth) : ColorRole::OnSurfaceVariant)
      );
    }
  }
}

void PowerTab::rebuildPeripherals() {
  uiAssertNotRendering("PowerTab::rebuildPeripherals");
  if (m_peripheralsCard == nullptr || m_peripheralsList == nullptr || m_upower == nullptr) {
    return;
  }

  std::vector<UPowerDeviceInfo> peripherals;
  for (auto& device : m_upower->batteryDevices()) {
    if (!device.isLaptopBattery() && device.isPresent) {
      peripherals.push_back(std::move(device));
    }
  }

  std::string key;
  for (const auto& device : peripherals) {
    key += device.path;
    key += ';';
  }

  const bool structuralChange = key != m_lastPeripheralKey;
  if (structuralChange) {
    m_lastPeripheralKey = key;

    for (auto& entry : m_peripheralRows) {
      if (entry.row != nullptr) {
        m_peripheralsList->removeChild(entry.row);
      }
    }
    m_peripheralRows.clear();

    const float scale = contentScale();
    for (const auto& device : peripherals) {
      PeripheralRow entry;
      entry.path = device.path;
      auto row = ui::row(
          {.out = &entry.row, .align = FlexAlign::Center, .gap = Style::spaceSm * scale},
          ui::glyph({
              .glyph = batteryDeviceGlyphName(device.type),
              .glyphSize = Style::fontSizeBody * scale,
              .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          }),
          ui::label({
              .out = &entry.nameLabel,
              .text = deviceDisplayName(device),
              .fontSize = Style::fontSizeCaption * scale,
              .color = colorSpecFromRole(ColorRole::OnSurface),
              .maxLines = 1,
              .ellipsize = TextEllipsize::End,
              .flexGrow = 1.0F,
          }),
          ui::label({
              .out = &entry.pctLabel,
              .text = "",
              .fontSize = Style::fontSizeCaption * scale,
              .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
              .minWidth = Style::controlHeightSm * scale,
          })
      );
      m_peripheralsList->addChild(std::move(row));
      m_peripheralRows.push_back(std::move(entry));
    }
  }

  m_peripheralsCard->setVisible(!peripherals.empty());

  for (std::size_t i = 0; i < m_peripheralRows.size() && i < peripherals.size(); ++i) {
    if (m_peripheralRows[i].pctLabel != nullptr) {
      m_peripheralRows[i].pctLabel->setText(std::format("{:.0F}%", peripherals[i].state.percentage));
    }
  }
}
