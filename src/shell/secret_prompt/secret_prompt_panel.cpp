#include "shell/secret_prompt/secret_prompt_panel.h"

#include "config/config_service.h"
#include "config/config_types.h"
#include "core/input/key_modifiers.h"
#include "core/input/keybind_matcher.h"
#include "i18n/i18n.h"
#include "render/core/renderer.h"
#include "render/scene/input_area.h"
#include "secret_prompt/prompt_queue.h"
#include "secret_prompt/security_key_prompt.h"
#include "shell/panel/panel_manager.h"
#include "ui/builders.h"
#include "ui/controls/glyph.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <optional>
#include <string>

namespace {

  using secret_prompt::PromptKind;
  using secret_prompt::PromptOrigin;
  using secret_prompt::PromptRequest;

  // ssh and gpg-agent end their prompts with ':'; as a placeholder it reads better without.
  std::string trimPrompt(std::string_view text) {
    while (!text.empty() && (text.back() == ' ' || text.back() == ':')) {
      text.remove_suffix(1);
    }
    return std::string(text);
  }

  std::optional<secret_prompt::SecurityKeyPrompt> securityKeyPrompt(const PromptRequest& request) {
    return request.origin == PromptOrigin::Ssh ? secret_prompt::parseSecurityKeyPrompt(request.description)
                                               : std::nullopt;
  }

  std::string titleFor(const PromptRequest& request) {
    if (!request.title.empty()) {
      return request.title;
    }
    if (const auto prompt = securityKeyPrompt(request)) {
      return i18n::tr(
          prompt->kind == secret_prompt::SecurityKeyPromptKind::Touch ? "auth.secret-prompt.sk-touch-title"
                                                                      : "auth.secret-prompt.sk-pin-title"
      );
    }
    return i18n::tr(
        request.origin == PromptOrigin::Ssh ? "auth.secret-prompt.ssh-title" : "auth.secret-prompt.gpg-title"
    );
  }

  // ssh's security key prompts in the user's language, with the lines after the first as they came;
  // any other description as it came.
  std::string descriptionFor(const PromptRequest& request) {
    const auto prompt = securityKeyPrompt(request);
    if (!prompt) {
      return request.description;
    }
    const char* key = "auth.secret-prompt.sk-pin";
    if (prompt->kind == secret_prompt::SecurityKeyPromptKind::PinTouch) {
      key = "auth.secret-prompt.sk-pin-touch";
    } else if (prompt->kind == secret_prompt::SecurityKeyPromptKind::Touch) {
      key = "auth.secret-prompt.sk-touch";
    }
    std::string text = i18n::tr(key, "type", prompt->type, "fingerprint", prompt->fingerprint);
    if (!prompt->rest.empty()) {
      text += '\n';
      text += prompt->rest;
    }
    return text;
  }

  std::string placeholderFor(const PromptRequest& request) {
    // A security key asks for its PIN, not a passphrase.
    if (const auto prompt = securityKeyPrompt(request);
        prompt && prompt->kind != secret_prompt::SecurityKeyPromptKind::Touch) {
      return i18n::tr("auth.secret-prompt.pin-placeholder");
    }
    if (std::string prompt = trimPrompt(request.prompt); !prompt.empty()) {
      return prompt;
    }
    return i18n::tr(
        request.visibleInput ? "auth.secret-prompt.answer-placeholder" : "auth.secret-prompt.passphrase-placeholder"
    );
  }

  std::string okLabelFor(const PromptRequest& request) {
    if (!request.okLabel.empty()) {
      return request.okLabel;
    }
    return i18n::tr(request.kind == PromptKind::Pin ? "auth.secret-prompt.unlock" : "auth.secret-prompt.ok");
  }

} // namespace

SecretPromptPanel::SecretPromptPanel(ConfigService* config, secret_prompt::PromptQueue* queue)
    : m_config(config), m_queue(queue) {}

PanelPlacement SecretPromptPanel::panelPlacement() const noexcept {
  // Where the polkit prompt goes: both ask for a secret in the middle of the session.
  return m_config != nullptr ? m_config->config().shell.panel.polkitPlacement : PanelPlacement::Floating;
}

