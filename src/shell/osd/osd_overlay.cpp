#include "shell/osd/osd_overlay.h"

#include "compositors/compositor_platform.h"
#include "config/config_service.h"
#include "config/config_types.h"
#include "core/deferred_call.h"
#include "core/log.h"
#include "core/ui_phase.h"
#include "ipc/ipc_arg_parse.h"
#include "ipc/ipc_service.h"
#include "render/core/render_math.h"
#include "render/core/renderer.h"
#include "render/render_context.h"
#include "render/scene/node.h"
#include "shell/surface/edge_inset.h"
#include "ui/builders.h"
#include "ui/palette.h"
#include "ui/style.h"
#include "wayland/surface.h"
#include "wayland/wayland_connection.h"

#include <algorithm>
#include <cmath>
#include <nlohmann/json.hpp>

namespace {

  constexpr Logger kLog("osd");

  // Keep a transparent texel below a bottom-anchored card even if the
  // compositor repeats or drops the last row of a fractional viewport.
  constexpr int kBottomPadding = 2;

  enum class OsdRevealDir { FromLeft, FromRight, FromTop, FromBottom };

  float osdContentOpacity(float reveal) {
    const float v = std::clamp(reveal, 0.0F, 1.0F);
    if (v <= 0.15F) {
      return 0.0F;
    }
    return std::clamp((v - 0.15F) / 0.85F, 0.0F, 1.0F);
  }

  float osdUiScale(const ConfigService* config) {
    if (config == nullptr) {
      return 1.0F;
    }
    const auto& accessibility = config->config().accessibility;
    const auto& osd = config->config().osd;
    return std::max(0.1F, accessibility.uiScale * osd.scale);
  }

  bool isOsdKindEnabled(const OsdKindsConfig& kinds, OsdKind kind) {
    switch (kind) {
    case OsdKind::Volume:
      return kinds.volume && kinds.volumeOutput;
    case OsdKind::Microphone:
      return kinds.volume && kinds.volumeInput;
    case OsdKind::Brightness:
      return kinds.brightness;
    case OsdKind::Wifi:
      return kinds.wifi;
    case OsdKind::Bluetooth:
      return kinds.bluetooth;
    case OsdKind::PowerProfile:
      return kinds.powerProfile;
    case OsdKind::Caffeine:
      return kinds.caffeine;
    case OsdKind::NightLight:
      return kinds.nightlight;
    case OsdKind::Dnd:
      return kinds.dnd;
    case OsdKind::LockKeys:
      return kinds.lockKeys;
    case OsdKind::KeyboardLayout:
      return kinds.keyboardLayout;
    case OsdKind::Media:
      return kinds.media;
    case OsdKind::MediaVolume:
      return kinds.mediaVolume;
    case OsdKind::Privacy:
      return kinds.privacy;
    case OsdKind::KeyboardBacklight:
      return kinds.keyboardBacklight;
    case OsdKind::Custom:
      return kinds.custom;
    }
    return true;
  }

  float osdBackgroundOpacity(const ConfigService* config) {
    if (config == nullptr) {
      return 0.97F;
    }
    return std::clamp(config->config().osd.backgroundOpacity, 0.0F, 1.0F);
  }

  ColorSpec osdBorderColor(const ConfigService* config) {
    if (config == nullptr) {
      return colorSpecFromRole(ColorRole::OutlineVariant);
    }
    return config->config().osd.borderColor;
  }

  float osdBorderWidth(const ConfigService* config, float scale) {
    if (config == nullptr) {
      return Style::borderWidth * scale;
    }
    const auto& osd = config->config().osd;
    return osd.border ? std::max(0.0F, osd.borderWidth) * scale : 0.0F;
  }

  bool isVerticalOrientation(const std::string& orientation) { return orientation == "vertical"; }

  std::string effectiveOsdOrientation(const OsdContent& content, const std::string& configOrientation) {
    if (!content.showProgress) {
      return "horizontal";
    }
    return configOrientation.empty() ? "horizontal" : configOrientation;
  }

  std::string effectiveOsdPosition(
      const std::string& effectiveOrientation, const std::string& horizontalPosition,
      const std::string& verticalPosition
  ) {
    if (isVerticalOrientation(effectiveOrientation)) {
      return verticalPosition.empty() ? "top_center" : verticalPosition;
    }
    return horizontalPosition.empty() ? "top_center" : horizontalPosition;
  }

  // Base units at ui_scale=1; passive overlay (no hit targets), between bar and old OSD size.
  float horizontalCardLength(float s) {
    return (Style::controlHeight * 6 + Style::spaceMd + Style::spaceSm + Style::spaceXs) * s;
  }

  // Card size and position are whole pixels; a fractional card blurs its border.
  float cardWidth(float s, const std::string& orientation) {
    if (isVerticalOrientation(orientation)) {
      return std::round((Style::controlHeight + Style::spaceLg + Style::spaceMd) * s);
    }
    return std::round(horizontalCardLength(s));
  }

  float cardHeight(float s, const std::string& orientation, bool showProgress) {
    if (isVerticalOrientation(orientation)) {
      if (!showProgress) {
        return std::round((Style::controlHeight * 2 + Style::spaceLg + Style::spaceSm) * s);
      }
      return std::round(horizontalCardLength(s));
    }
    return std::round((Style::controlHeight + Style::spaceSm) * s);
  }

