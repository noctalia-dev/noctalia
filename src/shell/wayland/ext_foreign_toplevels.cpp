#include "shell/wayland/ext_foreign_toplevels.h"

#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#include "system/app_identity.h"
#include "umbriel-toplevel-icon-v1-client-protocol.h"
#include "util/string_utils.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <sys/mman.h>
#include <unistd.h>

namespace {

  void listToplevel(void* data, ext_foreign_toplevel_list_v1* /*list*/, ext_foreign_toplevel_handle_v1* handle) {
    static_cast<WaylandExtForeignToplevels*>(data)->onToplevelCreated(handle);
  }

  void listFinished(void* data, ext_foreign_toplevel_list_v1* /*list*/) {
    static_cast<WaylandExtForeignToplevels*>(data)->onListFinished();
  }

  const ext_foreign_toplevel_list_v1_listener kListListener = {
      .toplevel = listToplevel,
      .finished = listFinished,
  };

  void handleClosed(void* data, ext_foreign_toplevel_handle_v1* handle) {
    static_cast<WaylandExtForeignToplevels*>(data)->onHandleClosed(handle);
  }

  void handleDone(void* data, ext_foreign_toplevel_handle_v1* handle) {
    static_cast<WaylandExtForeignToplevels*>(data)->onHandleDone(handle);
  }

  void handleTitle(void* data, ext_foreign_toplevel_handle_v1* handle, const char* title) {
    static_cast<WaylandExtForeignToplevels*>(data)->onHandleTitle(handle, title);
  }

  void handleAppId(void* data, ext_foreign_toplevel_handle_v1* handle, const char* appId) {
    static_cast<WaylandExtForeignToplevels*>(data)->onHandleAppId(handle, appId);
  }

  void handleIdentifier(void* data, ext_foreign_toplevel_handle_v1* handle, const char* identifier) {
    static_cast<WaylandExtForeignToplevels*>(data)->onHandleIdentifier(handle, identifier);
  }

  const ext_foreign_toplevel_handle_v1_listener kHandleListener = {
      .closed = handleClosed,
      .done = handleDone,
      .title = handleTitle,
      .app_id = handleAppId,
      .identifier = handleIdentifier,
  };

  // DRM_FORMAT_ARGB8888 ('AR24') and DRM_FORMAT_XRGB8888 ('XR24') in little-endian fourcc form.
  constexpr std::uint32_t kDrmFormatArgb8888 = 0x34325241U;
  constexpr std::uint32_t kDrmFormatXrgb8888 = 0x34325258U;

  void iconNameEvent(void* data, umbriel_toplevel_icon_v1* icon, const char* name) {
    static_cast<WaylandExtForeignToplevels*>(data)->onIconName(icon, name);
  }

  void iconBufferInfoEvent(
      void* data, umbriel_toplevel_icon_v1* icon, std::uint32_t width, std::uint32_t height, std::uint32_t scale,
      std::uint32_t format
  ) {
    static_cast<WaylandExtForeignToplevels*>(data)->onIconBufferInfo(icon, width, height, scale, format);
  }

  void iconDoneEvent(void* data, umbriel_toplevel_icon_v1* icon) {
    static_cast<WaylandExtForeignToplevels*>(data)->onIconDone(icon);
  }

  void iconPixelsEvent(
      void* data, umbriel_toplevel_icon_v1* icon, int fd, std::uint32_t width, std::uint32_t height,
      std::uint32_t stride, std::uint32_t format
  ) {
    static_cast<WaylandExtForeignToplevels*>(data)->onIconPixels(icon, fd, width, height, stride, format);
  }

  void iconPixelsFailedEvent(void* data, umbriel_toplevel_icon_v1* icon) {
    static_cast<WaylandExtForeignToplevels*>(data)->onIconPixelsFailed(icon);
  }

  void iconClosedEvent(void* data, umbriel_toplevel_icon_v1* icon) {
    static_cast<WaylandExtForeignToplevels*>(data)->onIconClosed(icon);
  }

  const umbriel_toplevel_icon_v1_listener kIconListener = {
      .name = iconNameEvent,
      .buffer_info = iconBufferInfoEvent,
      .done = iconDoneEvent,
      .pixels = iconPixelsEvent,
      .pixels_failed = iconPixelsFailedEvent,
      .closed = iconClosedEvent,
  };

  std::string effectiveAppId(const std::string& appId, const std::string& /*title*/) { return appId; }

} // namespace

void WaylandExtForeignToplevels::bind(ext_foreign_toplevel_list_v1* list, wl_display* display) {
  m_list = list;
  m_display = display;
  ext_foreign_toplevel_list_v1_add_listener(m_list, &kListListener, this);
  requestInitialSync();
}

