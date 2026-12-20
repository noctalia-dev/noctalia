#pragma once

#include "capture/screenshot_image.h"
#include "capture/screenshot_region_gesture.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class RenderContext;
class Segmented;
class WaylandConnection;
struct KeyboardEvent;
struct PointerEvent;

namespace capture {

  enum class ConfirmAction { None, ForceClipboard, ForceSave };

  // What a click or drag captures in the picker: Auto takes a dragged region, else the window under a
  // click, else the output; the others take only their own target.
  enum class PickMode : std::uint8_t { Auto, Screen, Window, Region };

  struct PickWindow {
    std::string id;
    LogicalRect rect;
  };

  // Where the picker's mode bar sits on one output: on the edge of a horizontal bar or dock, just
  // inside it, like a panel attached to the bar. Outputs without an entry get the bottom edge.
  struct ModeBarPlacement {
    wl_output* output = nullptr;
    bool top = false;
    float edgeInset = 0.0F; // logical pixels the bar or dock occupies from that screen edge
  };

  // A drag smaller than this on either axis, in logical pixels, counts as a click.
  inline constexpr int kPickClickThreshold = 8;

  class ScreenshotRegionOverlay {
  public:
    using CompleteCallback = std::function<void(std::optional<LogicalRect>, wl_output* output, ConfirmAction action)>;
    using FailureCallback = std::function<void(const std::string& message)>;
    using WindowPickCallback = std::function<void(const std::string& windowId)>;

    ScreenshotRegionOverlay();
    ~ScreenshotRegionOverlay();

    void initialize(WaylandConnection& wayland, RenderContext* renderContext);
    void setCompleteCallback(CompleteCallback callback);
    void setFailureCallback(FailureCallback callback);
    void setWindowPickCallback(WindowPickCallback callback);
    // Applies to the next begin(). A mode turns the overlay into the picker with a mode bar and a hover
    // highlight; nullopt keeps the plain region overlay. windowPicking offers the Window mode; windows
    // are the on-screen windows, topmost first.
    void setPickMode(std::optional<PickMode> mode, bool windowPicking, std::vector<PickWindow> windows);
    // Tooltip of the disabled Window mode.
    void setWindowPickUnavailableReason(std::string reason) { m_windowPickUnavailableReason = std::move(reason); }
    // Per-output mode bar edge. Applies to the next begin().
    void setModeBarPlacements(std::vector<ModeBarPlacement> placements);
    // The output that shows the mode bar, normally where the picker was opened; nullptr shows it on
    // every output. Applies to the next begin().
    void setModeBarOutput(wl_output* output);
    void setConfirmKeybindLabels(std::string copyLabel, std::string saveLabel, std::string cancelLabel);
    void setFrozenScreenshots(std::vector<FrozenScreenshot> screenshots);
    // KeyMod bitmask, or the Space key, to hold to move/resize a selection; 0 and false = no
    // modifier needed.
    void setRegionModifier(std::uint32_t mask, bool spaceKey);
    void setSelectionBorderWidth(float width);
    void setDimOpacity(float opacity);
    void setShowRegionHint(bool show);
    void setShowRegionDimensions(bool show);
    [[nodiscard]] std::vector<FrozenScreenshot> takeFrozenScreenshots();
    void begin(
        bool freezeScreen, bool fullscreenPick = false, bool confirmRegion = false,
        std::optional<LogicalRect> initialRegion = std::nullopt
    );
    void cancel();
    void cancelSelection();
    void onOutputChange();

    // Valid ≥2×2 selection left behind by cancelSelection (cleared on read).
    [[nodiscard]] std::optional<LogicalRect> takeAbandonedRegion();

    bool isActive() const noexcept { return m_active; }
    bool onPointerEvent(const PointerEvent& event);
    void onKeyboardEvent(const KeyboardEvent& event);
    // Tracks the release of a held Space modifier; true when the release was the overlay's.
    bool onKeyRelease(const KeyboardEvent& event);
    // Seat modifier change; refreshes the gesture cursor without pointer motion.
    void onModifiersChanged();