  std::uint32_t osdSurfaceWidth(float s, const std::string& orientation, float innerPadX) {
    const float w = cardWidth(s, orientation) + innerPadX * 2.0F;
    return static_cast<std::uint32_t>(std::max(1, static_cast<int>(std::ceil(w))));
  }

  std::uint32_t osdSurfaceHeight(float s, const std::string& orientation, bool showProgress) {
    const float h = cardHeight(s, orientation, showProgress) + Style::spaceLg * s;
    return static_cast<std::uint32_t>(std::max(1, static_cast<int>(std::ceil(h))));
  }

  float glyphSize(float s) { return (Style::fontSizeTitle + Style::borderWidth * 4) * s; }

  float valueFontSize(float s) { return Style::fontSizeBody * s; }

  float progressHeight(float s) { return (Style::spaceXs + Style::borderWidth * 2) * s; }

  float verticalProgressWidth(float s) { return progressHeight(s) * 1.75F; }

  float cardPadding(float s) { return Style::spaceMd * s; }

  float innerGap(float s) { return (Style::spaceSm + Style::spaceXs * 0.5F) * s; }

  float osdCardRadius(float cw, float ch, float layoutScale) {
    const float maxR = std::min(cw, ch) * 0.5F;
    return std::min(maxR, Style::scaledRadiusXl(layoutScale));
  }

  float osdProgressRadius(float layoutScale) {
    const float ph = progressHeight(layoutScale);
    return std::min(ph * 0.5F, Style::scaledRadiusSm(layoutScale));
  }

  bool isBottomPosition(const std::string& position) { return position.starts_with("bottom_"); }

  bool isCenterPosition(const std::string& position) { return position.starts_with("center_") || position == "center"; }

  bool isLeftPosition(const std::string& position) { return position.ends_with("_left"); }

  bool isRightPosition(const std::string& position) { return position.ends_with("_right"); }

  float cardBaseX(float surfaceWidth, float cardW, float pixelScale) {
    return snapToBufferPixel((surfaceWidth - cardW) * 0.5F, pixelScale);
  }

  float cardBaseYForPosition(const std::string& position, float surfaceHeight, float cardH, float pixelScale) {
    if (isBottomPosition(position)) {
      return std::max(0.0F, surfaceHeight - cardH - kBottomPadding);
    }
    if (isCenterPosition(position)) {
      return snapToBufferPixel((surfaceHeight - cardH) * 0.5F, pixelScale);
    }
    return 0.0F;
  }

  OsdRevealDir revealDirForPosition(const std::string& position) {
    if (isLeftPosition(position)) {
      return OsdRevealDir::FromLeft;
    }
    if (isRightPosition(position)) {
      return OsdRevealDir::FromRight;
    }
    if (isBottomPosition(position)) {
      return OsdRevealDir::FromBottom;
    }
    return OsdRevealDir::FromTop;
  }

} // namespace

OsdContent customOsdContent(std::string icon, std::string value, std::optional<double> progress, bool inactive) {
  return OsdContent{
      .kind = OsdKind::Custom,
      .icon = std::move(icon),
      .value = std::move(value),
      .progress = static_cast<float>(std::clamp(progress.value_or(0.0), 0.0, 1.0)),
      .showProgress = progress.has_value(),
      .inactive = inactive,
  };
}

OsdOverlay::OsdOverlay() = default;

OsdOverlay::~OsdOverlay() = default;

void OsdOverlay::initialize(
    WaylandConnection& wayland, CompositorPlatform& platform, ConfigService* config, RenderContext* renderContext
) {
  m_wayland = &wayland;
  m_platform = &platform;
  m_config = config;
  m_renderContext = renderContext;
  m_lastConfiguredEnabled = m_config == nullptr || m_config->config().osd.enabled;
}

