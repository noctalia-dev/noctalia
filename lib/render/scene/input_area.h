#pragma once

#include "render/scene/node.h"
#include "render/scene/tooltip_content.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <linux/input-event-codes.h>
#include <map>
#include <memory>
#include <string>
#include <string_view>

class TextInputClient;

class InputArea : public Node {
public:
  enum class HitShape : std::uint8_t {
    Rect,
    Circle,
  };

  struct PointerData {
    float localX = 0.0F;
    float localY = 0.0F;
    // Coordinates in the dispatcher's scene (the parent wl_surface).
    float sceneX = 0.0F;
    float sceneY = 0.0F;
    std::uint32_t serial = 0;
    std::uint32_t time = 0;
    std::uint32_t button = 0;
    std::uint32_t axis = 0;
    std::uint32_t axisSource = 0;
    bool pressed = false;
    double axisValue = 0.0;
    std::int32_t axisDiscrete = 0;
    std::int32_t axisValue120 = 0;
    float axisLines = 0.0F;
    float axisSteps = 0.0F;
    bool axisStepStartsGesture = false;

    float scrollDelta(float wheelStep) const noexcept;

    // Whole wheel-detent steps accumulated by the InputArea (positive = scroll
    // down), for discrete stepping (volume, workspace cycling, ...). An event
    // carrying detent info (value120/discrete) yields exactly one step per
    // notch, so notches never merge or multiply however fast the wheel turns.
    // Detent-less streams (touchpads, wheels on compositors that send neither)
    // accrue to a detent-equivalent and are rate-capped, so a flick steps at a
    // usable pace instead of racing the finger. Use scrollDelta() for
    // continuous content scrolling (lists, scrollbars).
    float scrollSteps() const noexcept { return axisSteps; }

    // True on the first step of a scroll gesture in this direction: the axis stream had gone
    // quiet, or it just reversed. A consumer that wants a quick flick to count once however many
    // notches it emitted acts only on this one and ignores the rest of the burst; ramping
    // consumers (volume, brightness, sliders) take every step and never look at it.
    bool scrollStepStartsGesture() const noexcept { return axisStepStartsGesture; }
  };

  struct KeyData {
    std::uint32_t sym = 0;       // XKB keysym
    std::uint32_t utf32 = 0;     // Unicode codepoint (0 for non-printable keys)
    std::uint32_t modifiers = 0; // KeyMod bitmask
    bool pressed = false;
    bool preedit = false; // dead key preview (composing in progress)
  };

  using PointerCallback = std::function<void(const PointerData&)>;
  using AxisCallback = std::function<bool(const PointerData&)>;
  using KeyCallback = std::function<void(const KeyData&)>;
  using VoidCallback = std::function<void()>;
  using DestroyCallback = std::function<void(InputArea*)>;
  using TooltipProvider = std::function<TooltipContent()>;
  using TooltipChangedCallback = std::function<void(InputArea*)>;

  InputArea();
  ~InputArea() override;

  static std::uint32_t buttonMask(std::uint32_t button) noexcept;
  static std::uint32_t buttonMask(std::initializer_list<std::uint32_t> buttons) noexcept;

  // InputArea is a transparent hit-test wrapper with no layout semantics of its
  // own; its internal layout hook forwards to visible children so callers can
  // use it as a clickable container without manually re-laying children.

  // Pointer callback setters
  void setOnEnter(PointerCallback callback);
  void setOnLeave(VoidCallback callback);
  void setOnMotion(PointerCallback callback);
  void setOnPress(PointerCallback callback);
  void setOnClick(PointerCallback callback);
  void setOnCancel(VoidCallback callback);
  void setOnAxis(PointerCallback callback);
  void setOnAxisHandler(AxisCallback callback);

