#include "capture/screencopy_capture.h"

#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "shell/wayland/capture_globals.h"
#include "wayland/wayland_connection.h"
#include "wlr-screencopy-unstable-v1-client-protocol.h"

#include <cerrno>
#include <cstring>
#include <format>
#include <limits>
#include <sys/mman.h>
#include <unistd.h>
#include <utility>
#include <vector>

struct ScreencopyCapturePending {
  ScreencopyCapture* owner = nullptr;
  wl_output* output = nullptr;
  std::optional<LogicalRect> region;
  bool overlayCursor = false;
  zwlr_screencopy_frame_v1* frame = nullptr;
  ext_image_capture_source_v1* extSource = nullptr;
  ext_image_copy_capture_session_v1* extSession = nullptr;
  ext_image_copy_capture_frame_v1* extFrame = nullptr;
  wl_shm_pool* pool = nullptr;
  wl_buffer* buffer = nullptr;
  void* mapped = MAP_FAILED;
  std::size_t mappedSize = 0;
  int fd = -1;
  std::uint32_t shmFormat = 0;
  int width = 0;
  int height = 0;
  int stride = 0;
  bool bufferDone = false;
  bool yInvert = false;
  bool croppedToRegion = false;
  bool receivingConstraints = false;
  bool hasFormat = false;
  std::uint32_t constraintWidth = 0;
  std::uint32_t constraintHeight = 0;
  std::uint32_t constraintFormat = 0;
  std::optional<std::int32_t> extTransform;
};

namespace {

  void destroyShmBuffer(wl_shm_pool*& pool, wl_buffer*& buffer, void*& data, std::size_t& size, int& fd) {
    if (buffer != nullptr) {
      wl_buffer_destroy(buffer);
      buffer = nullptr;
    }
    if (pool != nullptr) {
      wl_shm_pool_destroy(pool);
      pool = nullptr;
    }
    if (data != MAP_FAILED) {
      munmap(data, size);
      data = MAP_FAILED;
      size = 0;
    }
    if (fd >= 0) {
      close(fd);
      fd = -1;
    }
  }

  [[nodiscard]] int createAnonymousFile(std::size_t size) {
#ifdef __linux__
    const int fd = memfd_create("noctalia-screencopy", MFD_CLOEXEC | MFD_ALLOW_SEALING);
#else
    const int fd = -1;
#endif
    if (fd < 0) {
      return -1;
    }
    if (ftruncate(fd, static_cast<off_t>(size)) < 0) {
      close(fd);
      return -1;
    }
    return fd;
  }

  int bytesPerPixelFromStride(int width, int stride) {
    if (width <= 0 || stride <= 0) {
      return 0;
    }
    if (stride >= width * 4) {
      return 4;
    }
    if (stride >= width * 3) {
      return 3;
    }
    return 0;
  }

  bool isPacked2101010(std::uint32_t format) {
    switch (format) {
    case WL_SHM_FORMAT_XRGB2101010:
    case WL_SHM_FORMAT_ARGB2101010:
    case WL_SHM_FORMAT_XBGR2101010:
    case WL_SHM_FORMAT_ABGR2101010:
    case WL_SHM_FORMAT_RGBX1010102:
    case WL_SHM_FORMAT_RGBA1010102:
    case WL_SHM_FORMAT_BGRX1010102:
    case WL_SHM_FORMAT_BGRA1010102:
      return true;
    default:
      return false;
    }
  }

  int shmFormatPreference(std::uint32_t format) {
    switch (format) {
    case WL_SHM_FORMAT_ARGB8888:
      return 5;
    case WL_SHM_FORMAT_ABGR8888:
      return 4;
    case WL_SHM_FORMAT_XRGB8888:
      return 3;
    case WL_SHM_FORMAT_XBGR8888:
      return 2;
    default:
      return isPacked2101010(format) ? 1 : 0;
    }
  }

