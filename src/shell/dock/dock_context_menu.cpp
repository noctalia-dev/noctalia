#include "shell/dock/dock_context_menu.h"

#include "compositors/compositor_detect.h"
#include "compositors/compositor_platform.h"
#include "config/config_service.h"
#include "core/deferred_call.h"
#include "core/log.h"
#include "core/ui_phase.h"
#include "i18n/i18n.h"
#include "render/render_context.h"
#include "render/render_target.h"
#include "render/scene/node.h"
#include "shell/dock/pinned_apps.h"
#include "shell/wayland/layer_shell.h"
#include "shell/wayland/wayland_toplevels.h"
#include "system/desktop_entry.h"
#include "ui/builders.h"
#include "ui/controls/context_menu.h"
#include "ui/popup_chrome.h"
#include "ui/style.h"
#include "util/string_utils.h"
#include "wayland/popup_surface.h"
#include "wayland/wayland_connection.h"
#include "xdg-shell-client-protocol.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>

namespace shell::dock {
  namespace {

    constexpr Logger kLog("dock");

    constexpr float kMenuWidth = 240.0F;
    constexpr std::int32_t kMenuCloseId = -1;
    constexpr std::int32_t kMenuCloseAllId = -2;
    constexpr std::int32_t kMenuSeparatorId = -3;
    constexpr std::int32_t kMenuPinToggleId = -4;
    constexpr std::int32_t kMenuWindowBaseId = -1000;

    constexpr std::int32_t kFolderOpenId = -1;
    constexpr std::size_t kFolderMaxEntries = 24;

    struct FolderEntry {
      std::filesystem::path path;
      bool directory = false;
      bool executable = false;
    };

    // Visible entries, directories first, then case-insensitive by name; at most kFolderMaxEntries.
    std::vector<FolderEntry> listFolder(const std::filesystem::path& folder, bool& truncated) {
      std::vector<FolderEntry> out;
      truncated = false;
      const auto options = std::filesystem::directory_options::skip_permission_denied;
      std::error_code ec;
      for (std::filesystem::directory_iterator it(folder, options, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.empty() || name.front() == '.') {
          continue;
        }
        std::error_code statEc;
        const bool directory = it->is_directory(statEc);
        const bool executable = !directory && ::access(it->path().c_str(), X_OK) == 0;
        out.push_back(FolderEntry{.path = it->path(), .directory = directory, .executable = executable});
      }
      std::ranges::sort(out, [](const FolderEntry& a, const FolderEntry& b) {
        if (a.directory != b.directory) {
          return a.directory;
        }
        return StringUtils::toLower(a.path.filename().string()) < StringUtils::toLower(b.path.filename().string());
      });
      if (out.size() > kFolderMaxEntries) {
        out.resize(kFolderMaxEntries);
        truncated = true;
      }
      return out;
    }

    std::string_view folderGlyph(const FolderEntry& entry) {
      if (entry.directory) {
        return "folder";
      }
      return entry.executable ? "app-window" : "file";
    }

    bool isWindowClosable(const ToplevelInfo& window) {
      if (window.handle != nullptr) {
        return true;
      }
      // Exact-identity ext toplevels (Hyprland/Niri via workspace-metadata backend) close
      // through `closeToplevelInfo` via the backend, without a wlr handle.
      if (window.exactIdentity && !window.identifier.empty()) {
        return true;
      }
      if (compositors::isKde()) {
        return !window.identifier.empty() || (!window.title.empty() && !window.appId.empty());
      }
      return false;
    }

    popup_chrome::Attachment popupAttachmentForDockPosition(bool isBottom, bool isTop, bool isRight) {
      if (isBottom) {
        return popup_chrome::Attachment{
            .horizontal = popup_chrome::HorizontalAttachment::Center,
            .vertical = popup_chrome::VerticalAttachment::Bottom
        };
      }
      if (isTop) {
        return popup_chrome::Attachment{
            .horizontal = popup_chrome::HorizontalAttachment::Center, .vertical = popup_chrome::VerticalAttachment::Top
        };
      }
      if (isRight) {
        return popup_chrome::Attachment{
            .horizontal = popup_chrome::HorizontalAttachment::Right,
            .vertical = popup_chrome::VerticalAttachment::Center
        };
      }
      return popup_chrome::Attachment{
          .horizontal = popup_chrome::HorizontalAttachment::Left, .vertical = popup_chrome::VerticalAttachment::Center
      };
    }

  } // namespace

