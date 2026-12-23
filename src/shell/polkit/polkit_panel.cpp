#include "shell/polkit/polkit_panel.h"

#include "config/config_service.h"
#include "config/config_types.h"
#include "core/input/key_modifiers.h"
#include "core/input/keybind_matcher.h"
#include "dbus/polkit/polkit_agent.h"
#include "i18n/i18n.h"
#include "render/core/renderer.h"
#include "render/scene/input_area.h"
#include "shell/app_icon_colorization_settings.h"
#include "shell/panel/panel_manager.h"
#include "system/desktop_entry.h"
#include "ui/builders.h"
#include "ui/controls/image.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <memory>
#include <string>

namespace {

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

  using auth_prompt::BadgeState;

} // namespace

PolkitPanel::PolkitPanel(ConfigService* config, std::function<PolkitAgent*()> agentProvider)
    : m_config(config), m_agentProvider(std::move(agentProvider)) {
  m_appIconColorizeConn =
      shellAppIconColorizationChanged().connect([] { PanelManager::instance().requestUpdateOnly(); });
}

PanelPlacement PolkitPanel::panelPlacement() const noexcept {
  return m_config != nullptr ? m_config->config().shell.panel.polkitPlacement : PanelPlacement::Floating;
}

float PolkitPanel::measureContentHeight(Renderer& renderer, float contentWidth) {
  if (m_rootLayout == nullptr) {
    return 0.0F;
  }
  // Drop the height doLayout gave the root so it reports its natural one.
  m_rootLayout->setSize(contentWidth, 0.0F);
  LayoutConstraints constraints;
  constraints.setExactWidth(contentWidth);
  return m_rootLayout->measure(renderer, constraints).height;
}

void PolkitPanel::create() {
  const float scale = contentScale();
  auto root = ui::column({
      .out = &m_rootLayout,
      .align = FlexAlign::Stretch,
      .gap = Style::spaceMd * scale,
      .padding = Style::spaceLg * scale,
  });

  auto focusArea = ui::inputArea({});
  focusArea->setFocusable(true);
  focusArea->setVisible(false);
  m_focusArea = static_cast<InputArea*>(root->addChild(std::move(focusArea)));

  root->addChild(m_header.create(scale));
  m_header.setTitle(i18n::tr("auth.polkit.title"));

  auto bottomContent = ui::column(
      {.align = FlexAlign::Stretch, .gap = Style::spaceSm * scale},
      ui::label({
          .out = &m_promptLabel,
          .fontSize = Style::fontSizeBody * scale,
          .color = colorSpecFromRole(ColorRole::OnSurface),
          .maxLines = 3,
      }),
      ui::input({
          .out = &m_input,
          .placeholder = i18n::tr("auth.polkit.password-placeholder"),
          .passwordMode = true,
          .revealButtonEnabled = true,
          .surfaceOpacity = panelCardOpacity(),
          .onChange =
              [this](const std::string& value) {
                if (m_submitButton != nullptr) {
                  m_submitButton->setEnabled(m_lastResponseRequired && !value.empty());
                }
              },
          .onSubmit = [this](const std::string& value) { submit(value); },
          .onKeyEvent =
              [this](std::uint32_t sym, std::uint32_t modifiers) { return handleInputKeyEvent(sym, modifiers); },
          // Typing goes on in the field after the eye, by pointer or keyboard.
          .onRevealToggled =
              [this](bool /*revealed*/) {
                if (auto* manager = PanelManager::current(); manager != nullptr && m_input != nullptr) {
                  manager->focusArea(m_input->inputArea());
                }
              },
      }),
      ui::label({
          .out = &m_supplementaryLabel,
          .fontSize = Style::fontSizeCaption * scale,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          .maxLines = 4,
      }),
      ui::row(
          {
              .align = FlexAlign::Center,
              .justify = FlexJustify::End,
              .wrap = true,
              .gap = Style::spaceSm * scale,
              .fillWidth = true,
          },
          ui::button({
              .out = &m_cancelButton,
              .text = i18n::tr("common.actions.cancel"),
              .variant = ButtonVariant::Outline,
              .onClick =
                  [this] {
                    cancelAuth();
                    PanelManager::instance().close();
                  },
          }),
          ui::button({
              .out = &m_submitButton,
              .text = i18n::tr("auth.polkit.authenticate"),
              .variant = ButtonVariant::Primary,
              .onClick = [this] { submit(); },
          })
      )
  );
  root->addChild(std::move(bottomContent));
  setRoot(std::move(root));
}

