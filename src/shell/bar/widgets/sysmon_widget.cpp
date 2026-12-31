#include "shell/bar/widgets/sysmon_widget.h"

#include "config/config_service.h"
#include "i18n/i18n.h"
#include "render/scene/input_area.h"
#include "render/scene/node.h"
#include "shell/visuals/graph.h"
#include "system/format_units.h"
#include "system/system_monitor_service.h"
#include "ui/builders.h"
#include "ui/controls/flex.h"
#include "ui/controls/image.h"
#include "ui/palette.h"
#include "ui/style.h"
#include "util/file_utils.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <format>
#include <optional>
#include <vector>

namespace {

  std::string displaySysmonLabel(const std::string& raw, bool showUnits) {
    if (showUnits) {
      return raw;
    }

    if (raw.size() >= 2 && raw.back() == '%') {
      return raw.substr(0, raw.size() - 1);
    }

    const auto isSpace = [](char ch) { return std::isspace(static_cast<unsigned char>(ch)) != 0; };

    std::size_t end = raw.size();
    while (end > 0 && isSpace(raw[end - 1])) {
      --end;
    }
    if (end == 0) {
      return raw;
    }

    std::size_t lastDigit = end;
    while (lastDigit > 0 && !std::isdigit(static_cast<unsigned char>(raw[lastDigit - 1]))) {
      --lastDigit;
    }
    if (lastDigit == 0) {
      return raw;
    }

    std::string compact = raw.substr(0, lastDigit);
    while (!compact.empty() && isSpace(compact.back())) {
      compact.pop_back();
    }
    return compact.empty() ? raw : compact;
  }

  // The gauge track is a dimmed version of the gauge fill so it inherits the
  // fill's readability against whatever sits behind it (e.g. a custom capsule).
  ColorSpec gaugeTrackColor(const ColorSpec& fill) {
    ColorSpec track = fill;
    track.alpha *= 0.3F;
    return track;
  }

  constexpr float kGraphLineWidth = 0.75F;
  constexpr auto kSamplePublishSlack = std::chrono::milliseconds(20);
  constexpr auto kSampleRetryDelay = std::chrono::milliseconds(25);
  constexpr auto kInitialSampleRetryDelay = std::chrono::milliseconds(250);
  constexpr double kBytesPerMb = 1000.0 * 1000.0;
  constexpr double kFreqFallbackCeilingMhz = 5000.0;
  constexpr float kCoreGaugeGap = 1.0F;

  std::chrono::steady_clock::duration historyInterval(const SystemMonitorService* monitor) {
    return monitor != nullptr ? monitor->historySampleInterval()
                              : std::chrono::steady_clock::duration{std::chrono::seconds(1)};
  }

  double gradientFactor(double value, double activityThreshold, double criticalThreshold) {
    // Tint the value sits at right when it first crosses the activity threshold, so "active" is
    // immediately visible rather than fading in from nothing.
    constexpr double kActivityOnset = 0.25;
    const double clampedValue = std::max(value, 0.0);
    const double clampedCritical = std::max(criticalThreshold, 0.0);
    if (clampedCritical <= 0.0 || clampedValue <= 0.0) {
      return 0.0;
    }

    const double clampedActivity = std::clamp(activityThreshold, 0.0, clampedCritical);
    // Below the activity threshold: stay at the default color.
    if (clampedValue <= clampedActivity) {
      return 0.0;
    }
    // At or above the critical threshold: full highlight.
    if (clampedValue >= clampedCritical) {
      return 1.0;
    }
    // Between the two: jump to the onset tint, then ramp the rest of the way to full.
    const double t = (clampedValue - clampedActivity) / (clampedCritical - clampedActivity);
    return kActivityOnset + (1.0 - kActivityOnset) * t;
  }

  bool needsCpuTemp(SysmonStat stat) { return stat == SysmonStat::CpuTemp; }
  bool needsGpuTemp(SysmonStat stat) { return stat == SysmonStat::GpuTemp; }
  bool needsGpuUsage(SysmonStat stat) { return stat == SysmonStat::GpuUsage; }
  bool needsGpuVram(SysmonStat stat) { return stat == SysmonStat::GpuVram || stat == SysmonStat::GpuVramUsed; }

  bool isDiskStat(SysmonStat stat) {
    return stat == SysmonStat::DiskUsedPct
        || stat == SysmonStat::DiskUsed
        || stat == SysmonStat::DiskFreePct
        || stat == SysmonStat::DiskFree;
  }

  constexpr std::array<SysmonStat, 16> kTooltipStats{
      SysmonStat::CpuUsage,    SysmonStat::CpuTemp,  SysmonStat::CpuFreq,     SysmonStat::GpuTemp,
      SysmonStat::GpuUsage,    SysmonStat::GpuVram,  SysmonStat::GpuVramUsed, SysmonStat::RamUsed,
      SysmonStat::RamPct,      SysmonStat::SwapPct,  SysmonStat::DiskUsedPct, SysmonStat::DiskUsed,
      SysmonStat::DiskFreePct, SysmonStat::DiskFree, SysmonStat::NetRx,       SysmonStat::NetTx,
  };

  double netRxFromStats(const SystemStats& stats, std::string_view interfaceName) {
    if (interfaceName.empty()) {
      return stats.netRxBytesPerSec;
    }
    if (const auto it = stats.netThroughputByInterface.find(std::string(interfaceName));
        it != stats.netThroughputByInterface.end()) {
      return it->second.rxBytesPerSec;
    }
    return 0.0;
  }

  double netTxFromStats(const SystemStats& stats, std::string_view interfaceName) {
    if (interfaceName.empty()) {
      return stats.netTxBytesPerSec;
    }
    if (const auto it = stats.netThroughputByInterface.find(std::string(interfaceName));
        it != stats.netThroughputByInterface.end()) {
      return it->second.txBytesPerSec;
    }
    return 0.0;
  }

  std::string statDisplayName(SysmonStat stat) {
    switch (stat) {
    case SysmonStat::CpuUsage:
      return i18n::tr("bar.widgets.sysmon.cpu");
    case SysmonStat::CpuTemp:
      return i18n::tr("bar.widgets.sysmon.cpu-temp");
    case SysmonStat::CpuFreq:
      return i18n::tr("bar.widgets.sysmon.cpu-freq");
    case SysmonStat::GpuTemp:
      return i18n::tr("bar.widgets.sysmon.gpu-temp");
    case SysmonStat::GpuUsage:
      return i18n::tr("bar.widgets.sysmon.gpu-usage");
    case SysmonStat::GpuVram:
    case SysmonStat::GpuVramUsed:
      return i18n::tr("bar.widgets.sysmon.gpu-vram");
    case SysmonStat::RamUsed:
    case SysmonStat::RamPct:
      return i18n::tr("bar.widgets.sysmon.ram");
    case SysmonStat::SwapPct:
      return i18n::tr("bar.widgets.sysmon.swap");
    case SysmonStat::DiskUsedPct:
      return i18n::tr("bar.widgets.sysmon.disk-used-pct");
    case SysmonStat::DiskUsed:
      return i18n::tr("bar.widgets.sysmon.disk-used");
    case SysmonStat::DiskFreePct:
      return i18n::tr("bar.widgets.sysmon.disk-free-pct");
    case SysmonStat::DiskFree:
      return i18n::tr("bar.widgets.sysmon.disk-free");
    case SysmonStat::NetRx:
      return i18n::tr("bar.widgets.sysmon.download");
    case SysmonStat::NetTx:
      return i18n::tr("bar.widgets.sysmon.upload");
    }
    return i18n::tr("bar.widgets.sysmon.system");
  }

} // namespace