void WaylandExtForeignToplevels::bindIconManager(umbriel_toplevel_icon_manager_v1* manager) {
  if (m_iconManager != nullptr) {
    umbriel_toplevel_icon_manager_v1_destroy(m_iconManager);
  }
  m_iconManager = manager;
  if (m_iconManager == nullptr) {
    return;
  }
  for (auto& [handle, state] : m_handles) {
    attachIconObserver(handle, state);
  }
}

void WaylandExtForeignToplevels::setChangeCallback(ChangeCallback callback) { m_changeCallback = std::move(callback); }

void WaylandExtForeignToplevels::cleanup() {
  for (auto& [handle, state] : m_handles) {
    detachIconObserver(state);
    if (handle != nullptr) {
      ext_foreign_toplevel_handle_v1_destroy(handle);
    }
  }
  m_handles.clear();
  m_iconObservers.clear();

  if (m_iconManager != nullptr) {
    umbriel_toplevel_icon_manager_v1_destroy(m_iconManager);
    m_iconManager = nullptr;
  }
  if (m_list != nullptr) {
    ext_foreign_toplevel_list_v1_destroy(m_list);
    m_list = nullptr;
  }
  m_display = nullptr;
  m_initialSyncDone = false;
}

void WaylandExtForeignToplevels::requestInitialSync() {
  if (m_display == nullptr || m_initialSyncDone) {
    return;
  }
  wl_display_roundtrip(m_display);
  m_initialSyncDone = true;
  notifyChanged();
}

std::vector<std::string> WaylandExtForeignToplevels::allAppIds() const {
  std::vector<const ToplevelState*> ordered;
  ordered.reserve(m_handles.size());
  for (const auto& [_, state] : m_handles) {
    if (!state.ready) {
      continue;
    }
    const auto appId = effectiveAppId(state.committed.appId, state.committed.title);
    if (!appId.empty()) {
      ordered.push_back(&state);
    }
  }
  std::ranges::sort(ordered, [](const ToplevelState* lhs, const ToplevelState* rhs) {
    return lhs->order < rhs->order;
  });

  std::vector<std::string> ids;
  ids.reserve(ordered.size());
  for (const auto* state : ordered) {
    ids.push_back(effectiveAppId(state->committed.appId, state->committed.title));
  }
  return ids;
}

std::vector<ToplevelInfo>
WaylandExtForeignToplevels::windowsForApp(const std::string& idLower, const std::string& wmClassLower) const {
  struct MatchedWindow {
    std::uint64_t order = 0;
    ToplevelInfo info;
  };

  std::vector<MatchedWindow> matched;
  for (const auto& [handle, state] : m_handles) {
    if (!state.ready) {
      continue;
    }
    const auto appId = effectiveAppId(state.committed.appId, state.committed.title);
    if (appId.empty()) {
      continue;
    }
    std::string appLower = appId;
    for (auto& c : appLower) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (!app_identity::matchesLower(appLower, idLower, wmClassLower, {})) {
      continue;
    }
    matched.push_back(
        MatchedWindow{
            .order = state.order,
            .info = ToplevelInfo{
                .title = state.committed.title,
                .appId = appId,
                .identifier = state.committed.identifier,
                .order = state.order,
                .handle = nullptr,
                .extHandle = handle,
                .iconName = state.committedIconName,
                .iconPixels = state.iconPixels,
            },
        }
    );
  }
  std::ranges::sort(matched, {}, &MatchedWindow::order);

  std::vector<ToplevelInfo> out;
  out.reserve(matched.size());
  for (auto& window : matched) {
    out.push_back(std::move(window.info));
  }
  return out;
}

std::vector<ToplevelInfo> WaylandExtForeignToplevels::windowsWithoutAppId() const {
  struct OrphanWindow {
    std::uint64_t order = 0;
    ToplevelInfo info;
  };

  std::vector<OrphanWindow> orphans;
  for (const auto& [handle, state] : m_handles) {
    if (!state.ready) {
      continue;
    }
    const auto appId = effectiveAppId(state.committed.appId, state.committed.title);
    if (!appId.empty()) {
      continue;
    }
    orphans.push_back(
        OrphanWindow{
            .order = state.order,
            .info = ToplevelInfo{
                .title = state.committed.title,
                .appId = {},
                .identifier = state.committed.identifier,
                .order = state.order,
                .handle = nullptr,
                .extHandle = handle,
                .iconName = state.committedIconName,
                .iconPixels = state.iconPixels,
            },
        }
    );
  }
  std::ranges::sort(orphans, {}, &OrphanWindow::order);

  std::vector<ToplevelInfo> out;
  out.reserve(orphans.size());
  for (auto& window : orphans) {
    out.push_back(std::move(window.info));
  }
  return out;
}

