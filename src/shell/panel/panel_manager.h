#pragma once
#include "config/config_types.h"
#include "core/timer_manager.h"
#include "render/animation/animation_manager.h"
#include "render/scene/input_dispatcher.h"
#include "shell/dialogs/layer_popup_host.h"
#include "shell/panel/attached_panel_context.h"
#include "shell/panel/panel_click_shield.h"
#include "shell/panel/persistent_panel_host.h"
#include "wayland/popup_grab_host.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

class ConfigService;
class CompositorPlatform;
class ContextMenuPopup;
class SelectDropdownPopup;
class Box;
class IpcService;
class FocusGrab;
class LayerSurface;
class Node;
class Panel;
class RenderContext;
class Surface;
class WaylandConnection;
enum class LayerShellLayer : std::uint32_t;
enum class LayerShellKeyboard : std::uint32_t;
struct KeyboardEvent;
struct PointerEvent;
struct wl_output;
struct wl_surface;
struct wl_callback;

struct PanelOpenRequest {
  wl_output* output = nullptr;
  float anchorX = 0.0F;
  float anchorY = 0.0F;
  bool hasExplicitAnchor = false;
  bool hasAnchorPosition = false;
  std::string_view context;
  std::string_view sourceBarName;
};

class PanelManager : public PopupGrabHost {
public:
  PanelManager();
  ~PanelManager() override;

  PanelManager(const PanelManager&) = delete;
  PanelManager& operator=(const PanelManager&) = delete;

  static PanelManager& instance();
  static PanelManager* current() noexcept;

  void initialize(CompositorPlatform& platform, ConfigService* config, RenderContext* renderContext);

  // Optional: invoked from shell UI (e.g. control center) to spawn the standalone settings toplevel.
  void setOpenSettingsWindowCallback(std::function<void(std::string)> callback);
  void setOpenWidgetSettingsCallback(std::function<void(std::string barName, std::string widgetName)> callback);
  // Returns false when the plugin is unknown, disabled, or exposes no settings.
  void setOpenPluginSettingsCallback(std::function<bool(std::string pluginId)> callback);
  void setCloseSettingsWindowCallback(std::function<void()> callback);
  void setToggleSettingsWindowCallback(std::function<void(std::string)> callback);
  void setCloseDesktopWidgetsEditorCallback(std::function<void()> callback);
  void openSettingsWindow(std::string context = "");
  // Closes any open panel, then opens the settings window at the plugin's settings.
  // False when the settings window is unavailable, or the plugin is unknown, disabled, or
  // exposes no settings.
  [[nodiscard]] bool openPluginSettings(const std::string& pluginId);
  void closeSettingsWindow();
  void toggleSettingsWindow(std::string context = "");
  void setAttachedPanelGeometryCallback(
      std::function<void(wl_output*, std::string_view, std::optional<AttachedPanelGeometry>)> callback
  );
  // Callback to query the bar surface rects on a given output, in output-local
  // coordinates. The click shield's input region excludes these rects so
  // clicks on bar widgets keep flowing to the bar while a panel is open.
  void setClickShieldExcludeRectsProvider(std::function<std::vector<InputRect>(wl_output*)> provider);
  // Callback returning every bar wl_surface. Used to seed the Hyprland focus
  // grab whitelist so bar widgets keep receiving clicks while a panel is open.
  void setFocusGrabBarSurfacesProvider(std::function<std::vector<wl_surface*>()> provider);
  void setPanelClosedCallback(std::function<void()> callback);
  void setPanelOpenedCallback(std::function<void()> callback);
  void setAttachedPanelAvailabilityCallback(std::function<bool(wl_output*, std::string_view)> callback);
  void setBarConfigProvider(std::function<std::optional<BarConfig>(wl_output*, std::string_view)> provider);
  void setAttachedPanelStateCallback(std::function<void(wl_output*, std::string_view, bool)> callback);
  void setAttachedPanelBarSettledCallback(std::function<bool(wl_output*, std::string_view)> callback);
  // Called when an auto-hide bar finishes revealing for an attached panel open.
  void onAttachedBarRevealSettled(wl_output* output, std::string_view barName);
  // Keeps an open attached panel in sync with a runtime bar-layer-set change.
  void onAttachedBarLayerChanged(wl_output* output, std::string_view barName, std::string_view layerPolicy);

  void registerPanel(const std::string& id, std::unique_ptr<Panel> content);
  // Drops a previously registered panel, closing it first if it is open. Used to
  // retire plugin-backed panels on a plugin enable/disable/reload.
  void unregisterPanel(const std::string& id);
  // Every currently registered panel id (regular and persistent), unsorted.
  std::vector<std::string> availablePanelIds() const;