void OsdOverlay::registerIpc(IpcService& ipc) {
  ipc.bind(noctalia::cli::msg::osdEnable, [this](const std::string& args) -> std::string {
    if (!noctalia::ipc::splitWords(args).empty()) {
      return "error: osd-enable takes no arguments\n";
    }
    setEnabledOverride(true);
    return "ok\n";
  });
  ipc.bind(noctalia::cli::msg::osdDisable, [this](const std::string& args) -> std::string {
    if (!noctalia::ipc::splitWords(args).empty()) {
      return "error: osd-disable takes no arguments\n";
    }
    setEnabledOverride(false);
    return "ok\n";
  });
  ipc.bind(noctalia::cli::msg::osdToggle, [this](const std::string& args) -> std::string {
    if (!noctalia::ipc::splitWords(args).empty()) {
      return "error: osd-toggle takes no arguments\n";
    }
    setEnabledOverride(!isEnabled());
    return isEnabled() ? "on\n" : "off\n";
  });
  ipc.bind(noctalia::cli::msg::osdShow, [this](const std::string& args) -> std::string {
    const std::string input = StringUtils::trim(args);
    if (input.empty()) {
      return "error: osd-show requires <icon> [value] or <json-payload>\n";
    }

    std::string icon;
    std::string value;
    std::optional<double> progress;
    bool inactive = false;

    if (input.front() == '{') {
      const nlohmann::json payload = nlohmann::json::parse(input, nullptr, false);
      if (payload.is_discarded() || !payload.is_object()) {
        return "error: osd-show JSON payload must be an object\n";
      }
      if (const auto it = payload.find("icon"); it != payload.end()) {
        if (!it->is_string()) {
          return "error: osd-show field 'icon' must be a string\n";
        }
        icon = it->get<std::string>();
      }
      if (const auto it = payload.find("value"); it != payload.end()) {
        if (!it->is_string()) {
          return "error: osd-show field 'value' must be a string\n";
        }
        value = it->get<std::string>();
      }
      if (const auto it = payload.find("progress"); it != payload.end()) {
        if (!it->is_number()) {
          return "error: osd-show field 'progress' must be a number\n";
        }
        progress = it->get<double>();
      }
      if (const auto it = payload.find("inactive"); it != payload.end()) {
        if (!it->is_boolean()) {
          return "error: osd-show field 'inactive' must be a boolean\n";
        }
        inactive = it->get<bool>();
      }
    } else {
      const std::size_t split = input.find_first_of(" \t");
      icon = input.substr(0, split);
      if (split != std::string::npos) {
        value = StringUtils::trim(input.substr(split));
      }
    }

    if (icon.empty()) {
      return "error: osd-show requires a non-empty icon\n";
    }
    show(customOsdContent(std::move(icon), std::move(value), progress, inactive));
    return "ok\n";
  });
}

bool OsdOverlay::isEnabled() const noexcept {
  const bool configuredEnabled = m_config == nullptr || m_config->config().osd.enabled;
  return m_runtimeEnabledOverride.value_or(configuredEnabled);
}

void OsdOverlay::setEnabledOverride(bool enabled) {
  m_runtimeEnabledOverride = enabled;
  if (!enabled) {
    destroySurfaces();
  }
}

void OsdOverlay::requestRedraw() {
  for (auto& inst : m_instances) {
    if (inst->surface != nullptr) {
      inst->surface->requestRedraw();
    }
  }
}

void OsdOverlay::requestLayout() {
  for (auto& inst : m_instances) {
    if (inst->surface != nullptr) {
      inst->surface->requestLayout();
    }
  }
}

void OsdOverlay::show(const OsdContent& content) {
  if (m_wayland == nullptr || m_renderContext == nullptr) {
    return;
  }
  if (!isEnabled()) {
    return;
  }
  if (m_config != nullptr && !isOsdKindEnabled(m_config->config().osd.kinds, content.kind)) {
    return;
  }

  const bool followFocusedOutput = m_config != nullptr && m_config->config().osd.followFocusedOutput;
  if (followFocusedOutput && !isVisible() && m_platform != nullptr) {
    m_targetOutput = m_platform->preferredInteractiveOutput();
  }
  m_content = content;
  ensureSurfaces();
  for (auto& inst : m_instances) {
    if (inst->surface == nullptr) {
      continue;
    }
    inst->showPending = true;
    inst->surface->requestUpdate();
  }
}

bool OsdOverlay::isVisible() const {
  return std::ranges::any_of(m_instances, [](const auto& inst) {
    return inst->visible || inst->showPending || inst->showAnimId != 0;
  });
}

OsdOverlay::SurfaceMargins OsdOverlay::surfaceMarginsForPosition(
    const std::string& position, const WaylandOutput& output, std::uint32_t surfaceWidth, std::uint32_t surfaceHeight
) const {
  const int marginH = (m_config != nullptr) ? std::max(0, m_config->config().osd.offsetX) : 0;
  const int marginV = (m_config != nullptr) ? std::max(0, m_config->config().osd.offsetY) : 0;
  const float layoutScale = osdUiScale(m_config);
  const std::int32_t sideMargin = shell::surface_edge_inset::resolve(marginH, Style::spaceMd * layoutScale).layerMargin;

  SurfaceMargins margins{
      .top = marginV,
      .right = sideMargin,
      .bottom = 0,
      .left = 0,
  };

  if (position == "top_left") {
    margins.right = 0;
    margins.left = sideMargin;
  } else if (position == "top_center") {
    margins.right = 0;
  } else if (position == "bottom_left") {
    margins.top = 0;
    margins.right = 0;
    margins.bottom = marginV - kBottomPadding;
    margins.left = sideMargin;
  } else if (position == "bottom_center") {
    margins.top = 0;
    margins.right = 0;
    margins.bottom = marginV - kBottomPadding;
  } else if (position == "bottom_right") {
    margins.top = 0;
    margins.bottom = marginV - kBottomPadding;
  } else if (position == "center_left") {
    margins.top = 0;
    margins.right = 0;
    margins.left = sideMargin;
  } else if (position == "center_right") {
    margins.top = 0;
    margins.bottom = 0;
  } else if (position == "center") {
    // layer-shell ignores margins on unanchored axes; pin top-left and center via computed margins.
    // Edge offsets do not apply: the popup sits at the exact screen center.
    const std::int32_t centeredLeft =
        std::max(0, (output.effectiveLogicalWidth() - static_cast<std::int32_t>(surfaceWidth)) / 2);
    const std::int32_t centeredTop =
        std::max(0, (output.effectiveLogicalHeight() - static_cast<std::int32_t>(surfaceHeight)) / 2);
    return SurfaceMargins{.top = centeredTop, .right = 0, .bottom = 0, .left = centeredLeft};
  }

  return margins;
}