void PolkitPanel::onOpen(std::string_view /*context*/) {
  m_lastResponseRequired = false;
  m_iconResolved = false;
  m_hasTrackedRequest = false;
  m_trackedRequestCookie.clear();
  if (PolkitAgent* agent = m_agentProvider != nullptr ? m_agentProvider() : nullptr;
      agent != nullptr && agent->hasPendingRequest()) {
    m_trackedRequestCookie = agent->pendingRequest().cookie;
    m_hasTrackedRequest = true;
  }
  if (m_input != nullptr) {
    m_input->setValue("");
    m_input->setPasswordRevealed(false);
  }
}

void PolkitPanel::onClose() {
  // A panel close must settle the request it displayed. Match the cookie so a
  // chained authentication that arrived after a successful response survives.
  if (m_hasTrackedRequest) {
    if (PolkitAgent* agent = m_agentProvider != nullptr ? m_agentProvider() : nullptr;
        agent != nullptr && agent->hasPendingRequest() && agent->pendingRequest().cookie == m_trackedRequestCookie) {
      agent->cancelRequest();
    }
  }
  m_hasTrackedRequest = false;
  m_trackedRequestCookie.clear();
  m_lastResponseRequired = false;
  clearReleasedRoot();

  m_rootLayout = nullptr;
  m_focusArea = nullptr;
  m_header.reset();
  m_promptLabel = nullptr;
  m_supplementaryLabel = nullptr;
  m_input = nullptr;
  m_submitButton = nullptr;
  m_cancelButton = nullptr;
}

void PolkitPanel::cancelAuth() {
  PolkitAgent* agent = m_agentProvider != nullptr ? m_agentProvider() : nullptr;
  if (agent != nullptr && agent->hasPendingRequest()) {
    agent->cancelRequest();
  }
}

bool PolkitPanel::handleGlobalKey(
    std::uint32_t sym, std::uint32_t modifiers, bool pressed, bool /*preedit*/, bool /*repeat*/
) {
  if (!pressed || !KeybindMatcher::matches(KeybindAction::Cancel, sym, modifiers)) {
    return false;
  }
  cancelAuth();
  PanelManager::instance().close();
  return true;
}

InputArea* PolkitPanel::initialFocusArea() const {
  PolkitAgent* agent = m_agentProvider != nullptr ? m_agentProvider() : nullptr;
  if (agent != nullptr && !agent->isResponseRequired()) {
    return m_focusArea;
  }
  return m_input != nullptr ? m_input->inputArea() : m_focusArea;
}

void PolkitPanel::doLayout(Renderer& renderer, float width, float height) {
  if (m_rootLayout == nullptr) {
    return;
  }
  m_rootLayout->setSize(width, height);
  m_rootLayout->layout(renderer);
  m_header.layoutOverlay();
}

