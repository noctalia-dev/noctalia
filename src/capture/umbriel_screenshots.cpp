#include "capture/umbriel_screenshots.h"

#include "umbriel-screen-capture-v1-client-protocol.h"
#include "wayland/wayland_connection.h"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <wayland-client.h>

namespace {
  bool sealedFile(int fd, std::size_t bytes) {
    constexpr int required = F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_WRITE;
    const int seals = fcntl(fd, F_GET_SEALS);
    struct stat status{};
    return seals >= 0
        && (seals & required) == required
        && fstat(fd, &status) == 0
        && status.st_size == static_cast<off_t>(bytes);
  }

  bool readImage(int fd, ScreencopyImage& image, std::size_t start) {
    image.rgba.resize(static_cast<std::size_t>(image.width) * static_cast<std::size_t>(image.height) * 4);
    std::size_t offset = 0;
    while (offset < image.rgba.size()) {
      const auto count =
          pread(fd, image.rgba.data() + offset, image.rgba.size() - offset, static_cast<off_t>(start + offset));
      if (count < 0 && errno == EINTR) {
        continue;
      }
      if (count <= 0) {
        return false;
      }
      offset += static_cast<std::size_t>(count);
    }
    return true;
  }
} // namespace

void UmbrielScreenshots::onGlobal(
    wl_registry* registry, std::uint32_t name, std::string_view interface, std::uint32_t version
) {
  if (version < 1 || m_manager != nullptr || interface != umbriel_screen_capture_manager_v1_interface.name) {
    return;
  }
  static constexpr umbriel_screen_capture_manager_v1_listener listener{
      .frame =
          [](void* data, umbriel_screen_capture_manager_v1*, std::uint32_t serial, const char* output,
             std::uint32_t width, std::uint32_t height) {
            auto& self = *static_cast<UmbrielScreenshots*>(data);
            if (self.current(serial)) {
              self.addFrame(output, width, height);
            }
          },
      .cursor =
          [](void* data, umbriel_screen_capture_manager_v1*, std::uint32_t serial, int fd, std::int32_t x,
             std::int32_t y, std::uint32_t width, std::uint32_t height) {
            auto& self = *static_cast<UmbrielScreenshots*>(data);
            if (self.current(serial)) {
              if (self.m_parts.empty()
                  || self.m_parts.back().cursor.visible
                  || width == 0
                  || height == 0
                  || width > 1024
                  || height > 1024
                  || !sealedFile(fd, width * height * 4U)) {
                self.m_invalid = true;
              } else {
                auto& cursor = self.m_parts.back().cursor;
                cursor.visible = true;
                cursor.x = x;
                cursor.y = y;
                cursor.image.width = static_cast<int>(width);
                cursor.image.height = static_cast<int>(height);
                if (!readImage(fd, cursor.image, 0)) {
                  self.m_invalid = true;
                }
              }
            }
            close(fd);
          },
      .ready =
          [](void* data, umbriel_screen_capture_manager_v1* manager, std::uint32_t serial, int fd,
             std::uint32_t action) {
            auto& self = *static_cast<UmbrielScreenshots*>(data);
            const bool validAction = action == UMBRIEL_SCREEN_CAPTURE_MANAGER_V1_ACTION_DEFAULT
                || (self.m_kind == Kind::Region
                    && (action == UMBRIEL_SCREEN_CAPTURE_MANAGER_V1_ACTION_COPY
                        || action == UMBRIEL_SCREEN_CAPTURE_MANAGER_V1_ACTION_SAVE));
            const bool ok = self.current(serial) && validAction && self.importFrames(fd);
            if (ok) {
              self.m_frame.action = static_cast<capture::ConfirmAction>(action);
            }
            close(fd);
            umbriel_screen_capture_manager_v1_release(manager);
            self.complete(serial, ok ? Result::Ready : Result::Failed);
          },
      .color =
          [](void* data, umbriel_screen_capture_manager_v1*, std::uint32_t serial, std::uint32_t rgb) {
            auto& self = *static_cast<UmbrielScreenshots*>(data);
            if (self.current(serial)) {
              self.m_frame.rgb = rgb;
              self.complete(
                  serial, self.m_kind == Kind::PickColor && rgb <= 0xffffffU ? Result::Ready : Result::Failed
              );
            }
          },
      .cancelled = [](
                       void* data, umbriel_screen_capture_manager_v1*, std::uint32_t serial
                   ) { static_cast<UmbrielScreenshots*>(data)->complete(serial, Result::Cancelled); },
      .failed = [](void* data, umbriel_screen_capture_manager_v1*,
                   std::uint32_t serial) { static_cast<UmbrielScreenshots*>(data)->complete(serial, Result::Failed); },
      .region =
          [](void* data, umbriel_screen_capture_manager_v1*, std::uint32_t serial, std::int32_t x, std::int32_t y,
             std::int32_t width, std::int32_t height) {
            auto* self = static_cast<UmbrielScreenshots*>(data);
            if (self->m_pending && self->m_serial == serial) {
              self->m_frame.region = LogicalRect{x, y, width, height};
            }
          },
  };
  m_name = name;
  m_manager = static_cast<umbriel_screen_capture_manager_v1*>(
      wl_registry_bind(registry, name, &umbriel_screen_capture_manager_v1_interface, std::min(version, 2U))
  );
  umbriel_screen_capture_manager_v1_add_listener(m_manager, &listener, this);
}