std::vector<std::string> OsdOverlay::osdMonitors() const {
  if (m_config == nullptr) {
    return {};
  }
  return m_config->config().osd.monitors;
}

bool OsdOverlay::shouldRenderOnOutput(const WaylandOutput& output) const {
  if (m_followFocusedOutput) {
    return output.output == m_targetOutput;
  }
  const auto selectedMonitors = osdMonitors();
  if (selectedMonitors.empty()) {
    return true;
  }
  return std::ranges::any_of(selectedMonitors, [&output](const std::string& match) {
    return outputMatchesSelector(match, output);
  });
}

void OsdOverlay::onOutputChange() {
  if (m_instances.empty()) {
    return;
  }
  const bool wasVisible = isVisible();
  ensureSurfaces();
  if (wasVisible) {
    for (auto& inst : m_instances) {
      if (inst->surface != nullptr && !inst->visible && !inst->showPending && inst->showAnimId == 0) {
        inst->showPending = true;
        inst->surface->requestUpdate();
      }
    }
  }
  requestLayout();
}

void OsdOverlay::onConfigReload() {
  const bool configuredEnabled = m_config == nullptr || m_config->config().osd.enabled;
  if (configuredEnabled != m_lastConfiguredEnabled) {
    m_runtimeEnabledOverride.reset();
    m_lastConfiguredEnabled = configuredEnabled;
  }
  if (!isEnabled()) {
    destroySurfaces();
    return;
  }
  onOutputChange();
}

