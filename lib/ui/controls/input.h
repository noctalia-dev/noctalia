#pragma once

#include "core/timer_manager.h"
#include "render/core/renderer.h"
#include "render/scene/node.h"
#include "ui/palette.h"
#include "ui/signal.h"
#include "ui/style.h"
#include "ui/text_input_client.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

class TextClipboard;
class GlyphNode;
class InputArea;
class Label;
class RectNode;

class Input : public Node, public TextInputClient {
public:
  enum class PasswordMaskStyle : std::uint8_t {
    CircleFilled = 0,
    RandomIcons = 1,
  };

  Input();
  ~Input() override;

  void setValue(std::string_view value);
  void setPlaceholder(std::string_view placeholder);
  void setFontSize(float size);
  void setControlHeight(float height);
  void setHorizontalPadding(float padding);
  void setClearButtonEnabled(bool enabled);
  // Positive logical width; zero restores the height-based default.
  void setClearButtonWidth(float width);
  void setPasswordMode(bool enabled);
  /// Shows a password-mode value as plain text. Display only: the field keeps password semantics (no
  /// clipboard export, no undo history, sensitive text-input hints). Ignored outside password mode;
  /// entering or leaving password mode conceals the value again.
  void setPasswordRevealed(bool revealed);
  /// An eye inside a password field, where the clear button goes, that shows or hides the value.
  /// It takes the place of the clear button while password mode is on.
  void setRevealButtonEnabled(bool enabled);
  /// Called after the eye shows or hides the value, with the new state.
  void setOnRevealToggled(std::function<void(bool revealed)> callback);
  /// Multi-line editing: Enter inserts '\n' (Ctrl+Enter submits), the text wraps
  /// at the viewport width and scrolls vertically. The control keeps whatever
  /// height layout assigns (explicit height or flex-grown) instead of forcing
  /// the single-line control height. Mutually exclusive with password mode.
  void setMultiline(bool enabled);
  void setInvalid(bool invalid);
  void setFrameVisible(bool visible);
  /// When the frame is hidden, treat the field as sitting on a solid Primary fill (e.g. segmented control center).
  void setEmbeddedOnSolidPrimary(bool embedded);
  void setFontWeight(FontWeight fontWeight);
  void setMinLayoutWidth(float width);
  void setTextAlign(TextAlign align);
  void setOnChange(std::function<void(const std::string&)> callback);
  void setOnCompositionChange(std::function<void(bool)> callback);
  void setOnSubmit(std::function<void(const std::string&)> callback);
  void setOnKeyEvent(std::function<bool(std::uint32_t sym, std::uint32_t modifiers)> callback);
  void setOnFocusLoss(std::function<void()> callback);
  void setOnFocusGain(std::function<void()> callback);
  void setSubmitOnFocusLoss(bool enabled);
  /// Multiline chat-style submit: Enter submits and Shift+Enter inserts a
  /// newline. Off (default), Enter inserts a newline and Ctrl+Enter submits.
  void setSubmitOnEnter(bool enabled);
  void setEnabled(bool enabled);
  void setSurfaceOpacity(float opacity);
  /// Unfocused frame fill. Fields on a SurfaceContainer card use Surface so they stand out; focus always fills with
  /// Surface.
  void setSurfaceRole(ColorRole role);
  void setFrameRadius(float radius);
  bool enabled() const noexcept { return m_enabled; }
  bool passwordRevealed() const noexcept { return m_passwordRevealed; }
  void selectAll();
  // UTF-8 byte offsets advance to the next character boundary, preserving selection direction.
  void selectRange(std::size_t start, std::size_t end);
  void moveCaretLeft(bool shift = false);
  void moveCaretRight(bool shift = false);