  private:
    struct Instance;

    // Keys of the mode bar: digits, and the Focus Next/Previous, Navigate Left/Right and Validate
    // keybinds. True when handled.
    bool handlePickModeKey(const KeyboardEvent& event);

    DragMode m_dragMode = DragMode::None;
    double m_moveOffsetX = 0.0;
    double m_moveOffsetY = 0.0;
    // Edge-to-pointer grab offset at press, so modifier resize follows the pointer relatively.
    double m_resizeBaseX = 0.0;
    double m_resizeBaseY = 0.0;
    std::vector<ModeBarPlacement> m_modeBarPlacements;
    wl_output* m_modeBarOutput = nullptr;
    double m_cursorGlobalX = 0.0;
    double m_cursorGlobalY = 0.0;

    void ensureSurfaces();
    void destroySurfaces();
    bool surfacesMatchOutputs() const;
    void prepareFrame(Instance& instance, bool needsUpdate, bool needsLayout);
    void abortWithError(const std::string& message);
    void updateSelectionVisuals();
    // Stores the shape on every instance and pushes it to the compositor right away.
    void applyCursorShape(std::uint32_t shape);
    bool modifierMode() const;
    bool modifierHeld() const;
    void setSpaceHeld(bool held);
    void completeSelection();
    void selectEntireDesktop();
    void confirmPendingSelection(ConfirmAction action = ConfirmAction::None);
    void completeFullscreenPick(wl_output* output);
    std::optional<LogicalRect> selectionRectIfValid() const;
    // Window or output a click at this point takes in the current pick mode.
    struct PickTarget {
      LogicalRect rect;
      std::string windowId;
      wl_output* output = nullptr;
    };
    std::optional<PickTarget> pickTargetAt(double globalX, double globalY) const;
    void updateHover(double globalX, double globalY);
    void completePickAt(double globalX, double globalY);
    void changePickMode(PickMode mode);
    [[nodiscard]] bool dragIsClick() const;
    [[nodiscard]] std::vector<PickMode> availablePickModes() const;
    void redrawAll();

    WaylandConnection* m_wayland = nullptr;
    RenderContext* m_renderContext = nullptr;
    CompleteCallback m_onComplete;
    FailureCallback m_onFailure;
    WindowPickCallback m_onWindowPick;
    std::optional<PickMode> m_pickMode;
    bool m_windowPicking = false;
    std::string m_windowPickUnavailableReason;
    std::vector<PickWindow> m_pickWindows;
    std::optional<LogicalRect> m_hoverRect;
    std::vector<std::unique_ptr<Instance>> m_instances;
    std::vector<FrozenScreenshot> m_frozenScreenshots;
    std::optional<LogicalRect> m_abandonedRegion;
    std::string m_copyKeybindLabel;
    std::string m_saveKeybindLabel;
    std::string m_cancelKeybindLabel;
    std::uint32_t m_regionModifierMask = 0;
    bool m_regionModifierSpace = false;
    bool m_spaceHeld = false;
    float m_selectionBorderWidth = 2.0F;
    float m_dimOpacity = 0.65F;
    bool m_showRegionHint = true;
    bool m_showRegionDimensions = true;
    bool m_active = false;
    bool m_freezeScreen = false;
    bool m_fullscreenPick = false;
    bool m_confirmRegion = false;
    bool m_confirming = false;
    bool m_dragging = false;
    // Set on press, cleared by completeSelection(); blocks presses while the release's deferred completion is queued.
    bool m_selectionPending = false;
    std::uint32_t m_dragButton = 0;
    double m_startGlobalX = 0.0;
    double m_startGlobalY = 0.0;
    double m_currentGlobalX = 0.0;
    double m_currentGlobalY = 0.0;
  };

} // namespace capture