void OsdOverlay::ensureSurfaces() {
  if (m_wayland == nullptr || m_renderContext == nullptr) {
    return;
  }

  const std::string configOrientation = (m_config != nullptr && !m_config->config().osd.orientation.empty())
      ? m_config->config().osd.orientation
      : "horizontal";
  const std::string horizontalPosition = (m_config != nullptr && !m_config->config().osd.position.empty())
      ? m_config->config().osd.position
      : "top_center";
  const std::string verticalPosition = (m_config != nullptr && !m_config->config().osd.positionVertical.empty())
      ? m_config->config().osd.positionVertical
      : "top_center";
  const bool showProgress = m_content.showProgress;
  const std::string orientation = effectiveOsdOrientation(m_content, configOrientation);
  const std::string position = effectiveOsdPosition(orientation, horizontalPosition, verticalPosition);
  const float layoutScale = osdUiScale(m_config);
  m_followFocusedOutput = m_config != nullptr && m_config->config().osd.followFocusedOutput;
  if (!m_followFocusedOutput) {
    m_targetOutput = nullptr;
  } else {
    const WaylandOutput* targetOutput = m_targetOutput != nullptr ? m_wayland->findOutputByWl(m_targetOutput) : nullptr;
    if (targetOutput == nullptr || !targetOutput->done || !targetOutput->hasUsableGeometry()) {
      m_targetOutput = m_platform != nullptr ? m_platform->preferredInteractiveOutput() : nullptr;
    }
  }
  const auto selectedMonitors = m_followFocusedOutput ? std::vector<std::string>{} : osdMonitors();

  if (!m_instances.empty()
      && (position != m_lastPosition
          || orientation != m_lastOrientation
          || showProgress != m_lastShowProgress
          || selectedMonitors != m_lastMonitorSelectors)) {
    destroySurfaces();
  }

  if (!m_instances.empty() && std::abs(layoutScale - m_lastLayoutScale) > 1.0e-4F) {
    destroySurfaces();
  }

  const int marginH = (m_config != nullptr) ? std::max(0, m_config->config().osd.offsetX) : 0;
  const float horizontalInnerPad =
      shell::surface_edge_inset::resolve(marginH, Style::spaceMd * layoutScale).innerPadding;
  const auto surfaceWidth = osdSurfaceWidth(layoutScale, orientation, horizontalInnerPad);
  const auto surfaceHeight =
      osdSurfaceHeight(layoutScale, orientation, showProgress) + (isBottomPosition(position) ? kBottomPadding : 0);

  m_lastPosition = position;
  m_lastOrientation = orientation;
  m_lastShowProgress = showProgress;
  m_lastLayoutScale = layoutScale;
  m_lastMonitorSelectors = selectedMonitors;

  const bool anyConfiguredPresent =
      selectedMonitors.empty()
      || std::any_of(m_wayland->outputs().begin(), m_wayland->outputs().end(), [this](const WaylandOutput& output) {
           return output.done && output.output != nullptr && output.hasUsableGeometry() && shouldRenderOnOutput(output);
         });

  std::erase_if(m_instances, [this, anyConfiguredPresent](const std::unique_ptr<Instance>& inst) {
    if (inst->output == nullptr) {
      return true;
    }
    const WaylandOutput* wlOutput = m_wayland->findOutputByWl(inst->output);
    if (wlOutput == nullptr) {
      return true;
    }
    if (!wlOutput->done || !wlOutput->hasUsableGeometry()) {
      return true;
    }
    return anyConfiguredPresent && !shouldRenderOnOutput(*wlOutput);
  });

  for (auto& inst : m_instances) {
    if (inst->surface == nullptr) {
      continue;
    }
    const WaylandOutput* wlOutput = m_wayland->findOutputByWl(inst->output);
    const SurfaceMargins outputMargins = surfaceMarginsForPosition(position, *wlOutput, surfaceWidth, surfaceHeight);
    if (inst->surface->marginTop() != outputMargins.top
        || inst->surface->marginRight() != outputMargins.right
        || inst->surface->marginBottom() != outputMargins.bottom
        || inst->surface->marginLeft() != outputMargins.left) {
      inst->surface->setMargins(outputMargins.top, outputMargins.right, outputMargins.bottom, outputMargins.left);
    }
    if (inst->surface->width() != surfaceWidth || inst->surface->height() != surfaceHeight) {
      inst->surface->requestSize(surfaceWidth, surfaceHeight);
    }
  }

  for (const auto& output : m_wayland->outputs()) {
    if (!output.done || output.output == nullptr || !output.hasUsableGeometry()) {
      continue;
    }
    if (anyConfiguredPresent && !shouldRenderOnOutput(output)) {
      continue;
    }

    auto existingIt = std::ranges::find_if(m_instances, [&output](const auto& inst) {
      return inst != nullptr && inst->output == output.output;
    });
    if (existingIt != m_instances.end()) {
      (*existingIt)->scale = output.scale;
      (*existingIt)->uiLayoutScale = layoutScale;
      continue;
    }

    auto inst = std::make_unique<Instance>();
    inst->output = output.output;
    inst->scale = output.scale;
    inst->uiLayoutScale = layoutScale;

    std::uint32_t anchor = LayerShellAnchor::Top | LayerShellAnchor::Right;

    if (position == "top_left") {
      anchor = LayerShellAnchor::Top | LayerShellAnchor::Left;
    } else if (position == "top_center") {
      anchor = LayerShellAnchor::Top;
    } else if (position == "bottom_left") {
      anchor = LayerShellAnchor::Bottom | LayerShellAnchor::Left;
    } else if (position == "bottom_center") {
      anchor = LayerShellAnchor::Bottom;
    } else if (position == "bottom_right") {
      anchor = LayerShellAnchor::Bottom | LayerShellAnchor::Right;
    } else if (position == "center_left") {
      anchor = LayerShellAnchor::Left;
    } else if (position == "center_right") {
      anchor = LayerShellAnchor::Right;
    } else if (position == "center") {
      anchor = LayerShellAnchor::Top | LayerShellAnchor::Left;
    }

    const SurfaceMargins outputMargins = surfaceMarginsForPosition(position, output, surfaceWidth, surfaceHeight);

    auto surfaceConfig = LayerSurfaceConfig{
        .nameSpace = "noctalia-osd",
        .layer = LayerShellLayer::Overlay,
        .anchor = anchor,
        .width = surfaceWidth,
        .height = surfaceHeight,
        // Center margins are measured from the output origin, so bars' exclusive zones must not shift it.
        .exclusiveZone = position == "center" ? -1 : 0,
        .marginTop = outputMargins.top,
        .marginRight = outputMargins.right,
        .marginBottom = outputMargins.bottom,
        .marginLeft = outputMargins.left,
        .keyboard = LayerShellKeyboard::None,
        .defaultWidth = surfaceWidth,
        .defaultHeight = surfaceHeight,
        .prewarmBlur = true,
    };

    inst->surface = std::make_unique<LayerSurface>(*m_wayland, std::move(surfaceConfig));
    inst->surface->setRenderContext(m_renderContext);
    auto* instPtr = inst.get();
    inst->surface->setConfigureCallback([instPtr](std::uint32_t /*width*/, std::uint32_t /*height*/) {
      instPtr->surface->requestLayout();
    });
    inst->surface->setPrepareFrameCallback([this, instPtr](bool needsUpdate, bool needsLayout) {
      prepareFrame(*instPtr, needsUpdate, needsLayout);
    });
    inst->surface->setFrameTickCallback([this, instPtr](float /*deltaMs*/) {
      if (instPtr->animations.hasActive()) {
        updateBlurRegion(*instPtr);
      }
    });
    inst->surface->setAnimationManager(&inst->animations);

    if (!inst->surface->initialize(output.output)) {
      kLog.warn("osd overlay: failed to initialize surface on {}", output.connectorName);
      continue;
    }

    inst->surface->setInputRegion({});
    inst->wlSurface = inst->surface->wlSurface();
    m_instances.push_back(std::move(inst));
  }
}

void OsdOverlay::destroySurfaces() {
  for (auto& inst : m_instances) {
    inst->animations.cancelAll();
  }
  m_instances.clear();
}