  // Keyboard / focus
  void setFocusable(bool focusable);
  bool focusable() const noexcept { return m_focusable; }
  // A keyboard-accessible action inside an editor can leave pointer focus with the editor.
  void setFocusOnPointerPress(bool enabled) noexcept { m_focusOnPointerPress = enabled; }
  bool focusableByPointer() const noexcept { return m_focusable && m_focusOnPointerPress; }
  void setTabStop(bool tabStop);
  bool tabStop() const noexcept { return m_tabStop; }
  void setTabFocusKey(std::string key);
  std::string_view tabFocusKey() const noexcept { return m_tabFocusKey; }
  bool focused() const noexcept { return m_focused; }
  void setOnKeyDown(KeyCallback callback);
  void setOnKeyUp(KeyCallback callback);
  void setOnFocusGain(VoidCallback callback);
  void setOnFocusLoss(VoidCallback callback);
  // Called on the focused area when InputDispatcher::keyboardModality() flips, so focus indicators can follow it.
  void setOnKeyboardModalityChange(VoidCallback callback);
  void setTextInputClient(TextInputClient* client);
  TextInputClient* textInputClient() const noexcept { return m_textInputClient; }
  // Keyboard-capturing controls (e.g. keybind recorder) keep focus after a pointer release.
  void setRetainsFocusOnPointerRelease(bool retain);
  bool retainsFocusOnPointerRelease() const noexcept { return m_retainsFocusOnPointerRelease; }
  // While set, the focused area receives every key first, including chords hosts
  // would otherwise intercept (Cancel, Tab): a recording keybind recorder must be
  // able to record Escape.
  void setCapturesAllKeys(bool capture) noexcept { m_capturesAllKeys = capture; }
  bool capturesAllKeys() const noexcept { return m_capturesAllKeys; }

  // Configuration
  void setCursorShape(std::uint32_t shape);
  std::uint32_t cursorShape() const noexcept { return m_cursorShape; }

  void setAcceptedButtons(std::uint32_t mask);
  std::uint32_t acceptedButtons() const noexcept { return m_acceptedButtons; }
  bool acceptsButton(std::uint32_t button) const noexcept;

  // The axis counterpart of the button mask. An area that does not accept a scroll direction
  // reports those events unconsumed, so the dispatcher's ancestor walk carries them past it.
  enum class ScrollDirection : std::uint8_t { Up, Down, Left, Right };
  static std::uint32_t scrollDirectionMask(ScrollDirection direction) noexcept {
    return 1U << static_cast<std::uint32_t>(direction);
  }
  static std::uint32_t allScrollDirections() noexcept {
    return scrollDirectionMask(ScrollDirection::Up)
        | scrollDirectionMask(ScrollDirection::Down)
        | scrollDirectionMask(ScrollDirection::Left)
        | scrollDirectionMask(ScrollDirection::Right);
  }
  void setAcceptedScrollDirections(std::uint32_t mask) noexcept { m_acceptedScrollDirections = mask; }
  std::uint32_t acceptedScrollDirections() const noexcept { return m_acceptedScrollDirections; }

  // Marks a scroll-view viewport as a touch drag-to-scroll target on one axis.
  // The dispatcher hands a touch drag past child areas to the nearest marked ancestor.
  enum class TouchScrollAxis : std::uint8_t { None, Vertical, Horizontal };
  void setTouchScrollAxis(TouchScrollAxis axis) noexcept { m_touchScrollAxis = axis; }
  TouchScrollAxis touchScrollAxis() const noexcept { return m_touchScrollAxis; }

  void setPropagateEvents(bool propagate);
  bool propagateEvents() const noexcept { return m_propagateEvents; }

  void setEnabled(bool enabled);
  bool enabled() const noexcept { return m_enabled; }
  void setHitShape(HitShape shape);
  HitShape hitShape() const noexcept { return m_hitShape; }

  // Tooltip
  void setTooltip(std::string text);
  void setTooltip(std::vector<TooltipRow> rows);
  void setTooltipProvider(TooltipProvider provider, std::chrono::milliseconds refreshInterval = {});
  void clearTooltip();
  void requestTooltipRefresh();
  void setTooltipChangedCallback(TooltipChangedCallback callback);
  void setTooltipPlacement(TooltipPlacement placement);
  void setTooltipAnchorInsets(TooltipAnchorInsets insets);
  void clearTooltipAnchorInsets();
  void setTooltipAnchorNode(Node* node) noexcept { m_tooltipAnchorNode = node; }
  Node* tooltipAnchorNode() const noexcept { return m_tooltipAnchorNode; }
  TooltipPlacement tooltipPlacement() const noexcept { return m_tooltipPlacement; }
  bool hasTooltipAnchorInsets() const noexcept { return m_hasTooltipAnchorInsets; }
  TooltipAnchorInsets tooltipAnchorInsets() const noexcept { return m_tooltipAnchorInsets; }
  bool hasTooltip() const noexcept;
  TooltipContent tooltipContent() const;
  std::chrono::milliseconds tooltipRefreshInterval() const noexcept { return m_tooltipRefreshInterval; }

  // Auto-tracked state (read-only)
  bool hovered() const noexcept { return m_hovered; }
  bool pressed() const noexcept { return m_pressed; }