  // Decode a single little-endian 32-bit 10:10:10:2 / 2:10:10:10 packed pixel into 8-bit RGBA.
  void decodePacked2101010(const std::uint8_t* px, std::uint32_t format, std::uint8_t* dst) {
    const std::uint32_t v = static_cast<std::uint32_t>(px[0])
        | (static_cast<std::uint32_t>(px[1]) << 8)
        | (static_cast<std::uint32_t>(px[2]) << 16)
        | (static_cast<std::uint32_t>(px[3]) << 24);

    std::uint32_t r10 = 0;
    std::uint32_t g10 = 0;
    std::uint32_t b10 = 0;
    std::uint32_t a2 = 3;
    bool hasAlpha = false;

    switch (format) {
    case WL_SHM_FORMAT_ARGB2101010:
      hasAlpha = true;
      [[fallthrough]];
    case WL_SHM_FORMAT_XRGB2101010:
      a2 = (v >> 30) & 0x3U;
      r10 = (v >> 20) & 0x3FFU;
      g10 = (v >> 10) & 0x3FFU;
      b10 = v & 0x3FFU;
      break;
    case WL_SHM_FORMAT_ABGR2101010:
      hasAlpha = true;
      [[fallthrough]];
    case WL_SHM_FORMAT_XBGR2101010:
      a2 = (v >> 30) & 0x3U;
      b10 = (v >> 20) & 0x3FFU;
      g10 = (v >> 10) & 0x3FFU;
      r10 = v & 0x3FFU;
      break;
    case WL_SHM_FORMAT_RGBA1010102:
      hasAlpha = true;
      [[fallthrough]];
    case WL_SHM_FORMAT_RGBX1010102:
      r10 = (v >> 22) & 0x3FFU;
      g10 = (v >> 12) & 0x3FFU;
      b10 = (v >> 2) & 0x3FFU;
      a2 = v & 0x3U;
      break;
    case WL_SHM_FORMAT_BGRA1010102:
      hasAlpha = true;
      [[fallthrough]];
    case WL_SHM_FORMAT_BGRX1010102:
      b10 = (v >> 22) & 0x3FFU;
      g10 = (v >> 12) & 0x3FFU;
      r10 = (v >> 2) & 0x3FFU;
      a2 = v & 0x3U;
      break;
    default:
      break;
    }

    dst[0] = static_cast<std::uint8_t>(r10 >> 2);
    dst[1] = static_cast<std::uint8_t>(g10 >> 2);
    dst[2] = static_cast<std::uint8_t>(b10 >> 2);
    dst[3] = hasAlpha ? static_cast<std::uint8_t>(a2 * 0x55U) : 255;
  }