void OsdOverlay::prepareFrame(Instance& inst, bool needsUpdate, bool needsLayout) {
  if (m_renderContext == nullptr || inst.surface == nullptr) {
    return;
  }

  const auto width = inst.surface->width();
  const auto height = inst.surface->height();
  if (width == 0 || height == 0) {
    return;
  }

  m_renderContext->makeCurrent(inst.surface->renderTarget());

  const bool needsSceneBuild = inst.sceneRoot == nullptr
      || static_cast<std::uint32_t>(std::round(inst.sceneRoot->width())) != width
      || static_cast<std::uint32_t>(std::round(inst.sceneRoot->height())) != height;
  if (needsSceneBuild) {
    UiPhaseScope layoutPhase(UiPhase::Layout);
    buildScene(inst, width, height);
  }

  if ((needsUpdate || needsLayout || needsSceneBuild) && inst.sceneRoot != nullptr) {
    UiPhaseScope layoutPhase(UiPhase::Layout);
    updateInstanceContent(inst);
  }

  if (inst.sceneRoot != nullptr && inst.background != nullptr) {
    const float corner = Style::cornerRadiusScale();
    if (std::abs(corner - inst.appliedCornerRadiusScale) > 1.0e-4F) {
      const float s = inst.uiLayoutScale;
      const float cw = cardWidth(s, m_lastOrientation);
      const float ch = cardHeight(s, m_lastOrientation, m_lastShowProgress);
      inst.background->setRadius(osdCardRadius(cw, ch, s));
      if (inst.progress != nullptr) {
        inst.progress->setRadius(osdProgressRadius(s));
      }
      inst.appliedCornerRadiusScale = corner;
      inst.surface->requestRedraw();
    }
  }

  if (needsUpdate && inst.showPending) {
    animateInstance(inst);
    inst.showPending = false;
  }

  // Keep blur publication after animation state/positions are applied for this frame.
  updateBlurRegion(inst);
}

void OsdOverlay::buildScene(Instance& inst, std::uint32_t width, std::uint32_t height) {
  uiAssertNotRendering("OsdOverlay::buildScene");
  if (m_renderContext == nullptr || inst.surface == nullptr) {
    return;
  }
  Renderer& renderer = inst.surface->renderTarget().renderer();

  const auto w = static_cast<float>(width);
  const auto h = static_cast<float>(height);
  const float s = inst.uiLayoutScale;
  const bool vertical = isVerticalOrientation(m_lastOrientation);
  const float cw = cardWidth(s, m_lastOrientation);
  const float ch = cardHeight(s, m_lastOrientation, m_lastShowProgress);
  const float pad = cardPadding(s);
  const float gap = innerGap(s);

  inst.sceneRoot = ui::node({});
  inst.sceneRoot->setSize(w, h);
  inst.sceneRoot->setOpacity(1.0F);
  inst.surface->setSceneRoot(inst.sceneRoot.get());

  const float pixelScale = renderer.renderScale();
  const float cardX = cardBaseX(w, cw, pixelScale);
  const float cardY = cardBaseYForPosition(m_lastPosition, h, ch, pixelScale);
  const float backgroundOpacity = osdBackgroundOpacity(m_config);
  const ColorSpec borderColor = osdBorderColor(m_config);
  const float border = osdBorderWidth(m_config, s);

  inst.sceneRoot->addChild(
      ui::box({
          .out = &inst.background,
          .width = cw,
          .height = ch,
          .configure = [cardX, cardY, cw, ch, s, border, borderColor, backgroundOpacity](Box& box) {
            box.setFill(colorSpecFromRole(ColorRole::Surface, backgroundOpacity));
            box.setBorder(borderColor, border);
            box.setRadius(osdCardRadius(cw, ch, s));
            box.setPosition(cardX, cardY);
            box.setZIndex(0);
          },
      })
  );

  auto card = ui::box({
      .fill = clearColorSpec(),
      .width = cw,
      .height = ch,
      .configure = [cardX, cardY](Box& box) {
        box.setPosition(cardX, cardY);
        box.setZIndex(1);
      },
  });
  card->setClipChildren(true);
  inst.card = card.get();

  const auto rowProps = ui::FlexProps{
      .out = &inst.row,
      .align = FlexAlign::Center,
      .justify = FlexJustify::Start,
      .gap = gap,
      .width = cw - pad * 2.0F,
      .height = vertical ? ch - pad * 2.0F : ch,
      .configure = [](Flex& flex) { flex.setZIndex(1); },
  };

  auto icon = ui::glyph({
      .out = &inst.glyph,
      .glyphSize = glyphSize(s),
      .color = colorSpecFromRole(ColorRole::Primary),
      .configure = [](Glyph& glyph) { glyph.setZIndex(1); },
  });

  auto value = ui::label({
      .out = &inst.value,
      .text = "100%",
      .fontSize = valueFontSize(s),
      .fontWeight = FontWeight::Bold,
      .color = colorSpecFromRole(ColorRole::OnSurface),
      .maxWidth = vertical ? cw - pad * 2.0F : 0.0F,
      .maxLines = 1,
      .textAlign = vertical ? TextAlign::Center : TextAlign::End,
      .configure = [](Label& label) { label.setZIndex(1); },
  });
  // Reserve enough width for "100%" so the progress bar doesn't shrink at max values.
  value->measure(renderer);
  inst.progressValueMinWidth = value->width();
  value->setMinWidth(vertical ? 0.0F : inst.progressValueMinWidth);

  const float ph = progressHeight(s);
  auto progress = ui::progressBar({
      .out = &inst.progress,
      .fill = colorSpecFromRole(ColorRole::Primary),
      .track = colorSpecFromRole(ColorRole::SurfaceContainer),
      .radius = osdProgressRadius(s),
      .orientation = vertical ? ProgressBarOrientation::Vertical : ProgressBarOrientation::Horizontal,
      .width = vertical ? verticalProgressWidth(s) : 0.0F,
      .height = vertical ? 0.0F : ph,
      .flexGrow = 1.0F,
      .configure = [](ProgressBar& progressBar) { progressBar.setZIndex(1); },
  });

  std::unique_ptr<Flex> row;
  if (vertical) {
    row = ui::column(rowProps, std::move(icon), std::move(progress), std::move(value));
  } else {
    row = ui::row(rowProps, std::move(icon), std::move(progress), std::move(value));
  }
  card->addChild(std::move(row));

  inst.sceneRoot->addChild(std::move(card));

  inst.appliedCornerRadiusScale = Style::cornerRadiusScale();
}