ext_foreign_toplevel_handle_v1* WaylandExtForeignToplevels::extHandleForIdentifier(std::string_view identifier) const {
  if (identifier.empty()) {
    return nullptr;
  }
  for (const auto& [handle, state] : m_handles) {
    if (handle != nullptr && state.ready && state.committed.identifier == identifier) {
      return handle;
    }
  }
  return nullptr;
}

std::pair<std::string, std::shared_ptr<const ToplevelIconPixels>>
WaylandExtForeignToplevels::iconForIdentifier(std::string_view identifier) const {
  if (identifier.empty()) {
    return {};
  }
  for (const auto& [handle, state] : m_handles) {
    if (handle != nullptr && state.ready && state.committed.identifier == identifier) {
      return {state.committedIconName, state.iconPixels};
    }
  }
  return {};
}

ExtToplevelTitleMatch
uniqueExtHandleForTitle(const std::span<const ToplevelInfo> windows, const std::string_view title) {
  ExtToplevelTitleMatch match;
  for (const auto& window : windows) {
    if (window.extHandle == nullptr || (!title.empty() && window.title != title)) {
      continue;
    }
    if (match.matchCount == 0) {
      match.handle = window.extHandle;
    }
    ++match.matchCount;
  }
  if (match.matchCount > 1) {
    match.handle = nullptr;
  }
  return match;
}

void WaylandExtForeignToplevels::onToplevelCreated(ext_foreign_toplevel_handle_v1* handle) {
  if (handle == nullptr) {
    return;
  }
  auto [it, inserted] = m_handles.try_emplace(handle, ToplevelState{});
  if (inserted) {
    it->second.order = m_nextOrder++;
  }
  ext_foreign_toplevel_handle_v1_add_listener(handle, &kHandleListener, this);
  attachIconObserver(handle, it->second);
}

void WaylandExtForeignToplevels::onListFinished() {
  if (m_list != nullptr) {
    ext_foreign_toplevel_list_v1_destroy(m_list);
    m_list = nullptr;
  }
}

void WaylandExtForeignToplevels::onHandleClosed(ext_foreign_toplevel_handle_v1* handle) {
  if (handle != nullptr) {
    ext_foreign_toplevel_handle_v1_destroy(handle);
    removeHandle(handle);
  }
}

void WaylandExtForeignToplevels::onHandleDone(ext_foreign_toplevel_handle_v1* handle) {
  const auto it = m_handles.find(handle);
  if (it == m_handles.end()) {
    return;
  }
  const bool changed = !it->second.ready || it->second.committed != it->second.pending;
  it->second.committed = it->second.pending;
  it->second.ready = true;
  if (changed) {
    notifyChanged();
  }
}

void WaylandExtForeignToplevels::onHandleTitle(ext_foreign_toplevel_handle_v1* handle, const char* title) {
  const auto it = m_handles.find(handle);
  if (it == m_handles.end()) {
    return;
  }
  it->second.pending.title = StringUtils::windowTitleSingleLine(title != nullptr ? title : "");
}

void WaylandExtForeignToplevels::onHandleAppId(ext_foreign_toplevel_handle_v1* handle, const char* appId) {
  const auto it = m_handles.find(handle);
  if (it == m_handles.end()) {
    return;
  }
  it->second.pending.appId = appId != nullptr ? appId : "";
}

void WaylandExtForeignToplevels::onHandleIdentifier(ext_foreign_toplevel_handle_v1* handle, const char* identifier) {
  const auto it = m_handles.find(handle);
  if (it == m_handles.end()) {
    return;
  }
  it->second.pending.identifier = identifier != nullptr ? identifier : "";
}

void WaylandExtForeignToplevels::attachIconObserver(ext_foreign_toplevel_handle_v1* handle, ToplevelState& state) {
  if (m_iconManager == nullptr || handle == nullptr || state.iconObserver != nullptr) {
    return;
  }
  state.iconObserver = umbriel_toplevel_icon_manager_v1_get_toplevel_icon(m_iconManager, handle);
  if (state.iconObserver != nullptr) {
    m_iconObservers.emplace(state.iconObserver, handle);
    umbriel_toplevel_icon_v1_add_listener(state.iconObserver, &kIconListener, this);
  }
}

