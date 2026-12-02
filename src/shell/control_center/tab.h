#pragma once

#include "core/ui_phase.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

class Button;
class Collapsible;
class Flex;
class Label;
class Node;
enum class ButtonVariant : std::uint8_t;
class Renderer;

namespace control_center {

  void applySectionCardStyle(Flex& card, float scale = 1.0F, float fillOpacity = 1.0F);
  Label* addTitle(Flex& parent, const std::string& text, float scale = 1.0F);

  // Card header row: a card-title-styled label (flexGrow) ready for trailing
  // controls appended by the caller. Used for titled group cards.
  std::unique_ptr<Flex> makeCardHeaderRow(const std::string& title, float scale = 1.0F);

  // Expandable list rows (Bluetooth devices, Wi-Fi networks): a surface-filled Collapsible whose
  // header holds the summary and trailing actions, and whose body stacks detail rows.
  void applyExpandableRowStyle(Collapsible& row, float scale);
  std::unique_ptr<Flex> makeExpandableRowHeader(float scale);
  std::unique_ptr<Flex> makeExpandableRowBody(float scale);
  // One body line: caption label on the left, control on the right.
  std::unique_ptr<Flex> makeExpandableRowDetail(const std::string& label, std::unique_ptr<Node> control, float scale);
  // Compact glyph button for a row header's trailing actions.
  std::unique_ptr<Button>
  makeRowActionButton(std::string glyph, ButtonVariant variant, float scale, std::function<void()> onClick);

} // namespace control_center

class Tab {
public:
  virtual ~Tab() = default;

  // Creates and returns the tab's root Flex container.
  // The returned node is owned by the caller (added to m_tabBodies).
  // Implementations may cache a raw pointer to it for later use.
  virtual std::unique_ptr<Flex> create() = 0;

  // Optional trailing header actions shown in the shared control-center header
  // while this tab is active.
  virtual std::unique_ptr<Flex> createHeaderActions();

  // Called by ControlCenterPanel::layout() with the available content dimensions.
  void layout(Renderer& renderer, float contentWidth, float bodyHeight) {
    UiPhaseScope layoutPhase(UiPhase::Layout);
    doLayout(renderer, contentWidth, bodyHeight);
  }

  // Called by ControlCenterPanel::update() every frame.
  void update(Renderer& renderer) {
    UiPhaseScope updatePhase(UiPhase::Update);
    doUpdate(renderer);
  }

  // Called every Wayland frame callback with elapsed milliseconds. Default is a no-op.
  // Tabs override this to advance per-frame animations independently of data arrival.
  // Runs with the panel's render target current, so GPU uploads are allowed.
  virtual void onFrameTick(float deltaMs, Renderer& renderer) {
    (void)deltaMs;
    (void)renderer;
  }

  // Called when the tab becomes visible or hidden.
  virtual void setActive(bool active) { (void)active; }

  // Called when the panel closes. Null out all raw pointers to freed nodes.
  virtual void onClose() {}

  // Allows a tab to close transient UI (menus/popovers) when external empty
  // chrome areas are clicked.
  virtual bool dismissTransientUi() { return false; }

  // Key presses offered to the active tab before panel-level navigation; return true to consume.
  virtual bool handleKey(std::uint32_t sym, std::uint32_t modifiers, bool pressed, bool preedit) {
    (void)sym;
    (void)modifiers;
    (void)pressed;
    (void)preedit;
    return false;
  }

  void setContentScale(float scale) noexcept { m_contentScale = scale; }
  void setPanelCardOpacity(float opacity) noexcept {
    const float clamped = std::clamp(opacity, 0.0F, 1.0F);
    if (m_panelCardOpacity == clamped) {
      return;
    }
    m_panelCardOpacity = clamped;
    onPanelCardOpacityChanged(clamped);
  }

protected:
  float contentScale() const noexcept { return m_contentScale; }
  float panelCardOpacity() const noexcept { return m_panelCardOpacity; }
  float scaled(float value) const noexcept { return value * m_contentScale; }
  virtual void onPanelCardOpacityChanged(float opacity) { (void)opacity; }
  virtual void doLayout(Renderer& renderer, float contentWidth, float bodyHeight) {
    (void)renderer;
    (void)contentWidth;
    (void)bodyHeight;
  }
  virtual void doUpdate(Renderer& renderer) { (void)renderer; }

private:
  float m_contentScale = 1.0F;
  float m_panelCardOpacity = 1.0F;
};