SysmonWidget::SysmonWidget(SystemMonitorService* monitor, ConfigService& configService, Options options)
    : m_monitor(monitor), m_stat(options.stat), m_visualization(options.visualization),
      m_showCpuCores(options.showCpuCores), m_highlightColor(options.highlightColor), m_configService(configService),
      m_showGlyph(options.showGlyph), m_showValue(options.showValue),
      m_labelMinWidth(static_cast<float>(options.labelMinWidth)),
      m_diskPath(FileUtils::expandUserPath(options.diskPath).string()),
      m_networkInterface(std::move(options.networkInterface)), m_networkSpeedUnit(options.networkSpeedUnit),
      m_networkSpeedLabelStyle(
          options.networkSpeedCompact ? FormatUnits::ByteRateLabelStyle::Compact : FormatUnits::ByteRateLabelStyle::Full
      ),
      m_networkSpeedDecimalPlaces(options.networkSpeedDecimalPlaces), m_glyphOverride(std::move(options.glyph)),
      m_customLabelText(std::move(options.customLabel)),
      m_customImage(widget_custom_image::fromConfig(options.customImage, options.customImageColorize)),
      m_showUnits(options.showUnits), m_glyphPosition(options.glyphPosition) {
  setPeek(options.peek, options.peekDelayMs);
  if (m_monitor != nullptr) {
    if (needsCpuTemp(m_stat)) {
      m_monitor->retainCpuTemp();
    }
    if (needsGpuTemp(m_stat)) {
      m_monitor->retainGpuTemp();
    }
    if (needsGpuUsage(m_stat)) {
      m_monitor->retainGpuUsage();
    }
    if (needsGpuVram(m_stat)) {
      m_monitor->retainGpuVram();
    }
    if (isDiskStat(m_stat) && !m_diskPath.empty()) {
      m_monitor->retainDiskPath(m_diskPath);
    }
    if (splitCoresActive()) {
      m_monitor->retainCpuCores();
    }
  }
}

SysmonWidget::~SysmonWidget() {
  if (m_monitor != nullptr) {
    if (needsCpuTemp(m_stat)) {
      m_monitor->releaseCpuTemp();
    }
    if (needsGpuTemp(m_stat)) {
      m_monitor->releaseGpuTemp();
    }
    if (needsGpuUsage(m_stat)) {
      m_monitor->releaseGpuUsage();
    }
    if (needsGpuVram(m_stat)) {
      m_monitor->releaseGpuVram();
    }
    if (isDiskStat(m_stat) && !m_diskPath.empty()) {
      m_monitor->releaseDiskPath(m_diskPath);
    }
    if (splitCoresActive()) {
      m_monitor->releaseCpuCores();
    }
  }
}

void SysmonWidget::create() {
  // The shared `custom_label` is rendered inside the identity group below; keep the base
  // wrapper from adding a second copy for this widget.
  markCustomLabelHandled();

  auto container = ui::inputArea({});

  std::unique_ptr<Node> iconNode;
  if (m_showGlyph && m_customImage.enabled()) {
    iconNode = ui::image({.out = &m_image, .fit = ImageFit::Contain});
  } else if (m_showGlyph) {
    iconNode = ui::glyph({
        .out = &m_glyph,
        .glyph = m_glyphOverride.empty() ? glyphName(m_stat) : m_glyphOverride,
        .glyphSize = Style::baseGlyphSize * m_contentScale,
        .color = widgetIconColorOr(colorSpecFromRole(ColorRole::OnSurface)),
    });
  }

  std::unique_ptr<Node> customLabelNode;
  if (!m_customLabelText.empty()) {
    customLabelNode = ui::label({
        .out = &m_customLabel,
        .text = m_customLabelText,
        .fontSize = Style::fontSizeBody * fontScale(),
        .fontWeight = labelFontWeight(),
        .fontFamily = labelFontFamily(),
        .color = widgetIconColorOr(colorSpecFromRole(ColorRole::OnSurface)),
    });
  }

  std::unique_ptr<Node> identityNode;
  if (iconNode != nullptr || customLabelNode != nullptr) {
    auto identityGroup = ui::box({.fill = clearColorSpec()});
    m_identityGroup = static_cast<Box*>(identityGroup.get());
    if (iconNode != nullptr) {
      m_identityGroup->addChild(std::move(iconNode));
    }
    if (customLabelNode != nullptr) {
      m_identityGroup->addChild(std::move(customLabelNode));
    }
    identityNode = std::move(identityGroup);
  }

  std::unique_ptr<Node> graphOrGaugeNode;
  if (m_visualization == SysmonVisualization::Graph) {
    graphOrGaugeNode = ui::box();
    m_chartBg = static_cast<Box*>(graphOrGaugeNode.get());

    auto graph = std::make_unique<Graph>();
    graph->setLineWidth(kGraphLineWidth * m_contentScale);
    graph->setFillOpacity(0.15F);
    m_graph = static_cast<Graph*>(m_chartBg->addChild(std::move(graph)));
  }

  if (splitCoresActive()) {
    auto coreRaw = ui::row({.gap = kCoreGaugeGap * m_contentScale});
    m_coreGaugeRow = static_cast<Flex*>(coreRaw.get());
    graphOrGaugeNode = std::move(coreRaw);
  } else if (m_visualization == SysmonVisualization::Gauge) {
    const ColorSpec base = widgetForegroundOr(colorSpecFromRole(ColorRole::OnSurface));
    graphOrGaugeNode = ui::progressBar({
        .fill = base,
        .track = gaugeTrackColor(base),
        .progress = 0.0F,
    });
    m_gauge = static_cast<ProgressBar*>(graphOrGaugeNode.get());
  }

  std::unique_ptr<Node> textNode;
  if (m_showValue) {
    textNode = ui::label({
        .out = &m_label,
        .fontSize = Style::fontSizeBody * fontScale(),
        .fontWeight = labelFontWeight(),
        .fontFamily = labelFontFamily(),
        .minWidth =
            m_labelMinWidth > 0.0F ? std::optional<float>{m_labelMinWidth * m_contentScale} : std::optional<float>{},
    });
  }

  m_containerRow = static_cast<Flex*>(container->addChild(ui::row({.gap = Style::spaceXs * m_contentScale})));
  if (m_glyphPosition == GlyphPosition::Before) {
    if (identityNode != nullptr) {
      m_containerRow->addChild(std::move(identityNode));
    }
    if (graphOrGaugeNode != nullptr) {
      m_containerRow->addChild(std::move(graphOrGaugeNode));
    }
    if (textNode != nullptr) {
      m_containerRow->addChild(std::move(textNode));
    }
  } else {
    if (textNode != nullptr) {
      m_containerRow->addChild(std::move(textNode));
    }
    if (graphOrGaugeNode != nullptr) {
      m_containerRow->addChild(std::move(graphOrGaugeNode));
    }
    if (identityNode != nullptr) {
      m_containerRow->addChild(std::move(identityNode));
    }
  }

  setRoot(std::move(container));

  syncVisualPalette();
  m_paletteConn = paletteChanged().connect([this] {
    syncVisualPalette();
    requestRedraw();
  });
}

