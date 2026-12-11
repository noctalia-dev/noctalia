#include "capture/screenshot_region_overlay.h"

#include "capture/screenshot_geometry.h"
#include "capture/screenshot_region_badge.h"
#include "config/config_types.h"
#include "core/deferred_call.h"
#include "core/input/key_modifiers.h"
#include "core/input/key_symbols.h"
#include "core/input/keybind_matcher.h"
#include "core/log.h"
#include "core/ui_phase.h"
#include "cursor-shape-v1-client-protocol.h"
#include "i18n/i18n.h"
#include "render/animation/animation_manager.h"
#include "render/core/color.h"
#include "render/core/renderer.h"
#include "render/core/texture_manager.h"
#include "render/render_context.h"
#include "render/scene/input_area.h"
#include "render/scene/input_dispatcher.h"
#include "render/scene/node.h"
#include "shell/tooltip/tooltip_manager.h"
#include "shell/wayland/layer_surface.h"
#include "ui/builders.h"
#include "ui/controls/box.h"
#include "ui/controls/button.h"
#include "ui/controls/flex.h"
#include "ui/controls/image.h"
#include "ui/controls/label.h"
#include "ui/controls/segmented.h"
#include "ui/palette.h"
#include "ui/style.h"
#include "wayland/wayland_connection.h"
#include "wayland/wayland_seat.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <linux/input-event-codes.h>
#include <memory>
#include <utility>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace capture {
  namespace {

    constexpr Logger kLog("screenshot-region");
    constexpr float kDimensionFontSize = 14.0F;
    constexpr float kDimensionPaddingX = 6.0F;
    constexpr float kDimensionPaddingY = 4.0F;

    std::uint32_t cursorShapeForDragMode(capture::DragMode mode) {
      switch (mode) {
      case capture::DragMode::TopEdge:
      case capture::DragMode::BottomEdge:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NS_RESIZE;
      case capture::DragMode::LeftEdge:
      case capture::DragMode::RightEdge:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_EW_RESIZE;
      case capture::DragMode::TopLeftCorner:
      case capture::DragMode::BottomRightCorner:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NWSE_RESIZE;
      case capture::DragMode::TopRightCorner:
      case capture::DragMode::BottomLeftCorner:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NESW_RESIZE;
      case capture::DragMode::Move:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_SCROLL;
      default:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR;
      }
    }

    LayerShellKeyboard overlayKeyboardMode() { return LayerShellKeyboard::Exclusive; }

    const ScreencopyImage* frozenImageForOutput(const std::vector<FrozenScreenshot>& screenshots, wl_output* output) {
      for (const auto& entry : screenshots) {
        if (entry.output == output) {
          return &entry.image.image;
        }
      }
      return nullptr;
    }

    wl_output* outputAtGlobalPoint(const WaylandConnection& wayland, double globalX, double globalY) {
      for (const auto& out : wayland.outputs()) {
        if (out.output == nullptr || out.logicalWidth <= 0 || out.logicalHeight <= 0) {
          continue;
        }
        if (globalX >= static_cast<double>(out.logicalX)
            && globalX < static_cast<double>(out.logicalX + out.logicalWidth)
            && globalY >= static_cast<double>(out.logicalY)
            && globalY < static_cast<double>(out.logicalY + out.logicalHeight)) {
          return out.output;
        }
      }
      return nullptr;
    }

    std::optional<LogicalRect> globalDesktopBounds(const WaylandConnection& wayland) {
      bool any = false;
      int minX = 0;
      int minY = 0;
      int maxX = 0;
      int maxY = 0;
      for (const auto& out : wayland.outputs()) {
        if (out.output == nullptr || out.logicalWidth <= 0 || out.logicalHeight <= 0) {
          continue;
        }
        const int x0 = out.logicalX;
        const int y0 = out.logicalY;
        const int x1 = out.logicalX + out.logicalWidth;
        const int y1 = out.logicalY + out.logicalHeight;
        if (!any) {
          minX = x0;
          minY = y0;
          maxX = x1;
          maxY = y1;
          any = true;
          continue;
        }
        minX = std::min(minX, x0);
        minY = std::min(minY, y0);
        maxX = std::max(maxX, x1);
        maxY = std::max(maxY, y1);
      }
      if (!any) {
        return std::nullopt;
      }
      return LogicalRect{.x = minX, .y = minY, .width = maxX - minX, .height = maxY - minY};
    }

    std::string outputPickerLabel(const WaylandOutput& output) {
      if (!output.connectorName.empty()) {
        return output.connectorName;
      }
      if (!output.description.empty()) {
        return output.description;
      }
      return "Display";
    }

    std::unique_ptr<Flex>
    buildFullscreenPickerBar(const WaylandConnection& wayland, const std::function<void(wl_output*)>& onPick) {
      auto bar = ui::row(
          {
              .align = FlexAlign::Center,
              .justify = FlexJustify::Center,
              .gap = Style::spaceSm,
              .paddingV = Style::spaceSm,
              .paddingH = Style::spaceMd,
              .configure = [](Flex& control) { control.setCardStyle(1.0F, 0.94F, true); },
          },
          ui::label({
              .text = i18n::tr("bar.screenshot.choose-display"),
              .fontSize = Style::fontSizeCaption,
              .color = colorSpecFromRole(ColorRole::OnSurface),
          })
      );

      for (const auto& out : wayland.outputs()) {
        if (out.output == nullptr || out.logicalWidth <= 0 || out.logicalHeight <= 0) {
          continue;
        }
        bar->addChild(
            ui::button({
                .text = outputPickerLabel(out),
                .variant = ButtonVariant::Outline,
                .onClick = [onPick, output = out.output] { onPick(output); },
            })
        );
      }

      return bar;
    }

    std::unique_ptr<Flex> buildConfirmHintBar(Label*& hintOut) {
      return ui::row(
          {
              .align = FlexAlign::Center,
              .justify = FlexJustify::Center,
              .paddingV = Style::spaceSm,
              .paddingH = Style::spaceMd,
              .visible = false,
              .configure = [](Flex& control) { control.setCardStyle(1.0F, 0.94F, true); },
          },
          ui::label({
              .out = &hintOut,
              .fontSize = Style::fontSizeCaption,
              .color = colorSpecFromRole(ColorRole::OnSurface),
          })
      );
    }

    std::string pickModeLabel(PickMode mode) {
      switch (mode) {
      case PickMode::Auto:
        return i18n::tr("bar.screenshot.mode-auto");
      case PickMode::Screen:
        return i18n::tr("bar.screenshot.mode-screen");
      case PickMode::Window:
        return i18n::tr("bar.screenshot.mode-window");
      case PickMode::Region:
        return i18n::tr("bar.screenshot.mode-region");
      }
      return {};
    }

    std::string_view pickModeGlyph(PickMode mode) {
      switch (mode) {
      case PickMode::Auto:
        return "wand";
      case PickMode::Screen:
        return "device-desktop";
      case PickMode::Window:
        return "app-window";
      case PickMode::Region:
        return "crop";
      }
      return {};
    }

    bool rectContains(const LogicalRect& rect, double x, double y) {
      return x >= static_cast<double>(rect.x)
          && x < static_cast<double>(rect.x + rect.width)
          && y >= static_cast<double>(rect.y)
          && y < static_cast<double>(rect.y + rect.height);
    }

  } // namespace

  struct ScreenshotRegionOverlay::Instance {
    wl_output* output = nullptr;
    std::unique_ptr<LayerSurface> surface;
    std::unique_ptr<Node> sceneRoot;
    InputArea* input = nullptr;
    Image* backdrop = nullptr;
    Box* dimTop = nullptr;
    Box* dimBottom = nullptr;
    Box* dimLeft = nullptr;
    Box* dimRight = nullptr;
    Box* selection = nullptr;
    Box* dimensionsBadge = nullptr;
    Label* dimensionsLabel = nullptr;
    Flex* confirmHint = nullptr;
    Label* confirmHintLabel = nullptr;
    Flex* modeBarHost = nullptr;
    Segmented* modeBar = nullptr;
    AnimationManager animations;
    InputDispatcher inputDispatcher;
    bool pointerInside = false;
  };

  ScreenshotRegionOverlay::ScreenshotRegionOverlay() = default;

  ScreenshotRegionOverlay::~ScreenshotRegionOverlay() = default;

  void ScreenshotRegionOverlay::initialize(WaylandConnection& wayland, RenderContext* renderContext) {
    m_wayland = &wayland;
    m_renderContext = renderContext;
  }

  void ScreenshotRegionOverlay::setCompleteCallback(CompleteCallback callback) { m_onComplete = std::move(callback); }

  void ScreenshotRegionOverlay::setFailureCallback(FailureCallback callback) { m_onFailure = std::move(callback); }

  void ScreenshotRegionOverlay::setWindowPickCallback(WindowPickCallback callback) {
    m_onWindowPick = std::move(callback);
  }

  void ScreenshotRegionOverlay::setPickMode(
      std::optional<PickMode> mode, bool windowPicking, std::vector<PickWindow> windows
  ) {
    m_windowPicking = windowPicking;
    m_pickWindows = windowPicking ? std::move(windows) : std::vector<PickWindow>{};
    if (mode == PickMode::Window && !windowPicking) {
      mode = PickMode::Auto;
    }
    m_pickMode = mode;
    m_hoverRect.reset();
  }

  void ScreenshotRegionOverlay::setModeBarPlacements(std::vector<ModeBarPlacement> placements) {
    m_modeBarPlacements = std::move(placements);
  }

  void ScreenshotRegionOverlay::setModeBarOutput(wl_output* output) { m_modeBarOutput = output; }

  std::vector<PickMode> ScreenshotRegionOverlay::availablePickModes() const {
    // Window stays listed without window picking, shown disabled, so the bar looks the same everywhere.
    return {PickMode::Auto, PickMode::Screen, PickMode::Window, PickMode::Region};
  }

  void ScreenshotRegionOverlay::redrawAll() {
    for (auto& instance : m_instances) {
      if (instance->surface != nullptr) {
        instance->surface->requestRedraw();
      }
    }
  }

  bool ScreenshotRegionOverlay::dragIsClick() const {
    return std::abs(m_currentGlobalX - m_startGlobalX) < kPickClickThreshold
        || std::abs(m_currentGlobalY - m_startGlobalY) < kPickClickThreshold;
  }

  std::optional<ScreenshotRegionOverlay::PickTarget>
  ScreenshotRegionOverlay::pickTargetAt(double globalX, double globalY) const {
    if (!m_pickMode.has_value() || m_wayland == nullptr || *m_pickMode == PickMode::Region) {
      return std::nullopt;
    }
    if (*m_pickMode == PickMode::Auto || *m_pickMode == PickMode::Window) {
      for (const auto& window : m_pickWindows) {
        if (rectContains(window.rect, globalX, globalY)) {
          return PickTarget{.rect = window.rect, .windowId = window.id};
        }
      }
      if (*m_pickMode == PickMode::Window) {
        return std::nullopt;
      }
    }
    wl_output* output = outputAtGlobalPoint(*m_wayland, globalX, globalY);
    const auto* out = output != nullptr ? m_wayland->findOutputByWl(output) : nullptr;
    if (out == nullptr) {
      return std::nullopt;
    }
    return PickTarget{
        .rect =
            LogicalRect{
                .x = out->logicalX, .y = out->logicalY, .width = out->logicalWidth, .height = out->logicalHeight
            },
        .output = output,
    };
  }

  void ScreenshotRegionOverlay::updateHover(double globalX, double globalY) {
    std::optional<LogicalRect> rect;
    if (const auto target = pickTargetAt(globalX, globalY); target.has_value()) {
      rect = target->rect;
    }
    const bool changed = rect.has_value() != m_hoverRect.has_value()
        || (rect.has_value()
            && (rect->x != m_hoverRect->x
                || rect->y != m_hoverRect->y
                || rect->width != m_hoverRect->width
                || rect->height != m_hoverRect->height));
    if (!changed) {
      return;
    }
    m_hoverRect = rect;
    updateSelectionVisuals();
    redrawAll();
  }

  void ScreenshotRegionOverlay::completePickAt(double globalX, double globalY) {
    if (!m_active) {
      return;
    }
    const auto target = pickTargetAt(globalX, globalY);
    if (!target.has_value()) {
      return;
    }
    if (!target->windowId.empty()) {
      m_active = false;
      destroySurfaces();
      if (m_onWindowPick) {
        m_onWindowPick(target->windowId);
      }
      return;
    }
    completeFullscreenPick(target->output);
  }

  void ScreenshotRegionOverlay::changePickMode(PickMode mode) {
    if (!m_pickMode.has_value() || *m_pickMode == mode || (mode == PickMode::Window && !m_windowPicking)) {
      return;
    }
    m_pickMode = mode;
    const auto modes = availablePickModes();
    const auto it = std::ranges::find(modes, mode);
    const auto index = static_cast<std::size_t>(std::distance(modes.begin(), it));
    for (auto& instance : m_instances) {
      if (instance->modeBar != nullptr) {
        instance->modeBar->setSelectedIndexSilently(index);
      }
      if (instance->input != nullptr) {
        instance->input->setCursorShape(
            mode == PickMode::Window || mode == PickMode::Screen ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER
                                                                 : WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR
        );
      }
    }
    m_hoverRect.reset();
    updateHover(m_cursorGlobalX, m_cursorGlobalY);
    updateSelectionVisuals();
    redrawAll();
  }

  void ScreenshotRegionOverlay::setConfirmKeybindLabels(
      std::string copyLabel, std::string saveLabel, std::string cancelLabel
  ) {
    m_copyKeybindLabel = std::move(copyLabel);
    m_saveKeybindLabel = std::move(saveLabel);
    m_cancelKeybindLabel = std::move(cancelLabel);
  }

  void ScreenshotRegionOverlay::setRegionModifier(std::uint32_t mask, bool spaceKey) {
    m_regionModifierMask = mask;
    m_regionModifierSpace = spaceKey;
  }

  void ScreenshotRegionOverlay::setSelectionBorderWidth(float width) { m_selectionBorderWidth = width; }

  void ScreenshotRegionOverlay::setDimOpacity(float opacity) { m_dimOpacity = opacity; }

  void ScreenshotRegionOverlay::setShowRegionHint(bool show) { m_showRegionHint = show; }

  void ScreenshotRegionOverlay::setShowRegionDimensions(bool show) { m_showRegionDimensions = show; }

  void ScreenshotRegionOverlay::applyCursorShape(std::uint32_t shape) {
    for (auto& instance : m_instances) {
      if (instance->input != nullptr) {
        instance->input->setCursorShape(shape);
      }
    }
    // Stored shapes only reach the compositor on pointer events, so push it explicitly.
    if (m_wayland != nullptr) {
      m_wayland->setCursorShape(0, shape);
    }
  }

  void ScreenshotRegionOverlay::onModifiersChanged() {
    if (!modifierMode() || m_dragging || !m_confirming) {
      return;
    }
    applyCursorShape(
        modifierHeld() ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_SCROLL : WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR
    );
  }

  bool ScreenshotRegionOverlay::modifierMode() const { return m_regionModifierMask != 0 || m_regionModifierSpace; }

  bool ScreenshotRegionOverlay::modifierHeld() const {
    if (m_regionModifierSpace) {
      return m_spaceHeld;
    }
    return m_regionModifierMask != 0 && (m_wayland->keyboardModifiers() & m_regionModifierMask) != 0;
  }

  void ScreenshotRegionOverlay::setSpaceHeld(bool held) {
    if (m_spaceHeld == held) {
      return;
    }
    m_spaceHeld = held;
    if (!held && m_dragging && m_dragMode != DragMode::NewSelection) {
      // Releasing Space ends the move/resize it started; the button release that follows is ignored.
      m_dragging = false;
      m_dragButton = 0;
      applyCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR);
      completeSelection();
      return;
    }
    onModifiersChanged();
  }

  void ScreenshotRegionOverlay::setFrozenScreenshots(std::vector<FrozenScreenshot> screenshots) {
    m_frozenScreenshots = std::move(screenshots);
  }

  std::vector<FrozenScreenshot> ScreenshotRegionOverlay::takeFrozenScreenshots() {
    std::vector<FrozenScreenshot> screenshots = std::move(m_frozenScreenshots);
    m_frozenScreenshots.clear();
    return screenshots;
  }

  void ScreenshotRegionOverlay::begin(
      bool freezeScreen, bool fullscreenPick, bool confirmRegion, std::optional<LogicalRect> initialRegion
  ) {
    if (m_wayland == nullptr || m_renderContext == nullptr) {
      return;
    }
    destroySurfaces();
    m_abandonedRegion.reset();
    m_hoverRect.reset();
    m_freezeScreen = freezeScreen;
    m_fullscreenPick = fullscreenPick;
    m_confirmRegion = confirmRegion && !fullscreenPick;
    m_confirming = false;
    m_active = true;
    m_dragging = false;
    m_spaceHeld = false;
    if (!fullscreenPick && initialRegion.has_value() && initialRegion->width >= 2 && initialRegion->height >= 2) {
      m_startGlobalX = static_cast<double>(initialRegion->x);
      m_startGlobalY = static_cast<double>(initialRegion->y);
      m_currentGlobalX = static_cast<double>(initialRegion->x + initialRegion->width);
      m_currentGlobalY = static_cast<double>(initialRegion->y + initialRegion->height);
      m_confirming = true;
    }
    ensureSurfaces();
    if (m_confirming) {
      updateSelectionVisuals();
    }
    for (auto& inst : m_instances) {
      if (inst->surface != nullptr) {
        inst->surface->requestLayout();
        inst->surface->requestRedraw();
      }
    }
  }

  void ScreenshotRegionOverlay::cancel() {
    m_active = false;
    m_dragging = false;
    m_confirming = false;
    m_freezeScreen = false;
    m_fullscreenPick = false;
    m_confirmRegion = false;
    m_frozenScreenshots.clear();
    destroySurfaces();
  }

  void ScreenshotRegionOverlay::cancelSelection() {
    if (!m_active) {
      return;
    }
    DeferredCall::callLater([this] {
      if (!m_active) {
        return;
      }
      m_abandonedRegion = selectionRectIfValid();
      cancel();
      if (m_onComplete) {
        m_onComplete(std::nullopt, nullptr, ConfirmAction::None);
      }
    });
  }

  std::optional<LogicalRect> ScreenshotRegionOverlay::takeAbandonedRegion() {
    return std::exchange(m_abandonedRegion, std::nullopt);
  }

  std::optional<LogicalRect> ScreenshotRegionOverlay::selectionRectIfValid() const {
    if (m_fullscreenPick) {
      return std::nullopt;
    }
    const int globalX0 = static_cast<int>(std::floor(std::min(m_startGlobalX, m_currentGlobalX)));
    const int globalY0 = static_cast<int>(std::floor(std::min(m_startGlobalY, m_currentGlobalY)));
    const int globalX1 = static_cast<int>(std::ceil(std::max(m_startGlobalX, m_currentGlobalX)));
    const int globalY1 = static_cast<int>(std::ceil(std::max(m_startGlobalY, m_currentGlobalY)));
    const int width = globalX1 - globalX0;
    const int height = globalY1 - globalY0;
    if (width < 2 || height < 2) {
      return std::nullopt;
    }
    return LogicalRect{.x = globalX0, .y = globalY0, .width = width, .height = height};
  }

  void ScreenshotRegionOverlay::onOutputChange() {
    if (!m_active) {
      return;
    }
    if (!m_instances.empty() && !surfacesMatchOutputs()) {
      destroySurfaces();
      ensureSurfaces();
    }
  }

  bool ScreenshotRegionOverlay::surfacesMatchOutputs() const {
    if (m_wayland == nullptr) {
      return m_instances.empty();
    }
    const auto& outputs = m_wayland->outputs();
    if (m_instances.size() != outputs.size()) {
      return false;
    }
    for (std::size_t i = 0; i < outputs.size(); ++i) {
      if (m_instances[i] == nullptr || m_instances[i]->output != outputs[i].output) {
        return false;
      }
    }
    return true;
  }

  void ScreenshotRegionOverlay::ensureSurfaces() {
    if (m_wayland == nullptr || m_renderContext == nullptr || !m_active) {
      return;
    }
    if (!m_instances.empty() && surfacesMatchOutputs()) {
      return;
    }
    destroySurfaces();

    for (const auto& output : m_wayland->outputs()) {
      if (output.output == nullptr || output.logicalWidth <= 0 || output.logicalHeight <= 0) {
        continue;
      }

      auto inst = std::make_unique<Instance>();
      inst->output = output.output;

      auto config = LayerSurfaceConfig{
          .nameSpace = "noctalia-screenshot-region",
          .layer = LayerShellLayer::Overlay,
          .anchor = LayerShellAnchor::Top | LayerShellAnchor::Bottom | LayerShellAnchor::Left | LayerShellAnchor::Right,
          .width = 0,
          .height = 0,
          .exclusiveZone = -1,
          .keyboard = overlayKeyboardMode(),
          .defaultWidth = static_cast<std::uint32_t>(output.logicalWidth),
          .defaultHeight = static_cast<std::uint32_t>(output.logicalHeight),
      };

      inst->surface = std::make_unique<LayerSurface>(*m_wayland, std::move(config));
      auto* instPtr = inst.get();
      inst->surface->setRenderContext(m_renderContext);
      inst->surface->setAnimationManager(&inst->animations);
      inst->surface->setConfigureCallback([instPtr](std::uint32_t /*width*/, std::uint32_t /*height*/) {
        instPtr->surface->requestLayout();
      });
      inst->surface->setPrepareFrameCallback([this, instPtr](bool needsUpdate, bool needsLayout) {
        prepareFrame(*instPtr, needsUpdate, needsLayout);
      });

      if (!inst->surface->initialize(output.output)) {
        kLog.warn("failed to initialize screenshot region overlay on {}", output.connectorName);
        continue;
      }

      m_instances.push_back(std::move(inst));
    }
  }

  void ScreenshotRegionOverlay::destroySurfaces() {
    if (!m_instances.empty()) {
      TooltipManager::instance().forceDestroy();
    }
    for (auto& inst : m_instances) {
      if (inst != nullptr) {
        if (inst->backdrop != nullptr && inst->surface != nullptr && m_renderContext != nullptr) {
          Renderer& renderer = inst->surface->renderTarget().renderer();
          inst->backdrop->clear(renderer);
        }
        inst->inputDispatcher.setSceneRoot(nullptr);
        inst->animations.cancelAll();
      }
    }
    m_instances.clear();
    m_dragging = false;
  }

  void ScreenshotRegionOverlay::prepareFrame(Instance& inst, bool /*needsUpdate*/, bool /*needsLayout*/) {
    if (!m_active || m_renderContext == nullptr || inst.surface == nullptr) {
      return;
    }

    const auto width = inst.surface->width();
    const auto height = inst.surface->height();
    if (width == 0 || height == 0) {
      return;
    }

    // The overlay's EGL surface could not be made current (e.g. EGL_BAD_ALLOC when the
    // driver is out of video memory). Painting would be a no-op, leaving an invisible
    // fullscreen surface that eats input, so tear down and report instead of spinning.
    if (!m_renderContext->makeCurrent(inst.surface->renderTarget())) {
      abortWithError(i18n::tr("bar.screenshot.overlay-alloc-failed"));
      return;
    }
    Renderer& renderer = inst.surface->renderTarget().renderer();

    const bool needsSceneBuild = inst.sceneRoot == nullptr
        || static_cast<std::uint32_t>(std::round(inst.sceneRoot->width())) != width
        || static_cast<std::uint32_t>(std::round(inst.sceneRoot->height())) != height;
    if (!needsSceneBuild) {
      updateSelectionVisuals();
      return;
    }

    UiPhaseScope layoutPhase(UiPhase::Layout);

    const auto w = static_cast<float>(width);
    const auto h = static_cast<float>(height);

    inst.sceneRoot = ui::node({
        .width = w,
        .height = h,
    });

    const bool pointerCursor = m_pickMode == PickMode::Window || m_pickMode == PickMode::Screen;
    auto input = ui::inputArea({
        .acceptedButtons =
            modifierMode() ? InputArea::buttonMask({BTN_LEFT, BTN_RIGHT}) : InputArea::buttonMask(BTN_LEFT),
        .cursorShape =
            pointerCursor ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER : WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR,
        .focusable = true,
    });

    if (m_fullscreenPick) {
      input->setOnClick([this, surfaceOutput = inst.output](const InputArea::PointerData& data) {
        if (data.pressed || data.button != BTN_LEFT) {
          return;
        }
        const auto* surfaceOut = m_wayland->findOutputByWl(surfaceOutput);
        if (surfaceOut == nullptr) {
          return;
        }
        const double globalX = static_cast<double>(surfaceOut->logicalX) + static_cast<double>(data.localX);
        const double globalY = static_cast<double>(surfaceOut->logicalY) + static_cast<double>(data.localY);
        wl_output* picked = outputAtGlobalPoint(*m_wayland, globalX, globalY);
        if (picked == nullptr) {
          picked = surfaceOutput;
        }
        DeferredCall::callLater([this, picked] { completeFullscreenPick(picked); });
      });
    } else {
      input->setOnPress([this, output = inst.output](const InputArea::PointerData& data) {
        if (data.button != BTN_LEFT && data.button != BTN_RIGHT) {
          return;
        }

        if (m_pickMode == PickMode::Window || m_pickMode == PickMode::Screen) {
          const auto* pickOut = m_wayland->findOutputByWl(output);
          if (!data.pressed && data.button == BTN_LEFT && pickOut != nullptr) {
            const double pickX = static_cast<double>(pickOut->logicalX) + static_cast<double>(data.localX);
            const double pickY = static_cast<double>(pickOut->logicalY) + static_cast<double>(data.localY);
            // completePickAt() tears down surfaces; defer past InputDispatcher::pointerButton.
            DeferredCall::callLater([this, pickX, pickY] { completePickAt(pickX, pickY); });
          }
          return;
        }

        if (!data.pressed) {
          if (!m_dragging || data.button != m_dragButton) {
            return;
          }
          m_dragging = false;
          m_dragButton = 0;
          // completeSelection() tears down surfaces; defer past InputDispatcher::pointerButton.
          DeferredCall::callLater([this] { completeSelection(); });
          return;
        }

        if (m_dragging) {
          return;
        }

        const auto* out = m_wayland->findOutputByWl(output);
        if (out == nullptr) {
          return;
        }

        const double globalX = static_cast<double>(out->logicalX) + static_cast<double>(data.localX);
        const double globalY = static_cast<double>(out->logicalY) + static_cast<double>(data.localY);

        const DragMode pressMode = regionPressGesture({
            .confirming = m_confirming,
            .modifierMode = modifierMode(),
            .modifierHeld = modifierHeld(),
            .rightButton = data.button == BTN_RIGHT,
            .x = globalX,
            .y = globalY,
            .x0 = std::min(m_startGlobalX, m_currentGlobalX),
            .y0 = std::min(m_startGlobalY, m_currentGlobalY),
            .x1 = std::max(m_startGlobalX, m_currentGlobalX),
            .y1 = std::max(m_startGlobalY, m_currentGlobalY),
            .margin = std::max<double>(kRegionHandleMargin, m_selectionBorderWidth),
        });
        if (pressMode == DragMode::None) {
          return;
        }

        m_dragging = true;
        m_dragButton = data.button;
        m_dragMode = pressMode;

        if (m_dragMode == DragMode::NewSelection) {
          m_confirming = false;
          m_startGlobalX = globalX;
          m_startGlobalY = globalY;
          m_currentGlobalX = globalX;
          m_currentGlobalY = globalY;

          m_cursorGlobalX = globalX;
          m_cursorGlobalY = globalY;
          m_resizeBaseX = 0.0;
          m_resizeBaseY = 0.0;
        } else if (m_dragMode == DragMode::Move) {
          m_moveOffsetX = globalX;
          m_moveOffsetY = globalY;
        } else {
          // Calculate anchors (the opposite side of what we are dragging)
          const double x0 = std::min(m_startGlobalX, m_currentGlobalX);
          const double y0 = std::min(m_startGlobalY, m_currentGlobalY);
          const double x1 = std::max(m_startGlobalX, m_currentGlobalX);
          const double y1 = std::max(m_startGlobalY, m_currentGlobalY);

          m_resizeBaseX = 0.0;
          m_resizeBaseY = 0.0;

          if (m_dragMode == DragMode::LeftEdge
              || m_dragMode == DragMode::TopLeftCorner
              || m_dragMode == DragMode::BottomLeftCorner) {
            m_startGlobalX = x1;
            m_resizeBaseX = x0 - globalX;
            // Modifier resize keeps the edge relative to the grab point; plain drag snaps to it.
            m_currentGlobalX = modifierMode() ? x0 : globalX;
          } else if (
              m_dragMode == DragMode::RightEdge
              || m_dragMode == DragMode::TopRightCorner
              || m_dragMode == DragMode::BottomRightCorner
          ) {
            m_startGlobalX = x0;
            m_resizeBaseX = x1 - globalX;
            m_currentGlobalX = modifierMode() ? x1 : globalX;
          }

          if (m_dragMode == DragMode::TopEdge
              || m_dragMode == DragMode::TopLeftCorner
              || m_dragMode == DragMode::TopRightCorner) {
            m_startGlobalY = y1;
            m_resizeBaseY = y0 - globalY;
            m_currentGlobalY = modifierMode() ? y0 : globalY;
          } else if (
              m_dragMode == DragMode::BottomEdge
              || m_dragMode == DragMode::BottomLeftCorner
              || m_dragMode == DragMode::BottomRightCorner
          ) {
            m_startGlobalY = y0;
            m_resizeBaseY = y1 - globalY;
            m_currentGlobalY = modifierMode() ? y1 : globalY;
          }

          m_cursorGlobalX = globalX;
          m_cursorGlobalY = globalY;
        }

        // Set the gesture cursor on press, without waiting for motion.
        applyCursorShape(cursorShapeForDragMode(m_dragMode));
        updateSelectionVisuals();
        for (auto& instance : m_instances) {
          if (instance->surface != nullptr) {
            instance->surface->requestRedraw();
          }
        }
      });

      // The pointer already rests somewhere when the picker opens: highlight its target on enter,
      // not only after the first motion.
      input->setOnEnter([this, output = inst.output](const InputArea::PointerData& data) {
        const auto* out = m_wayland->findOutputByWl(output);
        if (out == nullptr || !m_pickMode.has_value() || m_dragging) {
          return;
        }
        m_cursorGlobalX = static_cast<double>(out->logicalX) + static_cast<double>(data.localX);
        m_cursorGlobalY = static_cast<double>(out->logicalY) + static_cast<double>(data.localY);
        updateHover(m_cursorGlobalX, m_cursorGlobalY);
      });
      input->setOnMotion([this, output = inst.output, inputPtr = input.get()](const InputArea::PointerData& data) {
        const auto* out = m_wayland->findOutputByWl(output);
        if (out == nullptr) {
          return;
        }

        const double globalX = static_cast<double>(out->logicalX) + static_cast<double>(data.localX);
        const double globalY = static_cast<double>(out->logicalY) + static_cast<double>(data.localY);

        if (m_pickMode.has_value() && !m_dragging) {
          m_cursorGlobalX = globalX;
          m_cursorGlobalY = globalY;
          updateHover(globalX, globalY);
          return;
        }

        if (!m_dragging) {
          if (m_confirming) {
            if (modifierMode()) {
              // Modifier drives the gesture: move cursor while held, crosshair otherwise.
              inputPtr->setCursorShape(
                  modifierHeld() ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_SCROLL
                                 : WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR
              );
            } else {
              // Default mode: preview the edge/corner hit zones on hover.
              const double x0 = std::min(m_startGlobalX, m_currentGlobalX);
              const double y0 = std::min(m_startGlobalY, m_currentGlobalY);
              const double x1 = std::max(m_startGlobalX, m_currentGlobalX);
              const double y1 = std::max(m_startGlobalY, m_currentGlobalY);

              DragMode hoverMode = hitTestSelection(
                  globalX, globalY, x0, y0, x1, y1, std::max<double>(kRegionHandleMargin, m_selectionBorderWidth)
              );
              inputPtr->setCursorShape(cursorShapeForDragMode(hoverMode));
            }
          } else {
            inputPtr->setCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR);
          }
          return;
        }

        if (m_dragMode == DragMode::Move) {
          const double deltaX = globalX - m_moveOffsetX;
          const double deltaY = globalY - m_moveOffsetY;

          m_startGlobalX += deltaX;
          m_currentGlobalX += deltaX;
          m_startGlobalY += deltaY;
          m_currentGlobalY += deltaY;

          m_moveOffsetX = globalX;
          m_moveOffsetY = globalY;
        } else {
          const bool resizeX = m_dragMode != DragMode::TopEdge && m_dragMode != DragMode::BottomEdge;
          const bool resizeY = m_dragMode != DragMode::LeftEdge && m_dragMode != DragMode::RightEdge;
          if (resizeX) {
            // Relative resize keeps the grabbed edge; other modes track the pointer.
            m_currentGlobalX = globalX + (modifierMode() ? m_resizeBaseX : 0.0);
          }
          if (resizeY) {
            m_currentGlobalY = globalY + (modifierMode() ? m_resizeBaseY : 0.0);
          }

          m_cursorGlobalX = globalX;
          m_cursorGlobalY = globalY;
        }

        updateSelectionVisuals();
        for (auto& instance : m_instances) {
          if (instance->surface != nullptr) {
            instance->surface->requestRedraw();
          }
        }
      });
    }

    input->setOnKeyDown([this](const InputArea::KeyData& key) {
      if (!key.pressed) {
        return;
      }
      if (KeybindMatcher::matches(KeybindAction::Cancel, key.sym, key.modifiers)) {
        cancelSelection();
        return;
      }
      if (m_confirming) {
        if (KeybindMatcher::matches(KeybindAction::Copy, key.sym, key.modifiers)) {
          DeferredCall::callLater([this] { confirmPendingSelection(ConfirmAction::ForceClipboard); });
          return;
        }
        if (KeybindMatcher::matches(KeybindAction::Save, key.sym, key.modifiers)) {
          DeferredCall::callLater([this] { confirmPendingSelection(ConfirmAction::ForceSave); });
          return;
        }
        if (isRegionConfirmKey(key.sym, m_regionModifierSpace)) {
          DeferredCall::callLater([this] { confirmPendingSelection(ConfirmAction::None); });
          return;
        }
      }
      if (KeybindMatcher::matches(KeybindAction::SelectAll, key.sym, key.modifiers)) {
        DeferredCall::callLater([this] { selectEntireDesktop(); });
      }
    });

    const auto* frozen = m_freezeScreen ? frozenImageForOutput(m_frozenScreenshots, inst.output) : nullptr;
    if (frozen != nullptr) {
      auto backdrop = ui::image({
          .fit = ImageFit::Stretch,
          .width = w,
          .height = h,
          .configure = [](Image& image) { image.setPosition(0.0F, 0.0F); },
      });
      if (!backdrop->setSourceRaw(
              renderer, frozen->rgba.data(), frozen->rgba.size(), frozen->width, frozen->height, frozen->width * 4,
              PixmapFormat::RGBA, false
          )) {
        kLog.warn("failed to upload frozen screenshot backdrop");
      }
      inst.backdrop = static_cast<Image*>(input->addChild(std::move(backdrop)));
    }

    // Dim the screen with four strips that frame the selected region. The
    // region itself stays fully transparent so it shows real colors and never
    // tints the captured pixels.
    auto makeDimStrip = [&] {
      auto strip = ui::box({
          // Fixed black scrim so it darkens under every theme.
          .fill = fixedColorSpec(rgba(0.0F, 0.0F, 0.0F, 1.0F)),
          .width = 0.0F,
          .height = 0.0F,
          .opacity = m_dimOpacity,
          .configure = [](Box& box) { box.setPosition(0.0F, 0.0F); },
      });
      return static_cast<Box*>(input->addChild(std::move(strip)));
    };
    inst.dimTop = makeDimStrip();
    inst.dimBottom = makeDimStrip();
    inst.dimLeft = makeDimStrip();
    inst.dimRight = makeDimStrip();

    Color border = colorForRole(ColorRole::Primary);
    border.a = 1.0F;

    auto selection = ui::box({
        .visible = false,
        .configure = [border, width = m_selectionBorderWidth](Box& box) {
          box.setBorder(fixedColorSpec(border), width);
        },
    });

    Color badgeFill = colorForRole(ColorRole::Surface);
    badgeFill.a = 0.94F;
    auto dimensionsBadge = ui::box({
        .fill = fixedColorSpec(badgeFill),
        .styleRadius = Style::radiusSm,
        .visible = false,
        .configure = [border](Box& box) { box.setBorder(fixedColorSpec(border), 1.0F); },
    });

    auto dimensionsLabel = ui::label({
        .fontSize = kDimensionFontSize,
        .fontWeight = FontWeight::Bold,
        .color = fixedColorSpec(border),
    });

    if (!m_fullscreenPick) {
      inst.dimensionsLabel = static_cast<Label*>(dimensionsBadge->addChild(std::move(dimensionsLabel)));
      inst.selection = static_cast<Box*>(input->addChild(std::move(selection)));
      inst.dimensionsBadge = static_cast<Box*>(input->addChild(std::move(dimensionsBadge)));
    }
    inst.input = input.get();
    inst.sceneRoot->addChild(std::move(input));

    if (m_fullscreenPick) {
      auto pickerBar = buildFullscreenPickerBar(*m_wayland, [this](wl_output* output) {
        DeferredCall::callLater([this, output] { completeFullscreenPick(output); });
      });
      Flex* pickerBarPtr = pickerBar.get();
      inst.sceneRoot->addChild(std::move(pickerBar));
      pickerBarPtr->layout(renderer);
      pickerBarPtr->setPosition((w - pickerBarPtr->width()) * 0.5F, Style::spaceMd);
    } else if (m_confirmRegion) {
      auto hintBar = buildConfirmHintBar(inst.confirmHintLabel);
      inst.confirmHint = hintBar.get();
      inst.sceneRoot->addChild(std::move(hintBar));
    }

    if (m_pickMode.has_value() && (m_modeBarOutput == nullptr || inst.output == m_modeBarOutput)) {
      const auto modes = availablePickModes();
      std::vector<ui::SegmentedOption> options;
      options.reserve(modes.size());
      std::size_t selected = 0;
      for (std::size_t i = 0; i < modes.size(); ++i) {
        options.push_back(
            {.label = pickModeLabel(modes[i]), .glyph = std::string(pickModeGlyph(modes[i])), .tooltip = {}}
        );
        if (modes[i] == *m_pickMode) {
          selected = i;
        }
      }
      auto host = ui::row(
          {
              .align = FlexAlign::Center,
              .justify = FlexJustify::Center,
              .padding = Style::spaceXs,
              .configure = [](Flex& control) { control.setCardStyle(1.0F, 0.94F, true); },
          },
          ui::segmented({
              .out = &inst.modeBar,
              .options = std::move(options),
              .selectedIndex = selected,
              .onChange = [this, modes](std::size_t index) {
                if (index < modes.size()) {
                  const PickMode mode = modes[index];
                  DeferredCall::callLater([this, mode] { changePickMode(mode); });
                }
              },
          })
      );
      if (!m_windowPicking && inst.modeBar != nullptr) {
        const auto windowIndex =
            static_cast<std::size_t>(std::distance(modes.begin(), std::ranges::find(modes, PickMode::Window)));
        inst.modeBar->setOptionEnabled(windowIndex, false);
        inst.modeBar->setOptionTooltip(windowIndex, m_windowPickUnavailableReason);
      }
      inst.modeBarHost = host.get();
      inst.sceneRoot->addChild(std::move(host));
      inst.modeBarHost->layout(renderer);
      const auto placement = std::ranges::find(m_modeBarPlacements, inst.output, &ModeBarPlacement::output);
      const bool atTop = placement != m_modeBarPlacements.end() && placement->top;
      const float inset = (placement != m_modeBarPlacements.end() ? placement->edgeInset : 0.0F) + Style::spaceLg;
      inst.modeBarHost->setPosition(
          std::round((w - inst.modeBarHost->width()) * 0.5F),
          atTop ? std::round(inset) : std::round(h - inst.modeBarHost->height() - inset)
      );
    }

    inst.surface->setSceneRoot(inst.sceneRoot.get());
    inst.inputDispatcher.setSceneRoot(inst.sceneRoot.get());
    // Mode bar tooltips are xdg_popups parented to this layer surface; destroySurfaces() force-destroys
    // them before the surface goes.
    inst.inputDispatcher.setHoverChangeCallback([instPtr = &inst](InputArea* /*old*/, InputArea* next) {
      if (instPtr->surface == nullptr) {
        return;
      }
      if (next != nullptr && instPtr->modeBarHost != nullptr) {
        const bool barInTopHalf = instPtr->modeBarHost->y() < static_cast<float>(instPtr->surface->height()) * 0.5F;
        next->setTooltipPlacement(barInTopHalf ? TooltipPlacement::Below : TooltipPlacement::Above);
      }
      TooltipManager::instance().onHoverChange(next, instPtr->surface->layerSurface(), instPtr->output);
    });
    inst.inputDispatcher.setCursorShapeCallback([this](std::uint32_t serial, std::uint32_t shape) {
      if (m_wayland != nullptr) {
        m_wayland->setCursorShape(serial, shape);
      }
    });
    if (inst.input != nullptr) {
      inst.inputDispatcher.setFocus(inst.input);
    }

    updateSelectionVisuals();
  }

  bool ScreenshotRegionOverlay::onPointerEvent(const PointerEvent& event) {
    if (!m_active) {
      return false;
    }

    Instance* target = nullptr;
    if (event.surface != nullptr) {
      for (auto& inst : m_instances) {
        if (inst != nullptr && inst->surface != nullptr && inst->surface->wlSurface() == event.surface) {
          target = inst.get();
          break;
        }
      }
    }

    if (target == nullptr) {
      for (auto& inst : m_instances) {
        if (inst != nullptr && inst->pointerInside) {
          target = inst.get();
          break;
        }
      }
    }

    if (target == nullptr) {
      return false;
    }

    const bool onTarget =
        event.surface != nullptr && target->surface != nullptr && event.surface == target->surface->wlSurface();

    switch (event.type) {
    case PointerEvent::Type::Enter:
      if (onTarget) {
        target->pointerInside = true;
        target->inputDispatcher.pointerEnter(static_cast<float>(event.sx), static_cast<float>(event.sy), event.serial);
      }
      return onTarget;
    case PointerEvent::Type::Leave:
      if (onTarget || target->pointerInside) {
        target->pointerInside = false;
        target->inputDispatcher.pointerLeave();
      }
      return onTarget || target->pointerInside;
    case PointerEvent::Type::Motion:
      if (onTarget) {
        target->pointerInside = true;
      }
      if (onTarget || target->pointerInside) {
        target->inputDispatcher.pointerMotion(static_cast<float>(event.sx), static_cast<float>(event.sy), 0);
        return true;
      }
      return false;
    case PointerEvent::Type::Button: {
      if (onTarget) {
        target->pointerInside = true;
      }
      if (!onTarget && !target->pointerInside) {
        return false;
      }
      const bool pressed = event.pressed;
      return target->inputDispatcher.pointerButton(
          static_cast<float>(event.sx), static_cast<float>(event.sy), event.button, pressed, event.serial, event.time,
          event.touch
      );
    }
    case PointerEvent::Type::Axis:
      if (onTarget || target->pointerInside) {
        return target->inputDispatcher.pointerAxis(
            static_cast<float>(event.sx), static_cast<float>(event.sy), event.axis, event.axisSource, event.axisValue,
            event.axisDiscrete, event.axisValue120, event.axisLines
        );
      }
      return false;
    }

    return false;
  }

  void ScreenshotRegionOverlay::onKeyboardEvent(const KeyboardEvent& event) {
    if (!m_active) {
      return;
    }

    if (m_regionModifierSpace && KeySymbol::isSpace(event.sym)) {
      setSpaceHeld(true);
      return;
    }

    // Whichever Noctalia surface holds the keyboard: on niri an older exclusive panel such as the
    // launcher keeps it under the overlay, and the keys must still act here, not there (#4641).
    if (KeybindMatcher::matches(KeybindAction::Cancel, event.sym, event.modifiers)) {
      cancelSelection();
      return;
    }
    if (m_confirming) {
      if (KeybindMatcher::matches(KeybindAction::Copy, event.sym, event.modifiers)) {
        confirmPendingSelection(ConfirmAction::ForceClipboard);
        return;
      }
      if (KeybindMatcher::matches(KeybindAction::Save, event.sym, event.modifiers)) {
        confirmPendingSelection(ConfirmAction::ForceSave);
        return;
      }
      if (isRegionConfirmKey(event.sym, m_regionModifierSpace)) {
        confirmPendingSelection(ConfirmAction::None);
        return;
      }
    }
    if (!m_confirming && !m_dragging && handlePickModeKey(event)) {
      return;
    }
    if (KeybindMatcher::matches(KeybindAction::SelectAll, event.sym, event.modifiers)) {
      selectEntireDesktop();
    }
  }

  bool ScreenshotRegionOverlay::handlePickModeKey(const KeyboardEvent& event) {
    if (!m_pickMode.has_value()) {
      return false;
    }
    const auto modes = availablePickModes();
    const auto selectable = [this](PickMode mode) { return mode != PickMode::Window || m_windowPicking; };
    // Digits pick a mode by its place in the mode bar.
    if (event.sym >= XKB_KEY_1
        && event.sym < XKB_KEY_1 + modes.size()
        && (event.modifiers & (KeyMod::Ctrl | KeyMod::Alt | KeyMod::Super)) == 0) {
      changePickMode(modes[event.sym - XKB_KEY_1]);
      return true;
    }
    // The configurable focus and navigation keys step through the modes, skipping a disabled one.
    const bool back = KeybindMatcher::matches(KeybindAction::TabPrevious, event.sym, event.modifiers)
        || KeybindMatcher::matches(KeybindAction::Left, event.sym, event.modifiers);
    const bool forward = !back
        && (KeybindMatcher::matches(KeybindAction::TabNext, event.sym, event.modifiers)
            || KeybindMatcher::matches(KeybindAction::Right, event.sym, event.modifiers));
    if (back || forward) {
      const auto current =
          static_cast<std::ptrdiff_t>(std::distance(modes.begin(), std::ranges::find(modes, *m_pickMode)));
      const auto count = static_cast<std::ptrdiff_t>(modes.size());
      for (std::ptrdiff_t step = 1; step < count; ++step) {
        const auto index = ((current + (back ? -step : step)) % count + count) % count;
        if (selectable(modes[static_cast<std::size_t>(index)])) {
          changePickMode(modes[static_cast<std::size_t>(index)]);
          break;
        }
      }
      return true;
    }
    // Validate (Enter or Space by default) takes what the highlight shows, as a click there would.
    if (KeybindMatcher::matches(KeybindAction::Validate, event.sym, event.modifiers)
        && *m_pickMode != PickMode::Region) {
      completePickAt(m_cursorGlobalX, m_cursorGlobalY);
      return true;
    }
    return false;
  }

  bool ScreenshotRegionOverlay::onKeyRelease(const KeyboardEvent& event) {
    if (!m_active || !m_regionModifierSpace || !KeySymbol::isSpace(event.sym)) {
      return false;
    }
    setSpaceHeld(false);
    return true;
  }

  void ScreenshotRegionOverlay::abortWithError(const std::string& message) {
    if (!m_active) {
      return;
    }
    // Stop further frames from re-triggering the abort while teardown is pending.
    m_active = false;
    kLog.warn("aborting screenshot region overlay: {}", message);
    FailureCallback onFailure = m_onFailure;
    // Defer past the surface's prepareFrame callback before destroying its surfaces.
    DeferredCall::callLater([this, onFailure, message] {
      cancel();
      if (onFailure) {
        onFailure(message);
      }
    });
  }

  void ScreenshotRegionOverlay::updateSelectionVisuals() {
    // Lay out the four dim strips so they cover the surface except for the hole
    // rect (surface-local). An empty hole dims the whole surface.
    const auto layoutDimFrame = [](Instance& inst, float surfaceW, float surfaceH, float hx0, float hy0, float hx1,
                                   float hy1) {
      hx0 = std::clamp(hx0, 0.0F, surfaceW);
      hx1 = std::clamp(hx1, 0.0F, surfaceW);
      hy0 = std::clamp(hy0, 0.0F, surfaceH);
      hy1 = std::clamp(hy1, 0.0F, surfaceH);
      if (hx1 < hx0 || hy1 < hy0) {
        hx0 = hy0 = hx1 = hy1 = 0.0F;
      }
      if (inst.dimTop != nullptr) {
        inst.dimTop->setPosition(0.0F, 0.0F);
        inst.dimTop->setSize(surfaceW, hy0);
      }
      if (inst.dimBottom != nullptr) {
        inst.dimBottom->setPosition(0.0F, hy1);
        inst.dimBottom->setSize(surfaceW, surfaceH - hy1);
      }
      if (inst.dimLeft != nullptr) {
        inst.dimLeft->setPosition(0.0F, hy0);
        inst.dimLeft->setSize(hx0, hy1 - hy0);
      }
      if (inst.dimRight != nullptr) {
        inst.dimRight->setPosition(hx1, hy0);
        inst.dimRight->setSize(surfaceW - hx1, hy1 - hy0);
      }
    };

    // While the picker shows a target (no drag, or one still too small for a region), the hover
    // highlight takes the selection's place.
    const bool showHover = m_pickMode.has_value()
        && m_hoverRect.has_value()
        && (!m_dragging || (*m_pickMode == PickMode::Auto && dragIsClick()));
    if (!showHover && m_pickMode.has_value() && m_dragging && dragIsClick()) {
      for (auto& inst : m_instances) {
        if (inst->surface != nullptr) {
          layoutDimFrame(
              *inst, static_cast<float>(inst->surface->width()), static_cast<float>(inst->surface->height()), 0.0F,
              0.0F, 0.0F, 0.0F
          );
        }
        if (inst->selection != nullptr) {
          inst->selection->setVisible(false);
        }
      }
      return;
    }
    if (!showHover && !m_dragging && !m_confirming) {
      for (auto& inst : m_instances) {
        if (inst->surface != nullptr) {
          layoutDimFrame(
              *inst, static_cast<float>(inst->surface->width()), static_cast<float>(inst->surface->height()), 0.0F,
              0.0F, 0.0F, 0.0F
          );
        }
        if (inst->selection != nullptr) {
          inst->selection->setVisible(false);
        }
        if (inst->dimensionsBadge != nullptr) {
          inst->dimensionsBadge->setVisible(false);
        }
        if (inst->confirmHint != nullptr) {
          inst->confirmHint->setVisible(false);
        }
      }
      return;
    }

    const int globalX0 =
        showHover ? m_hoverRect->x : static_cast<int>(std::floor(std::min(m_startGlobalX, m_currentGlobalX)));
    const int globalY0 =
        showHover ? m_hoverRect->y : static_cast<int>(std::floor(std::min(m_startGlobalY, m_currentGlobalY)));
    const int globalX1 = showHover ? m_hoverRect->x + m_hoverRect->width
                                   : static_cast<int>(std::ceil(std::max(m_startGlobalX, m_currentGlobalX)));
    const int globalY1 = showHover ? m_hoverRect->y + m_hoverRect->height
                                   : static_cast<int>(std::ceil(std::max(m_startGlobalY, m_currentGlobalY)));

    // The badge reports the saved file's dimensions: one touched output's crop passes through,
    // several compose onto a uniform-density canvas. Decide over every output. Odd transforms
    // swap the mode axes relative to the oriented frame.
    std::vector<RegionPieceRatio> coveredPieces;
    for (const auto& output : m_wayland->outputs()) {
      const int oLeft = output.logicalX;
      const int oTop = output.logicalY;
      const int oRight = output.logicalX + output.logicalWidth;
      const int oBottom = output.logicalY + output.logicalHeight;
      const int px0 = std::max(globalX0, oLeft);
      const int py0 = std::max(globalY0, oTop);
      const int px1 = std::min(globalX1, oRight);
      const int py1 = std::min(globalY1, oBottom);
      if (px1 <= px0 || py1 <= py0) {
        continue;
      }
      const bool rotated = (output.effectiveTransform() & 1) != 0;
      const int modeW = rotated ? output.height : output.width;
      const int modeH = rotated ? output.width : output.height;
      const double outputScale = output.configuredScale();
      const double scaleX = devicePixelsPerLogicalUnit(modeW, output.logicalWidth, outputScale);
      const double scaleY = devicePixelsPerLogicalUnit(modeH, output.logicalHeight, outputScale);
      coveredPieces.push_back(
          RegionPieceRatio{
              .cropWidth = deviceSelectionExtent(px0 - oLeft, px1 - oLeft, scaleX, modeW),
              .cropHeight = deviceSelectionExtent(py0 - oTop, py1 - oTop, scaleY, modeH),
              .outputWidth = modeW,
              .outputLogicalWidth = output.logicalWidth,
              .outputHeight = modeH,
              .outputLogicalHeight = output.logicalHeight,
              .outputScale = outputScale,
          }
      );
    }
    const RegionCanvasSize canvas = regionCanvasSize(globalX1 - globalX0, globalY1 - globalY0, coveredPieces);

    char dimensionText[32];
    std::snprintf(dimensionText, sizeof(dimensionText), "%dx%d", canvas.width, canvas.height);

    for (auto& inst : m_instances) {
      if (inst->selection == nullptr || inst->surface == nullptr) {
        continue;
      }
      const auto surfaceW = static_cast<float>(inst->surface->width());
      const auto surfaceH = static_cast<float>(inst->surface->height());
      const auto* out = m_wayland->findOutputByWl(inst->output);
      if (out == nullptr) {
        layoutDimFrame(*inst, surfaceW, surfaceH, 0.0F, 0.0F, 0.0F, 0.0F);
        inst->selection->setVisible(false);
        if (inst->dimensionsBadge != nullptr) {
          inst->dimensionsBadge->setVisible(false);
        }
        continue;
      }

      const int outLeft = out->logicalX;
      const int outTop = out->logicalY;
      const int outRight = out->logicalX + out->logicalWidth;
      const int outBottom = out->logicalY + out->logicalHeight;

      const int ix0 = std::max(globalX0, outLeft);
      const int iy0 = std::max(globalY0, outTop);
      const int ix1 = std::min(globalX1, outRight);
      const int iy1 = std::min(globalY1, outBottom);
      if (ix1 <= ix0 || iy1 <= iy0) {
        layoutDimFrame(*inst, surfaceW, surfaceH, 0.0F, 0.0F, 0.0F, 0.0F);
        inst->selection->setVisible(false);
        if (inst->dimensionsBadge != nullptr) {
          inst->dimensionsBadge->setVisible(false);
        }
        continue;
      }

      // Snap the hole to device pixels. At fractional scales a logical edge can
      // land mid-pixel, where the abutting strips each get partial AA coverage
      // and their blended alpha falls short of the scrim, leaving a faint seam.
      const float pixelScale = std::max(1.0F, inst->surface->effectiveBufferScale());
      const auto snapToDevicePixel = [pixelScale](int logical) {
        return std::round(static_cast<float>(logical) * pixelScale) / pixelScale;
      };
      const float holeX0 = snapToDevicePixel(ix0 - outLeft);
      const float holeY0 = snapToDevicePixel(iy0 - outTop);
      const float holeX1 = snapToDevicePixel(ix1 - outLeft);
      const float holeY1 = snapToDevicePixel(iy1 - outTop);
      layoutDimFrame(*inst, surfaceW, surfaceH, holeX0, holeY0, holeX1, holeY1);

      // The outline is inset, so expand it outward to keep the border out of the
      // captured (undimmed) region.
      // At a surface edge the outline moves inside the hole, so a whole-output target stays outlined.
      const float frameX0 = std::max(0.0F, holeX0 - m_selectionBorderWidth);
      const float frameY0 = std::max(0.0F, holeY0 - m_selectionBorderWidth);
      const float frameX1 = std::min(surfaceW, holeX1 + m_selectionBorderWidth);
      const float frameY1 = std::min(surfaceH, holeY1 + m_selectionBorderWidth);
      inst->selection->setVisible(true);
      inst->selection->setPosition(frameX0, frameY0);
      inst->selection->setSize(frameX1 - frameX0, frameY1 - frameY0);

      if (inst->dimensionsBadge != nullptr && inst->dimensionsLabel != nullptr && m_renderContext != nullptr) {
        const bool showBadge = m_dragging && !showHover && m_dragMode != DragMode::Move;
        const double targetX = m_cursorGlobalX;
        const double targetY = m_cursorGlobalY;
        const bool badgeOnOutput = targetX >= outLeft && targetX < outRight && targetY >= outTop && targetY < outBottom;

        if (showBadge && badgeOnOutput && m_showRegionDimensions) {
          inst->dimensionsLabel->setText(dimensionText);
          inst->dimensionsLabel->measure(inst->surface->renderTarget().renderer());

          const float badgeWidth = inst->dimensionsLabel->width() + (kDimensionPaddingX * 2.0F);
          const float badgeHeight = inst->dimensionsLabel->height() + (kDimensionPaddingY * 2.0F);
          inst->dimensionsBadge->setSize(badgeWidth, badgeHeight);

          const auto badgePos = placeRegionBadge(
              surfaceW, surfaceH, holeX0 - m_selectionBorderWidth, holeY0 - m_selectionBorderWidth,
              holeX1 + m_selectionBorderWidth, holeY1 + m_selectionBorderWidth, badgeWidth, badgeHeight
          );

          inst->dimensionsBadge->setPosition(badgePos.x, badgePos.y);
          inst->dimensionsLabel->setPosition(kDimensionPaddingX, kDimensionPaddingY);
          inst->dimensionsBadge->setVisible(true);
        } else {
          inst->dimensionsBadge->setVisible(false);
        }
      }
    }

    if (m_renderContext != nullptr) {
      for (auto& inst : m_instances) {
        if (inst->confirmHint == nullptr || inst->surface == nullptr) {
          continue;
        }
        const bool showHint = m_confirming && m_showRegionHint;
        inst->confirmHint->setVisible(showHint);
        if (!showHint) {
          continue;
        }
        if (inst->confirmHintLabel != nullptr) {
          inst->confirmHintLabel->setText(
              i18n::tr(
                  m_regionModifierSpace ? "bar.screenshot.confirm-region-space" : "bar.screenshot.confirm-region",
                  "copy", m_copyKeybindLabel, "save", m_saveKeybindLabel, "cancel", m_cancelKeybindLabel
              )
          );
        }
        const auto surfaceW = static_cast<float>(inst->surface->width());
        const auto surfaceH = static_cast<float>(inst->surface->height());
        Renderer& renderer = inst->surface->renderTarget().renderer();
        inst->confirmHint->layout(renderer);
        const float y = std::max(Style::spaceMd, surfaceH - inst->confirmHint->height() - Style::spaceMd);
        inst->confirmHint->setPosition((surfaceW - inst->confirmHint->width()) * 0.5F, y);
      }
    }
  }

  void ScreenshotRegionOverlay::completeSelection() {
    m_dragging = false;
    if (m_pickMode.has_value() && dragIsClick()) {
      if (m_pickMode == PickMode::Auto) {
        completePickAt(m_startGlobalX, m_startGlobalY);
        return;
      }
      // A click without a region keeps the picker open in Region mode.
      m_startGlobalX = m_currentGlobalX;
      m_startGlobalY = m_currentGlobalY;
      updateSelectionVisuals();
      redrawAll();
      return;
    }
    const int globalX0 = static_cast<int>(std::floor(std::min(m_startGlobalX, m_currentGlobalX)));
    const int globalY0 = static_cast<int>(std::floor(std::min(m_startGlobalY, m_currentGlobalY)));
    const int globalX1 = static_cast<int>(std::ceil(std::max(m_startGlobalX, m_currentGlobalX)));
    const int globalY1 = static_cast<int>(std::ceil(std::max(m_startGlobalY, m_currentGlobalY)));
    const int width = globalX1 - globalX0;
    const int height = globalY1 - globalY0;

    if (width < 2 || height < 2) {
      m_active = false;
      destroySurfaces();
      if (m_onComplete) {
        m_onComplete(std::nullopt, nullptr, ConfirmAction::None);
      }
      return;
    }

    if (m_confirmRegion) {
      m_confirming = true;
      m_startGlobalX = static_cast<double>(globalX0);
      m_startGlobalY = static_cast<double>(globalY0);
      m_currentGlobalX = static_cast<double>(globalX1);
      m_currentGlobalY = static_cast<double>(globalY1);
      updateSelectionVisuals();
      for (auto& instance : m_instances) {
        if (instance->surface != nullptr) {
          instance->surface->requestRedraw();
        }
      }
      return;
    }

    m_active = false;
    destroySurfaces();

    LogicalRect region{
        .x = globalX0,
        .y = globalY0,
        .width = width,
        .height = height,
    };
    if (m_onComplete) {
      m_onComplete(region, nullptr, ConfirmAction::None);
    }
  }

  void ScreenshotRegionOverlay::selectEntireDesktop() {
    if (!m_active || m_fullscreenPick || m_wayland == nullptr) {
      return;
    }
    const auto bounds = globalDesktopBounds(*m_wayland);
    if (!bounds.has_value() || bounds->width < 2 || bounds->height < 2) {
      return;
    }
    m_dragging = false;
    m_dragMode = DragMode::None;
    m_startGlobalX = static_cast<double>(bounds->x);
    m_startGlobalY = static_cast<double>(bounds->y);
    m_currentGlobalX = static_cast<double>(bounds->x + bounds->width);
    m_currentGlobalY = static_cast<double>(bounds->y + bounds->height);
    completeSelection();
  }

  void ScreenshotRegionOverlay::confirmPendingSelection(ConfirmAction action) {
    if (!m_active || !m_confirming) {
      return;
    }

    const int globalX0 = static_cast<int>(std::floor(std::min(m_startGlobalX, m_currentGlobalX)));
    const int globalY0 = static_cast<int>(std::floor(std::min(m_startGlobalY, m_currentGlobalY)));
    const int globalX1 = static_cast<int>(std::ceil(std::max(m_startGlobalX, m_currentGlobalX)));
    const int globalY1 = static_cast<int>(std::ceil(std::max(m_startGlobalY, m_currentGlobalY)));
    const int width = globalX1 - globalX0;
    const int height = globalY1 - globalY0;

    m_confirming = false;
    m_active = false;
    destroySurfaces();

    if (width < 2 || height < 2) {
      if (m_onComplete) {
        m_onComplete(std::nullopt, nullptr, ConfirmAction::None);
      }
      return;
    }

    LogicalRect region{
        .x = globalX0,
        .y = globalY0,
        .width = width,
        .height = height,
    };
    if (m_onComplete) {
      m_onComplete(region, nullptr, action);
    }
  }

  void ScreenshotRegionOverlay::completeFullscreenPick(wl_output* output) {
    if (!m_active || output == nullptr || m_wayland == nullptr) {
      if (m_onComplete) {
        m_onComplete(std::nullopt, nullptr, ConfirmAction::None);
      }
      return;
    }

    const auto* out = m_wayland->findOutputByWl(output);
    if (out == nullptr) {
      m_active = false;
      destroySurfaces();
      if (m_onComplete) {
        m_onComplete(std::nullopt, nullptr, ConfirmAction::None);
      }
      return;
    }

    m_active = false;
    destroySurfaces();

    LogicalRect region{
        .x = 0,
        .y = 0,
        .width = out->logicalWidth,
        .height = out->logicalHeight,
    };
    if (m_onComplete) {
      m_onComplete(region, output, ConfirmAction::None);
    }
  }

} // namespace capture
