#include "shell/secret_prompt/secret_prompt_panel.h"

#include "config/config_service.h"
#include "config/config_types.h"
#include "core/input/key_modifiers.h"
#include "core/input/keybind_matcher.h"
#include "i18n/i18n.h"
#include "render/core/renderer.h"
#include "render/scene/input_area.h"
#include "secret_prompt/askpass_text.h"
#include "secret_prompt/pinentry_text.h"
#include "secret_prompt/prompt_queue.h"
#include "shell/panel/panel_manager.h"
#include "ui/builders.h"
#include "ui/controls/glyph.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <array>
#include <cctype>
#include <cmath>
#include <string>

namespace {

  using secret_prompt::PromptKind;
  using secret_prompt::PromptOrigin;
  using secret_prompt::PromptRequest;

  constexpr float kIconSize = 48.0F;

  // Paths and fingerprints have no spaces to wrap at: break them like the polkit prompt does.
  std::string wrapLongRuns(const std::string& text, std::size_t maxRun = 48) {
    std::string out;
    out.reserve(text.size() + text.size() / maxRun);
    std::size_t run = 0;
    for (char ch : text) {
      const bool breakable = std::isspace(static_cast<unsigned char>(ch)) != 0 || ch == '/' || ch == ':' || ch == '-';
      out.push_back(ch);
      if (breakable) {
        run = 0;
        continue;
      }
      ++run;
      if (run >= maxRun) {
        out.push_back('\n');
        run = 0;
      }
    }
    return out;
  }

  std::string joinLines(const std::vector<std::string>& lines) {
    std::string out;
    for (const std::string& line : lines) {
      if (!out.empty()) {
        out += '\n';
      }
      out += line;
    }
    return out;
  }

  // What the prompt shows, read out of ssh's or gpg-agent's texts.
  struct PromptView {
    std::string glyph;
    std::string heading;
    std::string details;
    std::string error;
    std::string placeholder;
    std::string repeatPlaceholder;
    std::string okLabel;
    std::string cancelLabel;
    // A notice: no answer, only a Dismiss button.
    bool dismissOnly = false;
  };

  secret_prompt::AskpassAsk askOf(const PromptRequest& request) {
    switch (request.kind) {
    case PromptKind::Confirm:
      return secret_prompt::AskpassAsk::Confirm;
    case PromptKind::Message:
      return secret_prompt::AskpassAsk::Notify;
    case PromptKind::Pin:
      break;
    }
    return request.visibleInput ? secret_prompt::AskpassAsk::Text : secret_prompt::AskpassAsk::Secret;
  }

  // OpenSSH's prompts: a heading saying what is asked for, translated for the ones OpenSSH writes
  // from its own fixed text, and the key, account or host under it in OpenSSH's words.
  PromptView sshView(const PromptRequest& request) {
    using secret_prompt::AskpassKind;
    const secret_prompt::AskpassText text = secret_prompt::classifyAskpass(askOf(request), request.description);
    PromptView view;
    view.heading = !text.headingKey.empty() ? i18n::tr(text.headingKey)
        : !text.heading.empty()             ? text.heading
                                            : i18n::tr("auth.secret-prompt.ssh-title");
    view.details = wrapLongRuns(joinLines(text.details));
    view.okLabel = i18n::tr("auth.secret-prompt.ok");
    switch (text.kind) {
    case AskpassKind::Passphrase:
      view.glyph = "key";
      view.placeholder = i18n::tr("auth.secret-prompt.passphrase-placeholder");
      view.okLabel = i18n::tr("auth.secret-prompt.unlock");
      break;
    case AskpassKind::Pin:
      view.glyph = "device-usb";
      view.placeholder = i18n::tr("auth.secret-prompt.pin-placeholder");
      view.okLabel = i18n::tr("auth.secret-prompt.unlock");
      break;
    case AskpassKind::Password:
      view.glyph = "lock";
      view.placeholder = i18n::tr("auth.secret-prompt.password-placeholder");
      break;
    case AskpassKind::Unknown:
      view.glyph = "lock";
      view.placeholder = i18n::tr("auth.secret-prompt.answer-placeholder");
      break;
    case AskpassKind::Question:
      view.glyph = "fingerprint";
      view.placeholder = i18n::tr(
          text.fingerprint ? "auth.secret-prompt.yes-no-fingerprint-placeholder"
                           : "auth.secret-prompt.yes-no-placeholder"
      );
      break;
    case AskpassKind::Username:
      view.glyph = "user";
      view.placeholder = i18n::tr("auth.secret-prompt.username-placeholder");
      break;
    case AskpassKind::Confirm:
      view.glyph = "key";
      view.okLabel = i18n::tr("auth.secret-prompt.allow");
      view.cancelLabel = i18n::tr("auth.secret-prompt.deny");
      break;
    case AskpassKind::Touch:
      view.glyph = "device-usb";
      view.dismissOnly = true;
      break;
    case AskpassKind::Notify:
      view.glyph = "info-circle";
      view.dismissOnly = true;
      break;
    }
    // An answer OpenSSH didn't take, asked again.
    if (text.retry) {
      if (text.kind == AskpassKind::Question) {
        view.error = i18n::tr(
            text.fingerprint ? "auth.secret-prompt.wrong-answer-fingerprint" : "auth.secret-prompt.wrong-answer"
        );
      } else {
        view.error = i18n::tr("auth.secret-prompt.wrong-passphrase");
      }
    }
    view.repeatPlaceholder = i18n::tr("auth.secret-prompt.repeat-placeholder");
    return view;
  }