void SysmonWidget::syncVisualPalette() {
  if (m_chartBg != nullptr) {
    RoundedRectStyle bgStyle;
    bgStyle.fill = colorForRole(ColorRole::SurfaceContainer);
    bgStyle.softness = 0.5F;
    m_chartBg->setStyle(bgStyle);
    m_chartBg->setStyleRadius(Style::radiusSm);
  }
  if (m_graph != nullptr) {
    m_graph->setColor(currentValueColor(widgetForegroundOr(colorSpecFromRole(ColorRole::OnSurface))));
  }
  if (m_gauge != nullptr) {
    const ColorSpec base = widgetForegroundOr(colorSpecFromRole(ColorRole::OnSurface));
    m_gauge->setTrack(gaugeTrackColor(base));
  }
  const ColorSpec coreBase = widgetForegroundOr(colorSpecFromRole(ColorRole::OnSurface));
  const ColorSpec coreTrack = gaugeTrackColor(coreBase);
  const std::size_t coreCount = std::min(m_coreGauges.size(), m_lastCoreUsage.size());
  for (ProgressBar* gauge : m_coreGauges) {
    gauge->setTrack(coreTrack);
  }
  // Fills read the cached per-core values so a palette change recolors immediately instead of
  // waiting for the next 1s sample tick.
  for (std::size_t i = 0; i < coreCount; ++i) {
    m_coreGauges[i]->setFill(currentValueColor(coreBase, m_lastCoreUsage[i]));
  }
  syncValueColor();
}

void SysmonWidget::syncValueColor() {
  const Color valueColor = currentValueColor(widgetForegroundOr(colorSpecFromRole(ColorRole::OnSurface)));
  const Color iconColor = m_widgetIconColor.has_value() ? resolveColorSpec(m_widgetIconColor.value()) : valueColor;
  if (m_glyph != nullptr) {
    m_glyph->setColor(iconColor);
  }
  if (m_image != nullptr) {
    widget_custom_image::syncTint(*m_image, m_customImage, fixedColorSpec(iconColor));
  }
  if (m_customLabel != nullptr) {
    m_customLabel->setColor(iconColor);
  }
  if (m_label != nullptr) {
    m_label->setColor(valueColor);
  }
  if (m_graph != nullptr) {
    m_graph->setColor(valueColor);
  }
  if (m_gauge != nullptr) {
    m_gauge->setFill(valueColor);
  }
}

Color SysmonWidget::currentValueColor(ColorSpec baseColor, std::optional<double> value) {
  const Color base = resolveColorSpec(baseColor);
  const Color highlight = resolveColorSpec(m_highlightColor);
  const auto [activityThreshold, criticalThreshold] = currentThresholds();
  const double gradientValue = value ? *value : currentGradientValue();
  const auto factor = static_cast<float>(gradientFactor(gradientValue, activityThreshold, criticalThreshold));
  return lerpHsvChromaWeighted(base, highlight, factor);
}

void SysmonWidget::syncIdentity(Renderer& renderer) {
  const Color valueColor = currentValueColor(widgetForegroundOr(colorSpecFromRole(ColorRole::OnSurface)));
  const Color iconColor = m_widgetIconColor.has_value() ? resolveColorSpec(m_widgetIconColor.value()) : valueColor;
  if (m_image != nullptr) {
    widget_custom_image::sync(*m_image, renderer, m_customImage, m_contentScale, fixedColorSpec(iconColor));
  }
  if (m_glyph != nullptr) {
    m_glyph->setGlyphSize(Style::baseGlyphSize * m_contentScale);
    m_glyph->measure(renderer);
  }
  if (m_customLabel != nullptr) {
    m_customLabel->setFontSize((m_isVerticalBar ? Style::fontSizeCaption : Style::fontSizeBody) * fontScale());
    m_customLabel->measure(renderer);
  }
}

float SysmonWidget::iconWidth() const {
  if (m_image != nullptr) {
    return m_image->width();
  }
  return m_glyph != nullptr ? m_glyph->width() : 0.0F;
}

float SysmonWidget::iconHeight() const {
  if (m_image != nullptr) {
    return m_image->height();
  }
  return m_glyph != nullptr ? m_glyph->height() : 0.0F;
}

void SysmonWidget::setIconPosition(float x, float y) {
  if (m_image != nullptr) {
    m_image->setPosition(x, y);
  } else if (m_glyph != nullptr) {
    m_glyph->setPosition(x, y);
  }
}

LayoutSize SysmonWidget::layoutIdentityGroup(float gap) {
  if (m_identityGroup == nullptr) {
    return {};
  }

  const float iconW = iconWidth();
  const float iconH = iconHeight();
  const float customLabelW = m_customLabel != nullptr ? m_customLabel->width() : 0.0F;
  const float customLabelH = m_customLabel != nullptr ? m_customLabel->height() : 0.0F;
  const bool hasIcon = m_glyph != nullptr || m_image != nullptr;
  const bool hasCustomLabel = m_customLabel != nullptr;
  const float identityGap = hasIcon && hasCustomLabel ? gap : 0.0F;
  const bool iconFirst = m_glyphPosition == GlyphPosition::Before;

  LayoutSize size;
  if (m_isVerticalBar) {
    size.width = std::max(iconW, customLabelW);
    size.height = iconH + identityGap + customLabelH;
    const float iconY = iconFirst ? 0.0F : customLabelH + identityGap;
    const float customLabelY = iconFirst ? iconH + identityGap : 0.0F;
    setIconPosition((size.width - iconW) * 0.5F, iconY);
    if (m_customLabel != nullptr) {
      m_customLabel->setPosition((size.width - customLabelW) * 0.5F, customLabelY);
    }
  } else {
    size.width = iconW + identityGap + customLabelW;
    size.height = std::max(iconH, customLabelH);
    const float iconX = iconFirst ? 0.0F : customLabelW + identityGap;
    const float customLabelX = iconFirst ? iconW + identityGap : 0.0F;
    setIconPosition(iconX, (size.height - iconH) * 0.5F);
    if (m_customLabel != nullptr) {
      m_customLabel->setPosition(customLabelX, (size.height - customLabelH) * 0.5F);
    }
  }
  m_identityGroup->setSize(size.width, size.height);
  return size;
}