  // Set once at application startup; all Input instances use this for Ctrl+C/X/V.
  static void setTextClipboard(TextClipboard* clipboard) noexcept;
  static TextClipboard* textClipboard() noexcept;
  /// Submit invokes onSubmit only when this matcher returns true (Application wires ConfigService validate keybinds).
  static void setValidateKeyMatcher(std::function<bool(std::uint32_t sym, std::uint32_t modifiers)> matcher) noexcept;
  static void setPasswordMaskStyle(PasswordMaskStyle style) noexcept;
  /// Readline-style editing shortcuts for every Input (Ctrl+A moves to the start instead of selecting all).
  static void setReadlineShortcutsEnabled(bool enabled) noexcept;
  void clearSelection();

  const std::string& value() const noexcept { return m_value; }
  InputArea* inputArea() const noexcept { return m_inputArea; }
  bool composing() const noexcept { return m_preeditLen != 0; }
  bool invalid() const noexcept { return m_invalid; }

  TextInputState textInputState() const override;
  void textInputApplyEdit(const TextInputEdit& edit) override;
  void textInputResetPreedit() override;
  void textInputActivated(TextInputService& service) override;
  void textInputDeactivated(TextInputService& service) override;

private:
  enum class EditCoalesceKind : std::uint8_t {
    None = 0,
    Typing = 1,
    Discrete = 2,
  };

  struct EditSnapshot {
    std::string value;
    std::size_t cursorPos = 0;
    std::size_t selectionAnchor = 0;

    bool operator==(const EditSnapshot&) const = default;
  };

  struct PreeditReplacedSelection {
    std::string text;
    std::size_t cursorOffset = 0;
    std::size_t anchorOffset = 0;
  };

  void doLayout(Renderer& renderer) override;
  LayoutSize doMeasure(Renderer& renderer, const LayoutConstraints& constraints) override;
  void handleKey(std::uint32_t sym, std::uint32_t utf32, std::uint32_t modifiers, bool preedit = false);
  void notifyTextInputStateChanged(TextInputChangeCause cause);
  bool notifyCompositionChanged();
  void stashSelectionForPreedit();
  bool removePreeditText();
  bool deleteSurroundingText(std::uint32_t beforeLength, std::uint32_t afterLength);
  void applyVisualState();
  void updateDisplayText();
  void requestCaretUpdate();
  void updateInteractiveGeometry();
  void activateTrailingButton();
  void updateCursorVisibility();
  void revealCursor();
  void startCursorBlink();
  void stopCursorBlink();
  void ensureCursorVisible();
  void clampScrollOffset();
  void clampEditState();
  void selectWordAtByteOffset(std::size_t offset);
  void selectLineAtByteOffset(std::size_t offset);
  void extendPointerSelectionToByteOffset(std::size_t offset);
  std::size_t wordStartForByteOffset(std::size_t offset) const;
  std::size_t wordEndForByteOffset(std::size_t offset) const;
  std::size_t previousWordStartForByteOffset(std::size_t offset) const;
  std::size_t nextWordStartForByteOffset(std::size_t offset) const;
  std::size_t nextWordEndForByteOffset(std::size_t offset) const;
  float textViewportWidth() const noexcept;
  bool clearButtonVisible() const noexcept;
  bool revealButtonVisible() const noexcept;
  void syncClearButtonVisibility();
  float clearButtonHitWidth() const noexcept;
  float clearButtonTextReserveWidth() const noexcept;
  bool hasSelection() const noexcept;
  std::size_t selectionStart() const noexcept;
  std::size_t selectionEnd() const noexcept;
  bool isReadOnlyVisual() const noexcept;
  bool passwordMasked() const noexcept { return m_passwordMode && !m_passwordRevealed; }
  EditSnapshot currentEditSnapshot() const;
  void deleteSelection();
  void clearEditHistory();
  void resetUndoCoalescing();
  void pushUndoSnapshot(EditCoalesceKind kind);
  void noteTypingEditEnd();
  bool undoEdit();
  bool redoEdit();
  bool restoreFromHistory(std::vector<EditSnapshot>& source, std::vector<EditSnapshot>& target);
  void restoreEditSnapshot(const EditSnapshot& snapshot);
  std::size_t xToByteOffset(float localX) const;
  float stopXForByte(std::size_t bytePos) const;
  std::size_t visuallyAdjacentByte(std::size_t bytePos, bool left, bool wordStart) const;
  bool valueLaidOutRtl() const noexcept;
  bool labelSlicingEnabled() const noexcept;
  float restingScrollOffset() const;
  void syncPasswordGlyphNodes(std::size_t count);
  void animatePasswordGlyphIn(GlyphNode& glyph);

