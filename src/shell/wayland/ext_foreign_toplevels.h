#pragma once

#include "shell/wayland/wayland_toplevels.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

struct ext_foreign_toplevel_handle_v1;
struct ext_foreign_toplevel_list_v1;
struct umbriel_toplevel_icon_manager_v1;
struct umbriel_toplevel_icon_v1;
struct wl_display;

// ext-foreign-toplevel-list enumerates all mapped toplevels on bind (unlike wlr foreign-toplevel on Hyprland).
class WaylandExtForeignToplevels {
public:
  using ChangeCallback = std::function<void()>;

  void bind(ext_foreign_toplevel_list_v1* list, wl_display* display);
  void bindIconManager(umbriel_toplevel_icon_manager_v1* manager);
  void setChangeCallback(ChangeCallback callback);
  void cleanup();

  bool isBound() const noexcept { return m_list != nullptr; }
  std::vector<std::string> allAppIds() const;
  std::vector<ToplevelInfo> windowsForApp(const std::string& idLower, const std::string& wmClassLower) const;
  std::vector<ToplevelInfo> windowsWithoutAppId() const;
  // Ready handle whose committed identifier matches; exact-identity backends (Niri, Umbriel) use their IPC window id.
  ext_foreign_toplevel_handle_v1* extHandleForIdentifier(std::string_view identifier) const;
  std::pair<std::string, std::shared_ptr<const ToplevelIconPixels>>
  iconForIdentifier(std::string_view identifier) const;

  template <typename Fn> void visitExtHandles(Fn&& fn) const {
    for (const auto& [handle, state] : m_handles) {
      if (handle != nullptr && state.ready) {
        fn(handle);
      }
    }
  }

  void onToplevelCreated(ext_foreign_toplevel_handle_v1* handle);
  void onListFinished();
  void onHandleClosed(ext_foreign_toplevel_handle_v1* handle);
  void onHandleDone(ext_foreign_toplevel_handle_v1* handle);
  void onHandleTitle(ext_foreign_toplevel_handle_v1* handle, const char* title);
  void onHandleAppId(ext_foreign_toplevel_handle_v1* handle, const char* appId);
  void onHandleIdentifier(ext_foreign_toplevel_handle_v1* handle, const char* identifier);
  void onIconName(umbriel_toplevel_icon_v1* icon, const char* name);
  void onIconBufferInfo(
      umbriel_toplevel_icon_v1* icon, std::uint32_t width, std::uint32_t height, std::uint32_t scale,
      std::uint32_t format
  );
  void onIconDone(umbriel_toplevel_icon_v1* icon);
  void onIconPixels(
      umbriel_toplevel_icon_v1* icon, int fd, std::uint32_t width, std::uint32_t height, std::uint32_t stride,
      std::uint32_t format
  );
  void onIconPixelsFailed(umbriel_toplevel_icon_v1* icon);
  void onIconClosed(umbriel_toplevel_icon_v1* icon);

private:
  struct ToplevelProperties {
    std::string title;
    std::string appId;
    std::string identifier;

    bool operator==(const ToplevelProperties&) const = default;
  };

  struct ToplevelState {
    ToplevelProperties pending;
    ToplevelProperties committed;
    std::uint64_t order = 0;
    bool ready = false;
    umbriel_toplevel_icon_v1* iconObserver = nullptr;
    std::string pendingIconName;
    std::uint32_t pendingIconWidth = 0;
    std::uint32_t pendingIconHeight = 0;
    std::string committedIconName;
    std::shared_ptr<const ToplevelIconPixels> iconPixels;
  };

  void attachIconObserver(ext_foreign_toplevel_handle_v1* handle, ToplevelState& state);
  void detachIconObserver(ToplevelState& state);
  void requestInitialSync();
  void removeHandle(ext_foreign_toplevel_handle_v1* handle);
  void notifyChanged();

  ext_foreign_toplevel_list_v1* m_list = nullptr;
  umbriel_toplevel_icon_manager_v1* m_iconManager = nullptr;
  wl_display* m_display = nullptr;
  std::unordered_map<ext_foreign_toplevel_handle_v1*, ToplevelState> m_handles;
  std::unordered_map<umbriel_toplevel_icon_v1*, ext_foreign_toplevel_handle_v1*> m_iconObservers;
  std::uint64_t m_nextOrder = 0;
  std::uint64_t m_nextIconSerial = 0;
  bool m_initialSyncDone = false;
  ChangeCallback m_changeCallback;
};

// Unique ext toplevel with an exact title match, skipping wlr-only entries. handle is
// nullptr when nothing matches, or when several match, matchCount says which.
struct ExtToplevelTitleMatch {
  ext_foreign_toplevel_handle_v1* handle = nullptr;
  std::size_t matchCount = 0;
};

ExtToplevelTitleMatch uniqueExtHandleForTitle(std::span<const ToplevelInfo> windows, std::string_view title);

// Converts little-endian DRM_FORMAT_ARGB8888 (premultiplied) or DRM_FORMAT_XRGB8888 rows into
// straight-alpha RGBA suitable for ImageProgram.
std::vector<std::uint8_t> convertToplevelIconPixelsToStraightRgba(
    std::span<const std::uint8_t> src, std::uint32_t width, std::uint32_t height, std::uint32_t stride,
    std::uint32_t format
);

// True when all four corner pixels of straight-alpha RGBA rows are fully opaque.
bool toplevelIconHasOpaqueCorners(std::span<const std::uint8_t> rgba, std::uint32_t width, std::uint32_t height);
