#pragma once

#include "core/timer_manager.h"
#include "dbus/tray/tray_service.h"
#include "render/scene/input_dispatcher.h"
#include "render/scene/node.h"
#include "shell/wayland/background_effect_surface.h"
#include "shell/wayland/hyprland/focus_grab_service.h"
#include "ui/controls/context_menu.h"
#include "ui/controls/scroll_view.h"
#include "ui/popup_chrome.h"
#include "wayland/popup_surface.h"

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

class ConfigService;
class RenderContext;
class WaylandConnection;
struct KeyboardEvent;
struct PointerEvent;
struct wl_surface;
struct zwlr_layer_surface_v1;

class TrayMenu {
public:
  TrayMenu() = default;

  void initialize(WaylandConnection& wayland, ConfigService* config, TrayService* tray, RenderContext* renderContext);
  void onTrayChanged();

  // widgetName is the config name of the tray widget that asked; its settings style the menu.
  void toggleForItem(const std::string& itemId, std::string_view widgetName);
  void close();
  void onFontChanged();
  void onThemeChanged();
  void requestLayout();
  void setClosedCallback(std::function<void()> callback);
  bool isOpen() const noexcept { return m_visible; }

  bool onPointerEvent(const PointerEvent& event);
  // Consumes keys while the menu is open (modal grab); Cancel closes it.
  bool onKeyboardEvent(const KeyboardEvent& event);

private:
  struct MenuInstance {
    wl_output* output = nullptr;
    std::unique_ptr<PopupSurface> surface;
    // Declared after `surface` so it is destroyed before the wl_surface it blurs.
    std::unique_ptr<BackgroundEffectSurface> blur;
    std::unique_ptr<Node> sceneRoot;
    popup_chrome::Geometry chrome;
    InputDispatcher inputDispatcher;
    wl_surface* wlSurface = nullptr;
    bool pointerInside = false;
    ContextSubmenuDirection submenuDirection = ContextSubmenuDirection::Right;
    ScrollViewState scrollState;
  };

  struct CardStyle {
    float backgroundOpacity = 1.0F;
    bool compositorBlur = false;
  };

  void refreshEntries();
  void scheduleEntryRetry(int attempt);
  uint32_t surfaceHeightPx() const;
  uint32_t submenuHeightPx(const std::vector<TrayMenuEntry>& submenuEntries) const;
  bool ownsSurface(wl_surface* surface) const;
  float contentScale() const noexcept;
  float menuWidth() const noexcept;
  CardStyle cardStyle() const;
  void addCardChrome(MenuInstance& inst);
  // Publishes inst.chrome's card as the blur region of a translucent menu, or drops the blur.
  void updateBlurRegion(MenuInstance& inst, const CardStyle& style);
  void ensureSurface();
  void resizeMainSurfaceToEntries();
  void destroySurface();
  void restoreBarKeyboardInteractivity();
  void rebuildScenes();
  void prepareMainMenuFrame(MenuInstance& inst, bool needsUpdate, bool needsLayout);
  void buildScene(MenuInstance& inst, uint32_t width, uint32_t height);
  void openSubmenuAtLevel(std::size_t levelIndex, std::int32_t parentEntryId, float rowCenterY);
  void closeSubmenu();
  void closeSubmenusFrom(std::size_t levelIndex);
  void prepareSubmenuFrame(std::size_t levelIndex, MenuInstance& inst, bool needsUpdate, bool needsLayout);
  void buildSubmenuScene(std::size_t levelIndex, MenuInstance& inst, uint32_t width, uint32_t height);
  std::optional<TrayItemInfo> activeTrayItem() const;
  bool activeItemPinned() const;
  bool toggleActiveItemPinned();

  WaylandConnection* m_wayland = nullptr;
  ConfigService* m_config = nullptr;
  TrayService* m_tray = nullptr;
  RenderContext* m_renderContext = nullptr;

  std::string m_activeItemId;
  // Config name of the tray widget that opened the menu.
  std::string m_activeWidgetName;
  std::vector<TrayMenuEntry> m_entries;
  std::unique_ptr<MenuInstance> m_instance;

  // Bar layer surface (owned by the bar) whose keyboard interactivity is flipped
  // to OnDemand while the menu is open so the grabbing popup inherits keyboard
  // focus, then restored to None on close.
  zwlr_layer_surface_v1* m_keyboardBarLayerSurface = nullptr;
  wl_surface* m_keyboardBarWlSurface = nullptr;
  bool m_visible = false;
  std::string m_lastClosedItemId;
  std::chrono::steady_clock::time_point m_lastCloseTime;

  struct SubmenuLevel {
    std::vector<TrayMenuEntry> entries;
    std::int32_t parentEntryId = 0;
    std::int32_t pendingParentEntryId = 0;
    float pendingRowCenterY = 0.0F;
    std::unique_ptr<MenuInstance> instance;
  };
  std::vector<SubmenuLevel> m_submenuLevels;

  // Hyprland-only: keeps the popup surfaces in the focus whitelist so motion
  // events (hover) reach the popup eagerly instead of waiting for a click to
  // transfer focus from the bar's OnDemand layer surface.
  std::unique_ptr<FocusGrab> m_focusGrab;

  Timer m_retryTimer;
  std::function<void()> m_closedCallback;
};