  // Multiline mode: geometry comes from the wrapped cursor-stop rects
  // (m_stopRect, parallel to m_stopByte) instead of the 1-D x array.
  bool multilineStopsValid() const noexcept;
  std::size_t stopIndexForByte(std::size_t bytePos) const;
  std::size_t pointToByteOffset(float localX, float localY) const;
  std::size_t lineStartForByte(std::size_t bytePos) const;
  std::size_t lineEndForByte(std::size_t bytePos) const;
  std::size_t byteForVerticalMove(std::size_t from, int lineDelta);
  float contentTextHeight() const noexcept;
  float textViewportHeight() const noexcept;
  float currentLineHeight() const noexcept;
  void ensureCursorVisibleY();
  void clampScrollOffsetY();
  void updateMultilineSelection();
  void syncSelectionLineRects(std::size_t count);

  void markTextContentChanged();
  void ensureCursorStopsFresh();
  void rebuildCursorStops(Renderer& renderer);
  void rebuildCursorStopsFull(Renderer& renderer);
  void recomputeContentLeadSlack(Renderer& renderer, float width, bool showClearButton);
  void updateLabelVisibleSlice(Renderer& renderer);
  void syncLabelScrollPosition();
  std::size_t visibleLabelStartByte() const;
  std::size_t visibleLabelEndByte(float contentWidth, std::size_t startByte) const;

  static std::size_t nextCharPos(const std::string& s, std::size_t pos);
  static std::size_t prevCharPos(const std::string& s, std::size_t pos);

  RectNode* m_background = nullptr;
  Node* m_textViewport = nullptr;
  RectNode* m_selectionRect = nullptr;
  Label* m_label = nullptr;
  RectNode* m_cursor = nullptr;
  InputArea* m_inputArea = nullptr;
  InputArea* m_clearButtonArea = nullptr;
  GlyphNode* m_clearButtonGlyph = nullptr;

  std::string m_value;
  std::string m_placeholder;
  std::uint64_t m_editRevision = 0;
  std::size_t m_cursorPos = 0;
  std::size_t m_selectionAnchor = 0;
  std::size_t m_preeditStart = 0;
  std::size_t m_preeditLen = 0;
  // Selection hidden while an uncommitted preedit overlays it; restored on preedit cancel/removal.
  std::optional<PreeditReplacedSelection> m_preeditReplaced;
  std::vector<EditSnapshot> m_undoStack;
  std::vector<EditSnapshot> m_redoStack;
  EditCoalesceKind m_lastEditCoalesceKind = EditCoalesceKind::None;
  std::chrono::steady_clock::time_point m_lastUndoRecordTime;
  std::size_t m_typingCoalesceCursorPos = 0;

