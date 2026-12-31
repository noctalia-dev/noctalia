#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class InputArea;
class Node;
class TextInputService;
struct wl_surface;

class InputDispatcher {
public:
  using CursorShapeCallback = std::function<void(std::uint32_t serial, std::uint32_t shape)>;
  using HoverChangeCallback = std::function<void(InputArea* oldArea, InputArea* newArea)>;
  using FocusChangeCallback = std::function<void(InputArea* oldArea, InputArea* newArea)>;
  struct TabFocusSnapshot {
    std::optional<std::size_t> index;
    std::optional<std::string> key;
  };

  InputDispatcher();
  ~InputDispatcher();
  InputDispatcher(const InputDispatcher&) = delete;
  InputDispatcher& operator=(const InputDispatcher&) = delete;

  void setSceneRoot(Node* root);
  void setCursorShapeCallback(CursorShapeCallback callback);
  void setHoverChangeCallback(HoverChangeCallback callback);
  void setFocusChangeCallback(FocusChangeCallback callback);
  void setTextInputContext(
      wl_surface* surface, TextInputService* service, bool keyboardFocusActivation = false,
      wl_surface* keyboardFocusParentSurface = nullptr
  );

  // Dispatch Wayland pointer events into the scene graph
  void pointerEnter(float x, float y, std::uint32_t serial);
  void pointerLeave();
  void pointerMotion(float x, float y, std::uint32_t serial);
  void syncPointerHover();
  // Returns true if the event was consumed by a scene widget
  bool pointerButton(
      float x, float y, std::uint32_t button, bool pressed, std::uint32_t serial, std::uint32_t time, bool touch
  );
  bool pointerAxis(
      float x, float y, std::uint32_t axis, std::uint32_t axisSource, double value, std::int32_t discrete,
      std::int32_t value120, float lines, std::uint32_t axisGestureSerial = 0
  );
  void cancelPointerCapture();

  // Dispatch keyboard events to the focused area
  void keyEvent(std::uint32_t sym, std::uint32_t utf32, std::uint32_t modifiers, bool pressed, bool preedit = false);

  // Focus management
  // Preserve the IME conversation only while forwarding its in-flight edit on the same surface.
  void setFocus(InputArea* area, bool preserveTextInput = false);
  void stashTabFocus();
  void restoreStashedTabFocus();
  TabFocusSnapshot captureTabFocus() const;
  void restoreTabFocus(TabFocusSnapshot snapshot);
  bool cycleTabFocus(bool reverse);
  bool cycleTabFocusInSubtree(Node* subtree, bool reverse);
  bool stepTabFocusInSubtree(Node* subtree, bool reverse);
  InputArea* inputAreaAt(float x, float y);
  InputArea* firstTabFocusUnder(Node* subtree) const;
  InputArea* lastTabFocusUnder(Node* subtree) const;
  InputArea* focusedArea() const noexcept { return m_focusedArea; }
  InputArea* hoveredArea() const noexcept { return m_hoveredArea; }
  bool pointerCaptured() const noexcept { return m_capturedArea != nullptr; }
  // True when the last press on any surface was a key rather than a pointer button, so focus that
  // code moves shows its indicator only to keyboard users (like CSS :focus-visible).
  static bool keyboardModality() noexcept { return s_keyboardModality; }
  // WaylandSeat reports every press here before the application sees it, whichever path the
  // application then routes it through. Modifier keys alone do not count as keyboard navigation.
  static void noteKeyPress(std::uint32_t sym);
  static void notePointerPress();

private:
  static inline bool s_keyboardModality = false;
  static inline std::vector<InputDispatcher*> s_instances;

  // Updates the modality and tells every dispatcher's focused area, whose focus indicator depends on it.
  static void setKeyboardModality(bool keyboard);

  InputArea* findInputAreaAt(float x, float y);
  bool advanceTabFocusInSubtree(Node* subtree, bool reverse, bool wrap);
  bool isAttachedToScene(const InputArea* area) const;
  void pruneDetachedAreas();
  void updateHover(float x, float y, std::uint32_t serial);
  void updateCursor(std::uint32_t serial);
  void trackArea(InputArea* area);
  void clearTextInputFocus(InputArea* area);
  void syncTextInputFocus();

  struct TouchScrollGesture {
    bool pending = false;
    float pressX = 0.0F;
    float pressY = 0.0F;
    std::uint32_t button = 0;
    std::uint32_t serial = 0;
    std::uint32_t time = 0;
    InputArea* verticalArea = nullptr;
    InputArea* horizontalArea = nullptr;
  };

  Node* m_sceneRoot = nullptr;
  CursorShapeCallback m_cursorShapeCallback;
  HoverChangeCallback m_hoverChangeCallback;
  FocusChangeCallback m_focusChangeCallback;
  wl_surface* m_textInputSurface = nullptr;
  TextInputService* m_textInputService = nullptr;
  bool m_textInputKeyboardFocusActivation = false;
  wl_surface* m_textInputKeyboardFocusParentSurface = nullptr;
  InputArea* m_hoveredArea = nullptr;
  InputArea* m_focusedArea = nullptr;
  InputArea* m_capturedArea = nullptr; // held while any button is pressed
  TouchScrollGesture m_touchGesture;
  // Scroll-gesture owner: set on the first consumed axis frame of a gesture, held until the
  // gesture ends (pointer moved, button pressed, or pause), so content moving under a
  // stationary pointer cannot take over the rest of the gesture.
  InputArea* m_axisGestureArea = nullptr;
  std::chrono::steady_clock::time_point m_lastAxisTime;
  std::optional<std::size_t> m_stashedTabFocusIndex;
  std::optional<std::string> m_stashedTabFocusKey;
  std::uint32_t m_lastSerial = 0;
  float m_lastPointerX = 0.0F;
  float m_lastPointerY = 0.0F;
  bool m_hasPointerPosition = false;
  bool m_cancelingPointerCapture = false;
  std::shared_ptr<void> m_lifetime = std::make_shared<int>(0);
};