std::pair<double, double> SysmonWidget::currentThresholds() const {
  const auto& monitorConfig = m_configService.config().system.monitor;
  switch (m_stat) {
  case SysmonStat::CpuUsage:
    return {monitorConfig.cpuUsageActivityThreshold, monitorConfig.cpuUsageCriticalThreshold};
  case SysmonStat::CpuTemp:
    return {monitorConfig.cpuTempActivityThreshold, monitorConfig.cpuTempCriticalThreshold};
  case SysmonStat::CpuFreq:
    return {monitorConfig.cpuFreqActivityThreshold, monitorConfig.cpuFreqCriticalThreshold};
  case SysmonStat::GpuTemp:
    return {monitorConfig.gpuTempActivityThreshold, monitorConfig.gpuTempCriticalThreshold};
  case SysmonStat::GpuUsage:
    return {monitorConfig.gpuUsageActivityThreshold, monitorConfig.gpuUsageCriticalThreshold};
  case SysmonStat::GpuVram:
  case SysmonStat::GpuVramUsed:
    return {monitorConfig.gpuVramActivityThreshold, monitorConfig.gpuVramCriticalThreshold};
  case SysmonStat::RamUsed:
  case SysmonStat::RamPct:
    return {monitorConfig.ramPctActivityThreshold, monitorConfig.ramPctCriticalThreshold};
  case SysmonStat::SwapPct:
    return {monitorConfig.swapPctActivityThreshold, monitorConfig.swapPctCriticalThreshold};
  case SysmonStat::DiskUsedPct:
    return {monitorConfig.diskUsedPctActivityThreshold, monitorConfig.diskUsedPctCriticalThreshold};
  case SysmonStat::DiskUsed:
    return {monitorConfig.diskUsedActivityThreshold, monitorConfig.diskUsedCriticalThreshold};
  case SysmonStat::DiskFreePct:
    return {monitorConfig.diskFreePctActivityThreshold, monitorConfig.diskFreePctCriticalThreshold};
  case SysmonStat::DiskFree:
    return {monitorConfig.diskFreeActivityThreshold, monitorConfig.diskFreeCriticalThreshold};
  case SysmonStat::NetRx:
    return {monitorConfig.netRxActivityThreshold, monitorConfig.netRxCriticalThreshold};
  case SysmonStat::NetTx:
    return {monitorConfig.netTxActivityThreshold, monitorConfig.netTxCriticalThreshold};
  }
  return {monitorConfig.cpuUsageActivityThreshold, monitorConfig.cpuUsageCriticalThreshold};
}

double SysmonWidget::currentGradientValue() {
  if (m_monitor == nullptr || !m_monitor->isRunning()) {
    return 0.0;
  }

  if (m_stat == SysmonStat::DiskUsedPct || m_stat == SysmonStat::DiskUsed) {
    return std::max(static_cast<double>(m_monitor->diskUsagePercent(m_diskPath)), 0.0);
  }
  if (m_stat == SysmonStat::DiskFreePct || m_stat == SysmonStat::DiskFree) {
    return 100.0 - std::max(static_cast<double>(m_monitor->diskUsagePercent(m_diskPath)), 0.0);
  }

  const auto stats = m_monitor->latest();
  switch (m_stat) {
  case SysmonStat::CpuUsage:
    return std::max(stats.cpuUsagePercent, 0.0);
  case SysmonStat::CpuTemp:
    return stats.cpuTempAvailable ? stats.cpuTempC.value_or(0.0) : 0.0;
  case SysmonStat::CpuFreq:
    return stats.cpuFreqAvailable ? stats.cpuFreqMhz / 1000.0 : 0.0;
  case SysmonStat::GpuTemp:
    return stats.gpuTempC.value_or(0.0);
  case SysmonStat::GpuUsage:
    return stats.gpuUsagePercent.value_or(0.0);
  case SysmonStat::GpuVram:
  case SysmonStat::GpuVramUsed:
    if (stats.gpuVramUsedBytes.has_value() && stats.gpuVramTotalBytes.has_value() && *stats.gpuVramTotalBytes > 0) {
      return 100.0 * static_cast<double>(*stats.gpuVramUsedBytes) / static_cast<double>(*stats.gpuVramTotalBytes);
    }
    return 0.0;
  case SysmonStat::RamUsed:
  case SysmonStat::RamPct:
    return std::max(stats.ramUsagePercent, 0.0);
  case SysmonStat::SwapPct:
    if (stats.swapTotalMb > 0) {
      return 100.0 * static_cast<double>(stats.swapUsedMb) / static_cast<double>(stats.swapTotalMb);
    }
    return 0.0;
  case SysmonStat::NetRx:
    return std::max(m_monitor->netRxBytesPerSec(m_networkInterface) / kBytesPerMb, 0.0);
  case SysmonStat::NetTx:
    return std::max(m_monitor->netTxBytesPerSec(m_networkInterface) / kBytesPerMb, 0.0);
  case SysmonStat::DiskUsedPct:
  case SysmonStat::DiskUsed:
  case SysmonStat::DiskFreePct:
  case SysmonStat::DiskFree:
    return 0.0;
  }
  return 0.0;
}

bool SysmonWidget::syncLabelText(const std::string& raw) {
  if (m_label == nullptr) {
    return false;
  }

  if (raw == m_lastRawValue && m_isVerticalBar == m_lastLabelVertical) {
    return false;
  }

  m_lastRawValue = raw;
  m_lastLabelVertical = m_isVerticalBar;
  m_label->setText(displaySysmonLabel(raw, m_showUnits));
  requestRedraw();
  return true;
}

void SysmonWidget::syncGaugeProgress(double normalized) {
  if (m_gauge == nullptr) {
    return;
  }

  const float fillAxis = m_isVerticalBar ? m_gauge->width() : m_gauge->height();
  const float progress = (fillAxis > 0.0F && normalized * fillAxis < 1.0F) ? 0.0F : static_cast<float>(normalized);
  m_gauge->setProgress(progress);
  requestRedraw();
}

bool SysmonWidget::splitCoresActive() const {
  return m_showCpuCores && m_stat == SysmonStat::CpuUsage && m_visualization == SysmonVisualization::Gauge;
}