  std::vector<float> m_stopX;
  std::vector<std::size_t> m_stopByte;
  std::vector<TextCursorStop> m_stopRect;
  // Single-line text only: false when bidi reordering puts some cursor stops out of byte order (any
  // right-to-left run). Multiline and masked text keep it true.
  bool m_stopsInLogicalOrder = true;
  // Per-character screen extents (parallel to m_stopByte minus the last stop), measured only for
  // single-line text whose stops are out of byte order.
  std::vector<TextCharSpan> m_charSpans;
  float m_stopsBuiltForWidth = -1.0F;
  bool m_textMetricsDirty = true;
  float m_cachedLabelY = 0.0F;
  std::string m_labelVisibleSlice;
  std::size_t m_labelVisibleStartByte = 0;
  float m_labelSliceOriginX = 0.0F;
  // Multiline: x of the wrapped label, so its lines land on the cursor stops.
  float m_multilineLabelX = 0.0F;
  std::vector<GlyphNode*> m_passwordGlyphs;
  std::vector<RectNode*> m_selectionLineRects;
  float m_scrollOffset = 0.0F;
  float m_scrollOffsetY = 0.0F;
  // Multiline: the caret moved or the text changed since the last layout, so
  // the next layout scrolls it into view. Otherwise layout keeps the offset.
  bool m_revealCursorYPending = false;
  // Sticky caret column for Up/Down runs; negative = unset.
  float m_goalCaretX = -1.0F;
  bool m_cursorBlinkVisible = true;
  Timer m_cursorBlinkTimer;

  std::function<void(const std::string&)> m_onChange;
  std::function<void(bool)> m_onCompositionChange;
  bool m_reportedComposing = false;
  std::function<void(const std::string&)> m_onSubmit;
  std::function<bool(std::uint32_t, std::uint32_t)> m_onKeyEvent;
  std::function<void()> m_onFocusLoss;
  std::function<void()> m_onFocusGain;
  bool m_submitOnFocusLoss = false;
  bool m_submitOnEnter = false;
  float m_fontSize = Style::fontSizeBody;
  float m_controlHeight = Style::controlHeight;
  float m_horizontalPadding = Style::spaceMd;
  float m_clearButtonWidth = 0.0F;
  bool m_clearButtonEnabled = false;
  bool m_revealButtonEnabled = false;
  std::function<void(bool)> m_onRevealToggled;
  bool m_passwordMode = false;
  bool m_passwordRevealed = false;
  bool m_multiline = false;
  bool m_invalid = false;
  bool m_frameVisible = true;
  bool m_embeddedOnSolidPrimary = false;
  ColorRole m_surfaceRole = ColorRole::SurfaceContainer;
  float m_surfaceOpacity = 1.0F;
  float m_frameRadius = Style::radiusMd;
  bool m_enabled = true;
  // Retained from doLayout() (same surface-stable lifetime contract as Image::m_renderer) so pointer
  // hit-testing and navigation can refresh cursor stops immediately after preedit removal.
  Renderer* m_renderer = nullptr;
  TextInputService* m_textInputService = nullptr;
  float m_minLayoutWidth = 0.0F;
  float m_contentLeadSlack = 0.0F;
  TextAlign m_textAlign = TextAlign::Start;
  std::chrono::steady_clock::time_point m_lastPrimaryPressTime;
  float m_lastPrimaryPressX = 0.0F;
  float m_lastPrimaryPressY = 0.0F;
  bool m_hasLastPrimaryPress = false;
  // 1 = caret/char drag, 2 = word, 3 = line (resets outside the multi-click window).
  int m_primaryClickCount = 0;
  enum class PointerSelectGranularity : std::uint8_t { Character, Word, Line };
  PointerSelectGranularity m_pointerSelectGranularity = PointerSelectGranularity::Character;
  // Bounds of the unit selected on the multi-click that started the drag; motion
  // expands the selection to include the unit under the pointer.
  std::size_t m_pointerSelectPivotStart = 0;
  std::size_t m_pointerSelectPivotEnd = 0;
  Signal<>::ScopedConnection m_paletteConn;
  Signal<>::ScopedConnection m_inputBordersConn;
  Signal<>::ScopedConnection m_radiusConn;

  // Detects synchronous self-destruction from user callbacks (onSubmit/onKeyEvent
  // can close a dialog that owns this Input). handleKey takes a weak_ptr to it and
  // bails before touching members if the callback tore us down.
  std::shared_ptr<int> m_aliveToken = std::make_shared<int>(0);
};