  [[nodiscard]] bool convertToRgba(
      const std::uint8_t* src, int width, int height, int stride, std::uint32_t format, std::vector<std::uint8_t>& out
  ) {
    const int bytesPerPixel = bytesPerPixelFromStride(width, stride);
    if (bytesPerPixel == 0) {
      return false;
    }
    const bool packed = bytesPerPixel == 4 && isPacked2101010(format);

    out.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4U);
    for (int y = 0; y < height; ++y) {
      const auto* row = src + static_cast<std::size_t>(y) * static_cast<std::size_t>(stride);
      auto* dst = out.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width) * 4U;
      for (int x = 0; x < width; ++x) {
        if (bytesPerPixel == 3) {
          const auto* px = row + static_cast<std::size_t>(x) * 3U;
          // stride = width * 3: wire bytes are R, G, B even when the format enum says BGR888.
          dst[0] = px[0];
          dst[1] = px[1];
          dst[2] = px[2];
          dst[3] = 255;
        } else if (packed) {
          decodePacked2101010(row + static_cast<std::size_t>(x) * 4U, format, dst);
        } else {
          const auto* px = row + static_cast<std::size_t>(x) * 4U;
          if (format == WL_SHM_FORMAT_ARGB8888 || format == WL_SHM_FORMAT_XRGB8888) {
            dst[0] = px[2];
            dst[1] = px[1];
            dst[2] = px[0];
            dst[3] = format == WL_SHM_FORMAT_XRGB8888 ? 255 : px[3];
          } else if (format == WL_SHM_FORMAT_ABGR8888 || format == WL_SHM_FORMAT_XBGR8888) {
            dst[0] = px[0];
            dst[1] = px[1];
            dst[2] = px[2];
            dst[3] = format == WL_SHM_FORMAT_XBGR8888 ? 255 : px[3];
          } else {
            dst[0] = px[0];
            dst[1] = px[1];
            dst[2] = px[2];
            dst[3] = 255;
          }
        }
        dst += 4;
      }
    }
    return true;
  }

  const wl_buffer_listener kBufferListener = {
      .release = [](void* data, wl_buffer* /*buffer*/) {
        auto* pending = static_cast<ScreencopyCapturePending*>(data);
        if (pending == nullptr) {
          return;
        }
        destroyShmBuffer(pending->pool, pending->buffer, pending->mapped, pending->mappedSize, pending->fd);
      },
  };

  bool hasImageCopyCaptureSupport(const WaylandConnection& wayland, const ImageCaptureGlobals& imageCapture) noexcept {
    return imageCapture.copyCaptureManager() != nullptr
        && imageCapture.outputSourceManager() != nullptr
        && wayland.shm() != nullptr
        && wayland.display() != nullptr;
  }

  bool hasWlrScreencopySupport(const WaylandConnection& wayland, const ScreencopyGlobals& screencopy) noexcept {
    return screencopy.manager() != nullptr && wayland.shm() != nullptr && wayland.display() != nullptr;
  }

  [[nodiscard]] bool allocateShmBuffer(ScreencopyCapturePending* pending, wl_shm* shm, std::string& error) {
    if (pending == nullptr || shm == nullptr || pending->width <= 0 || pending->height <= 0 || pending->stride <= 0) {
      error = "invalid SHM buffer parameters";
      return false;
    }

    const auto maxPoolSize = static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max());
    const auto strideSize = static_cast<std::size_t>(pending->stride);
    const auto heightSize = static_cast<std::size_t>(pending->height);
    if (strideSize > maxPoolSize / heightSize) {
      error = "output capture buffer is too large";
      return false;
    }

    const std::size_t bufferSize = strideSize * heightSize;
    pending->fd = createAnonymousFile(bufferSize);
    if (pending->fd < 0) {
      error = "failed to allocate SHM buffer";
      return false;
    }
    pending->mappedSize = bufferSize;
    pending->mapped = mmap(nullptr, bufferSize, PROT_READ | PROT_WRITE, MAP_SHARED, pending->fd, 0);
    if (pending->mapped == MAP_FAILED) {
      error = "failed to map SHM buffer";
      return false;
    }

    pending->pool = wl_shm_create_pool(shm, pending->fd, static_cast<std::int32_t>(bufferSize));
    if (pending->pool == nullptr) {
      error = "failed to create SHM pool";
      return false;
    }
    pending->buffer = wl_shm_pool_create_buffer(
        pending->pool, 0, pending->width, pending->height, pending->stride, pending->shmFormat
    );
    if (pending->buffer == nullptr) {
      error = "failed to create SHM buffer";
      return false;
    }
    return true;
  }

  void tryIssueCopy(ScreencopyCapturePending* pending) {
    if (pending == nullptr || pending->owner == nullptr || pending->frame == nullptr) {
      return;
    }
    if (!pending->bufferDone || pending->width <= 0 || pending->height <= 0 || pending->stride <= 0) {
      return;
    }

    wl_shm* shm = pending->owner->wayland().shm();
    if (shm == nullptr) {
      pending->owner->fail("wl_shm unavailable");
      return;
    }

    std::string error;
    if (!allocateShmBuffer(pending, shm, error)) {
      pending->owner->fail(std::move(error));
      return;
    }
    wl_buffer_add_listener(pending->buffer, &kBufferListener, pending);
    zwlr_screencopy_frame_v1_copy(pending->frame, pending->buffer);
    if (wl_display_flush(pending->owner->wayland().display()) < 0 && errno != EAGAIN) {
      pending->owner->fail("failed to submit screencopy frame");
    }
  }

  const zwlr_screencopy_frame_v1_listener kFrameListener = {
      .buffer =
          [](void* data, zwlr_screencopy_frame_v1* /*frame*/, std::uint32_t format, std::uint32_t width,
             std::uint32_t height, std::uint32_t stride) {
            auto* pending = static_cast<ScreencopyCapturePending*>(data);
            if (pending == nullptr) {
              return;
            }
            pending->shmFormat = format;
            pending->width = static_cast<int>(width);
            pending->height = static_cast<int>(height);
            pending->stride = static_cast<int>(stride);
          },
      .flags =
          [](void* data, zwlr_screencopy_frame_v1* /*frame*/, std::uint32_t flags) {
            auto* pending = static_cast<ScreencopyCapturePending*>(data);
            if (pending == nullptr) {
              return;
            }
            pending->yInvert = (flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT) != 0;
          },
      .ready =
          [](void* data, zwlr_screencopy_frame_v1* frame, std::uint32_t /*tvSecHi*/, std::uint32_t /*tvSecLo*/,
             std::uint32_t /*tvNsec*/) {
            auto* pending = static_cast<ScreencopyCapturePending*>(data);
            if (pending == nullptr || pending->owner == nullptr) {
              zwlr_screencopy_frame_v1_destroy(frame);
              return;
            }

            ScreencopyImage image;
            image.width = pending->width;
            image.height = pending->height;
            image.yInvert = pending->yInvert;
            image.croppedToRegion = pending->croppedToRegion;
            if (!convertToRgba(
                    static_cast<const std::uint8_t*>(pending->mapped), pending->width, pending->height, pending->stride,
                    pending->shmFormat, image.rgba
                )) {
              zwlr_screencopy_frame_v1_destroy(frame);
              pending->frame = nullptr;
              destroyShmBuffer(pending->pool, pending->buffer, pending->mapped, pending->mappedSize, pending->fd);
              pending->owner->fail(
                  std::format(
                      "unsupported screencopy buffer layout (format=0x{:x} stride={} width={})", pending->shmFormat,
                      pending->stride, pending->width
                  )
              );
              return;
            }

            zwlr_screencopy_frame_v1_destroy(frame);
            pending->frame = nullptr;
            destroyShmBuffer(pending->pool, pending->buffer, pending->mapped, pending->mappedSize, pending->fd);
            pending->owner->finish(std::move(image));
          },
      .failed =
          [](void* data, zwlr_screencopy_frame_v1* frame) {
            auto* pending = static_cast<ScreencopyCapturePending*>(data);
            zwlr_screencopy_frame_v1_destroy(frame);
            if (pending != nullptr) {
              pending->frame = nullptr;
            }
            if (pending != nullptr && pending->owner != nullptr) {
              pending->owner->fail("screencopy frame failed");
            }
          },
      // copy_with_damage only; SHM path uses copy().
      .damage = [](void* /*data*/, zwlr_screencopy_frame_v1* /*frame*/, std::uint32_t /*x*/, std::uint32_t /*y*/,
                   std::uint32_t /*width*/, std::uint32_t /*height*/) {},
      // Advertised on v3; we capture via wl_shm only.
      .linux_dmabuf = [](void* /*data*/, zwlr_screencopy_frame_v1* /*frame*/, std::uint32_t /*format*/,
                         std::uint32_t /*width*/, std::uint32_t /*height*/) {},
      .buffer_done =
          [](void* data, zwlr_screencopy_frame_v1* /*frame*/) {
            auto* pending = static_cast<ScreencopyCapturePending*>(data);
            if (pending == nullptr) {
              return;
            }
            pending->bufferDone = true;
            tryIssueCopy(pending);
          },
  };

  void beginExtConstraints(ScreencopyCapturePending* pending) {
    if (pending == nullptr || pending->receivingConstraints) {
      return;
    }
    pending->receivingConstraints = true;
    pending->constraintWidth = 0;
    pending->constraintHeight = 0;
    pending->constraintFormat = 0;
    pending->hasFormat = false;
  }

  const ext_image_copy_capture_frame_v1_listener kExtFrameListener = {
      .transform =
          [](void* data, ext_image_copy_capture_frame_v1* /*frame*/, std::uint32_t transform) {
            auto* pending = static_cast<ScreencopyCapturePending*>(data);
            if (pending != nullptr) {
              pending->extTransform = static_cast<std::int32_t>(transform);
            }
          },
      .damage = [](void* /*data*/, ext_image_copy_capture_frame_v1* /*frame*/, std::int32_t /*x*/, std::int32_t /*y*/,
                   std::int32_t /*width*/, std::int32_t /*height*/) {},
      .presentation_time = [](void* /*data*/, ext_image_copy_capture_frame_v1* /*frame*/, std::uint32_t /*tvSecHi*/,
                              std::uint32_t /*tvSecLo*/, std::uint32_t /*tvNsec*/) {},
      .ready =
          [](void* data, ext_image_copy_capture_frame_v1* /*frame*/) {
            auto* pending = static_cast<ScreencopyCapturePending*>(data);
            if (pending == nullptr || pending->owner == nullptr) {
              return;
            }

            ScreencopyImage image;
            image.width = pending->width;
            image.height = pending->height;
            image.frameTransform = pending->extTransform;
            if (!convertToRgba(
                    static_cast<const std::uint8_t*>(pending->mapped), pending->width, pending->height, pending->stride,
                    pending->shmFormat, image.rgba
                )) {
              pending->owner->fail(
                  std::format(
                      "unsupported output capture buffer layout (format=0x{:x} stride={} width={})", pending->shmFormat,
                      pending->stride, pending->width
                  )
              );
              return;
            }

            pending->owner->finish(std::move(image));
          },
      .failed =
          [](void* data, ext_image_copy_capture_frame_v1* /*frame*/, std::uint32_t reason) {
            auto* pending = static_cast<ScreencopyCapturePending*>(data);
            if (pending == nullptr || pending->owner == nullptr) {
              return;
            }
            switch (reason) {
            case EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS:
              pending->owner->fail("output capture buffer constraints changed");
              return;
            case EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED:
              pending->owner->fail("output capture session stopped");
              return;
            default:
              pending->owner->fail("compositor failed to capture output image");
              return;
            }
          },
  };

  void captureExtFrame(ScreencopyCapturePending* pending) {
    if (pending == nullptr || pending->owner == nullptr || pending->extSession == nullptr) {
      return;
    }
    if (pending->constraintWidth == 0 || pending->constraintHeight == 0) {
      pending->owner->fail("output capture has empty buffer constraints");
      return;
    }
    if (!pending->hasFormat) {
      if (pending->owner->fallbackToWlrScreencopy()) {
        return;
      }
      pending->owner->fail("output capture has no supported shared-memory format");
      return;
    }

    const auto maxWidth = static_cast<std::uint32_t>(std::numeric_limits<int>::max()) / 4U;
    if (pending->constraintWidth > maxWidth
        || pending->constraintHeight > static_cast<std::uint32_t>(std::numeric_limits<int>::max())) {
      pending->owner->fail("output capture buffer is too large");
      return;
    }

    wl_shm* shm = pending->owner->wayland().shm();
    if (shm == nullptr) {
      pending->owner->fail("wl_shm unavailable");
      return;
    }

    pending->width = static_cast<int>(pending->constraintWidth);
    pending->height = static_cast<int>(pending->constraintHeight);
    pending->stride = pending->width * 4;
    pending->shmFormat = pending->constraintFormat;
    pending->extTransform.reset();

    std::string error;
    if (!allocateShmBuffer(pending, shm, error)) {
      pending->owner->fail(std::move(error));
      return;
    }

    pending->extFrame = ext_image_copy_capture_session_v1_create_frame(pending->extSession);
    if (pending->extFrame == nullptr
        || ext_image_copy_capture_frame_v1_add_listener(pending->extFrame, &kExtFrameListener, pending) != 0) {
      pending->owner->fail("failed to create output capture frame");
      return;
    }

    ext_image_copy_capture_frame_v1_attach_buffer(pending->extFrame, pending->buffer);
    ext_image_copy_capture_frame_v1_damage_buffer(pending->extFrame, 0, 0, pending->width, pending->height);
    ext_image_copy_capture_frame_v1_capture(pending->extFrame);
    if (wl_display_flush(pending->owner->wayland().display()) < 0 && errno != EAGAIN) {
      pending->owner->fail("failed to submit output capture frame");
    }
  }

  const ext_image_copy_capture_session_v1_listener kExtSessionListener = {
      .buffer_size =
          [](void* data, ext_image_copy_capture_session_v1* /*session*/, std::uint32_t width, std::uint32_t height) {
            auto* pending = static_cast<ScreencopyCapturePending*>(data);
            if (pending == nullptr) {
              return;
            }
            beginExtConstraints(pending);
            pending->constraintWidth = width;
            pending->constraintHeight = height;
          },
      .shm_format =
          [](void* data, ext_image_copy_capture_session_v1* /*session*/, std::uint32_t format) {
            auto* pending = static_cast<ScreencopyCapturePending*>(data);
            if (pending == nullptr) {
              return;
            }
            beginExtConstraints(pending);
            const int candidatePref = shmFormatPreference(format);
            if (candidatePref > 0
                && (!pending->hasFormat || candidatePref > shmFormatPreference(pending->constraintFormat))) {
              pending->constraintFormat = format;
              pending->hasFormat = true;
            }
          },
      .dmabuf_device = [](void* data, ext_image_copy_capture_session_v1* /*session*/,
                          wl_array* /*device*/) { beginExtConstraints(static_cast<ScreencopyCapturePending*>(data)); },
      .dmabuf_format =
          [](void* data, ext_image_copy_capture_session_v1* /*session*/, std::uint32_t /*format*/,
             wl_array* /*modifiers*/) { beginExtConstraints(static_cast<ScreencopyCapturePending*>(data)); },
      .done =
          [](void* data, ext_image_copy_capture_session_v1* /*session*/) {
            auto* pending = static_cast<ScreencopyCapturePending*>(data);
            if (pending == nullptr) {
              return;
            }
            pending->receivingConstraints = false;
            if (pending->extFrame == nullptr) {
              captureExtFrame(pending);
            }
          },
      .stopped =
          [](void* data, ext_image_copy_capture_session_v1* /*session*/) {
            auto* pending = static_cast<ScreencopyCapturePending*>(data);
            if (pending != nullptr && pending->owner != nullptr) {
              pending->owner->fail("output capture session stopped");
            }
          },
  };

} // namespace