void SysmonWidget::syncCoreGauge() {
  if (m_coreGaugeRow == nullptr || m_monitor == nullptr) {
    return;
  }

  if (!m_monitor->isRunning()) {
    m_lastCoreUsage.clear();
    for (ProgressBar* gauge : m_coreGauges) {
      gauge->setProgress(0.0F);
    }
    return;
  }

  // Per-core ticks never advance sampledAt, so split gauges self-schedule on the sampler's own
  // fixed cadence rather than the history-driven timing the graph uses.
  m_updateTimer.start(SystemMonitorService::kCpuCoreInterval, [this] { requestUpdate(); });

  std::vector<double> cores = m_monitor->latest().cpuCoreUsagePercent;
  if (cores.empty()) {
    return;
  }

  if (cores.size() != m_coreGauges.size()) {
    rebuildCoreGauge(cores.size());
  }

  for (std::size_t i = 0; i < m_coreGauges.size(); ++i) {
    m_coreGauges[i]->setProgress(static_cast<float>(std::clamp(cores[i] / 100.0, 0.0, 1.0)));
  }
  m_lastCoreUsage = std::move(cores);
  requestRedraw();
}

void SysmonWidget::rebuildCoreGauge(std::size_t coreCount) {
  m_coreGauges.clear();
  while (!m_coreGaugeRow->children().empty()) {
    m_coreGaugeRow->removeChild(m_coreGaugeRow->children().front().get());
  }

  const ColorSpec track = gaugeTrackColor(widgetForegroundOr(colorSpecFromRole(ColorRole::OnSurface)));
  m_coreGauges.reserve(coreCount);
  for (std::size_t i = 0; i < coreCount; ++i) {
    m_coreGauges.push_back(
        static_cast<ProgressBar*>(m_coreGaugeRow->addChild(ui::progressBar({.track = track, .progress = 0.0F})))
    );
  }
}

void SysmonWidget::doLayout(Renderer& renderer, float containerWidth, float containerHeight) {
  auto* rootNode = root();
  if (rootNode == nullptr
      || m_containerRow == nullptr
      || (m_showGlyph && m_glyph == nullptr && m_image == nullptr)
      || (!m_customLabelText.empty() && m_customLabel == nullptr)) {
    return;
  }

  const bool isVerticalBar = containerHeight > containerWidth;
  const bool orientationChanged = m_isVerticalBar != isVerticalBar;
  m_isVerticalBar = isVerticalBar;
  m_containerRow->setDirection(isVerticalBar ? FlexDirection::Vertical : FlexDirection::Horizontal);

  syncVisualPalette();
  syncIdentity(renderer);

  const float gap = Style::spaceXs * m_contentScale;
  const LayoutSize identitySize = layoutIdentityGroup(gap);
  const bool hasIdentity = m_identityGroup != nullptr;
  const float baseSize = Style::fontSizeBody * m_contentScale;

  if (m_label != nullptr) {
    // TextAlign is logical (End is the left edge in RTL); keep values physically right-aligned in both directions.
    const TextAlign rightAlign = Style::rtl() ? TextAlign::Start : TextAlign::End;
    m_label->setTextAlign(isVerticalBar ? TextAlign::Center : rightAlign);
    if (orientationChanged || m_lastRawValue.empty()) {
      syncLabelText(m_lastRawValue.empty() ? formatValue() : m_lastRawValue);
    }
    m_label->setFontSize((isVerticalBar ? Style::fontSizeCaption : Style::fontSizeBody) * fontScale());
    m_label->measure(renderer);
  }
  const float labelW = m_label != nullptr ? m_label->width() : 0.0F;
  const float labelH = m_label != nullptr ? m_label->height() : 0.0F;

  Node* visualizationNode = nullptr;
  float visualizationW = 0.0F;
  float visualizationH = 0.0F;
  const float gaugeStem = hasIdentity ? std::round(baseSize * 0.85F) : std::round(baseSize * 1.2F);
  if (m_visualization == SysmonVisualization::Gauge && m_coreGaugeRow != nullptr) {
    const float coreThickness = std::max(2.0F, roundf(baseSize * 0.2F));
    const float coreGap = kCoreGaugeGap * m_contentScale;
    m_coreGaugeRow->setDirection(isVerticalBar ? FlexDirection::Vertical : FlexDirection::Horizontal);
    if (!m_coreGauges.empty()) {
      const auto coreCount = static_cast<float>(m_coreGauges.size());
      const float coresExtent = coreCount * coreThickness + (coreCount - 1.0F) * coreGap;
      if (isVerticalBar) {
        visualizationW = std::max(identitySize.width, gaugeStem);
        visualizationH = coresExtent;
      } else {
        visualizationW = coresExtent;
        visualizationH = gaugeStem;
      }
      for (ProgressBar* gauge : m_coreGauges) {
        gauge->setOrientation(isVerticalBar ? ProgressBarOrientation::Horizontal : ProgressBarOrientation::Vertical);
        gauge->setRadius(coreThickness / 2.0F);
        const float gaugeW = isVerticalBar ? visualizationW : coreThickness;
        const float gaugeH = isVerticalBar ? coreThickness : visualizationH;
        gauge->setSize(gaugeW, gaugeH);
      }
      m_coreGaugeRow->setSize(visualizationW, visualizationH);
      visualizationNode = m_coreGaugeRow;
    }
  } else if (m_visualization == SysmonVisualization::Gauge && m_gauge != nullptr) {
    const float gaugeThickness = std::max(3.0F, roundf(baseSize * 0.3F));
    if (isVerticalBar) {
      visualizationW = std::max(identitySize.width, gaugeStem);
      visualizationH = gaugeThickness;
      m_gauge->setOrientation(ProgressBarOrientation::Horizontal);
      m_gauge->setRadius(visualizationH / 2.0F);
    } else {
      visualizationW = gaugeThickness;
      visualizationH = gaugeStem;
      m_gauge->setOrientation(ProgressBarOrientation::Vertical);
      m_gauge->setRadius(visualizationW / 2.0F);
    }
    m_gauge->setSize(visualizationW, visualizationH);
    visualizationNode = m_gauge;
  } else if (m_visualization == SysmonVisualization::Graph && m_chartBg != nullptr) {
    visualizationW =
        isVerticalBar ? std::min(50.0F * m_contentScale, std::max(1.0F, containerWidth)) : 50.0F * m_contentScale;
    visualizationH = hasIdentity ? identitySize.height : std::round(baseSize * 1.2F);
    m_chartBg->setSize(visualizationW, visualizationH);
    if (m_graph != nullptr) {
      m_graph->setPosition(0.0F, 0.0F);
      m_graph->setSize(visualizationW, visualizationH);
    }
    visualizationNode = m_chartBg;
  }

  float cursor = 0.0F;
  bool hasPrevious = false;
  const auto nextPosition = [&](float extent) {
    if (hasPrevious) {
      cursor += gap;
    }
    const float position = cursor;
    cursor += extent;
    hasPrevious = true;
    return position;
  };

  if (isVerticalBar) {
    const float contentW = std::max({identitySize.width, visualizationW, labelW});
    const auto placeIdentity = [&] {
      if (!hasIdentity) {
        return;
      }
      const float y = nextPosition(identitySize.height);
      m_identityGroup->setPosition((contentW - identitySize.width) * 0.5F, y);
    };
    const auto placeVisualization = [&] {
      if (visualizationNode == nullptr) {
        return;
      }
      const float y = nextPosition(visualizationH);
      visualizationNode->setPosition(std::round((contentW - visualizationW) * 0.5F), y);
    };
    const auto placeValue = [&] {
      if (m_label == nullptr) {
        return;
      }
      const float y = nextPosition(labelH);
      m_label->setPosition((contentW - labelW) * 0.5F, y);
    };
    if (m_glyphPosition == GlyphPosition::Before) {
      placeIdentity();
      placeVisualization();
      placeValue();
    } else {
      placeValue();
      placeVisualization();
      placeIdentity();
    }
    m_containerRow->setSize(contentW, cursor);
    rootNode->setSize(contentW, cursor);
  } else {
    const float contentH = std::max({identitySize.height, visualizationH, labelH});
    const auto placeIdentity = [&] {
      if (!hasIdentity) {
        return;
      }
      const float x = nextPosition(identitySize.width);
      m_identityGroup->setPosition(x, (contentH - identitySize.height) * 0.5F);
    };
    const auto placeVisualization = [&] {
      if (visualizationNode == nullptr) {
        return;
      }
      const float x = nextPosition(visualizationW);
      visualizationNode->setPosition(x, std::round((contentH - visualizationH) * 0.5F));
    };
    const auto placeValue = [&] {
      if (m_label == nullptr) {
        return;
      }
      const float x = nextPosition(labelW);
      m_label->setPosition(x, (contentH - labelH) * 0.5F);
    };
    if (m_glyphPosition == GlyphPosition::Before) {
      placeIdentity();
      placeVisualization();
      placeValue();
    } else {
      placeValue();
      placeVisualization();
      placeIdentity();
    }
    m_containerRow->setSize(cursor, contentH);
    rootNode->setSize(cursor, contentH);
  }

  // Peek reveals the visualization and value together; the identity group is the always-visible glyph slot.
  const float identityMain = hasIdentity ? (isVerticalBar ? identitySize.height : identitySize.width) : 0.0F;
  const float peekOffset = applyPeek(cursor, identityMain, m_glyphPosition, isVerticalBar);
  m_containerRow->setPosition(isVerticalBar ? 0.0F : peekOffset, isVerticalBar ? peekOffset : 0.0F);

  if (m_gauge != nullptr) {
    syncGaugeProgress(currentNormalized());
    syncValueColor();
  }
}