  void openPanel(const std::string& panelId, PanelOpenRequest request = {});
  void closePanel(bool animateClose = true);
  // Call outside input dispatch to clear the displayed buffer before closing and running the action.
  void closePanelForCapture(std::function<void()> afterClose);
  void togglePanel(const std::string& panelId, PanelOpenRequest request);
  // Opens the panel on the request's context, like togglePanel, but never closes
  // it: an open panel just switches context. For prompts that must reach the user.
  void showPanel(const std::string& panelId, PanelOpenRequest request);
  // IPC-friendly overload: asks CompositorPlatform for preferred interactive output.
  void togglePanel(const std::string& panelId);

  bool onPointerEvent(const PointerEvent& event);
  bool onKeyboardEvent(const KeyboardEvent& event);
  void onKeyboardFocusLost(wl_surface* surface);

  bool isOpen() const noexcept;
  bool isOpenPanel(std::string_view panelId) const noexcept;
  bool isPanelTransitionActive() const noexcept;
  bool isAttachedOpen() const noexcept;
  // Output the active panel is on; null when none is open.
  wl_output* attachedPanelOutput() const noexcept;
  // Bar that opened the active panel; empty when none was recorded.
  std::string_view attachedSourceBarName() const noexcept;
  const std::string& activePanelId() const noexcept;
  Panel* activePanel() const noexcept { return m_activePanel; }
  // True when a panel is open and it reports the given context as active (e.g. control-center tab).
  bool isActivePanelContext(std::string_view context) const noexcept;
  std::optional<LayerPopupParentContext> popupParentContextForSurface(wl_surface* surface) const noexcept;
  std::optional<LayerPopupParentContext> fallbackPopupParentContext() const noexcept;
  std::optional<LayerPopupParentContext> popupParentContextForPanel(std::string_view panelId) const noexcept;

  RenderContext* renderContext() const noexcept { return m_renderContext; }
  WaylandConnection* wayland() const noexcept;

  // Applies the shell's effective popup shadow settings to a panel-owned
  // context menu before it opens.
  void configureContextMenuPopup(ContextMenuPopup& popup) const;
  void setActivePopup(ContextMenuPopup* popup);
  void clearActivePopup();

  void refresh();
  // Refresh a single panel by id, whichever host owns it. Used by content that
  // knows which panel it belongs to (e.g. a plugin panel's new UI tree).
  void refreshPanel(std::string_view panelId);
  // Close a panel by id, whichever host owns it.
  void closePanelById(std::string_view panelId);
  // Arms the next frame tick for a panel by id, whichever host owns it. Requests
  // a redraw: that queues a frame and flags the frame callback to run the panel's
  // onFrameTick, so a panel can sustain its own animation loop without knowing
  // which host it lives in.
  void requestAnimationFrameForPanel(std::string_view panelId);
  // Reacts to a ConfigService reload while a panel is open: re-pulls the host bar's
  // per-panel-relevant config (attached background opacity), styling, and compositor
  // blur region. No-op when no panel is open.
  void onConfigReloaded();
  void onIconThemeChanged();
  void focusArea(InputArea* area);
  InputDispatcher& inputDispatcher() noexcept { return m_inputDispatcher; }
  const InputDispatcher& inputDispatcher() const noexcept { return m_inputDispatcher; }
  void requestUpdateOnly();
  void requestLayout();
  // Requests a redraw on the active panel surface without re-running panel
  // update/layout. Used for reactive palette restyling.
  void requestRedraw();
  void requestFrameTick();
  void close();
  void beginAttachedPopup(wl_surface* surface);
  void endAttachedPopup(wl_surface* surface);

  // PopupGrabHost. PopupSurface enrolls itself with us while our focus_grab
  // is active so the compositor doesn't fire `cleared` when the user
  // interacts with a popup opened from inside the panel.
  void registerPopupSurface(wl_surface* surface) override;
  void unregisterPopupSurface(wl_surface* surface) override;

  void registerIpc(IpcService& ipc);

private:
  static PanelManager* s_instance;