void OsdOverlay::updateInstanceContent(Instance& inst) {
  if (m_renderContext == nullptr
      || inst.surface == nullptr
      || inst.card == nullptr
      || inst.row == nullptr
      || inst.background == nullptr
      || inst.glyph == nullptr
      || inst.value == nullptr
      || inst.progress == nullptr) {
    return;
  }

  const float s = inst.uiLayoutScale;
  const bool vertical = isVerticalOrientation(m_lastOrientation);
  // Card frame size is animated during reveal; measure layout against intrinsic size.
  const float cw = cardWidth(s, m_lastOrientation);
  const float ch = cardHeight(s, m_lastOrientation, m_lastShowProgress);
  inst.background->setFill(colorSpecFromRole(ColorRole::Surface, osdBackgroundOpacity(m_config)));
  inst.background->setBorder(osdBorderColor(m_config), osdBorderWidth(m_config, s));

  const ColorRole accentRole = m_content.overLimit ? ColorRole::Error
      : m_content.inactive                         ? ColorRole::OnSurfaceVariant
                                                   : ColorRole::Primary;
  inst.glyph->setGlyph(m_content.icon);
  inst.glyph->setColor(colorSpecFromRole(accentRole));
  inst.progress->setVisible(m_content.showProgress);
  inst.progress->setFill(colorSpecFromRole(accentRole));
  inst.progress->setOrientation(vertical ? ProgressBarOrientation::Vertical : ProgressBarOrientation::Horizontal);
  inst.row->setJustify((vertical || !m_content.showProgress) ? FlexJustify::Center : FlexJustify::Start);
  inst.value->setFontSize(valueFontSize(s));
  const ColorRole valueRole = m_content.overLimit ? ColorRole::Error
      : m_content.inactive                        ? ColorRole::OnSurfaceVariant
                                                  : ColorRole::OnSurface;
  inst.value->setColor(colorSpecFromRole(valueRole));
  inst.value->setTextAlign((vertical || !m_content.showProgress) ? TextAlign::Center : TextAlign::End);
  // Text OSDs (media title, device name, ...) carry arbitrary-length values; cap them to the card
  // interior so they ellipsize within the padding instead of overflowing. Progress OSDs keep the
  // uncapped "100%" value so it can reserve minWidth beside the bar.
  const float horizontalValueMax = cw - cardPadding(s) * 2.0F - glyphSize(s) - innerGap(s);

  // Progress OSDs: cap the label so a long custom label can't squeeze the bar to nothing.
  // Built-in "100%" values are far below this cap, so they are unaffected.
  const float fullBar = cw - cardPadding(s) * 2.0F - glyphSize(s) - innerGap(s) * 2.0F - inst.progressValueMinWidth;
  const float minBar = fullBar / 3.0F;
  const float progressValueMax = std::max(inst.progressValueMinWidth, horizontalValueMax - innerGap(s) - minBar);

  inst.value->setMaxWidth(
      vertical                      ? cw - cardPadding(s) * 2.0F
          : !m_content.showProgress ? std::max(0.0F, horizontalValueMax)
                                    : progressValueMax
  );
  inst.value->setMinWidth((!vertical && m_content.showProgress) ? inst.progressValueMinWidth : 0.0F);
  inst.value->setText(m_content.value);
  inst.progress->setRadius(osdProgressRadius(s));
  inst.progress->setProgress(m_content.progress);
  Renderer& renderer = inst.surface->renderTarget().renderer();
  inst.row->layout(renderer);
  const float pixelScale = renderer.renderScale();
  const float rowX = snapToBufferPixel((cw - inst.row->width()) * 0.5F, pixelScale);
  const float rowY = snapToBufferPixel((ch - inst.row->height()) * 0.5F, pixelScale);
  inst.rowBaseX = vertical ? rowX : cardPadding(s);
  inst.rowBaseY = rowY;
  inst.row->setPosition(inst.rowBaseX, inst.rowBaseY);
}

void OsdOverlay::updateBlurRegion(Instance& inst) const {
  if (inst.surface == nullptr || inst.background == nullptr || inst.sceneRoot == nullptr) {
    return;
  }
  if (!inst.visible && !inst.showPending && inst.showAnimId == 0 && inst.hideAnimId == 0) {
    inst.surface->setBlurRegion({});
    return;
  }

  // Each edge rounds to the nearest pixel so the blur does not overshoot the drawn card.
  const int rx = static_cast<int>(std::lround(inst.background->x()));
  const int ry = static_cast<int>(std::lround(inst.background->y()));
  const int rw = std::max(1, static_cast<int>(std::lround(inst.background->x() + inst.background->width())) - rx);
  const int rh = std::max(1, static_cast<int>(std::lround(inst.background->y() + inst.background->height())) - ry);
  const float radius = osdCardRadius(inst.background->width(), inst.background->height(), inst.uiLayoutScale);
  inst.surface->setBlurRegion(Surface::tessellateRoundedRect(rx, ry, rw, rh, radius));
}