void SysmonWidget::doUpdate(Renderer& renderer) {
  if ((m_showGlyph && m_glyph == nullptr && m_image == nullptr)
      || (!m_customLabelText.empty() && m_customLabel == nullptr)) {
    return;
  }

  const std::string value = formatValue();
  syncValueColor();
  if (m_label != nullptr) {
    m_label->setFontSize((m_isVerticalBar ? Style::fontSizeCaption : Style::fontSizeBody) * fontScale());
    if (syncLabelText(value)) {
      m_label->measure(renderer);
    }
  }

  if (auto* rootNode = root(); rootNode != nullptr) {
    static_cast<InputArea*>(rootNode)->setTooltip(buildTooltipRows(value));
  }

  if (m_visualization == SysmonVisualization::Gauge) {
    if (splitCoresActive()) {
      syncCoreGauge();
      return;
    }
    syncGaugeProgress(currentNormalized());
  } else if (m_visualization == SysmonVisualization::Graph) {
    if (m_monitor != nullptr && m_monitor->isRunning()) {
      updateGraph(renderer);
    } else {
      clearGraph();
    }
  }

  if (m_monitor != nullptr && m_monitor->isRunning()) {
    scheduleNextUpdate(m_monitor->latest().sampledAt);
  }
}

void SysmonWidget::onFrameTick(float deltaMs) {
  (void)deltaMs;
  if (m_graph == nullptr || m_scrollProgress >= 1.0F) {
    m_redrawLimiter.reset();
    return;
  }
  if (!m_redrawLimiter.shouldStep([this] { requestRedraw(); })) {
    return;
  }
  m_scrollProgress = scrollProgressForSample(m_lastSampleAt);
  m_graph->setScroll(m_scrollProgress);
  if (m_scrollProgress < 1.0F) {
    requestRedraw();
  } else {
    m_redrawLimiter.reset();
  }
}

bool SysmonWidget::needsFrameTick() const {
  return m_visualization == SysmonVisualization::Graph && m_scrollProgress < 1.0F;
}

void SysmonWidget::scheduleNextUpdate(std::chrono::steady_clock::time_point latestSampleAt) {
  if (latestSampleAt == std::chrono::steady_clock::time_point{}) {
    m_updateTimer.start(kInitialSampleRetryDelay, [this] { requestUpdate(); });
    return;
  }

  const auto now = std::chrono::steady_clock::now();
  const auto nextExpectedAt = latestSampleAt + historyInterval(m_monitor) + kSamplePublishSlack;
  const auto delay = now < nextExpectedAt ? std::chrono::duration_cast<std::chrono::milliseconds>(nextExpectedAt - now)
                                          : kSampleRetryDelay;
  m_updateTimer.start(delay, [this] { requestUpdate(); });
}

void SysmonWidget::clearGraph() {
  if (m_graph == nullptr || !m_graphInitialized) {
    return;
  }

  m_graph->setValues({});
  m_graphInitialized = false;
  m_lastSampleAt = {};
  m_scrollProgress = 1.0F;
  requestRedraw();
}

void SysmonWidget::updateGraph(Renderer& renderer) {
  if (m_graph == nullptr || m_monitor == nullptr || !m_monitor->isRunning()) {
    return;
  }

  const auto latestSampleAt = m_monitor->latest().sampledAt;
  const bool newData = latestSampleAt != m_lastSampleAt;
  if (!newData && m_graphInitialized) {
    return;
  }

  std::vector<float> data;
  if (isDiskStat(m_stat)) {
    data = m_monitor->diskHistory(m_diskPath, kHistorySamples);
    if (data.size() < 4) {
      return;
    }
    for (float& sample : data) {
      if (m_stat == SysmonStat::DiskFreePct || m_stat == SysmonStat::DiskFree) {
        sample = std::clamp((100.0F - sample) / 100.0F, 0.0F, 1.0F);
      } else {
        sample = std::clamp(sample / 100.0F, 0.0F, 1.0F);
      }
    }
  } else {
    const auto hist = m_monitor->history(kHistorySamples);
    if (hist.size() < 4) {
      return;
    }
    data.resize(hist.size());
    for (std::size_t i = 0; i < hist.size(); ++i) {
      data[i] = static_cast<float>(
          std::clamp(normalizedFromStats(m_stat, hist[i], m_tempMin, m_tempMax, m_networkInterface), 0.0, 1.0)
      );
    }
  }
  m_graph->setValues(std::move(data));
  m_graph->sync(renderer);
  m_graphInitialized = true;
  m_lastSampleAt = latestSampleAt;
  m_scrollProgress = scrollProgressForSample(m_lastSampleAt);
  m_graph->setScroll(m_scrollProgress);
  requestRedraw();
}