ScreencopyCapture::ScreencopyCapture(WaylandConnection& wayland)
    : m_wayland(wayland), m_screencopy(wayland.extension<ScreencopyGlobals>()),
      m_imageCapture(wayland.extension<ImageCaptureGlobals>()) {}

ScreencopyCapture::~ScreencopyCapture() { destroyPending(); }

bool ScreencopyCapture::supported(WaylandConnection& wayland) {
  return hasImageCopyCaptureSupport(wayland, wayland.extension<ImageCaptureGlobals>())
      || hasWlrScreencopySupport(wayland, wayland.extension<ScreencopyGlobals>());
}

bool ScreencopyCapture::hasImageCopyCapture() const noexcept {
  return hasImageCopyCaptureSupport(m_wayland, m_imageCapture);
}

bool ScreencopyCapture::hasWlrScreencopy() const noexcept { return hasWlrScreencopySupport(m_wayland, m_screencopy); }

bool ScreencopyCapture::available() const noexcept { return hasImageCopyCapture() || hasWlrScreencopy(); }

bool ScreencopyCapture::startWlrCapture(wl_output* output, std::optional<LogicalRect> region, bool overlayCursor) {
  auto* manager = m_screencopy.manager();
  if (manager == nullptr || output == nullptr) {
    return false;
  }

  m_pending = std::make_unique<ScreencopyCapturePending>();
  m_pending->owner = this;
  m_pending->output = output;
  m_pending->region = region;
  m_pending->overlayCursor = overlayCursor;

  if (region.has_value() && region->width > 0 && region->height > 0) {
    m_pending->croppedToRegion = true;
    m_pending->frame = zwlr_screencopy_manager_v1_capture_output_region(
        manager, overlayCursor ? 1 : 0, output, region->x, region->y, region->width, region->height
    );
  } else {
    m_pending->frame = zwlr_screencopy_manager_v1_capture_output(manager, overlayCursor ? 1 : 0, output);
  }
  if (m_pending->frame == nullptr) {
    fail("failed to create screencopy frame");
    return true;
  }

  zwlr_screencopy_frame_v1_add_listener(m_pending->frame, &kFrameListener, m_pending.get());
  if (wl_display_flush(wayland().display()) < 0 && errno != EAGAIN) {
    fail("failed to submit screencopy frame");
  }
  return true;
}

