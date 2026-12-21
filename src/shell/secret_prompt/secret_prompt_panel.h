#pragma once

#include "shell/panel/panel.h"

#include <cstdint>
#include <string>
#include <string_view>

class Button;
class ConfigService;
class Flex;
class Glyph;
class Input;
class InputArea;
class Label;
class Node;
class Renderer;

namespace secret_prompt {
  class PromptQueue;
  struct QueuedPrompt;
} // namespace secret_prompt

// Shows the first secret prompt in the queue in the polkit prompt's anatomy and at its configured
// placement and position: a glyph saying what is asked for, a heading with the details under it,
// gpg-agent's error or a wrong answer asked again, the field and the buttons. Escape or Cancel
// settles only the prompt on screen;
// the next one follows.
class SecretPromptPanel : public Panel {
public:
  static constexpr std::string_view kId = "secret-prompt";

  SecretPromptPanel(ConfigService* config, secret_prompt::PromptQueue* queue);

  void create() override;
  void onOpen(std::string_view context) override;
  void onClose() override;
  // The queue emptied and the panel is about to close: until it opens again it shows nothing new,
  // so a prompt that arrives meanwhile isn't cancelled by onClose() before it was ever shown.
  void beginClose() noexcept { m_closing = true; }

  float preferredWidth() const override { return scaled(440.0F); }
  // Fits its content; this is the maximum.
  float preferredHeight() const override { return scaled(560.0F); }
  bool fitsContentHeight() const noexcept override { return true; }
  float measureContentHeight(Renderer& renderer, float contentWidth) override;
  PanelPlacement panelPlacement() const noexcept override;
  LayerShellLayer layer() const override { return LayerShellLayer::Overlay; }
  LayerShellKeyboard keyboardMode() const override { return LayerShellKeyboard::Exclusive; }
  bool dismissOnOutsideClick() const override { return false; }
  InputArea* initialFocusArea() const override;
  bool handleGlobalKey(std::uint32_t sym, std::uint32_t modifiers, bool pressed, bool preedit, bool repeat) override;

private:
  void onPanelCardOpacityChanged(float opacity) override;
  void doLayout(Renderer& renderer, float width, float height) override;
  void doUpdate(Renderer& renderer) override;
  void show(const secret_prompt::QueuedPrompt& prompt);
  void submit();
  void decline();
  void cancel();
  void clearInputs();
  void setMismatch(bool mismatch);
  void setRevealed(bool revealed);
  // Prompts without a field: Tab moves the keyboard highlight between the buttons and Enter presses
  // the highlighted one. It starts on Cancel, so Enter alone never confirms.
  void moveButtonFocus(int step);
  void setButtonFocus(Button* button);
  bool handleInputKeyEvent(Input* input, std::uint32_t sym, std::uint32_t modifiers);

  ConfigService* m_config = nullptr;
  secret_prompt::PromptQueue* m_queue = nullptr;
  Flex* m_rootLayout = nullptr;
  InputArea* m_focusArea = nullptr;
  Node* m_iconContainer = nullptr;
  Glyph* m_icon = nullptr;
  Label* m_titleLabel = nullptr;
  Label* m_detailsLabel = nullptr;
  Label* m_errorLabel = nullptr;
  Flex* m_fieldRow = nullptr;
  Input* m_input = nullptr;
  Input* m_repeatInput = nullptr;
  Button* m_revealButton = nullptr;
  Label* m_mismatchLabel = nullptr;
  Flex* m_buttonRow = nullptr;
  Button* m_cancelButton = nullptr;
  Button* m_notOkButton = nullptr;
  Button* m_okButton = nullptr;
  Button* m_focusedButton = nullptr;
  // The prompt on screen. A close settles it only while it is still the current one, so one that
  // arrives while the panel closes waits for the next open instead.
  std::string m_shownId;
  bool m_closing = false;
};