float SysmonWidget::scrollProgressForSample(std::chrono::steady_clock::time_point sampledAt) const {
  if (sampledAt == std::chrono::steady_clock::time_point{}) {
    return 1.0F;
  }

  const auto sampleInterval = historyInterval(m_monitor);
  if (sampleInterval.count() <= 0) {
    return 1.0F;
  }

  const auto elapsed = std::chrono::steady_clock::now() - sampledAt;
  const auto clamped = std::clamp(elapsed, std::chrono::steady_clock::duration::zero(), sampleInterval);
  return std::chrono::duration<float>(clamped).count() / std::chrono::duration<float>(sampleInterval).count();
}

double SysmonWidget::normalizedFromStats(
    SysmonStat stat, const SystemStats& stats, double& tempMin, double& tempMax, std::string_view networkInterface
) {
  switch (stat) {
  case SysmonStat::CpuUsage:
    return stats.cpuUsagePercent / 100.0;

  case SysmonStat::CpuTemp:
    if (stats.cpuTempAvailable && stats.cpuTempC.has_value()) {
      const double temp = *stats.cpuTempC;
      tempMin = std::min(tempMin, temp);
      tempMax = std::max(tempMax, temp);
      const double range = tempMax - tempMin;
      if (range <= 0.0) {
        return 0.5;
      }
      return std::clamp((temp - tempMin) / range, 0.0, 1.0);
    }
    return 0.0;

  case SysmonStat::CpuFreq: {
    const double maxF = stats.cpuMaxFreqMhz.value_or(0.0);
    return stats.cpuFreqAvailable
        ? std::clamp(stats.cpuFreqMhz / (maxF > 0.0 ? maxF : kFreqFallbackCeilingMhz), 0.0, 1.0)
        : 0.0;
  }

  case SysmonStat::GpuTemp:
    if (stats.gpuTempC.has_value()) {
      const double temp = *stats.gpuTempC;
      tempMin = std::min(tempMin, temp);
      tempMax = std::max(tempMax, temp);
      const double range = tempMax - tempMin;
      if (range <= 0.0) {
        return 0.5;
      }
      return std::clamp((temp - tempMin) / range, 0.0, 1.0);
    }
    return 0.0;

  case SysmonStat::GpuUsage:
    if (stats.gpuUsagePercent.has_value()) {
      return *stats.gpuUsagePercent / 100.0;
    }
    return 0.0;

  case SysmonStat::GpuVram:
  case SysmonStat::GpuVramUsed:
    if (stats.gpuVramUsedBytes.has_value() && stats.gpuVramTotalBytes.has_value() && *stats.gpuVramTotalBytes > 0) {
      return static_cast<double>(*stats.gpuVramUsedBytes) / static_cast<double>(*stats.gpuVramTotalBytes);
    }
    return 0.0;

  case SysmonStat::RamUsed:
    if (stats.ramTotalMb > 0) {
      return static_cast<double>(stats.ramUsedMb) / static_cast<double>(stats.ramTotalMb);
    }
    return 0.0;

  case SysmonStat::RamPct:
    return stats.ramUsagePercent / 100.0;

  case SysmonStat::SwapPct:
    if (stats.swapTotalMb > 0) {
      return static_cast<double>(stats.swapUsedMb) / static_cast<double>(stats.swapTotalMb);
    }
    return 0.0;

  case SysmonStat::NetRx: {
    const double value = networkInterface.empty() ? stats.netRxBytesPerSec : [&stats, networkInterface] {
      if (const auto it = stats.netThroughputByInterface.find(std::string(networkInterface));
          it != stats.netThroughputByInterface.end()) {
        return it->second.rxBytesPerSec;
      }
      return 0.0;
    }();
    tempMax = std::max(tempMax, value);
    return tempMax > 0.0 ? std::clamp(value / tempMax, 0.0, 1.0) : 0.0;
  }

  case SysmonStat::NetTx: {
    const double value = networkInterface.empty() ? stats.netTxBytesPerSec : [&stats, networkInterface] {
      if (const auto it = stats.netThroughputByInterface.find(std::string(networkInterface));
          it != stats.netThroughputByInterface.end()) {
        return it->second.txBytesPerSec;
      }
      return 0.0;
    }();
    tempMax = std::max(tempMax, value);
    return tempMax > 0.0 ? std::clamp(value / tempMax, 0.0, 1.0) : 0.0;
  }

  case SysmonStat::DiskUsedPct:
  case SysmonStat::DiskUsed:
  case SysmonStat::DiskFreePct:
  case SysmonStat::DiskFree:
    return 0.0;
  }
  return 0.0;
}

double SysmonWidget::currentNormalized() {
  if (m_monitor == nullptr || !m_monitor->isRunning()) {
    return 0.0;
  }

  if (m_stat == SysmonStat::DiskUsedPct || m_stat == SysmonStat::DiskUsed) {
    return std::clamp(static_cast<double>(m_monitor->diskUsagePercent(m_diskPath)) / 100.0, 0.0, 1.0);
  }
  if (m_stat == SysmonStat::DiskFreePct || m_stat == SysmonStat::DiskFree) {
    return std::clamp((100.0 - static_cast<double>(m_monitor->diskUsagePercent(m_diskPath))) / 100.0, 0.0, 1.0);
  }

  return std::clamp(
      normalizedFromStats(m_stat, m_monitor->latest(), m_tempMin, m_tempMax, m_networkInterface), 0.0, 1.0
  );
}

std::string SysmonWidget::formatValue() const {
  if (m_monitor == nullptr || !m_monitor->isRunning()) {
    return "--";
  }

  return formatValueFor(m_stat, m_monitor->latest()).value_or("--");
}