void UmbrielScreenshots::onGlobalRemove(std::uint32_t name) {
  if (name == m_name) {
    releaseGlobals();
  }
}

void UmbrielScreenshots::releaseGlobals() {
  if (m_manager != nullptr) {
    umbriel_screen_capture_manager_v1_destroy(std::exchange(m_manager, nullptr));
  }
  if (m_pending) {
    complete(m_serial, Result::Cancelled);
  }
}

void UmbrielScreenshots::setCompletion(Completion completion) { m_completion = std::move(completion); }

bool UmbrielScreenshots::request(
    Kind kind, const std::string& connector, bool confirm, bool freeze, const ShellConfig::ScreenshotConfig& options,
    LogicalRect initial, ext_foreign_toplevel_handle_v1* window
) {
  if (!enabled() || m_pending || !m_completion) {
    return false;
  }
  if (++m_serial == 0) {
    ++m_serial;
  }
  if (kind == Kind::Region
      && umbriel_screen_capture_manager_v1_get_version(m_manager)
          >= UMBRIEL_SCREEN_CAPTURE_MANAGER_V1_CAPTURE_REGION_SINCE_VERSION) {
    umbriel_screen_capture_manager_v1_capture_region(
        m_manager, m_serial, confirm, freeze, initial.x, initial.y, initial.width, initial.height,
        static_cast<std::uint32_t>(options.regionModifier), wl_fixed_from_double(options.regionBorderWidth),
        wl_fixed_from_double(options.regionDimOpacity), options.showRegionHint, options.showRegionDimensions
    );
  } else {
    umbriel_screen_capture_manager_v1_capture(
        m_manager, m_serial, static_cast<std::uint32_t>(kind), connector.c_str(), window, confirm ? 1U : 0U,
        freeze ? 1U : 0U, initial.x, initial.y, initial.width, initial.height
    );
  }
  m_kind = kind;
  m_pending = true;
  return true;
}

void UmbrielScreenshots::addFrame(const char* output, std::uint32_t width, std::uint32_t height) {
  constexpr std::size_t maxPixels = 64U * 1024U * 1024U;
  const auto pixels = static_cast<std::uint64_t>(width) * height;
  const bool batch = m_kind == Kind::Outputs;
  if (pixels == 0
      || pixels > maxPixels - m_bytes / 4
      || m_parts.size() >= 64
      || batch != (*output != '\0')
      || (!batch && !m_parts.empty())
      || std::ranges::find(m_parts, output, &Part::output) != m_parts.end()) {
    m_invalid = true;
    return;
  }
  m_bytes += static_cast<std::size_t>(pixels * 4);
  m_parts.push_back(
      {.output = output, .image = {.width = static_cast<int>(width), .height = static_cast<int>(height)}}
  );
}

bool UmbrielScreenshots::importFrames(int fd) {
  if (m_invalid || m_parts.empty() || m_kind == Kind::PickColor || !sealedFile(fd, m_bytes)) {
    return false;
  }
  std::size_t offset = 0;
  for (auto& part : m_parts) {
    if (!readImage(fd, part.image, offset)) {
      return false;
    }
    offset += part.image.rgba.size();
    if (m_kind != Kind::Outputs) {
      m_frame.image = std::move(part.image);
      m_frame.cursor = std::move(part.cursor);
      return true;
    }
    const auto& outputs = m_wayland.outputs();
    const auto output = std::ranges::find(outputs, part.output, &WaylandOutput::connectorName);
    if (output == outputs.end() || !output->output) {
      return false;
    }
    m_frame.frozen.push_back(
        {.output = output->output,
         .image = capture::composeCapturedCursor(std::move(part.image), std::move(part.cursor))}
    );
  }
  return true;
}

void UmbrielScreenshots::complete(std::uint32_t serial, Result result) {
  if (!current(serial)) {
    return;
  }
  m_pending = false;
  m_parts.clear();
  m_bytes = 0;
  m_invalid = false;
  auto frame = std::exchange(m_frame, {});
  if (m_completion) {
    m_completion(result, m_kind, std::move(frame));
  }
}

const char* UmbrielScreenshots::fileLabel(Kind kind) {
  switch (kind) {
  case Kind::PickOutput:
  case Kind::PickColor:
  case Kind::Outputs:
  case Kind::Output:
    break;
  case Kind::Desktop:
    return "desktop";
  case Kind::Window:
    return "window";
  case Kind::Region:
    return "region";
  }
  return "screenshot";
}