void WaylandExtForeignToplevels::detachIconObserver(ToplevelState& state) {
  if (state.iconObserver != nullptr) {
    m_iconObservers.erase(state.iconObserver);
    umbriel_toplevel_icon_v1_destroy(state.iconObserver);
    state.iconObserver = nullptr;
  }
}

void WaylandExtForeignToplevels::onIconName(umbriel_toplevel_icon_v1* icon, const char* name) {
  const auto obsIt = m_iconObservers.find(icon);
  if (obsIt == m_iconObservers.end()) {
    return;
  }
  const auto it = m_handles.find(obsIt->second);
  if (it == m_handles.end()) {
    return;
  }
  it->second.pendingIconName = name != nullptr ? name : "";
}

void WaylandExtForeignToplevels::onIconBufferInfo(
    umbriel_toplevel_icon_v1* icon, std::uint32_t width, std::uint32_t height, std::uint32_t /*scale*/,
    std::uint32_t /*format*/
) {
  const auto obsIt = m_iconObservers.find(icon);
  if (obsIt == m_iconObservers.end()) {
    return;
  }
  const auto it = m_handles.find(obsIt->second);
  if (it == m_handles.end()) {
    return;
  }
  it->second.pendingIconWidth = width;
  it->second.pendingIconHeight = height;
}

void WaylandExtForeignToplevels::onIconDone(umbriel_toplevel_icon_v1* icon) {
  const auto obsIt = m_iconObservers.find(icon);
  if (obsIt == m_iconObservers.end()) {
    return;
  }
  const auto it = m_handles.find(obsIt->second);
  if (it == m_handles.end()) {
    return;
  }
  auto& state = it->second;
  bool changed = (state.committedIconName != state.pendingIconName);
  state.committedIconName = state.pendingIconName;

  if (state.pendingIconWidth > 0 && state.pendingIconHeight > 0 && state.iconObserver != nullptr) {
    umbriel_toplevel_icon_v1_request_pixels(state.iconObserver);
  } else if (state.iconPixels != nullptr) {
    state.iconPixels.reset();
    changed = true;
  }

  if (changed && state.ready) {
    notifyChanged();
  }
}

void WaylandExtForeignToplevels::onIconPixels(
    umbriel_toplevel_icon_v1* icon, int fd, std::uint32_t width, std::uint32_t height, std::uint32_t stride,
    std::uint32_t format
) {
  struct FdGuard {
    int value = -1;
    ~FdGuard() {
      if (value >= 0) {
        ::close(value);
      }
    }
  } fdGuard{.value = fd};

  const auto obsIt = m_iconObservers.find(icon);
  if (obsIt == m_iconObservers.end()) {
    return;
  }
  const auto it = m_handles.find(obsIt->second);
  if (it == m_handles.end()) {
    return;
  }

  const bool supportedFormat = (format == kDrmFormatArgb8888 || format == kDrmFormatXrgb8888);
  const std::size_t rowBytes = static_cast<std::size_t>(width) * 4U;
  if (!supportedFormat
      || fd < 0
      || width == 0
      || height == 0
      || width > static_cast<std::uint32_t>(std::numeric_limits<int>::max())
      || height > static_cast<std::uint32_t>(std::numeric_limits<int>::max())
      || stride < rowBytes
      || static_cast<std::size_t>(height) > std::numeric_limits<std::size_t>::max() / stride) {
    return;
  }

  const std::size_t mapSize = static_cast<std::size_t>(stride) * static_cast<std::size_t>(height);
  void* mapped = ::mmap(nullptr, mapSize, PROT_READ, MAP_SHARED, fd, 0);
  if (mapped == MAP_FAILED) {
    return;
  }

  auto pixels = std::make_shared<ToplevelIconPixels>();
  pixels->width = static_cast<int>(width);
  pixels->height = static_cast<int>(height);
  pixels->serial = ++m_nextIconSerial;
  pixels->rgba = convertToplevelIconPixelsToStraightRgba(
      std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(mapped), mapSize), width, height, stride, format
  );
  ::munmap(mapped, mapSize);
  pixels->opaqueCorners = toplevelIconHasOpaqueCorners(pixels->rgba, width, height);

  it->second.iconPixels = std::move(pixels);
  if (it->second.ready) {
    notifyChanged();
  }
}