bool ScreencopyCapture::fallbackToWlrScreencopy() {
  if (!m_busy || m_pending == nullptr || !hasWlrScreencopy()) {
    return false;
  }
  wl_output* output = m_pending->output;
  const std::optional<LogicalRect> region = m_pending->region;
  const bool overlayCursor = m_pending->overlayCursor;
  destroyPending();
  return startWlrCapture(output, region, overlayCursor);
}

void ScreencopyCapture::capture(
    wl_output* output, std::optional<LogicalRect> region, bool overlayCursor, CompletionCallback onComplete
) {
  if (m_busy) {
    if (onComplete) {
      onComplete(std::nullopt, "capture already in progress");
    }
    return;
  }
  if (!available() || output == nullptr) {
    if (onComplete) {
      onComplete(std::nullopt, "screencopy unavailable");
    }
    return;
  }

  destroyPending();

  m_busy = true;
  m_onComplete = std::move(onComplete);

  if (hasImageCopyCapture()) {
    m_pending = std::make_unique<ScreencopyCapturePending>();
    m_pending->owner = this;
    m_pending->output = output;
    m_pending->region = region;
    m_pending->overlayCursor = overlayCursor;
    m_pending->extSource =
        ext_output_image_capture_source_manager_v1_create_source(m_imageCapture.outputSourceManager(), output);
    if (m_pending->extSource == nullptr) {
      fail("failed to create output capture source");
      return;
    }

    const std::uint32_t options =
        overlayCursor ? static_cast<std::uint32_t>(EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS) : 0U;
    m_pending->extSession = ext_image_copy_capture_manager_v1_create_session(
        m_imageCapture.copyCaptureManager(), m_pending->extSource, options
    );
    if (m_pending->extSession == nullptr
        || ext_image_copy_capture_session_v1_add_listener(m_pending->extSession, &kExtSessionListener, m_pending.get())
            != 0) {
      fail("failed to create output capture session");
      return;
    }
    if (wl_display_flush(wayland().display()) < 0 && errno != EAGAIN) {
      fail("failed to submit output capture session");
    }
    return;
  }

  if (!startWlrCapture(output, region, overlayCursor)) {
    fail("screencopy manager missing");
  }
}