  void buildScene(std::uint32_t width, std::uint32_t height);
  void prepareFrame(bool needsUpdate, bool needsLayout);
  void applyPendingPanelFocus();
  void destroyPanel();
  // Moves an open attached, open-near-click panel to a new anchor along its bar
  // instead of reopening it. Returns false when the panel can't slide there.
  bool slideAttachedPanel(const std::string& panelId, const PanelOpenRequest& request);
  void applyAttachedSlide(std::int32_t visual);
  static void handleCaptureCloseFrame(void* data, wl_callback* callback, std::uint32_t time);
  // Called before the panel surface commits so outside-click dismissal is ready
  // for its first frame. The panel rect is excluded separately because
  // same-layer stacking order is compositor-defined.
  void activateClickShield(LayerShellLayer layer);
  // Called AFTER the panel surface is mapped so the panel wl_surface is
  // available for the whitelist. No-op when focus-grab is unavailable.
  void activateFocusGrab();
  void applyKeyboardRelaxation(LayerShellKeyboard mode);
  void addFocusGrabWhitelistSurfaces(FocusGrab& grab, wl_surface* excludedSurface);
  bool isFocusGrabWhitelistSurface(wl_surface* surface) const;
  void deactivateOutsideClickHandlers();
  void applyAttachedReveal(float progress);
  void applyDetachedReveal(float progress);
  void startAttachedOpenAnimation();
  void publishAttachedPanelGeometry(float revealProgress);
  // Restyle the attached-panel decoration nodes (bg fill, drop shadow, contact shadow)
  // using the cached attached background opacity and bar position. Geometry/positions are not touched.
  // Safe to call any time after buildScene has run.
  void applyAttachedDecorationStyle();
  [[nodiscard]] float activeDetachedBackgroundOpacity() const noexcept;
  // Submit a wl_region matching the panel body after applying the current reveal clip.
  void applyPanelCompositorBlur(int bodyX, int bodyY, int bodyW, int bodyH, int clipX, int clipY, int clipW, int clipH);
  // Positions the background, shadows, and content node around the current card and sets
  // the content size the panel lays out at.
  void placePanelChrome();
  // Lays out the active panel; a content-fitted panel is then measured, its card animated
  // toward the fitted height, and its content laid out again at that height.
  void layoutActivePanel(Renderer& renderer);
  // Moves and resizes the visible card inside the fixed content-fit slot, along with the
  // input region, click-shield rect, attached-bar geometry, and blur. Returns false when
  // the height is unchanged.
  bool setCardHeight(std::uint32_t height);

  CompositorPlatform* m_platform = nullptr;
  ConfigService* m_config = nullptr;
  RenderContext* m_renderContext = nullptr;
  std::function<void(std::string)> m_openSettingsWindow;
  std::function<void(std::string, std::string)> m_openWidgetSettings;
  std::function<bool(std::string)> m_openPluginSettings;
  std::function<void()> m_closeSettingsWindow;
  std::function<void(std::string)> m_toggleSettingsWindow;
  std::function<void()> m_closeDesktopWidgetsEditor;
  std::function<void(wl_output*, std::string_view, std::optional<AttachedPanelGeometry>)>
      m_attachedPanelGeometryCallback;
  std::function<std::vector<InputRect>(wl_output*)> m_clickShieldExcludeRectsProvider;
  std::function<std::vector<wl_surface*>()> m_focusGrabBarSurfacesProvider;
  std::function<void()> m_panelClosedCallback;
  std::function<void()> m_panelOpenedCallback;
  std::function<bool(wl_output*, std::string_view)> m_attachedPanelAvailabilityCallback;
  std::function<std::optional<BarConfig>(wl_output*, std::string_view)> m_barConfigProvider;
  std::function<void(wl_output*, std::string_view, bool)> m_attachedPanelStateCallback;
  std::function<bool(wl_output*, std::string_view)> m_attachedPanelBarSettledCallback;
  PanelClickShield m_clickShield;
  PersistentPanelHost m_persistentHost;
  std::unique_ptr<FocusGrab> m_focusGrab;
  std::unordered_set<wl_surface*> m_focusGrabPopupSurfaces;

  std::unique_ptr<Surface> m_surface;
  LayerSurface* m_layerSurface = nullptr;
  LayerShellLayer m_panelLayer = LayerShellLayer::Top;
  // m_sceneRoot must be destroyed before m_animations — ~Node() calls cancelForOwner().
  // Also m_panels (which own their own Nodes parented under m_sceneRoot) must be destroyed
  // before m_animations for the same reason.
  AnimationManager m_animations;
  std::unique_ptr<Node> m_sceneRoot;
  Node* m_bgNode = nullptr;
  Node* m_contentNode = nullptr;
  Node* m_detachedRevealClipNode = nullptr;
  Node* m_detachedRevealContentNode = nullptr;
  Node* m_attachedRevealClipNode = nullptr;
  Node* m_attachedRevealContentNode = nullptr;
  Box* m_panelShadowNode = nullptr;
  Box* m_panelContactShadowNode = nullptr;
  InputDispatcher m_inputDispatcher;