float SecretPromptPanel::measureContentHeight(Renderer& renderer, float contentWidth) {
  if (m_rootLayout == nullptr) {
    return 0.0F;
  }
  // Drop the height doLayout gave the root so it reports its natural one.
  m_rootLayout->setSize(contentWidth, 0.0F);
  LayoutConstraints constraints;
  constraints.setExactWidth(contentWidth);
  return m_rootLayout->measure(renderer, constraints).height;
}

void SecretPromptPanel::create() {
  const float scale = contentScale();
  auto root = ui::column({
      .out = &m_rootLayout,
      .align = FlexAlign::Stretch,
      .gap = Style::spaceMd * scale,
      .padding = Style::spaceLg * scale,
  });

  // Focus for prompts without an input, so Enter and Escape still reach the panel.
  auto focusArea = ui::inputArea({});
  focusArea->setFocusable(true);
  focusArea->setVisible(false);
  m_focusArea = static_cast<InputArea*>(root->addChild(std::move(focusArea)));

  root->addChild(
      ui::row(
          {.align = FlexAlign::Center, .gap = Style::spaceMd * scale},
          ui::glyph({
              .out = &m_icon,
              .glyph = "key",
              .glyphSize = 32.0F * scale,
              .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          }),
          ui::label({
              .out = &m_titleLabel,
              .fontSize = Style::fontSizeTitle * scale,
              .fontWeight = FontWeight::Bold,
              .color = colorSpecFromRole(ColorRole::Primary),
              .flexGrow = 1.0F,
          })
      )
  );
  root->addChild(
      ui::label({
          .out = &m_descriptionLabel,
          .fontSize = Style::fontSizeBody * scale,
          .color = colorSpecFromRole(ColorRole::OnSurface),
          .maxLines = 10,
      })
  );
  root->addChild(
      ui::label({
          .out = &m_errorLabel,
          .fontSize = Style::fontSizeBody * scale,
          .color = colorSpecFromRole(ColorRole::Error),
          .maxLines = 3,
      })
  );
  root->addChild(
      ui::input({
          .out = &m_input,
          .passwordMode = true,
          .surfaceOpacity = panelCardOpacity(),
          .onChange = [this](const std::string& /*value*/) { setMismatch(false); },
          .onKeyEvent = [this](
                            std::uint32_t sym, std::uint32_t modifiers
                        ) { return handleInputKeyEvent(m_input, sym, modifiers); },
      })
  );
  root->addChild(
      ui::input({
          .out = &m_repeatInput,
          .passwordMode = true,
          .surfaceOpacity = panelCardOpacity(),
          .onChange = [this](const std::string& /*value*/) { setMismatch(false); },
          .onKeyEvent = [this](
                            std::uint32_t sym, std::uint32_t modifiers
                        ) { return handleInputKeyEvent(m_repeatInput, sym, modifiers); },
      })
  );
  root->addChild(
      ui::label({
          .out = &m_mismatchLabel,
          .fontSize = Style::fontSizeCaption * scale,
          .color = colorSpecFromRole(ColorRole::Error),
          .maxLines = 2,
      })
  );
  root->addChild(
      ui::row(
          {
              .out = &m_buttonRow,
              .align = FlexAlign::Center,
              .justify = FlexJustify::End,
              .wrap = true,
              .gap = Style::spaceSm * scale,
              .fillWidth = true,
          },
          ui::button({
              .out = &m_cancelButton,
              .variant = ButtonVariant::Outline,
              .onClick = [this] { cancel(); },
          }),
          ui::button({
              .out = &m_notOkButton,
              .variant = ButtonVariant::Outline,
              .onClick = [this] { decline(); },
          }),
          ui::button({
              .out = &m_okButton,
              .variant = ButtonVariant::Primary,
              .onClick = [this] { submit(); },
          })
      )
  );
  setRoot(std::move(root));
}

void SecretPromptPanel::onOpen(std::string_view /*context*/) {
  m_closing = false;
  m_shownId.clear();
  clearInputs();
}

