#pragma once

#include "core/input/key_chord.h"
#include "ui/controls/flex.h"
#include "ui/signal.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

class Glyph;
class InputArea;
class Label;

enum class ModifierPolicy : std::uint8_t {
  Required,  // A modifier (Ctrl/Alt/Shift) must accompany printable keys.
  Optional,  // Bare printable keys and modifier combos are both accepted.
  Forbidden, // Modifiers are rejected; only bare keys are accepted.
};

enum class KeybindRejection : std::uint8_t {
  Super,     // Super is reserved for the compositor.
  Modifier,  // A modifier was pressed under ModifierPolicy::Forbidden.
  Printable, // A printable key without a meaningful modifier.
};

// Records a KeyChord from live keyboard input. Super is opt-in.
class KeybindRecorder : public Flex {
public:
  KeybindRecorder();
  ~KeybindRecorder() override;

  void setChord(std::optional<KeyChord> chord);
  std::optional<KeyChord> chord() const noexcept { return m_chord; }
  void setScale(float scale);
  void setEnabled(bool enabled);
  void setUnsetPlaceholder(std::string_view text);
  void setRecordingPlaceholder(std::string_view text);
  void setOnCommit(std::function<void(KeyChord)> callback);
  // Called when a recorded chord is refused; recording stops without committing.
  void setOnReject(std::function<void(KeybindRejection)> callback);
  void setModifierPolicy(ModifierPolicy policy);
  void setAllowSuper(bool allowed);
  void setTabFocusKey(std::string key);

  bool isRecording() const noexcept { return m_recording; }

private:
  enum class VisualState : std::uint8_t {
    Idle,
    Focused,
    Recording,
  };

  void doLayout(Renderer& renderer) override;
  LayoutSize doMeasure(Renderer& renderer, const LayoutConstraints& constraints) override;
  void doArrange(Renderer& renderer, const LayoutRect& rect) override;
  void handleKeyDown(std::uint32_t sym, std::uint32_t modifiers);
  void handleKeyUp(std::uint32_t sym, std::uint32_t modifiers);
  void enterRecording();
  void exitRecording(bool commit);
  void reject(KeybindRejection reason);
  void refreshLabel();
  void applyVisualState(VisualState state);
  Label* m_label = nullptr;
  Glyph* m_glyph = nullptr;
  InputArea* m_inputArea = nullptr;
  std::optional<KeyChord> m_chord;
  std::function<void(KeyChord)> m_onCommit;
  std::function<void(KeybindRejection)> m_onReject;
  std::string m_unsetPlaceholder;
  std::string m_recordingPlaceholder;
  std::uint32_t m_pendingModifiers = 0;
  float m_scale = 1.0F;
  bool m_recording = false;
  bool m_enabled = true;
  bool m_allowSuper = false;
  ModifierPolicy m_modifierPolicy = ModifierPolicy::Required;
  VisualState m_visualState = VisualState::Idle;
  Signal<>::ScopedConnection m_focusRingConn;
};