void OsdOverlay::applyReveal(Instance& inst, float reveal) {
  if (inst.card == nullptr || inst.background == nullptr || inst.sceneRoot == nullptr) {
    return;
  }

  const float s = inst.uiLayoutScale;
  const float cw = cardWidth(s, m_lastOrientation);
  const float ch = cardHeight(s, m_lastOrientation, m_lastShowProgress);
  const float pixelScale = inst.surface != nullptr ? inst.surface->renderTarget().renderer().renderScale() : 1.0F;
  const float baseX = cardBaseX(inst.sceneRoot->width(), cw, pixelScale);
  const float baseY = cardBaseYForPosition(m_lastPosition, inst.sceneRoot->height(), ch, pixelScale);
  const float r = std::clamp(reveal, 0.0F, 1.0F);

  if (inst.row != nullptr) {
    inst.row->setOpacity(osdContentOpacity(r));
  }

  // Grow the card from its anchored edge by clipping the visible extent; the rounded
  // background and content stay at the resting position so nothing slides past the
  // surface buffer (which the compositor would hard-clip into a flat edge).
  switch (revealDirForPosition(m_lastPosition)) {
  case OsdRevealDir::FromLeft: {
    const float vw = std::round(cw * r);
    inst.background->setPosition(baseX, baseY);
    inst.background->setFrameSize(vw, ch);
    inst.card->setPosition(baseX, baseY);
    inst.card->setFrameSize(vw, ch);
    inst.row->setPosition(inst.rowBaseX, inst.rowBaseY);
    break;
  }
  case OsdRevealDir::FromRight: {
    const float vw = std::round(cw * r);
    const float hw = cw - vw;
    inst.background->setPosition(baseX + hw, baseY);
    inst.background->setFrameSize(vw, ch);
    inst.card->setPosition(baseX + hw, baseY);
    inst.card->setFrameSize(vw, ch);
    inst.row->setPosition(inst.rowBaseX - hw, inst.rowBaseY);
    break;
  }
  case OsdRevealDir::FromTop: {
    const float vh = std::round(ch * r);
    inst.background->setPosition(baseX, baseY);
    inst.background->setFrameSize(cw, vh);
    inst.card->setPosition(baseX, baseY);
    inst.card->setFrameSize(cw, vh);
    inst.row->setPosition(inst.rowBaseX, inst.rowBaseY);
    break;
  }
  case OsdRevealDir::FromBottom: {
    const float vh = std::round(ch * r);
    const float hh = ch - vh;
    inst.background->setPosition(baseX, baseY + hh);
    inst.background->setFrameSize(cw, vh);
    inst.card->setPosition(baseX, baseY + hh);
    inst.card->setFrameSize(cw, vh);
    inst.row->setPosition(inst.rowBaseX, inst.rowBaseY - hh);
    break;
  }
  }
}

void OsdOverlay::animateInstance(Instance& inst) {
  if (inst.sceneRoot == nullptr) {
    return;
  }

  if (inst.hideAnimId != 0) {
    inst.animations.cancel(inst.hideAnimId);
    inst.hideAnimId = 0;
  }

  if (!inst.visible) {
    // During fast updates (e.g. slider drag), don't restart the show animation
    // every tick; keep the current show motion and only extend hide timing.
    if (inst.showAnimId == 0) {
      inst.sceneRoot->setOpacity(1.0F);
      applyReveal(inst, 0.0F);
      inst.showAnimId = inst.animations.animate(
          0.0F, 1.0F, Style::animNormal, Easing::EaseOutCubic, [this, &inst](float v) { applyReveal(inst, v); },
          [&inst] {
            inst.showAnimId = 0;
            inst.visible = true;
          }
      );
    }
  } else {
    applyReveal(inst, 1.0F);
  }

  const float hideDelayMs =
      static_cast<float>(m_config != nullptr ? m_config->config().osd.hideDelayMs : OsdConfig{}.hideDelayMs);
  inst.hideAnimId = inst.animations.animateTimer(
      1.0F, 0.0F, hideDelayMs, Easing::Linear, [](float /*v*/) {},
      [this, &inst] {
        inst.hideAnimId = inst.animations.animate(
            1.0F, 0.0F, Style::animNormal, Easing::EaseInQuad, [this, &inst](float v) { applyReveal(inst, v); },
            [this, &inst] {
              inst.hideAnimId = 0;
              inst.visible = false;
              DeferredCall::callLater([this] {
                const bool allIdle = std::ranges::all_of(m_instances, [](const auto& i) {
                  return !i->visible && !i->showPending && i->showAnimId == 0 && i->hideAnimId == 0;
                });
                if (allIdle) {
                  destroySurfaces();
                  m_targetOutput = nullptr;
                }
              });
            }
        );
      }
  );
}