void SecretPromptPanel::onClose() {
  // Closed by the user or by another panel: the prompt on screen is cancelled. One that arrived
  // since is not the one shown, and stays queued for the next open.
  if (m_queue != nullptr && !m_shownId.empty()) {
    if (const auto* current = m_queue->current(); current != nullptr && current->id == m_shownId) {
      m_queue->cancelCurrent();
    }
  }
  m_shownId.clear();
  m_closing = false;
  clearInputs();
  clearReleasedRoot();

  m_rootLayout = nullptr;
  m_focusArea = nullptr;
  m_icon = nullptr;
  m_titleLabel = nullptr;
  m_descriptionLabel = nullptr;
  m_errorLabel = nullptr;
  m_input = nullptr;
  m_repeatInput = nullptr;
  m_mismatchLabel = nullptr;
  m_buttonRow = nullptr;
  m_cancelButton = nullptr;
  m_notOkButton = nullptr;
  m_okButton = nullptr;
}

InputArea* SecretPromptPanel::initialFocusArea() const {
  const auto* current = m_queue != nullptr ? m_queue->current() : nullptr;
  if (current != nullptr && current->request.kind == PromptKind::Pin && m_input != nullptr) {
    return m_input->inputArea();
  }
  return m_focusArea;
}

bool SecretPromptPanel::handleGlobalKey(
    std::uint32_t sym, std::uint32_t modifiers, bool pressed, bool /*preedit*/, bool /*repeat*/
) {
  if (!pressed) {
    return false;
  }
  if (KeybindMatcher::matches(KeybindAction::Cancel, sym, modifiers)) {
    cancel();
    return true;
  }
  // Enter confirms a prompt without an input; with one, the input handles it.
  const auto* current = m_queue != nullptr ? m_queue->current() : nullptr;
  if (current != nullptr
      && current->request.kind != PromptKind::Pin
      && !current->request.noButtons
      && KeybindMatcher::matches(KeybindAction::Validate, sym, modifiers)) {
    submit();
    return true;
  }
  return false;
}

void SecretPromptPanel::doLayout(Renderer& renderer, float width, float height) {
  if (m_rootLayout == nullptr) {
    return;
  }
  m_rootLayout->setSize(width, height);
  m_rootLayout->layout(renderer);
}

void SecretPromptPanel::doUpdate(Renderer& /*renderer*/) {
  if (m_queue == nullptr || m_rootLayout == nullptr) {
    return;
  }
  const auto* current = m_queue->current();
  if (m_closing || current == nullptr || current->id == m_shownId) {
    return;
  }
  show(*current);
}

void SecretPromptPanel::show(const secret_prompt::QueuedPrompt& prompt) {
  if (m_icon == nullptr
      || m_titleLabel == nullptr
      || m_descriptionLabel == nullptr
      || m_errorLabel == nullptr
      || m_input == nullptr
      || m_repeatInput == nullptr
      || m_mismatchLabel == nullptr
      || m_buttonRow == nullptr
      || m_cancelButton == nullptr
      || m_notOkButton == nullptr
      || m_okButton == nullptr) {
    return;
  }
  m_shownId = prompt.id;
  const PromptRequest& request = prompt.request;
  const bool pin = request.kind == PromptKind::Pin;

  clearInputs();
  // A key for passphrases and security keys (PIN and touch alike), a terminal for anything else ssh
  // asks.
  m_icon->setGlyph(request.origin == PromptOrigin::Ssh && !securityKeyPrompt(request) ? "terminal-2" : "key");
  m_titleLabel->setText(titleFor(request));
  m_descriptionLabel->setText(descriptionFor(request));
  m_descriptionLabel->setVisible(!request.description.empty());
  m_errorLabel->setText(request.error);
  m_errorLabel->setVisible(!request.error.empty());

  m_input->setVisible(pin);
  m_input->setPasswordMode(!request.visibleInput);
  m_input->setPlaceholder(placeholderFor(request));
  m_repeatInput->setVisible(pin && request.wantsRepeat);
  m_repeatInput->setPlaceholder(
      request.repeatPrompt.empty() ? i18n::tr("auth.secret-prompt.repeat-placeholder")
                                   : trimPrompt(request.repeatPrompt)
  );
  m_mismatchLabel->setText(request.repeatError.empty() ? i18n::tr("auth.secret-prompt.mismatch") : request.repeatError);
  setMismatch(false);

  // MESSAGE and CONFIRM --one-button: a single OK. A notice from ssh (SSH_ASKPASS_PROMPT=none):
  // no button at all; it closes when ssh is done with it.
  const bool single = request.kind == PromptKind::Message || request.oneButton;
  m_buttonRow->setVisible(!request.noButtons);
  m_cancelButton->setVisible(!single);
  m_cancelButton->setText(request.cancelLabel.empty() ? i18n::tr("common.actions.cancel") : request.cancelLabel);
  m_notOkButton->setVisible(!single && request.kind == PromptKind::Confirm && !request.notOkLabel.empty());
  m_notOkButton->setText(request.notOkLabel);
  m_okButton->setText(okLabelFor(request));

  if (auto* manager = PanelManager::current(); manager != nullptr && manager->isOpenPanel(kId)) {
    manager->focusArea(pin ? m_input->inputArea() : m_focusArea);
  }
  PanelManager::instance().requestLayout();
}