  // gpg-agent's texts split into a heading and its details.
  PromptView gpgView(const PromptRequest& request) {
    const secret_prompt::PinentryText text =
        secret_prompt::splitPinentryText(request.title, request.description, request.error);
    const bool pin = secret_prompt::pinentryAsksForPin(request.prompt);
    PromptView view;
    view.heading = text.heading.empty() ? i18n::tr("auth.secret-prompt.gpg-title") : text.heading;
    view.details = wrapLongRuns(joinLines(text.details));
    view.error = wrapLongRuns(text.error);
    switch (request.kind) {
    case PromptKind::Pin:
      view.glyph = pin ? "device-usb" : "key";
      break;
    case PromptKind::Confirm:
      view.glyph = "key";
      break;
    case PromptKind::Message:
      view.glyph = "info-circle";
      break;
    }
    // Say what is asked for: gpg-agent's own prompt ("Passphrase:", "PIN:") adds nothing to the
    // description above it.
    if (request.visibleInput) {
      view.placeholder = i18n::tr("auth.secret-prompt.answer-placeholder");
    } else {
      view.placeholder =
          i18n::tr(pin ? "auth.secret-prompt.pin-placeholder" : "auth.secret-prompt.passphrase-placeholder");
    }
    view.repeatPlaceholder =
        i18n::tr(pin ? "auth.secret-prompt.repeat-pin-placeholder" : "auth.secret-prompt.repeat-placeholder");
    view.okLabel = i18n::tr(request.kind == PromptKind::Pin ? "auth.secret-prompt.unlock" : "auth.secret-prompt.ok");
    return view;
  }