std::optional<std::string> SysmonWidget::formatValueFor(SysmonStat stat, const SystemStats& stats) const {
  if (m_monitor == nullptr || !m_monitor->isRunning()) {
    return std::nullopt;
  }

  if (stat == SysmonStat::DiskUsedPct) {
    return std::format("{:.0F}%", m_monitor->diskUsagePercent(m_diskPath));
  }
  if (stat == SysmonStat::DiskUsed) {
    const auto total = m_monitor->diskTotalBytes(m_diskPath);
    const auto free = m_monitor->diskFreeBytes(m_diskPath);
    if (total == 0) {
      return std::nullopt;
    }
    return FormatUnits::formatBinaryBytesAsGib(total - free);
  }
  if (stat == SysmonStat::DiskFreePct) {
    return std::format("{:.0F}%", 100.0 - m_monitor->diskUsagePercent(m_diskPath));
  }
  if (stat == SysmonStat::DiskFree) {
    const auto avail = m_monitor->diskAvailBytes(m_diskPath);
    if (avail == 0) {
      return std::nullopt;
    }
    return FormatUnits::formatBinaryBytesAsGib(avail);
  }

  const bool fahrenheit = m_configService.config().system.monitor.temperatureUnit == TemperatureUnit::Fahrenheit;
  switch (stat) {
  case SysmonStat::CpuUsage:
    return std::format("{:.0F}%", stats.cpuUsagePercent);

  case SysmonStat::CpuTemp:
    if (stats.cpuTempAvailable && stats.cpuTempC.has_value()) {
      return FormatUnits::formatTemperature(*stats.cpuTempC, fahrenheit);
    }
    return std::nullopt;
  case SysmonStat::CpuFreq:
    if (stats.cpuFreqAvailable) {
      return std::format("{:.1f} GHz", stats.cpuFreqMhz / 1000.0);
    }
    return std::nullopt;
  case SysmonStat::GpuTemp:
    if (stats.gpuTempC.has_value()) {
      return FormatUnits::formatTemperature(*stats.gpuTempC, fahrenheit);
    }
    return std::nullopt;

  case SysmonStat::GpuUsage:
    if (stats.gpuUsagePercent.has_value()) {
      return std::format("{:.0F}%", *stats.gpuUsagePercent);
    }
    return std::nullopt;

  case SysmonStat::GpuVram:
    if (stats.gpuVramUsedBytes.has_value() && stats.gpuVramTotalBytes.has_value() && *stats.gpuVramTotalBytes > 0) {
      return std::format(
          "{:.0F}%",
          100.0 * static_cast<double>(*stats.gpuVramUsedBytes) / static_cast<double>(*stats.gpuVramTotalBytes)
      );
    }
    return std::nullopt;

  case SysmonStat::GpuVramUsed:
    if (stats.gpuVramUsedBytes.has_value()) {
      return FormatUnits::formatBinaryBytesAsGib(*stats.gpuVramUsedBytes);
    }
    return std::nullopt;

  case SysmonStat::RamUsed:
    return FormatUnits::formatBinaryMib(stats.ramUsedMb);

  case SysmonStat::RamPct:
    return std::format("{:.0F}%", stats.ramUsagePercent);

  case SysmonStat::SwapPct:
    if (stats.swapTotalMb > 0) {
      return std::format(
          "{:.0F}%", 100.0 * static_cast<double>(stats.swapUsedMb) / static_cast<double>(stats.swapTotalMb)
      );
    }
    return std::nullopt;

  case SysmonStat::NetRx:
    return FormatUnits::formatDecimalBytesPerSecond(
        netRxFromStats(stats, m_networkInterface), m_networkSpeedUnit, m_networkSpeedLabelStyle,
        m_networkSpeedDecimalPlaces
    );

  case SysmonStat::NetTx:
    return FormatUnits::formatDecimalBytesPerSecond(
        netTxFromStats(stats, m_networkInterface), m_networkSpeedUnit, m_networkSpeedLabelStyle,
        m_networkSpeedDecimalPlaces
    );

  case SysmonStat::DiskUsedPct:
  case SysmonStat::DiskUsed:
  case SysmonStat::DiskFreePct:
  case SysmonStat::DiskFree:
    break; // handled above
  }

  return std::nullopt;
}

bool SysmonWidget::statAvailableForTooltip(SysmonStat stat, const SystemStats& stats) const {
  const auto& monitorConfig = m_configService.config().system.monitor;
  const bool sampled = stats.sampledAt != std::chrono::steady_clock::time_point{};

  switch (stat) {
  case SysmonStat::CpuUsage:
    return monitorConfig.cpuPollSeconds > 0.0F && sampled;
  case SysmonStat::CpuTemp:
    return monitorConfig.cpuPollSeconds > 0.0F && stats.cpuTempAvailable && stats.cpuTempC.has_value();
  case SysmonStat::CpuFreq:
    return monitorConfig.cpuPollSeconds > 0.0F && stats.cpuFreqAvailable;
  case SysmonStat::GpuTemp:
    return monitorConfig.gpuPollSeconds > 0.0F && stats.gpuTempC.has_value();
  case SysmonStat::GpuUsage:
    return monitorConfig.gpuPollSeconds > 0.0F && stats.gpuUsagePercent.has_value();
  case SysmonStat::GpuVram:
  case SysmonStat::GpuVramUsed:
    return monitorConfig.gpuPollSeconds > 0.0F
        && stats.gpuVramUsedBytes.has_value()
        && stats.gpuVramTotalBytes.has_value()
        && *stats.gpuVramTotalBytes > 0;
  case SysmonStat::RamUsed:
  case SysmonStat::RamPct:
    return monitorConfig.memoryPollSeconds > 0.0F && stats.ramTotalMb > 0;
  case SysmonStat::SwapPct:
    return monitorConfig.diskPollSeconds > 0.0F && stats.swapTotalMb > 0;
  case SysmonStat::DiskUsedPct:
  case SysmonStat::DiskUsed:
  case SysmonStat::DiskFreePct:
  case SysmonStat::DiskFree:
    return monitorConfig.diskPollSeconds > 0.0F
        && m_monitor != nullptr
        && !m_diskPath.empty()
        && !m_monitor->diskHistory(m_diskPath, 1).empty();
  case SysmonStat::NetRx:
  case SysmonStat::NetTx:
    return monitorConfig.networkPollSeconds > 0.0F
        && sampled
        && (m_networkInterface.empty() || stats.netThroughputByInterface.contains(m_networkInterface));
  }

  return false;
}

std::vector<TooltipRow> SysmonWidget::buildTooltipRows(const std::string& currentValue) const {
  std::vector<TooltipRow> rows;
  rows.push_back({statDisplayName(m_stat), currentValue});

  if (m_monitor == nullptr || !m_monitor->isRunning()) {
    return rows;
  }

  const SystemStats stats = m_monitor->latest();
  for (const SysmonStat stat : kTooltipStats) {
    if (stat == m_stat) {
      continue;
    }
    if (!statAvailableForTooltip(stat, stats)) {
      continue;
    }
    if (auto value = formatValueFor(stat, stats); value.has_value()) {
      rows.push_back({statDisplayName(stat), std::move(*value)});
    }
  }

  return rows;
}

const char* SysmonWidget::glyphName(SysmonStat stat) {
  switch (stat) {
  case SysmonStat::CpuUsage:
    return "cpu-usage";
  case SysmonStat::CpuTemp:
    return "cpu-temperature";
  case SysmonStat::CpuFreq:
    return "performance";
  case SysmonStat::GpuTemp:
    return "temperature";
  case SysmonStat::GpuUsage:
    return "gpu-usage";
  case SysmonStat::GpuVram:
  case SysmonStat::GpuVramUsed:
  case SysmonStat::RamUsed:
  case SysmonStat::RamPct:
    return "memory";
  case SysmonStat::SwapPct:
  case SysmonStat::DiskUsedPct:
  case SysmonStat::DiskUsed:
  case SysmonStat::DiskFreePct:
  case SysmonStat::DiskFree:
    return "storage";
  case SysmonStat::NetRx:
    return "download";
  case SysmonStat::NetTx:
    return "upload";
  }
  return "cpu-usage";
}
