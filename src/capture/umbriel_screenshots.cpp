#include "capture/umbriel_screenshots.h"

#include "umbriel-screenshot-v1-client-protocol.h"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <wayland-client.h>

namespace {
  // A sealed file has a stable length. Reject oversized buffers before allocating the shell image.
  ScreencopyImage readImage(int fd, std::uint32_t width, std::uint32_t height) {
    constexpr int required = F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_WRITE;
    const auto pixels = static_cast<std::uint64_t>(width) * height;
    const int seals = fcntl(fd, F_GET_SEALS);
    struct stat status{};
    if (pixels == 0
        || pixels > 64U * 1024U * 1024U
        || seals < 0
        || (seals & required) != required
        || fstat(fd, &status) != 0
        || status.st_size != static_cast<off_t>(pixels * 4)) {
      return {};
    }
    ScreencopyImage image{.width = static_cast<int>(width), .height = static_cast<int>(height)};
    image.rgba.resize(static_cast<std::size_t>(pixels) * 4);
    std::size_t offset = 0;
    while (offset < image.rgba.size()) {
      const auto count = pread(fd, image.rgba.data() + offset, image.rgba.size() - offset, static_cast<off_t>(offset));
      if (count < 0 && errno == EINTR) {
        continue;
      }
      if (count <= 0) {
        return {};
      }
      offset += static_cast<std::size_t>(count);
    }
    return image;
  }
} // namespace

void UmbrielScreenshots::onGlobal(
    wl_registry* registry, std::uint32_t name, std::string_view interface, std::uint32_t version
) {
  if (m_manager != nullptr || interface != umbriel_screenshot_manager_v1_interface.name) {
    return;
  }
  static constexpr umbriel_screenshot_manager_v1_listener listener{
      .enabled =
          [](void* data, umbriel_screenshot_manager_v1*) {
            auto* self = static_cast<UmbrielScreenshots*>(data);
            self->m_enabled = true;
            self->syncFreezeScreen();
          },
      .image = [](
                   void* data, umbriel_screenshot_manager_v1*, std::uint32_t serial, std::uint32_t kind, int fd,
                   std::uint32_t width, std::uint32_t height
               ) { static_cast<UmbrielScreenshots*>(data)->receive(serial, kind, fd, width, height); },
      .cancelled = [](
                       void* data, umbriel_screenshot_manager_v1*, std::uint32_t serial
                   ) { static_cast<UmbrielScreenshots*>(data)->complete(serial, Result::Cancelled); },
      .failed = [](void* data, umbriel_screenshot_manager_v1*,
                   std::uint32_t serial) { static_cast<UmbrielScreenshots*>(data)->complete(serial, Result::Failed); },
      .image_with_cursor =
          [](void* data, umbriel_screenshot_manager_v1*, std::uint32_t serial, std::uint32_t kind, int fd,
             std::uint32_t width, std::uint32_t height, int cursorFd, std::int32_t x, std::int32_t y,
             std::uint32_t cursorWidth, std::uint32_t cursorHeight) {
            capture::CapturedCursor cursor{.visible = true, .x = x, .y = y};
            if (cursorWidth <= 1024 && cursorHeight <= 1024) {
              cursor.image = readImage(cursorFd, cursorWidth, cursorHeight);
            }
            close(cursorFd);
            static_cast<UmbrielScreenshots*>(data)->receive(serial, kind, fd, width, height, std::move(cursor));
          },
  };
  m_name = name;
  m_manager = static_cast<umbriel_screenshot_manager_v1*>(
      wl_registry_bind(registry, name, &umbriel_screenshot_manager_v1_interface, std::min(version, 3U))
  );
  umbriel_screenshot_manager_v1_add_listener(m_manager, &listener, this);
}

void UmbrielScreenshots::onGlobalRemove(std::uint32_t name) {
  if (name == m_name) {
    releaseGlobals();
  }
}

void UmbrielScreenshots::releaseGlobals() {
  m_enabled = false;
  if (m_manager != nullptr) {
    umbriel_screenshot_manager_v1_destroy(std::exchange(m_manager, nullptr));
  }
  if (m_pending) {
    complete(1, Result::Cancelled);
  }
}

void UmbrielScreenshots::setCompletion(Completion completion) { m_completion = std::move(completion); }

bool UmbrielScreenshots::enabled(bool showCursor) const {
  return m_enabled
      && (!showCursor
          || umbriel_screenshot_manager_v1_get_version(m_manager)
              >= UMBRIEL_SCREENSHOT_MANAGER_V1_IMAGE_WITH_CURSOR_SINCE_VERSION);
}

void UmbrielScreenshots::setFreezeScreen(bool freeze) {
  if (m_freezeScreen != freeze) {
    m_freezeScreen = freeze;
    syncFreezeScreen();
  }
}

void UmbrielScreenshots::syncFreezeScreen() {
  if (m_enabled
      && umbriel_screenshot_manager_v1_get_version(m_manager)
          >= UMBRIEL_SCREENSHOT_MANAGER_V1_SET_FREEZE_SCREEN_SINCE_VERSION) {
    umbriel_screenshot_manager_v1_set_freeze_screen(m_manager, m_freezeScreen ? 1U : 0U);
  }
}

bool UmbrielScreenshots::request(Kind kind, const std::string& connector, bool confirm, bool freeze) {
  if (!m_enabled || m_pending || !m_completion) {
    return false;
  }
  if (kind == Kind::Region && !freeze) {
    if (umbriel_screenshot_manager_v1_get_version(m_manager)
        < UMBRIEL_SCREENSHOT_MANAGER_V1_CAPTURE_LIVE_REGION_SINCE_VERSION) {
      return false;
    }
    umbriel_screenshot_manager_v1_capture_live_region(m_manager, 1, confirm ? 1U : 0U);
  } else {
    umbriel_screenshot_manager_v1_capture(
        m_manager, 1, static_cast<std::uint32_t>(kind), connector.c_str(), confirm ? 1U : 0U
    );
  }
  m_pending = true;
  return true;
}

void UmbrielScreenshots::receive(
    std::uint32_t serial, std::uint32_t kind, int fd, std::uint32_t width, std::uint32_t height,
    std::optional<capture::CapturedCursor> cursor
) {
  auto image = readImage(fd, width, height);
  close(fd);
  umbriel_screenshot_manager_v1_release(m_manager);
  if (image.rgba.empty()
      || kind > UMBRIEL_SCREENSHOT_MANAGER_V1_KIND_REGION
      || (cursor && cursor->image.rgba.empty())) {
    complete(serial, Result::Failed);
    return;
  }
  if (!cursor && enabled(true)) {
    // The pointer was hidden or outside the final crop.
    cursor.emplace();
  }
  complete(serial, Result::Ready, static_cast<Kind>(kind), Frame{std::move(image), std::move(cursor)});
}

void UmbrielScreenshots::complete(std::uint32_t serial, Result result, Kind kind, Frame frame) {
  if (serial != 0 && (serial != 1 || !std::exchange(m_pending, false))) {
    return;
  }
  if (m_completion) {
    m_completion(result, kind, serial != 0, std::move(frame));
  }
}