  std::unordered_map<std::string, std::unique_ptr<Panel>> m_panels;
  // Active panel unregistered while its surface was initializing; destroyed once the open finishes.
  std::unique_ptr<Panel> m_retiredActivePanel;
  Panel* m_activePanel = nullptr;
  std::string m_activePanelId;
  std::string m_pendingOpenContext;

  wl_output* m_output = nullptr;
  wl_surface* m_wlSurface = nullptr;
  float m_contentWidth = 0.0F;
  float m_contentHeight = 0.0F;
  std::int32_t m_panelInsetX = 0;
  std::int32_t m_panelInsetY = 0;
  std::uint32_t m_panelVisualWidth = 0;
  std::uint32_t m_panelVisualHeight = 0;
  std::optional<InputRect> m_panelOutputInputRect;
  // Content-fitted panels (Panel::fitsContentHeight): the surface is sized once at open for
  // the panel's maximum height (the slot), and the visible card moves within it as the
  // content changes. The card keeps the slot edge the panel is anchored to: top-anchored
  // panels grow down, bottom-anchored ones up, centered ones both ways.
  enum class CardAlign : std::uint8_t { Start, Center, End };
  struct ContentFit {
    bool enabled = false;
    CardAlign align = CardAlign::Start;
    std::int32_t slotInsetY = 0;
    std::uint32_t slotHeight = 0;
    std::int32_t slotOutputY = 0;
    std::optional<AttachedPanelGeometry> attachedSlotGeometry;
    // Height the content asked for; the card animates toward it. 0 until first measured.
    std::uint32_t targetHeight = 0;
    AnimationManager::Id animation = 0;
  };
  ContentFit m_contentFit;
  // An attached panel placed near a click can follow a new anchor along the bar
  // (a bar menu whose dropdown follows the hovered title). Captured at open.
  struct AttachedSlide {
    bool enabled = false;
    bool vertical = false;   // the bar is vertical: the panel slides along Y
    std::int32_t minPos = 0; // visual start position range along the bar
    std::int32_t maxPos = 0;
    std::int32_t panelMain = 0;        // panel extent along the bar
    std::int32_t crossOutsetStart = 0; // surface origin = visual - crossOutsetStart
    std::int32_t visual = 0;           // current visual start position along the bar
    std::int32_t marginTop = 0;
    std::int32_t marginRight = 0;
    std::int32_t marginBottom = 0;
    std::int32_t marginLeft = 0;
    AnimationManager::Id animation = 0;
  };
  AttachedSlide m_attachedSlide;
  // Fill axes derive their visual size from the compositor-configured surface
  // size in buildScene; that math also needs the trailing shadow bleed.
  bool m_panelFillWidth = false;
  bool m_panelFillHeight = false;
  std::int32_t m_detachedBleedRight = 0;
  std::int32_t m_detachedBleedBottom = 0;
  float m_attachedBackgroundOpacity = 1.0F;
  float m_detachedBackgroundOpacity = 1.0F;
  bool m_attachedContactShadow = false;
  float m_attachedRevealProgress = 1.0F;
  float m_detachedRevealProgress = 1.0F;
  AttachedRevealDirection m_attachedRevealDirection = AttachedRevealDirection::Down;
  AttachedRevealDirection m_detachedRevealDirection = AttachedRevealDirection::Down;
  Timer m_keyboardRelaxTimer;
  Timer m_captureCloseTimer;
  wl_callback* m_captureCloseFrame = nullptr;
  std::function<void()> m_afterCaptureClose;
  std::string m_attachedBarPosition; // "top" / "bottom" / "left" / "right" while attached, empty otherwise
  std::string m_sourceBarName;       // name of the bar that opened the current panel
  std::optional<AttachedPanelGeometry> m_attachedPanelGeometry;
  bool m_pointerInside = false;
  bool m_inTransition = false;
  bool m_closing = false;
  bool m_attachedToBar = false;
  bool m_attachedOpenAnimationPending = false;
  std::size_t m_attachedPopupCount = 0;
  ContextMenuPopup* m_activePopup = nullptr;
  std::unique_ptr<SelectDropdownPopup> m_selectPopup;
  std::uint64_t m_destroyGeneration = 0; // invalidates stale deferred destroyPanel calls
};