  // A reparented area can be tracked by multiple dispatchers. Each owner has one notification,
  // ignored once its lifetime ends. Register and destroy on the scene's thread.
  void observeDestruction(const std::shared_ptr<void>& owner, DestroyCallback callback);

  // Dispatch methods (called by InputDispatcher)
  void dispatchEnter(float localX, float localY);
  void dispatchLeave();
  void dispatchMotion(float localX, float localY);
  void dispatchPress(
      float localX, float localY, std::uint32_t button, bool isPressed, float sceneX = 0.0F, float sceneY = 0.0F,
      std::uint32_t serial = 0, std::uint32_t time = 0
  );
  void dispatchCancel();
  bool dispatchAxis(
      float localX, float localY, std::uint32_t axis, std::uint32_t axisSource, double axisValue,
      std::int32_t axisDiscrete, std::int32_t axisValue120, float axisLines, std::uint32_t axisGestureSerial = 0
  );
  void dispatchKey(std::uint32_t sym, std::uint32_t utf32, std::uint32_t modifiers, bool pressed, bool preedit = false);
  void dispatchFocusGain();
  void dispatchFocusLoss();
  void dispatchKeyboardModalityChange();

protected:
  bool containsLocalPoint(float localX, float localY, bool includeHitOutset) const override;
  // Invoked whenever tooltip content is set, cleared, or refreshed.
  virtual void onTooltipChanged() {}

private:
  void notifyTooltipChanged();
  void resetScrollAccumulators() noexcept;

  struct DestructionObserver {
    std::weak_ptr<void> owner;
    DestroyCallback callback;
  };
  std::map<const void*, DestructionObserver> m_destroyObservers;
  PointerCallback m_onEnter;
  VoidCallback m_onLeave;
  PointerCallback m_onMotion;
  PointerCallback m_onPress;
  PointerCallback m_onClick;
  VoidCallback m_onCancel;
  AxisCallback m_onAxis;
  KeyCallback m_onKeyDown;
  KeyCallback m_onKeyUp;
  VoidCallback m_onFocusGain;
  VoidCallback m_onFocusLoss;
  VoidCallback m_onKeyboardModalityChange;

  std::uint32_t m_cursorShape = 0;
  std::uint32_t m_acceptedButtons = buttonMask(BTN_LEFT);
  std::uint32_t m_acceptedScrollDirections = allScrollDirections();
  TouchScrollAxis m_touchScrollAxis = TouchScrollAxis::None;
  bool m_propagateEvents = false;
  bool m_enabled = true;
  HitShape m_hitShape = HitShape::Rect;
  bool m_hovered = false;
  bool m_pressed = false;
  std::uint32_t m_pressedButton = 0;
  float m_pressedSceneX = 0.0F;
  float m_pressedSceneY = 0.0F;
  std::uint32_t m_pressedSerial = 0;
  std::uint32_t m_pressedTime = 0;
  // Detent-unit scroll accumulators, indexed by wl_pointer axis (vertical, horizontal).
  std::array<float, 2> m_scrollStepAccum{};
  // When the last step was delivered on each axis, and in which direction (0 = none this
  // gesture). Both gates below arm on a reversal, so flicking back is never swallowed.
  std::array<std::chrono::steady_clock::time_point, 2> m_lastScrollStepTime{};
  std::array<float, 2> m_lastScrollStepSign{};
  std::array<std::uint32_t, 2> m_axisGestureSerial{};
  // When the last axis event landed; a gap ends the gesture, so leftover fraction from one
  // gesture can't bank into the next.
  std::chrono::steady_clock::time_point m_lastAxisTime;
  bool m_focusable = false;
  bool m_focusOnPointerPress = true;
  bool m_tabStop = true;
  std::string m_tabFocusKey;
  bool m_focused = false;
  TextInputClient* m_textInputClient = nullptr;
  bool m_retainsFocusOnPointerRelease = false;
  bool m_capturesAllKeys = false;

  TooltipContent m_tooltipContent;
  TooltipProvider m_tooltipProvider;
  TooltipChangedCallback m_tooltipChangedCallback;
  std::chrono::milliseconds m_tooltipRefreshInterval{};
  TooltipPlacement m_tooltipPlacement = TooltipPlacement::Default;
  TooltipAnchorInsets m_tooltipAnchorInsets{};
  bool m_hasTooltipAnchorInsets = false;
  Node* m_tooltipAnchorNode = nullptr;
};