void PolkitPanel::doUpdate(Renderer& renderer) {
  PolkitAgent* agent = m_agentProvider != nullptr ? m_agentProvider() : nullptr;
  if (agent == nullptr
      || !m_header.ready()
      || m_promptLabel == nullptr
      || m_supplementaryLabel == nullptr
      || m_submitButton == nullptr
      || m_input == nullptr) {
    return;
  }
  const PolkitRequest request = agent->pendingRequest();
  if (agent->hasPendingRequest()) {
    if (!m_hasTrackedRequest || m_trackedRequestCookie != request.cookie) {
      m_input->setValue("");
      m_lastResponseRequired = false;
    }
    m_trackedRequestCookie = request.cookie;
    m_hasTrackedRequest = true;
  }
  const bool needsInput = agent->isResponseRequired();
  const std::string supplementaryRaw = agent->supplementaryMessage();
  const bool supplementaryError = agent->supplementaryIsError();
  // The status under the action's message: an error, "Authenticating…", or what PAM says while it
  // asks for nothing. The field keeps PAM's own prompt ("Password:") over it.
  std::string status;
  const std::string promptText = wrapLongRuns(agent->inputPrompt());
  std::string supplementaryText = wrapLongRuns(supplementaryRaw);
  if (!supplementaryText.empty()
      && (!needsInput || supplementaryError || supplementaryText == i18n::tr("auth.polkit.authenticating"))) {
    status = supplementaryText;
    supplementaryText.clear();
  }
  m_header.setState(supplementaryError ? BadgeState::Error : BadgeState::Neutral);
  m_header.setDetails(wrapLongRuns(request.message.empty() ? request.actionId : request.message));
  m_header.setStatus(status, supplementaryError);
  m_promptLabel->setText(promptText);
  m_promptLabel->setVisible(needsInput && !promptText.empty());
  m_supplementaryLabel->setText(supplementaryText);
  m_supplementaryLabel->setVisible(!supplementaryText.empty());
  m_input->setVisible(needsInput);
  if (needsInput) {
    m_input->setPasswordMode(!agent->responseVisible());
  } else {
    m_input->setPasswordRevealed(false);
  }
  m_submitButton->setVisible(needsInput);
  m_submitButton->setEnabled(needsInput && !m_input->value().empty());
  if (needsInput && !m_lastResponseRequired) {
    // Only the current prompt may opt into showing its response.
    m_input->setPasswordRevealed(false);
    if (auto* manager = PanelManager::current(); manager != nullptr && manager->isOpenPanel("polkit")) {
      manager->focusArea(m_input->inputArea());
    }
  }
  m_lastResponseRequired = needsInput;

  if (request.iconName != m_lastIconName || !m_iconResolved) {
    m_lastIconName = request.iconName;
    m_iconResolved = true;
    resolveIcon(renderer, request);
  }
  m_header.emblem()->setAppIconColorization(
      m_config != nullptr
          ? effectiveShellAppIconColorizationTint(
                m_config->config().shell, m_iconIsAppIcon && m_config->config().shell.polkitColorizeIcons
            )
          : std::nullopt
  );
}

// The requesting app's icon, when polkit names one, goes on the badge's corner.
void PolkitPanel::resolveIcon(Renderer& renderer, const PolkitRequest& request) {
  m_iconIsAppIcon =
      !request.iconName.empty() && std::ranges::any_of(desktopEntries(), [&request](const DesktopEntry& entry) {
        return entry.icon == request.iconName;
      });
  if (!request.iconName.empty()) {
    const int iconSize = static_cast<int>(std::round(scaled(auth_prompt::kEmblemSize)));
    if (const std::string& resolved = m_iconResolver.resolve(request.iconName, iconSize); !resolved.empty()) {
      m_header.setEmblem(renderer, resolved);
      return;
    }
  }
  m_header.clearEmblem(renderer);
}

void PolkitPanel::submit(std::string_view response) {
  PolkitAgent* agent = m_agentProvider != nullptr ? m_agentProvider() : nullptr;
  if (agent == nullptr || m_input == nullptr) {
    return;
  }
  // The agent may have replaced the request before the next panel update.
  if (!m_hasTrackedRequest
      || !agent->isResponseRequired()
      || !agent->hasPendingRequest()
      || agent->pendingRequest().cookie != m_trackedRequestCookie) {
    return;
  }
  const std::string password = response.empty() ? m_input->value() : std::string(response);
  if (password.empty()) {
    return;
  }
  m_input->setValue("");
  m_input->setPasswordRevealed(false);
  agent->submitResponse(password);
}

bool PolkitPanel::handleInputKeyEvent(std::uint32_t sym, std::uint32_t modifiers) {
  if (KeybindMatcher::matches(KeybindAction::Validate, sym, modifiers)) {
    submit();
    return true;
  }
  const bool shift = (modifiers & KeyMod::Shift) != 0;
  if (KeybindMatcher::matches(KeybindAction::Left, sym, modifiers)) {
    if (m_input != nullptr) {
      m_input->moveCaretLeft(shift);
    }
    return true;
  }
  if (KeybindMatcher::matches(KeybindAction::Right, sym, modifiers)) {
    if (m_input != nullptr) {
      m_input->moveCaretRight(shift);
    }
    return true;
  }
  return false;
}

void PolkitPanel::onPanelCardOpacityChanged(float opacity) {
  if (m_input != nullptr) {
    m_input->setSurfaceOpacity(opacity);
  }
}