  DockPopup::DockPopup() = default;
  DockPopup::~DockPopup() = default;

  bool routePopupEvent(DockPopup& popup, const PointerEvent& event) {
    const bool onPopup = (event.surface != nullptr && event.surface == popup.wlSurface);
    bool consumed = false;

    switch (event.type) {
    case PointerEvent::Type::Enter:
      if (onPopup) {
        popup.pointerInside = true;
        popup.inputDispatcher.pointerEnter(static_cast<float>(event.sx), static_cast<float>(event.sy), event.serial);
      }
      break;
    case PointerEvent::Type::Leave:
      if (onPopup) {
        popup.pointerInside = false;
        popup.inputDispatcher.pointerLeave();
      }
      break;
    case PointerEvent::Type::Motion:
      if (onPopup) {
        popup.pointerInside = true;
        popup.inputDispatcher.pointerMotion(static_cast<float>(event.sx), static_cast<float>(event.sy), 0);
        consumed = true;
      } else if (popup.pointerInside && event.surface != nullptr) {
        // Grab may omit Leave when the pointer moves to another noctalia surface.
        popup.pointerInside = false;
        popup.inputDispatcher.pointerLeave();
      }
      break;
    case PointerEvent::Type::Button:
      if (onPopup) {
        popup.pointerInside = true;
        // Keep hover state synced before click dispatch so stationary pointers can
        // still activate rows even if Enter/Motion ordering is flaky.
        popup.inputDispatcher.pointerMotion(static_cast<float>(event.sx), static_cast<float>(event.sy), event.serial);
        const bool pressed = event.pressed;
        popup.inputDispatcher.pointerButton(
            static_cast<float>(event.sx), static_cast<float>(event.sy), event.button, pressed, event.serial, event.time,
            event.touch
        );
        consumed = true;
      } else if (popup.pointerInside && event.surface != nullptr) {
        popup.pointerInside = false;
        popup.inputDispatcher.pointerLeave();
      }
      break;
    case PointerEvent::Type::Axis:
      break;
    }

    if (popup.surface != nullptr
        && popup.sceneRoot != nullptr
        && (popup.sceneRoot->paintDirty() || popup.sceneRoot->layoutDirty())) {
      if (popup.sceneRoot->layoutDirty()) {
        popup.surface->requestLayout();
      } else {
        popup.surface->requestRedraw();
      }
    }

    return consumed;
  }

