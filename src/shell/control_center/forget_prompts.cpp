#include "shell/control_center/forget_prompts.h"

#include "i18n/i18n.h"
#include "render/scene/input_dispatcher.h"
#include "shell/control_center/tab.h"
#include "shell/panel/panel_manager.h"
#include "ui/builders.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <utility>

namespace {

  std::unique_ptr<Button>
  makePromptButton(Button** out, std::string text, ButtonVariant variant, float scale, std::function<void()> onClick) {
    return ui::button({
        .out = out,
        .text = std::move(text),
        .fontSize = Style::fontSizeCaption * scale,
        .variant = variant,
        .minHeight = Style::controlHeightSm * scale,
        .paddingV = Style::spaceXs * scale,
        .paddingH = Style::spaceSm * scale,
        .styleRadius = Style::radiusSm,
        .styleRadiusScale = scale,
        .onClick = std::move(onClick),
    });
  }

} // namespace

std::unique_ptr<Button> ForgetPrompts::makeButton(const std::string& id, float scale) {
  auto button = control_center::makeRowActionButton("trash", ButtonVariant::Ghost, scale, [this, id] {
    if (m_openId == id) {
      close();
    } else {
      open(id);
    }
  });
  m_nodes[id].trash = button.get();
  return button;
}

std::unique_ptr<Flex> ForgetPrompts::makePrompt(
    const std::string& id, const std::string& name, const std::string& description, float scale,
    std::function<void()> onForget
) {
  Nodes& nodes = m_nodes[id];
  const bool isOpen = m_openId == id;
  return ui::column(
      {
          .out = &nodes.prompt,
          .align = FlexAlign::Stretch,
          .gap = Style::spaceXs * scale,
          .padding = Style::spaceSm * scale,
          .fill = colorSpecFromRole(ColorRole::ErrorContainer),
          .styleRadius = Style::radiusSm,
          .styleRadiusScale = scale,
          .border = colorSpecFromRole(ColorRole::Error),
          .visible = isOpen,
          .participatesInLayout = isOpen,
      },
      ui::label({
          .text = i18n::tr("control-center.forget.confirm-title", "name", name),
          .fontSize = Style::fontSizeBody * scale,
          .fontWeight = FontWeight::Bold,
          .color = colorSpecFromRole(ColorRole::OnErrorContainer),
      }),
      ui::label({
          .text = description,
          .fontSize = Style::fontSizeCaption * scale,
          .color = colorSpecFromRole(ColorRole::OnErrorContainer),
      }),
      // Opening a prompt can scroll the list. Buttons at the start stay clear of the trash button's column, so a
      // double-click on it cannot land on Forget.
      ui::row(
          {.align = FlexAlign::Center, .gap = Style::spaceSm * scale},
          makePromptButton(
              &nodes.cancel, i18n::tr("common.actions.cancel"), ButtonVariant::Ghost, scale, [this] { close(); }
          ),
          makePromptButton(
              nullptr, i18n::tr("control-center.forget.action"), ButtonVariant::Destructive, scale,
              [this, onForget = std::move(onForget)] {
                close();
                onForget();
              }
          )
      )
  );
}

void ForgetPrompts::focusOpenedPrompt() {
  if (!std::exchange(m_focusPending, false)) {
    return;
  }
  if (const auto it = m_nodes.find(m_openId); it != m_nodes.end() && it->second.cancel != nullptr) {
    PanelManager::instance().focusArea(it->second.cancel->inputArea());
  }
}

void ForgetPrompts::clearNodes() { m_nodes.clear(); }

void ForgetPrompts::reset() {
  clearNodes();
  m_openId.clear();
  m_focusPending = false;
}

void ForgetPrompts::open(const std::string& id) {
  m_openId = id;
  m_focusPending = true;
  syncVisibility();
}

void ForgetPrompts::close() {
  const auto it = m_nodes.find(std::exchange(m_openId, {}));
  m_focusPending = false;
  syncVisibility();
  // The focused prompt button is hidden now; hand keyboard focus back to the row.
  if (InputDispatcher::keyboardModality() && it != m_nodes.end() && it->second.trash != nullptr) {
    PanelManager::instance().focusArea(it->second.trash->inputArea());
  }
}

void ForgetPrompts::syncVisibility() {
  for (const auto& [id, nodes] : m_nodes) {
    if (nodes.prompt != nullptr) {
      nodes.prompt->setVisible(id == m_openId);
      nodes.prompt->setParticipatesInLayout(id == m_openId);
    }
  }
  PanelManager::instance().requestLayout();
}