void SecretPromptPanel::submit() {
  const auto* current = m_queue != nullptr ? m_queue->current() : nullptr;
  if (current == nullptr || current->id != m_shownId) {
    return;
  }
  if (current->request.kind != PromptKind::Pin) {
    m_queue->confirm(true);
    return;
  }
  if (m_input == nullptr || m_repeatInput == nullptr) {
    return;
  }
  if (current->request.wantsRepeat && m_input->value() != m_repeatInput->value()) {
    setMismatch(true);
    return;
  }
  std::string value = m_input->value();
  clearInputs();
  m_queue->answer(value); // wipes `value`
}

void SecretPromptPanel::decline() {
  const auto* current = m_queue != nullptr ? m_queue->current() : nullptr;
  if (current != nullptr && current->id == m_shownId) {
    clearInputs();
    m_queue->confirm(false);
  }
}

void SecretPromptPanel::cancel() {
  const auto* current = m_queue != nullptr ? m_queue->current() : nullptr;
  if (current != nullptr && current->id == m_shownId) {
    clearInputs();
    m_queue->cancelCurrent();
  }
}

void SecretPromptPanel::clearInputs() {
  for (Input* input : {m_input, m_repeatInput}) {
    if (input != nullptr && !input->value().empty()) {
      input->setValue("");
    }
  }
}

void SecretPromptPanel::setMismatch(bool mismatch) {
  if (m_mismatchLabel != nullptr) {
    m_mismatchLabel->setVisible(mismatch);
  }
  if (m_repeatInput != nullptr) {
    m_repeatInput->setInvalid(mismatch);
  }
}

bool SecretPromptPanel::handleInputKeyEvent(Input* input, std::uint32_t sym, std::uint32_t modifiers) {
  if (KeybindMatcher::matches(KeybindAction::Validate, sym, modifiers)) {
    // Enter in the first of two fields moves to the second.
    const auto* current = m_queue != nullptr ? m_queue->current() : nullptr;
    if (input == m_input && current != nullptr && current->request.wantsRepeat && m_repeatInput != nullptr) {
      if (auto* manager = PanelManager::current(); manager != nullptr) {
        manager->focusArea(m_repeatInput->inputArea());
      }
      return true;
    }
    submit();
    return true;
  }
  const bool shift = (modifiers & KeyMod::Shift) != 0;
  if (KeybindMatcher::matches(KeybindAction::Left, sym, modifiers)) {
    input->moveCaretLeft(shift);
    return true;
  }
  if (KeybindMatcher::matches(KeybindAction::Right, sym, modifiers)) {
    input->moveCaretRight(shift);
    return true;
  }
  return false;
}

void SecretPromptPanel::onPanelCardOpacityChanged(float opacity) {
  for (Input* input : {m_input, m_repeatInput}) {
    if (input != nullptr) {
      input->setSurfaceOpacity(opacity);
    }
  }
}