  std::unique_ptr<DockPopup> createItemMenu(
      CompositorPlatform& platform, ConfigService& config, RenderContext& renderContext,
      zwlr_layer_surface_v1* parentLayerSurface, wl_output* output, const DockConfig& dockConfig,
      const DesktopEntry& entry, const std::vector<ToplevelInfo>& windows, const DockMenuCallbacks& callbacks
  ) {
    auto menu = std::make_unique<DockPopup>();

    // Collect running windows for activation/close actions.
    menu->windows = windows;

    // IDs 0..N-1 -> desktop actions; negative constants -> windows / close commands.
    std::vector<ContextMenuControlEntry> entries;
    entries.reserve(windows.size() * 2 + entry.actions.size() + 5);

    const bool isPinned = pinned_apps::containsEntry(dockConfig.pinned, entry);
    entries.push_back(
        ContextMenuControlEntry{
            .id = kMenuPinToggleId,
            .label = i18n::tr(isPinned ? "tray.menu.unpin" : "tray.menu.pin"),
            .enabled = callbacks.setEntryPinned != nullptr,
            .separator = false,
            .hasSubmenu = false,
        }
    );

    std::vector<ContextMenuControlEntry> bodyEntries;
    bodyEntries.reserve(windows.size() * 2 + entry.actions.size() + 4);

    for (std::size_t i = 0; i < menu->windows.size(); ++i) {
      auto& window = menu->windows[i];
      window.minimizeState = platform.windowMinimizeState(window);
      std::string title = window.title.empty() ? entry.name : window.title;
      if (window.minimizeState.has_value() && window.minimizeState->minimized) {
        title += " (" + i18n::tr("common.minimized") + ")";
      }
      bodyEntries.push_back(
          ContextMenuControlEntry{
              .id = kMenuWindowBaseId - static_cast<std::int32_t>(i) * 2,
              .label = title,
              .enabled = window.handle != nullptr
                  || !window.identifier.empty()
                  || (compositors::isKde() && (!window.title.empty() || !window.appId.empty())),
              .separator = false,
              .hasSubmenu = false,
          }
      );
      if (window.minimizeState.has_value()) {
        const auto& state = *window.minimizeState;
        bodyEntries.push_back(
            ContextMenuControlEntry{
                .id = kMenuWindowBaseId - static_cast<std::int32_t>(i) * 2 - 1,
                .label = i18n::tr(state.minimized ? "common.restore" : "common.minimize"),
                .enabled = callbacks.setWindowMinimized != nullptr && (state.minimized || state.minimizable),
                .indentLevel = 1,
            }
        );
      }
    }

    const bool hasWindowEntries = !windows.empty();
    const bool hasActionEntries = !entry.actions.empty();
    std::vector<std::size_t> closableWindowIndices;
    closableWindowIndices.reserve(menu->windows.size());
    for (std::size_t i = 0; i < menu->windows.size(); ++i) {
      if (isWindowClosable(menu->windows[i])) {
        closableWindowIndices.push_back(i);
      }
    }
    const std::size_t closableCount = closableWindowIndices.size();
    const bool hasCloseEntries = closableCount > 0;
    if (hasWindowEntries && (hasActionEntries || hasCloseEntries)) {
      bodyEntries.push_back(
          ContextMenuControlEntry{
              .id = kMenuSeparatorId, .label = {}, .enabled = false, .separator = true, .hasSubmenu = false
          }
      );
    }

    for (std::int32_t i = 0; i < static_cast<std::int32_t>(entry.actions.size()); ++i) {
      bodyEntries.push_back(
          ContextMenuControlEntry{
              .id = i,
              .label = entry.actions[static_cast<std::size_t>(i)].name,
              .enabled = true,
              .separator = false,
              .hasSubmenu = false,
          }
      );
    }

    if (closableCount > 0) {
      if (hasActionEntries) {
        bodyEntries.push_back(
            ContextMenuControlEntry{
                .id = kMenuSeparatorId, .label = {}, .enabled = false, .separator = true, .hasSubmenu = false
            }
        );
      }
      if (closableCount == 1) {
        bodyEntries.push_back(
            ContextMenuControlEntry{
                .id = kMenuCloseId,
                .label = i18n::tr("dock.actions.close"),
                .enabled = true,
                .separator = false,
                .hasSubmenu = false
            }
        );
      } else {
        bodyEntries.push_back(
            ContextMenuControlEntry{
                .id = kMenuCloseAllId,
                .label = i18n::tr("dock.actions.close-all"),
                .enabled = true,
                .separator = false,
                .hasSubmenu = false
            }
        );
      }
    }

    if (!bodyEntries.empty()) {
      entries.push_back(
          ContextMenuControlEntry{
              .id = kMenuSeparatorId, .label = {}, .enabled = false, .separator = true, .hasSubmenu = false
          }
      );
      entries.insert(entries.end(), bodyEntries.begin(), bodyEntries.end());
    }

    if (entries.empty()) {
      return nullptr;
    }

    // Compute popup geometry; width grows past the base width to fit long window titles.
    const float menuHeight = ContextMenuControl::preferredHeight(entries, entries.size());
    float measureScale = 1.0F;
    if (const WaylandOutput* menuOutput = platform.wayland().findOutputByWl(output); menuOutput != nullptr) {
      measureScale = menuOutput->configuredScale();
    }
    ScaledRenderer measureRenderer(renderContext, measureScale);
    const float menuWidth =
        std::clamp(ContextMenuControl::preferredWidth(measureRenderer, entries), kMenuWidth, Style::menuAutoMaxWidth);

    // Determine anchor / gravity + gap based on dock position.
    const DockEdge edge = dockConfig.position;
    const bool isBottom = edge == DockEdge::Bottom;
    const bool isTop = edge == DockEdge::Top;
    const bool isRight = edge == DockEdge::Right;

    std::uint32_t anchor = XDG_POSITIONER_ANCHOR_NONE;
    std::uint32_t gravity = XDG_POSITIONER_GRAVITY_NONE;
    std::int32_t offsetX = 0;
    std::int32_t offsetY = 0;
    // Clearance past the icon/tooltip; chrome Bottom attachment folds bleed into offset.
    const std::int32_t kGap = std::max(2, static_cast<std::int32_t>(Style::spaceLg + Style::spaceMd));

    if (isBottom) {
      anchor = XDG_POSITIONER_ANCHOR_TOP;
      gravity = XDG_POSITIONER_GRAVITY_TOP;
      offsetY = -kGap;
    } else if (isTop) {
      anchor = XDG_POSITIONER_ANCHOR_BOTTOM;
      gravity = XDG_POSITIONER_GRAVITY_BOTTOM;
      offsetY = kGap;
    } else if (isRight) {
      anchor = XDG_POSITIONER_ANCHOR_LEFT;
      gravity = XDG_POSITIONER_GRAVITY_LEFT;
      offsetX = -kGap;
    } else { // left
      anchor = XDG_POSITIONER_ANCHOR_RIGHT;
      gravity = XDG_POSITIONER_GRAVITY_RIGHT;
      offsetX = kGap;
    }

    const auto ptrX = static_cast<std::int32_t>(platform.lastPointerX());
    const auto ptrY = static_cast<std::int32_t>(platform.lastPointerY());
    const std::int32_t halfCell = std::max(1, dockConfig.iconSize / 2);

    // Pointer-centred cell (tray-style); panel-face anchors miss hover-zoom padding.
    const std::int32_t aX = ptrX - halfCell;
    const std::int32_t aY = ptrY - halfCell;
    const std::int32_t aW = halfCell * 2;
    const std::int32_t aH = halfCell * 2;

    const auto menuChrome = popup_chrome::computeGeometry(
        menuWidth, menuHeight, config.config().shell.shadow, Style::popupShadowsEnabled()
    );
    PopupSurfaceConfig popupCfg{
        .anchorX = aX,
        .anchorY = aY,
        .anchorWidth = std::max(1, aW),
        .anchorHeight = std::max(1, aH),
        .width = menuChrome.surfaceWidth,
        .height = menuChrome.surfaceHeight,
        .anchor = anchor,
        .gravity = gravity,
        .constraintAdjustment = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X
            | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y
            | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X
            | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y,
        .offsetX = offsetX,
        .offsetY = offsetY,
        .serial = platform.lastInputSerial(),
        .grab = true,
    };
    popup_chrome::applyToConfig(popupCfg, menuChrome, popupAttachmentForDockPosition(isBottom, isTop, isRight));

    menu->surface = std::make_unique<PopupSurface>(platform.wayland());
    menu->surface->setRenderContext(&renderContext);
    menu->chrome = menuChrome;

    auto* menuPtr = menu.get();

    // Capture actions by value; the entry may be rebuilt before the callback fires.
    auto entryActions = entry.actions;

    menu->surface->setConfigureCallback([menuPtr](std::uint32_t /*w*/, std::uint32_t /*h*/) {
      menuPtr->surface->requestLayout();
    });
    menu->surface->setPrepareFrameCallback([&platform, &config, &renderContext, menuPtr, entries, entryActions,
                                            callbacks, isPinned,
                                            closableWindowIndices](bool /*needsUpdate*/, bool needsLayout) {
      if (menuPtr->surface == nullptr) {
        return;
      }

      const auto width = menuPtr->surface->width();
      const auto height = menuPtr->surface->height();
      if (width == 0 || height == 0) {
        return;
      }

      renderContext.makeCurrent(menuPtr->surface->renderTarget());

      const bool needsSceneBuild = menuPtr->sceneRoot == nullptr
          || static_cast<std::uint32_t>(std::round(menuPtr->sceneRoot->width())) != width
          || static_cast<std::uint32_t>(std::round(menuPtr->sceneRoot->height())) != height;
      if (!needsSceneBuild && !needsLayout) {
        return;
      }

      UiPhaseScope layoutPhase(UiPhase::Layout);

      const auto fw = static_cast<float>(width);
      const auto fh = static_cast<float>(height);

      menuPtr->sceneRoot = ui::node({});
      menuPtr->sceneRoot->setSize(fw, fh);
      if (Style::popupShadowsEnabled()) {
        popup_chrome::addShadow(
            *menuPtr->sceneRoot, menuPtr->chrome, config.config().shell.shadow, Style::scaledRadiusLg()
        );
      }
      popup_chrome::addCardBackground(*menuPtr->sceneRoot, menuPtr->chrome, 1.0F);

      auto ctrl = std::make_unique<ContextMenuControl>();
      ctrl->setMenuWidth(menuPtr->chrome.contentWidth);
      ctrl->setMaxVisible(entries.size());
      ctrl->setEntries(entries);
      ctrl->setRedrawCallback([menuPtr] {
        if (menuPtr->surface) {
          menuPtr->surface->requestRedraw();
        }
      });
      ctrl->setOnActivate([menuPtr, entryActions, callbacks, isPinned,
                           closableWindowIndices](const ContextMenuControlEntry& e) {
        const std::int32_t id = e.id;
        auto menuWindows = menuPtr->windows;
        DeferredCall::callLater([id, entryActions, callbacks, isPinned, menuWindows = std::move(menuWindows),
                                 closableWindowIndices] mutable {
          if (id == kMenuPinToggleId) {
            if (callbacks.setEntryPinned) {
              callbacks.setEntryPinned(!isPinned);
            }
          } else if (id <= kMenuWindowBaseId) {
            const auto actionIndex = static_cast<std::size_t>(kMenuWindowBaseId - id);
            const auto idx = actionIndex / 2;
            if (idx < menuWindows.size()) {
              if (actionIndex % 2 == 0 && callbacks.activateWindow) {
                callbacks.activateWindow(idx);
              } else if (
                  actionIndex % 2 != 0 && menuWindows[idx].minimizeState.has_value() && callbacks.setWindowMinimized
              ) {
                callbacks.setWindowMinimized(idx, !menuWindows[idx].minimizeState->minimized);
              }
            }
          } else if (id >= 0) {
            const auto idx = static_cast<std::size_t>(id);
            if (idx < entryActions.size() && callbacks.launchAction) {
              callbacks.launchAction(entryActions[idx]);
            }
          } else if (id == kMenuCloseId && !closableWindowIndices.empty()) {
            if (callbacks.closeWindow) {
              callbacks.closeWindow(closableWindowIndices[0]);
            }
          } else if (id == kMenuCloseAllId) {
            if (callbacks.closeWindow) {
              for (std::size_t windowIndex : closableWindowIndices) {
                if (windowIndex < menuWindows.size()) {
                  callbacks.closeWindow(windowIndex);
                }
              }
            }
          }
          if (callbacks.closeMenu) {
            callbacks.closeMenu();
          }
        });
      });
      ctrl->setPosition(menuPtr->chrome.contentX(), menuPtr->chrome.contentY());
      ctrl->setSize(menuPtr->chrome.contentWidth, menuPtr->chrome.contentHeight);
      ctrl->layout(menuPtr->surface->renderTarget().renderer());

      menuPtr->sceneRoot->addChild(std::move(ctrl));
      menuPtr->inputDispatcher.setSceneRoot(menuPtr->sceneRoot.get());
      menuPtr->inputDispatcher.setCursorShapeCallback([&platform](std::uint32_t serial, std::uint32_t shape) {
        platform.setCursorShape(serial, shape);
      });
      menuPtr->surface->setSceneRoot(menuPtr->sceneRoot.get());
    });

    menu->surface->setDismissedCallback([callbacks] {
      DeferredCall::callLater([callbacks] {
        if (callbacks.closeMenu) {
          callbacks.closeMenu();
        }
      });
    });

    if (parentLayerSurface == nullptr
        || !menu->surface->initialize(LayerShell::popupAttach(parentLayerSurface), output, popupCfg)) {
      kLog.warn("dock: failed to create item-menu popup");
      return nullptr;
    }

    popup_chrome::setContentInputRegion(*menu->surface, menu->chrome);
    menu->wlSurface = menu->surface->wlSurface();
    return menu;
  }