  PromptView viewFor(const PromptRequest& request) {
    PromptView view = request.origin == PromptOrigin::Ssh ? sshView(request) : gpgView(request);
    // The client's own labels win.
    if (!request.okLabel.empty()) {
      view.okLabel = request.okLabel;
    }
    if (!request.cancelLabel.empty()) {
      view.cancelLabel = request.cancelLabel;
    }
    if (view.cancelLabel.empty()) {
      view.cancelLabel = i18n::tr(view.dismissOnly ? "auth.secret-prompt.dismiss" : "common.actions.cancel");
    }
    return view;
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
  const float iconSize = scaled(kIconSize);
  auto root = ui::column({
      .out = &m_rootLayout,
      .align = FlexAlign::Stretch,
      .gap = Style::spaceMd * scale,
      .padding = Style::spaceLg * scale,
  });

  // Focus for prompts without a field, so Enter, Tab and Escape still reach the panel.
  auto focusArea = ui::inputArea({});
  focusArea->setFocusable(true);
  focusArea->setVisible(false);
  m_focusArea = static_cast<InputArea*>(root->addChild(std::move(focusArea)));

  // The polkit prompt's header: a 48px icon, the heading and the details under it.
  auto iconContainer = ui::node({
      .out = &m_iconContainer,
      .width = iconSize,
      .height = iconSize,
  });
  iconContainer->addChild(
      ui::glyph({
          .out = &m_icon,
          .glyph = "key",
          .glyphSize = iconSize * 0.65F,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
      })
  );
  root->addChild(
      ui::row(
          {.align = FlexAlign::Center, .gap = Style::spaceMd * scale}, std::move(iconContainer),
          ui::column(
              {.align = FlexAlign::Stretch, .flexGrow = 1.0F},
              ui::label({
                  .out = &m_titleLabel,
                  .fontSize = Style::fontSizeTitle * scale,
                  .fontWeight = FontWeight::Bold,
                  .color = colorSpecFromRole(ColorRole::Primary),
                  .maxLines = 3,
              }),
              ui::label({
                  .out = &m_detailsLabel,
                  .fontSize = Style::fontSizeBody * scale,
                  .color = colorSpecFromRole(ColorRole::OnSurface),
                  .maxLines = 6,
              })
          )
      )
  );

  // gpg-agent's error, or an answer that wasn't taken, asked again, where polkit shows its own.
  root->addChild(
      ui::label({
          .out = &m_errorLabel,
          .fontSize = Style::fontSizeBody * scale,
          .color = colorSpecFromRole(ColorRole::Error),
          .maxLines = 3,
      })
  );

  // The field, the repeat under it, and the eye that shows both.
  root->addChild(
      ui::row(
          {.out = &m_fieldRow, .align = FlexAlign::Start, .gap = Style::spaceSm * scale},
          ui::column(
              {.align = FlexAlign::Stretch, .gap = Style::spaceSm * scale, .flexGrow = 1.0F},
              ui::input({
                  .out = &m_input,
                  .passwordMode = true,
                  .surfaceOpacity = panelCardOpacity(),
                  .onChange =
                      [this](const std::string& /*value*/) {
                        setMismatch(false);
                        if (m_input != nullptr) {
                          m_input->setInvalid(false);
                        }
                      },
                  .onKeyEvent = [this](
                                    std::uint32_t sym, std::uint32_t modifiers
                                ) { return handleInputKeyEvent(m_input, sym, modifiers); },
              }),
              ui::input({
                  .out = &m_repeatInput,
                  .passwordMode = true,
                  .surfaceOpacity = panelCardOpacity(),
                  .onChange = [this](const std::string& /*value*/) { setMismatch(false); },
                  .onKeyEvent = [this](
                                    std::uint32_t sym, std::uint32_t modifiers
                                ) { return handleInputKeyEvent(m_repeatInput, sym, modifiers); },
              })
          ),
          ui::button({
              .out = &m_revealButton,
              .glyph = "eye",
              .glyphSize = Style::baseGlyphSize * scale,
              .variant = ButtonVariant::Ghost,
              .tooltip = i18n::tr("auth.secret-prompt.show-password"),
              .minWidth = Style::controlHeight * scale,
              .minHeight = Style::controlHeight * scale,
              .padding = Style::spaceXs * scale,
              .styleRadius = Style::radiusMd,
              .styleRadiusScale = scale,
              .onClick = [this] {
                setRevealed(m_input == nullptr || !m_input->passwordRevealed());
                // Typing goes on in the field.
                if (auto* manager = PanelManager::current(); manager != nullptr && m_input != nullptr) {
                  manager->focusArea(m_input->inputArea());
                }
              },
          })
      )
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
  setRevealed(false);
  clearReleasedRoot();

  m_rootLayout = nullptr;
  m_focusArea = nullptr;
  m_iconContainer = nullptr;
  m_icon = nullptr;
  m_titleLabel = nullptr;
  m_detailsLabel = nullptr;
  m_errorLabel = nullptr;
  m_fieldRow = nullptr;
  m_input = nullptr;
  m_repeatInput = nullptr;
  m_revealButton = nullptr;
  m_mismatchLabel = nullptr;
  m_buttonRow = nullptr;
  m_cancelButton = nullptr;
  m_notOkButton = nullptr;
  m_okButton = nullptr;
  m_focusedButton = nullptr;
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
  const auto* current = m_queue != nullptr ? m_queue->current() : nullptr;
  if (current == nullptr || current->request.kind == PromptKind::Pin) {
    // With a field, the field handles Enter.
    return false;
  }
  if (KeybindMatcher::matches(KeybindAction::TabNext, sym, modifiers)) {
    moveButtonFocus(1);
    return true;
  }
  if (KeybindMatcher::matches(KeybindAction::TabPrevious, sym, modifiers)) {
    moveButtonFocus(-1);
    return true;
  }
  // Enter presses the highlighted button: Cancel until Tab moves on, so it never confirms alone.
  if (KeybindMatcher::matches(KeybindAction::Validate, sym, modifiers)) {
    if (m_focusedButton == m_okButton) {
      submit();
    } else if (m_focusedButton == m_notOkButton) {
      decline();
    } else {
      cancel();
    }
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
  if (m_iconContainer != nullptr && m_icon != nullptr) {
    const float ox = std::round((m_iconContainer->width() - m_icon->width()) * 0.5F);
    const float oy = std::round((m_iconContainer->height() - m_icon->height()) * 0.5F);
    m_icon->setPosition(ox, oy);
  }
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
      || m_detailsLabel == nullptr
      || m_errorLabel == nullptr
      || m_fieldRow == nullptr
      || m_input == nullptr
      || m_repeatInput == nullptr
      || m_revealButton == nullptr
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
  const PromptView view = viewFor(request);

  clearInputs();
  m_icon->setGlyph(view.glyph);
  m_titleLabel->setText(view.heading);
  m_detailsLabel->setText(view.details);
  m_detailsLabel->setVisible(!view.details.empty());
  m_errorLabel->setText(view.error);
  m_errorLabel->setVisible(!view.error.empty());

  m_fieldRow->setVisible(pin);
  m_input->setPasswordMode(!request.visibleInput);
  m_input->setPlaceholder(view.placeholder);
  // A wrong passphrase asked again: the field says so until the user types.
  m_input->setInvalid(pin && !view.error.empty());
  m_repeatInput->setVisible(pin && request.wantsRepeat);
  m_repeatInput->setPlaceholder(view.repeatPlaceholder);
  m_revealButton->setVisible(pin && !request.visibleInput);
  setRevealed(false);
  m_mismatchLabel->setText(request.repeatError.empty() ? i18n::tr("auth.secret-prompt.mismatch") : request.repeatError);
  setMismatch(false);

  // MESSAGE and CONFIRM --one-button: a single OK. A notice from ssh (SSH_ASKPASS_PROMPT=none):
  // a single Dismiss; it also closes when ssh is done with it.
  const bool single = request.kind == PromptKind::Message || request.oneButton;
  m_buttonRow->setVisible(true);
  m_cancelButton->setVisible(!single || view.dismissOnly);
  m_cancelButton->setText(view.cancelLabel);
  m_notOkButton->setVisible(!single && request.kind == PromptKind::Confirm && !request.notOkLabel.empty());
  m_notOkButton->setText(request.notOkLabel);
  m_okButton->setVisible(!view.dismissOnly);
  m_okButton->setText(view.okLabel);
  // A confirmation starts on Cancel (Deny); a lone button is the only answer there is.
  Button* initial = nullptr;
  if (!pin) {
    initial = view.dismissOnly ? m_cancelButton : (single ? m_okButton : m_cancelButton);
  }
  setButtonFocus(initial);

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

void SecretPromptPanel::setRevealed(bool revealed) {
  for (Input* input : {m_input, m_repeatInput}) {
    if (input != nullptr) {
      input->setPasswordRevealed(revealed);
    }
  }
  if (m_revealButton != nullptr) {
    m_revealButton->setGlyph(revealed ? "eye-off" : "eye");
    m_revealButton->setTooltip(
        i18n::tr(revealed ? "auth.secret-prompt.hide-password" : "auth.secret-prompt.show-password")
    );
  }
}

void SecretPromptPanel::moveButtonFocus(int step) {
  std::array<Button*, 3> order{m_cancelButton, m_notOkButton, m_okButton};
  std::vector<Button*> shown;
  for (Button* button : order) {
    if (button != nullptr && button->visible()) {
      shown.push_back(button);
    }
  }
  if (shown.empty()) {
    return;
  }
  const auto count = static_cast<int>(shown.size());
  int index = 0;
  for (int i = 0; i < count; ++i) {
    if (shown[static_cast<std::size_t>(i)] == m_focusedButton) {
      index = (i + step + count) % count;
      break;
    }
  }
  setButtonFocus(shown[static_cast<std::size_t>(index)]);
}

void SecretPromptPanel::setButtonFocus(Button* button) {
  m_focusedButton = button;
  for (Button* each : {m_cancelButton, m_notOkButton, m_okButton}) {
    if (each != nullptr) {
      each->setKeyboardFocusHint(each == button);
    }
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