std::vector<std::uint8_t> convertToplevelIconPixelsToStraightRgba(
    std::span<const std::uint8_t> src, std::uint32_t width, std::uint32_t height, std::uint32_t stride,
    std::uint32_t format
) {
  const std::size_t rowBytes = static_cast<std::size_t>(width) * 4U;
  std::vector<std::uint8_t> rgba(rowBytes * static_cast<std::size_t>(height));
  const bool opaque = (format == kDrmFormatXrgb8888);
  for (std::uint32_t y = 0; y < height; ++y) {
    const std::uint8_t* srcRow = src.data() + static_cast<std::size_t>(y) * stride;
    std::uint8_t* dstRow = rgba.data() + static_cast<std::size_t>(y) * rowBytes;
    for (std::uint32_t x = 0; x < width; ++x) {
      const std::size_t off = static_cast<std::size_t>(x) * 4U;
      // Little-endian ARGB8888/XRGB8888 lays out bytes as B, G, R, A/X.
      const std::uint8_t b = srcRow[off + 0U];
      const std::uint8_t g = srcRow[off + 1U];
      const std::uint8_t r = srcRow[off + 2U];
      if (opaque) {
        dstRow[off + 0U] = r;
        dstRow[off + 1U] = g;
        dstRow[off + 2U] = b;
        dstRow[off + 3U] = 0xFFU;
        continue;
      }
      const std::uint8_t a = srcRow[off + 3U];
      if (a == 0U) {
        dstRow[off + 0U] = 0U;
        dstRow[off + 1U] = 0U;
        dstRow[off + 2U] = 0U;
        dstRow[off + 3U] = 0U;
      } else if (a == 0xFFU) {
        dstRow[off + 0U] = r;
        dstRow[off + 1U] = g;
        dstRow[off + 2U] = b;
        dstRow[off + 3U] = 0xFFU;
      } else {
        // Wayland ARGB8888 is premultiplied; ImageProgram expects straight-alpha RGB.
        const auto unpremul = [a](std::uint8_t channel) -> std::uint8_t {
          const std::uint32_t rounded = (static_cast<std::uint32_t>(channel) * 255U + (a / 2U)) / a;
          return static_cast<std::uint8_t>(std::min<std::uint32_t>(rounded, 255U));
        };
        dstRow[off + 0U] = unpremul(r);
        dstRow[off + 1U] = unpremul(g);
        dstRow[off + 2U] = unpremul(b);
        dstRow[off + 3U] = a;
      }
    }
  }
  return rgba;
}

bool toplevelIconHasOpaqueCorners(std::span<const std::uint8_t> rgba, std::uint32_t width, std::uint32_t height) {
  if (width == 0 || height == 0 || rgba.size() < static_cast<std::size_t>(width) * height * 4U) {
    return false;
  }
  const auto opaqueAt = [&](std::uint32_t x, std::uint32_t y) {
    return rgba[(static_cast<std::size_t>(y) * width + x) * 4U + 3U] == 0xFFU;
  };
  return opaqueAt(0, 0) && opaqueAt(width - 1, 0) && opaqueAt(0, height - 1) && opaqueAt(width - 1, height - 1);
}

void WaylandExtForeignToplevels::onIconPixelsFailed(umbriel_toplevel_icon_v1* icon) {
  const auto obsIt = m_iconObservers.find(icon);
  if (obsIt == m_iconObservers.end()) {
    return;
  }
  const auto it = m_handles.find(obsIt->second);
  if (it == m_handles.end()) {
    return;
  }
  if (it->second.iconPixels != nullptr) {
    it->second.iconPixels.reset();
    if (it->second.ready) {
      notifyChanged();
    }
  }
}

void WaylandExtForeignToplevels::onIconClosed(umbriel_toplevel_icon_v1* icon) {
  const auto obsIt = m_iconObservers.find(icon);
  if (obsIt == m_iconObservers.end()) {
    umbriel_toplevel_icon_v1_destroy(icon);
    return;
  }
  auto* const handle = obsIt->second;
  m_iconObservers.erase(obsIt);
  umbriel_toplevel_icon_v1_destroy(icon);
  if (const auto it = m_handles.find(handle); it != m_handles.end()) {
    it->second.iconObserver = nullptr;
    const bool hadIcon = !it->second.committedIconName.empty() || it->second.iconPixels != nullptr;
    it->second.committedIconName.clear();
    it->second.iconPixels.reset();
    if (hadIcon && it->second.ready) {
      notifyChanged();
    }
  }
}

void WaylandExtForeignToplevels::removeHandle(ext_foreign_toplevel_handle_v1* handle) {
  if (const auto it = m_handles.find(handle); it != m_handles.end()) {
    detachIconObserver(it->second);
    m_handles.erase(it);
    notifyChanged();
  }
}

void WaylandExtForeignToplevels::notifyChanged() {
  if (m_changeCallback) {
    m_changeCallback();
  }
}