  std::unique_ptr<DockPopup> createFolderMenu(
      CompositorPlatform& platform, ConfigService& config, RenderContext& renderContext,
      zwlr_layer_surface_v1* parentLayerSurface, wl_output* output, const DockConfig& dockConfig,
      const std::filesystem::path& folder, const FolderMenuCallbacks& callbacks
  ) {
    auto menu = std::make_unique<DockPopup>();

    bool truncated = false;
    const auto listing = listFolder(folder, truncated);

    // IDs 0..N-1 index `listing`; kFolderOpenId opens the folder itself.
    std::vector<ContextMenuControlEntry> entries;
    entries.reserve(listing.size() + 2);
    if (listing.empty()) {
      entries.push_back(
          ContextMenuControlEntry{.id = kMenuSeparatorId, .label = i18n::tr("dock.folder.empty"), .enabled = false}
      );
    }
    for (std::size_t i = 0; i < listing.size(); ++i) {
      entries.push_back(
          ContextMenuControlEntry{
              .id = static_cast<std::int32_t>(i),
              .label = listing[i].path.filename().string(),
              .glyph = std::string(folderGlyph(listing[i])),
          }
      );
    }
    if (truncated || listing.empty()) {
      if (!listing.empty()) {
        entries.push_back(ContextMenuControlEntry{.id = kMenuSeparatorId, .separator = true});
      }
      entries.push_back(ContextMenuControlEntry{.id = kFolderOpenId, .label = i18n::tr("dock.folder.open")});
    }

    const float menuHeight = ContextMenuControl::preferredHeight(entries, entries.size());
    float measureScale = 1.0F;
    if (const WaylandOutput* menuOutput = platform.wayland().findOutputByWl(output); menuOutput != nullptr) {
      measureScale = menuOutput->configuredScale();
    }
    ScaledRenderer measureRenderer(renderContext, measureScale);
    const float menuWidth =
        std::clamp(ContextMenuControl::preferredWidth(measureRenderer, entries), kMenuWidth, Style::menuAutoMaxWidth);

    const DockEdge edge = dockConfig.position;
    const bool isBottom = edge == DockEdge::Bottom;
    const bool isTop = edge == DockEdge::Top;
    const bool isRight = edge == DockEdge::Right;

    std::uint32_t anchor = XDG_POSITIONER_ANCHOR_RIGHT;
    std::uint32_t gravity = XDG_POSITIONER_GRAVITY_RIGHT;
    std::int32_t offsetX = 0;
    std::int32_t offsetY = 0;
    const std::int32_t kGap = std::max(2, static_cast<std::int32_t>(Style::spaceLg + Style::spaceMd));
    if (isBottom) {
      anchor = XDG_POSITIONER_ANCHOR_TOP;
      gravity = XDG_POSITIONER_GRAVITY_TOP;
      offsetY = -kGap;
    } else if (isTop) {
      anchor = XDG_POSITIONER_ANCHOR_BOTTOM;
      gravity = XDG_POSITIONER_GRAVITY_BOTTOM;
      offsetY = kGap;
    } else if (isRight) {
      anchor = XDG_POSITIONER_ANCHOR_LEFT;
      gravity = XDG_POSITIONER_GRAVITY_LEFT;
      offsetX = -kGap;
    } else {
      offsetX = kGap;
    }

    const auto ptrX = static_cast<std::int32_t>(platform.lastPointerX());
    const auto ptrY = static_cast<std::int32_t>(platform.lastPointerY());
    const std::int32_t halfCell = std::max(1, dockConfig.iconSize / 2);

    const auto menuChrome = popup_chrome::computeGeometry(
        menuWidth, menuHeight, config.config().shell.shadow, Style::popupShadowsEnabled()
    );
    PopupSurfaceConfig popupCfg{
        .anchorX = ptrX - halfCell,
        .anchorY = ptrY - halfCell,
        .anchorWidth = halfCell * 2,
        .anchorHeight = halfCell * 2,
        .width = menuChrome.surfaceWidth,
        .height = menuChrome.surfaceHeight,
        .anchor = anchor,
        .gravity = gravity,
        .constraintAdjustment = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X
            | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y
            | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X
            | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y,
        .offsetX = offsetX,
        .offsetY = offsetY,
        .serial = platform.lastInputSerial(),
        .grab = false,
    };
    popup_chrome::applyToConfig(popupCfg, menuChrome, popupAttachmentForDockPosition(isBottom, isTop, isRight));

    menu->surface = std::make_unique<PopupSurface>(platform.wayland());
    menu->surface->setRenderContext(&renderContext);
    menu->chrome = menuChrome;

    auto* menuPtr = menu.get();
    std::vector<std::filesystem::path> paths;
    paths.reserve(listing.size());
    for (const auto& item : listing) {
      paths.push_back(item.path);
    }

    menu->surface->setConfigureCallback([menuPtr](std::uint32_t /*w*/, std::uint32_t /*h*/) {
      menuPtr->surface->requestLayout();
    });
    menu->surface->setPrepareFrameCallback([&config, &renderContext, menuPtr, entries, callbacks, paths,
                                            folder](bool /*needsUpdate*/, bool needsLayout) {
      if (menuPtr->surface == nullptr) {
        return;
      }
      const auto width = menuPtr->surface->width();
      const auto height = menuPtr->surface->height();
      if (width == 0 || height == 0) {
        return;
      }

      renderContext.makeCurrent(menuPtr->surface->renderTarget());

      const bool needsSceneBuild = menuPtr->sceneRoot == nullptr
          || static_cast<std::uint32_t>(std::round(menuPtr->sceneRoot->width())) != width
          || static_cast<std::uint32_t>(std::round(menuPtr->sceneRoot->height())) != height;
      if (!needsSceneBuild && !needsLayout) {
        return;
      }

      UiPhaseScope layoutPhase(UiPhase::Layout);

      menuPtr->sceneRoot = ui::node({});
      menuPtr->sceneRoot->setSize(static_cast<float>(width), static_cast<float>(height));
      if (Style::popupShadowsEnabled()) {
        popup_chrome::addShadow(
            *menuPtr->sceneRoot, menuPtr->chrome, config.config().shell.shadow, Style::scaledRadiusLg()
        );
      }
      popup_chrome::addCardBackground(*menuPtr->sceneRoot, menuPtr->chrome, 1.0F);

      auto ctrl = std::make_unique<ContextMenuControl>();
      ctrl->setMenuWidth(menuPtr->chrome.contentWidth);
      ctrl->setMaxVisible(entries.size());
      ctrl->setEntries(entries);
      ctrl->setRedrawCallback([menuPtr] {
        if (menuPtr->surface) {
          menuPtr->surface->requestRedraw();
        }
      });
      ctrl->setOnActivate([callbacks, paths, folder](const ContextMenuControlEntry& e) {
        const std::int32_t id = e.id;
        DeferredCall::callLater([callbacks, paths, folder, id] {
          if (id == kFolderOpenId) {
            if (callbacks.openPath) {
              callbacks.openPath(folder);
            }
          } else if (id >= 0 && static_cast<std::size_t>(id) < paths.size() && callbacks.openPath) {
            callbacks.openPath(paths[static_cast<std::size_t>(id)]);
          }
          if (callbacks.closeMenu) {
            callbacks.closeMenu();
          }
        });
      });
      ctrl->setPosition(menuPtr->chrome.contentX(), menuPtr->chrome.contentY());
      ctrl->setSize(menuPtr->chrome.contentWidth, menuPtr->chrome.contentHeight);
      ctrl->layout(menuPtr->surface->renderTarget().renderer());

      menuPtr->sceneRoot->addChild(std::move(ctrl));
      menuPtr->inputDispatcher.setSceneRoot(menuPtr->sceneRoot.get());
      menuPtr->surface->setSceneRoot(menuPtr->sceneRoot.get());
    });

    menu->surface->setDismissedCallback([callbacks] {
      DeferredCall::callLater([callbacks] {
        if (callbacks.closeMenu) {
          callbacks.closeMenu();
        }
      });
    });

    if (parentLayerSurface == nullptr
        || !menu->surface->initialize(LayerShell::popupAttach(parentLayerSurface), output, popupCfg)) {
      kLog.warn("dock: failed to create folder popup");
      return nullptr;
    }

    popup_chrome::setContentInputRegion(*menu->surface, menu->chrome);
    menu->wlSurface = menu->surface->wlSurface();
    return menu;
  }

} // namespace shell::dock