void ScreencopyCapture::cancelInFlight() {
  destroyPending();
  m_busy = false;
  m_onComplete = {};
}

void ScreencopyCapture::fail(std::string message) {
  destroyPending();
  m_busy = false;
  auto onComplete = std::exchange(m_onComplete, {});
  if (onComplete) {
    onComplete(std::nullopt, std::move(message));
  }
}

void ScreencopyCapture::finish(ScreencopyImage image) {
  destroyPending();
  m_busy = false;
  auto onComplete = std::exchange(m_onComplete, {});
  if (onComplete) {
    onComplete(std::move(image), {});
  }
}

void ScreencopyCapture::destroyPending() {
  if (m_pending == nullptr) {
    return;
  }
  if (m_pending->extFrame != nullptr) {
    ext_image_copy_capture_frame_v1_destroy(m_pending->extFrame);
    m_pending->extFrame = nullptr;
  }
  if (m_pending->extSession != nullptr) {
    ext_image_copy_capture_session_v1_destroy(m_pending->extSession);
    m_pending->extSession = nullptr;
  }
  if (m_pending->extSource != nullptr) {
    ext_image_capture_source_v1_destroy(m_pending->extSource);
    m_pending->extSource = nullptr;
  }
  if (m_pending->frame != nullptr) {
    zwlr_screencopy_frame_v1_destroy(m_pending->frame);
    m_pending->frame = nullptr;
  }
  destroyShmBuffer(m_pending->pool, m_pending->buffer, m_pending->mapped, m_pending->mappedSize, m_pending->fd);
  m_pending.reset();
}
