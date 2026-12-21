#include "capture/screencopy_capture.h"
#include "capture/screencopy_util.h"
#include "capture/screenshot_capture.h"
#include "ext-image-capture-source-v1-test-server-protocol.h"
#include "ext-image-copy-capture-v1-test-server-protocol.h"
#include "shell/wayland/capture_globals.h"
#include "tests/test_check.h"
#include "wayland/wayland_connection.h"
#include "wlr-screencopy-unstable-v1-test-server-protocol.h"
#include "xdg-output-unstable-v1-test-server-protocol.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <print>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <wayland-client-core.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>

namespace {

  struct MockShmPool {
    void* mapped = MAP_FAILED;
    std::size_t size = 0;

    ~MockShmPool() {
      if (mapped != MAP_FAILED) {
        munmap(mapped, size);
      }
    }
  };

  struct MockShmBuffer {
    MockShmPool* pool = nullptr;
    std::int32_t offset = 0;
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::int32_t stride = 0;
    std::uint32_t format = 0;
  };

  struct CaptureCase {
    std::uint32_t outputTransform = WL_OUTPUT_TRANSFORM_NORMAL;
    std::uint32_t frameTransform = WL_OUTPUT_TRANSFORM_NORMAL;
    std::vector<std::uint32_t> extShmFormats = {WL_SHM_FORMAT_ARGB8888};
    bool advertiseWlr = false;
    std::uint32_t wlrShmFormat = WL_SHM_FORMAT_ARGB8888;
    bool sendSecondConstraintsBatch = false;
    std::int32_t outputWidth = 3;
    std::int32_t outputHeight = 2;
    std::int32_t logicalWidth = 3;
    std::int32_t logicalHeight = 2;
    std::int32_t bufferWidth = 3;
    std::int32_t bufferHeight = 2;
    bool overlayCursor = false;
  };

  std::uint32_t packXbgr2101010(std::uint8_t r8, std::uint8_t g8, std::uint8_t b8) {
    const std::uint32_t r10 = static_cast<std::uint32_t>(r8) << 2U;
    const std::uint32_t g10 = static_cast<std::uint32_t>(g8) << 2U;
    const std::uint32_t b10 = static_cast<std::uint32_t>(b8) << 2U;
    return (3U << 30U) | (b10 << 20U) | (g10 << 10U) | r10;
  }

  std::uint32_t packArgb8888(std::uint8_t r8, std::uint8_t g8, std::uint8_t b8) {
    return (0xFFU << 24U) | (static_cast<std::uint32_t>(r8) << 16U) | (static_cast<std::uint32_t>(g8) << 8U) | b8;
  }

  void fillPatternBuffer(const MockShmBuffer& buffer) {
    auto* pixels = static_cast<std::uint8_t*>(buffer.pool->mapped) + buffer.offset;
    for (int y = 0; y < buffer.height; ++y) {
      auto* row = pixels + static_cast<std::size_t>(y) * static_cast<std::size_t>(buffer.stride);
      for (int x = 0; x < buffer.width; ++x) {
        const auto r = static_cast<std::uint8_t>(x + (10 * y));
        const auto g = static_cast<std::uint8_t>(100 + x);
        const auto b = static_cast<std::uint8_t>(200 + y);
        const std::uint32_t encoded =
            buffer.format == WL_SHM_FORMAT_XBGR2101010 ? packXbgr2101010(r, g, b) : packArgb8888(r, g, b);
        std::memcpy(row + static_cast<std::size_t>(x) * 4U, &encoded, sizeof(encoded));
      }
    }
  }

  class MockImageCopyServer {
  public:
    explicit MockImageCopyServer(CaptureCase captureCase) : m_case(std::move(captureCase)) {
      const char* runtimeDir = std::getenv("XDG_RUNTIME_DIR");
      if (runtimeDir != nullptr) {
        m_previousRuntimeDir = runtimeDir;
      }
      const char* displayName = std::getenv("WAYLAND_DISPLAY");
      if (displayName != nullptr) {
        m_previousDisplayName = displayName;
      }
      const char* waylandSocket = std::getenv("WAYLAND_SOCKET");
      if (waylandSocket != nullptr) {
        m_previousWaylandSocket = waylandSocket;
      }

      char runtimeTemplate[] = "/tmp/noctalia-ext-capture-test-XXXXXX";
      const char* createdRuntimeDir = mkdtemp(runtimeTemplate);
      if (createdRuntimeDir == nullptr) {
        throw std::runtime_error(std::string("mkdtemp failed: ") + std::strerror(errno));
      }
      m_runtimeDir = createdRuntimeDir;

      try {
        setEnvironment("XDG_RUNTIME_DIR", m_runtimeDir);
        if (unsetenv("WAYLAND_SOCKET") != 0) {
          throw std::runtime_error(std::string("unsetenv failed for WAYLAND_SOCKET: ") + std::strerror(errno));
        }

        m_display = wl_display_create();
        if (m_display == nullptr) {
          throw std::runtime_error("wl_display_create failed");
        }

        const char* socketName = wl_display_add_socket_auto(m_display);
        if (socketName == nullptr) {
          throw std::runtime_error("wl_display_add_socket_auto failed");
        }
        setEnvironment("WAYLAND_DISPLAY", socketName);

        createGlobal(&wl_shm_interface, 1, &bindShm);
        createGlobal(&zxdg_output_manager_v1_interface, 3, &bindXdgOutputManager);
        createGlobal(&wl_output_interface, 4, &bindOutput);
        createGlobal(&ext_output_image_capture_source_manager_v1_interface, 1, &bindOutputSourceManager);
        createGlobal(&ext_image_copy_capture_manager_v1_interface, 1, &bindCopyCaptureManager);
        if (m_case.advertiseWlr) {
          createGlobal(&zwlr_screencopy_manager_v1_interface, 3, &bindWlrScreencopyManager);
        }

        m_serverThread = std::jthread([this](const std::stop_token& stopToken) { run(stopToken); });
      } catch (...) {
        cleanup();
        throw;
      }
    }

    ~MockImageCopyServer() { cleanup(); }

    MockImageCopyServer(const MockImageCopyServer&) = delete;
    MockImageCopyServer& operator=(const MockImageCopyServer&) = delete;

    std::uint32_t lastSessionOptions() const noexcept { return m_lastSessionOptions.load(); }
    std::uint32_t lastChosenFormat() const noexcept { return m_lastChosenFormat.load(); }
    int extSessionCount() const noexcept { return m_extSessionCount.load(); }
    int extFrameCount() const noexcept { return m_extFrameCount.load(); }
    int wlrCaptureCount() const noexcept { return m_wlrCaptureCount.load(); }

  private:
    using BindCallback = void (*)(wl_client*, void*, std::uint32_t, std::uint32_t);

    struct FrameState {
      MockImageCopyServer* server = nullptr;
      wl_resource* sessionResource = nullptr;
      MockShmBuffer* buffer = nullptr;
    };

    static void setEnvironment(const char* name, const std::string& value) {
      if (setenv(name, value.c_str(), 1) != 0) {
        throw std::runtime_error(std::string("setenv failed for ") + name + ": " + std::strerror(errno));
      }
    }

    static void restoreEnvironment(const char* name, const std::optional<std::string>& value) noexcept {
      if (value.has_value()) {
        static_cast<void>(setenv(name, value->c_str(), 1));
      } else {
        static_cast<void>(unsetenv(name));
      }
    }

    void createGlobal(const wl_interface* interface, int version, BindCallback bind) {
      if (wl_global_create(m_display, interface, version, this, bind) == nullptr) {
        throw std::runtime_error(std::string("wl_global_create failed for ") + interface->name);
      }
    }

    static wl_resource*
    createResource(wl_client* client, const wl_interface* interface, std::uint32_t version, std::uint32_t id) {
      auto* resource = wl_resource_create(client, interface, static_cast<int>(version), id);
      if (resource == nullptr) {
        wl_client_post_no_memory(client);
      }
      return resource;
    }

    static void destroyResource(wl_client* /*client*/, wl_resource* resource) { wl_resource_destroy(resource); }

    static void destroyBufferData(wl_resource* resource) {
      delete static_cast<MockShmBuffer*>(wl_resource_get_user_data(resource));
    }

    static void destroyPoolData(wl_resource* resource) {
      delete static_cast<MockShmPool*>(wl_resource_get_user_data(resource));
    }

    static void destroyFrameData(wl_resource* resource) {
      delete static_cast<FrameState*>(wl_resource_get_user_data(resource));
    }

    static void createBuffer(
        wl_client* client, wl_resource* poolResource, std::uint32_t id, std::int32_t offset, std::int32_t width,
        std::int32_t height, std::int32_t stride, std::uint32_t format
    ) {
      auto* pool = static_cast<MockShmPool*>(wl_resource_get_user_data(poolResource));
      auto* resource = createResource(client, &wl_buffer_interface, 1, id);
      if (resource == nullptr) {
        return;
      }
      auto* buffer = new MockShmBuffer{
          .pool = pool,
          .offset = offset,
          .width = width,
          .height = height,
          .stride = stride,
          .format = format,
      };
      static const struct wl_buffer_interface implementation = {
          .destroy = &destroyResource,
      };
      wl_resource_set_implementation(resource, &implementation, buffer, &destroyBufferData);
    }

    static void resizePool(wl_client* /*client*/, wl_resource* /*resource*/, std::int32_t /*size*/) {}

    static void
    createShmPool(wl_client* client, wl_resource* /*resource*/, std::uint32_t id, std::int32_t fd, std::int32_t size) {
      void* mapped = mmap(nullptr, static_cast<std::size_t>(size), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
      close(fd);
      if (mapped == MAP_FAILED) {
        wl_client_post_no_memory(client);
        return;
      }
      auto* resource = createResource(client, &wl_shm_pool_interface, 1, id);
      if (resource == nullptr) {
        munmap(mapped, static_cast<std::size_t>(size));
        return;
      }
      auto* pool = new MockShmPool{.mapped = mapped, .size = static_cast<std::size_t>(size)};
      static const struct wl_shm_pool_interface implementation = {
          .create_buffer = &createBuffer,
          .destroy = &destroyResource,
          .resize = &resizePool,
      };
      wl_resource_set_implementation(resource, &implementation, pool, &destroyPoolData);
    }

    static void bindShm(wl_client* client, void* data, std::uint32_t version, std::uint32_t id) {
      auto* self = static_cast<MockImageCopyServer*>(data);
      auto* resource = createResource(client, &wl_shm_interface, std::min(version, 1U), id);
      if (resource == nullptr) {
        return;
      }
      static const struct wl_shm_interface implementation = {
          .create_pool = &createShmPool,
      };
      wl_resource_set_implementation(resource, &implementation, self, nullptr);
      wl_shm_send_format(resource, WL_SHM_FORMAT_ARGB8888);
      wl_shm_send_format(resource, WL_SHM_FORMAT_XBGR2101010);
    }

    static void bindOutput(wl_client* client, void* data, std::uint32_t version, std::uint32_t id) {
      auto* self = static_cast<MockImageCopyServer*>(data);
      const std::uint32_t resourceVersion = std::min(version, 4U);
      auto* resource = createResource(client, &wl_output_interface, resourceVersion, id);
      if (resource == nullptr) {
        return;
      }
      static const struct wl_output_interface implementation = {
          .release = &destroyResource,
      };
      wl_resource_set_implementation(resource, &implementation, self, nullptr);
      wl_output_send_geometry(
          resource, 0, 0, 600, 340, WL_OUTPUT_SUBPIXEL_UNKNOWN, "Noctalia", "Mock output",
          static_cast<std::int32_t>(self->m_case.outputTransform)
      );
      wl_output_send_mode(
          resource, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, self->m_case.outputWidth,
          self->m_case.outputHeight, 60000
      );
      if (resourceVersion >= WL_OUTPUT_SCALE_SINCE_VERSION) {
        wl_output_send_scale(resource, 1);
      }
      if (resourceVersion >= WL_OUTPUT_NAME_SINCE_VERSION) {
        wl_output_send_name(resource, "MOCK-1");
        wl_output_send_description(resource, "Noctalia ext-image-copy-capture test output");
      }
      if (resourceVersion >= WL_OUTPUT_DONE_SINCE_VERSION) {
        wl_output_send_done(resource);
      }
    }

    static void
    getXdgOutput(wl_client* client, wl_resource* managerResource, std::uint32_t id, wl_resource* outputResource) {
      auto* self = static_cast<MockImageCopyServer*>(wl_resource_get_user_data(managerResource));
      const std::uint32_t resourceVersion = wl_resource_get_version(managerResource);
      auto* resource = createResource(client, &zxdg_output_v1_interface, resourceVersion, id);
      if (resource == nullptr) {
        return;
      }
      static const struct zxdg_output_v1_interface implementation = {
          .destroy = &destroyResource,
      };
      wl_resource_set_implementation(resource, &implementation, self, nullptr);
      zxdg_output_v1_send_logical_position(resource, 0, 0);
      zxdg_output_v1_send_logical_size(resource, self->m_case.logicalWidth, self->m_case.logicalHeight);
      zxdg_output_v1_send_name(resource, "MOCK-1");
      zxdg_output_v1_send_description(resource, "Noctalia ext-image-copy-capture test output");
      if (resourceVersion < ZXDG_OUTPUT_V1_DONE_SINCE_VERSION || resourceVersion < 3U) {
        zxdg_output_v1_send_done(resource);
      } else if (outputResource != nullptr) {
        wl_output_send_done(outputResource);
      }
    }

    static void bindXdgOutputManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id) {
      auto* self = static_cast<MockImageCopyServer*>(data);
      auto* resource = createResource(client, &zxdg_output_manager_v1_interface, std::min(version, 3U), id);
      if (resource == nullptr) {
        return;
      }
      static const struct zxdg_output_manager_v1_interface implementation = {
          .destroy = &destroyResource,
          .get_xdg_output = &getXdgOutput,
      };
      wl_resource_set_implementation(resource, &implementation, self, nullptr);
    }

    static void createOutputSource(
        wl_client* client, wl_resource* /*manager*/, std::uint32_t sourceId, wl_resource* /*output*/
    ) {
      auto* resource = createResource(client, &ext_image_capture_source_v1_interface, 1, sourceId);
      if (resource == nullptr) {
        return;
      }
      static const struct ext_image_capture_source_v1_interface implementation = {
          .destroy = &destroyResource,
      };
      wl_resource_set_implementation(resource, &implementation, nullptr, nullptr);
    }

    static void bindOutputSourceManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id) {
      auto* self = static_cast<MockImageCopyServer*>(data);
      auto* resource =
          createResource(client, &ext_output_image_capture_source_manager_v1_interface, std::min(version, 1U), id);
      if (resource == nullptr) {
        return;
      }
      static const struct ext_output_image_capture_source_manager_v1_interface implementation = {
          .create_source = &createOutputSource,
          .destroy = &destroyResource,
      };
      wl_resource_set_implementation(resource, &implementation, self, nullptr);
    }

    static void attachBuffer(wl_client* /*client*/, wl_resource* frameResource, wl_resource* bufferResource) {
      auto* state = static_cast<FrameState*>(wl_resource_get_user_data(frameResource));
      if (state != nullptr && bufferResource != nullptr) {
        state->buffer = static_cast<MockShmBuffer*>(wl_resource_get_user_data(bufferResource));
      }
    }

    static void damageBuffer(
        wl_client* /*client*/, wl_resource* /*frameResource*/, std::int32_t /*x*/, std::int32_t /*y*/,
        std::int32_t /*width*/, std::int32_t /*height*/
    ) {}

    static void captureFrame(wl_client* /*client*/, wl_resource* frameResource) {
      auto* state = static_cast<FrameState*>(wl_resource_get_user_data(frameResource));
      if (state == nullptr || state->server == nullptr || state->buffer == nullptr || state->buffer->pool == nullptr) {
        ext_image_copy_capture_frame_v1_send_failed(
            frameResource, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN
        );
        return;
      }

      const auto& advertised = state->server->m_case.extShmFormats;
      const bool formatAdvertised = std::ranges::find(advertised, state->buffer->format) != advertised.end();
      if (!formatAdvertised
          || state->buffer->width != state->server->m_case.bufferWidth
          || state->buffer->height != state->server->m_case.bufferHeight) {
        ext_image_copy_capture_frame_v1_send_failed(
            frameResource, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS
        );
        return;
      }

      state->server->m_lastChosenFormat.store(state->buffer->format);

      if (state->server->m_case.sendSecondConstraintsBatch && state->sessionResource != nullptr) {
        // Send a second constraints batch while this frame is in flight; the client must not
        // spawn a duplicate frame or overwrite the submitted frame's geometry before ready.
        ext_image_copy_capture_session_v1_send_buffer_size(state->sessionResource, 9, 7);
        ext_image_copy_capture_session_v1_send_shm_format(state->sessionResource, WL_SHM_FORMAT_ARGB8888);
        ext_image_copy_capture_session_v1_send_done(state->sessionResource);
      }

      fillPatternBuffer(*state->buffer);
      ext_image_copy_capture_frame_v1_send_transform(frameResource, state->server->m_case.frameTransform);
      ext_image_copy_capture_frame_v1_send_damage(frameResource, 0, 0, state->buffer->width, state->buffer->height);
      ext_image_copy_capture_frame_v1_send_presentation_time(frameResource, 0, 1, 0);
      ext_image_copy_capture_frame_v1_send_ready(frameResource);
    }

    static void createSessionFrame(wl_client* client, wl_resource* sessionResource, std::uint32_t frameId) {
      auto* self = static_cast<MockImageCopyServer*>(wl_resource_get_user_data(sessionResource));
      self->m_extFrameCount.fetch_add(1);
      auto* resource = createResource(client, &ext_image_copy_capture_frame_v1_interface, 1, frameId);
      if (resource == nullptr) {
        return;
      }
      auto* state = new FrameState{.server = self, .sessionResource = sessionResource};
      static const struct ext_image_copy_capture_frame_v1_interface implementation = {
          .destroy = &destroyResource,
          .attach_buffer = &attachBuffer,
          .damage_buffer = &damageBuffer,
          .capture = &captureFrame,
      };
      wl_resource_set_implementation(resource, &implementation, state, &destroyFrameData);
    }

    static void createSession(
        wl_client* client, wl_resource* managerResource, std::uint32_t sessionId, wl_resource* /*source*/,
        std::uint32_t options
    ) {
      auto* self = static_cast<MockImageCopyServer*>(wl_resource_get_user_data(managerResource));
      self->m_extSessionCount.fetch_add(1);
      self->m_lastSessionOptions.store(options);

      auto* resource = createResource(client, &ext_image_copy_capture_session_v1_interface, 1, sessionId);
      if (resource == nullptr) {
        return;
      }
      static const struct ext_image_copy_capture_session_v1_interface implementation = {
          .create_frame = &createSessionFrame,
          .destroy = &destroyResource,
      };
      wl_resource_set_implementation(resource, &implementation, self, nullptr);

      ext_image_copy_capture_session_v1_send_buffer_size(
          resource, static_cast<std::uint32_t>(self->m_case.bufferWidth),
          static_cast<std::uint32_t>(self->m_case.bufferHeight)
      );
      for (const std::uint32_t format : self->m_case.extShmFormats) {
        ext_image_copy_capture_session_v1_send_shm_format(resource, format);
      }
      ext_image_copy_capture_session_v1_send_done(resource);
    }

    static void createPointerCursorSession(
        wl_client* client, wl_resource* /*managerResource*/, std::uint32_t /*sessionId*/, wl_resource* /*source*/,
        wl_resource* /*pointer*/
    ) {
      wl_client_post_no_memory(client);
    }

    static void bindCopyCaptureManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id) {
      auto* self = static_cast<MockImageCopyServer*>(data);
      auto* resource = createResource(client, &ext_image_copy_capture_manager_v1_interface, std::min(version, 1U), id);
      if (resource == nullptr) {
        return;
      }
      static const struct ext_image_copy_capture_manager_v1_interface implementation = {
          .create_session = &createSession,
          .create_pointer_cursor_session = &createPointerCursorSession,
          .destroy = &destroyResource,
      };
      wl_resource_set_implementation(resource, &implementation, self, nullptr);
    }

    static void wlrCopy(wl_client* /*client*/, wl_resource* frameResource, wl_resource* bufferResource) {
      auto* buffer = static_cast<MockShmBuffer*>(wl_resource_get_user_data(bufferResource));
      if (buffer == nullptr || buffer->pool == nullptr) {
        zwlr_screencopy_frame_v1_send_failed(frameResource);
        return;
      }
      fillPatternBuffer(*buffer);
      zwlr_screencopy_frame_v1_send_flags(frameResource, 0);
      zwlr_screencopy_frame_v1_send_ready(frameResource, 0, 1, 0);
    }

    static void wlrCopyWithDamage(wl_client* client, wl_resource* frameResource, wl_resource* bufferResource) {
      wlrCopy(client, frameResource, bufferResource);
    }

    static void createWlrFrame(wl_client* client, wl_resource* managerResource, std::uint32_t frameId) {
      auto* self = static_cast<MockImageCopyServer*>(wl_resource_get_user_data(managerResource));
      self->m_wlrCaptureCount.fetch_add(1);
      auto* resource = createResource(client, &zwlr_screencopy_frame_v1_interface, 3, frameId);
      if (resource == nullptr) {
        return;
      }
      static const struct zwlr_screencopy_frame_v1_interface implementation = {
          .copy = &wlrCopy,
          .destroy = &destroyResource,
          .copy_with_damage = &wlrCopyWithDamage,
      };
      wl_resource_set_implementation(resource, &implementation, self, nullptr);
      zwlr_screencopy_frame_v1_send_buffer(
          resource, self->m_case.wlrShmFormat, static_cast<std::uint32_t>(self->m_case.bufferWidth),
          static_cast<std::uint32_t>(self->m_case.bufferHeight),
          static_cast<std::uint32_t>(self->m_case.bufferWidth * 4)
      );
      zwlr_screencopy_frame_v1_send_buffer_done(resource);
    }

    static void wlrCaptureOutput(
        wl_client* client, wl_resource* managerResource, std::uint32_t frameId, std::int32_t /*overlayCursor*/,
        wl_resource* /*output*/
    ) {
      createWlrFrame(client, managerResource, frameId);
    }

    static void wlrCaptureOutputRegion(
        wl_client* client, wl_resource* managerResource, std::uint32_t frameId, std::int32_t /*overlayCursor*/,
        wl_resource* /*output*/, std::int32_t /*x*/, std::int32_t /*y*/, std::int32_t /*width*/, std::int32_t /*height*/
    ) {
      createWlrFrame(client, managerResource, frameId);
    }

    static void bindWlrScreencopyManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id) {
      auto* self = static_cast<MockImageCopyServer*>(data);
      auto* resource = createResource(client, &zwlr_screencopy_manager_v1_interface, std::min(version, 3U), id);
      if (resource == nullptr) {
        return;
      }
      static const struct zwlr_screencopy_manager_v1_interface implementation = {
          .capture_output = &wlrCaptureOutput,
          .capture_output_region = &wlrCaptureOutputRegion,
          .destroy = &destroyResource,
      };
      wl_resource_set_implementation(resource, &implementation, self, nullptr);
    }

    void run(const std::stop_token& stopToken) noexcept {
      auto* eventLoop = wl_display_get_event_loop(m_display);
      while (!stopToken.stop_requested()) {
        if (wl_event_loop_dispatch(eventLoop, 10) < 0 && errno != EINTR) {
          return;
        }
        wl_display_flush_clients(m_display);
      }
    }

    void cleanup() noexcept {
      if (m_serverThread.joinable()) {
        m_serverThread.request_stop();
        m_serverThread.join();
      }
      if (m_display != nullptr) {
        wl_display_destroy_clients(m_display);
        wl_display_destroy(m_display);
        m_display = nullptr;
      }
      restoreEnvironment("WAYLAND_DISPLAY", m_previousDisplayName);
      restoreEnvironment("XDG_RUNTIME_DIR", m_previousRuntimeDir);
      restoreEnvironment("WAYLAND_SOCKET", m_previousWaylandSocket);
      if (!m_runtimeDir.empty()) {
        static_cast<void>(rmdir(m_runtimeDir.c_str()));
        m_runtimeDir.clear();
      }
    }

    CaptureCase m_case;
    std::optional<std::string> m_previousRuntimeDir;
    std::optional<std::string> m_previousDisplayName;
    std::optional<std::string> m_previousWaylandSocket;
    std::string m_runtimeDir;
    wl_display* m_display = nullptr;
    std::jthread m_serverThread;
    std::atomic<std::uint32_t> m_lastSessionOptions = 0;
    std::atomic<std::uint32_t> m_lastChosenFormat = 0;
    std::atomic<int> m_extSessionCount = 0;
    std::atomic<int> m_extFrameCount = 0;
    std::atomic<int> m_wlrCaptureCount = 0;
  };

  std::vector<std::uint8_t> channel(const std::vector<std::uint8_t>& rgba, std::size_t offset) {
    std::vector<std::uint8_t> values;
    values.reserve(rgba.size() / 4U);
    for (std::size_t i = offset; i < rgba.size(); i += 4U) {
      values.push_back(rgba[i]);
    }
    return values;
  }

  void checkExtPreferredAnd10Bit() {
    bool supported = false;
    bool captured = false;
    bool oriented = false;
    std::uint32_t sessionOptions = 0;
    std::uint32_t chosenFormat = 0;
    int extSessions = 0;
    int wlrCaptures = 0;
    ScreencopyImage result;
    std::string error;

    {
      MockImageCopyServer server(
          CaptureCase{
              .outputTransform = WL_OUTPUT_TRANSFORM_180,
              .frameTransform = WL_OUTPUT_TRANSFORM_NORMAL,
              .extShmFormats = {WL_SHM_FORMAT_XBGR2101010},
              .advertiseWlr = true,
              .overlayCursor = true,
          }
      );
      WaylandConnection wayland;
      wayland.extension<ImageCaptureGlobals>();
      wayland.extension<ScreencopyGlobals>();
      TEST_CHECK(wayland.connect());

      supported = ScreencopyCapture::supported(wayland);
      ScreencopyCapture capture(wayland);
      const auto status =
          screencopy::captureOutputBlocking(capture, wayland, wayland.outputs().front().output, result, error, true);
      captured = status == screencopy::CaptureOutputStatus::Success;
      if (captured) {
        oriented = screencopy::orientCaptureNative(result, wayland, wayland.outputs().front().output);
      }
      sessionOptions = server.lastSessionOptions();
      chosenFormat = server.lastChosenFormat();
      extSessions = server.extSessionCount();
      wlrCaptures = server.wlrCaptureCount();
    }

    TEST_CHECK(supported);
    TEST_CHECK(captured);
    TEST_CHECK(oriented);
    TEST_CHECK(!result.frameTransform.has_value());
    TEST_CHECK(extSessions == 1 && wlrCaptures == 0);
    TEST_CHECK(chosenFormat == WL_SHM_FORMAT_XBGR2101010);
    TEST_CHECK(sessionOptions == static_cast<std::uint32_t>(EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS));
    TEST_CHECK(result.width == 3 && result.height == 2);
    TEST_CHECK(channel(result.rgba, 0) == std::vector<std::uint8_t>{0, 1, 2, 10, 11, 12});
    TEST_CHECK(channel(result.rgba, 1) == std::vector<std::uint8_t>{100, 101, 102, 100, 101, 102});
    TEST_CHECK(channel(result.rgba, 2) == std::vector<std::uint8_t>{200, 200, 200, 201, 201, 201});
    TEST_CHECK(channel(result.rgba, 3) == std::vector<std::uint8_t>{255, 255, 255, 255, 255, 255});
  }

  void checkFormatPreferenceAndMidFlightConstraints() {
    bool captured = false;
    bool oriented = false;
    std::uint32_t sessionOptions = 1;
    std::uint32_t chosenFormat = 0;
    int extFrames = 0;
    ScreencopyImage result;
    std::string error;

    {
      MockImageCopyServer server(
          CaptureCase{
              .outputTransform = WL_OUTPUT_TRANSFORM_90,
              .frameTransform = WL_OUTPUT_TRANSFORM_90,
              .extShmFormats = {WL_SHM_FORMAT_XBGR2101010, WL_SHM_FORMAT_ARGB8888},
              .sendSecondConstraintsBatch = true,
              .overlayCursor = false,
          }
      );
      WaylandConnection wayland;
      wayland.extension<ImageCaptureGlobals>();
      TEST_CHECK(wayland.connect());

      ScreencopyCapture capture(wayland);
      const auto status =
          screencopy::captureOutputBlocking(capture, wayland, wayland.outputs().front().output, result, error, false);
      captured = status == screencopy::CaptureOutputStatus::Success;
      if (captured) {
        oriented = screencopy::orientCaptureNative(result, wayland, wayland.outputs().front().output);
      }
      sessionOptions = server.lastSessionOptions();
      chosenFormat = server.lastChosenFormat();
      extFrames = server.extFrameCount();
    }

    TEST_CHECK(captured);
    TEST_CHECK(oriented);
    TEST_CHECK(sessionOptions == 0U);
    TEST_CHECK(chosenFormat == WL_SHM_FORMAT_ARGB8888);
    TEST_CHECK(extFrames == 1);
    TEST_CHECK(result.width == 2 && result.height == 3);
    TEST_CHECK(channel(result.rgba, 0) == std::vector<std::uint8_t>{10, 0, 11, 1, 12, 2});
  }

  void checkDmabufOnlyFallbackToWlr() {
    bool captured = false;
    int extSessions = 0;
    int wlrCaptures = 0;
    ScreencopyImage result;
    std::string error;

    {
      MockImageCopyServer server(
          CaptureCase{
              .outputTransform = WL_OUTPUT_TRANSFORM_NORMAL,
              .extShmFormats = {},
              .advertiseWlr = true,
          }
      );
      WaylandConnection wayland;
      wayland.extension<ImageCaptureGlobals>();
      wayland.extension<ScreencopyGlobals>();
      TEST_CHECK(wayland.connect());

      ScreencopyCapture capture(wayland);
      const auto status =
          screencopy::captureOutputBlocking(capture, wayland, wayland.outputs().front().output, result, error, false);
      captured = status == screencopy::CaptureOutputStatus::Success;
      extSessions = server.extSessionCount();
      wlrCaptures = server.wlrCaptureCount();
    }

    TEST_CHECK(captured);
    TEST_CHECK(extSessions == 1 && wlrCaptures == 1);
    TEST_CHECK(result.width == 3 && result.height == 2);
    TEST_CHECK(channel(result.rgba, 0) == std::vector<std::uint8_t>{0, 1, 2, 10, 11, 12});
  }

  void checkDmabufOnlyFailsWithoutWlr() {
    bool failed = false;
    std::string error;

    {
      MockImageCopyServer server(
          CaptureCase{
              .outputTransform = WL_OUTPUT_TRANSFORM_NORMAL,
              .extShmFormats = {},
              .advertiseWlr = false,
          }
      );
      WaylandConnection wayland;
      wayland.extension<ImageCaptureGlobals>();
      TEST_CHECK(wayland.connect());

      ScreencopyCapture capture(wayland);
      ScreencopyImage result;
      const auto status =
          screencopy::captureOutputBlocking(capture, wayland, wayland.outputs().front().output, result, error, false);
      failed = status == screencopy::CaptureOutputStatus::CaptureFailed;
    }

    TEST_CHECK(failed);
    TEST_CHECK(error.contains("no supported shared-memory format"));
  }

  void checkRegionCropAfterOrientationWithoutCursor() {
    bool finished = false;
    std::optional<capture::ScreenshotImage> captured;
    std::string error;

    {
      // Raw 3x2 buffer rotated 90 degrees -> upright 2x3 matching logical 2x3; crop (1, 1, 1, 2).
      MockImageCopyServer server(
          CaptureCase{
              .outputTransform = WL_OUTPUT_TRANSFORM_90,
              .frameTransform = WL_OUTPUT_TRANSFORM_90,
              .extShmFormats = {WL_SHM_FORMAT_ARGB8888},
              .outputWidth = 3,
              .outputHeight = 2,
              .logicalWidth = 2,
              .logicalHeight = 3,
              .bufferWidth = 3,
              .bufferHeight = 2,
          }
      );
      WaylandConnection wayland;
      wayland.extension<ImageCaptureGlobals>();
      TEST_CHECK(wayland.connect());
      TEST_CHECK(wl_display_roundtrip(wayland.display()) >= 0);

      ScreenshotCapture capture(wayland);
      capture.capture(
          wayland.outputs().front().output, LogicalRect{.x = 1, .y = 1, .width = 1, .height = 2}, false, false,
          [&](std::optional<capture::ScreenshotImage> image, std::string err) {
            finished = true;
            captured = std::move(image);
            error = std::move(err);
          }
      );

      const std::array targets{wayland::DispatchTarget{.connection = &wayland, .role = "capture"}};
      const auto dispatch = wayland::dispatchUntil(
          targets, std::chrono::steady_clock::now() + screencopy::kBlockingCaptureTimeout,
          [&finished] { return finished; }
      );
      TEST_CHECK(dispatch.status == wayland::DispatchStatus::Completed);
    }

    if (!captured.has_value()) {
      std::println(stderr, "checkRegionCropAfterOrientationWithoutCursor failed: {}", error);
    }
    TEST_CHECK(finished);
    TEST_CHECK(captured.has_value());
    TEST_CHECK(captured->image.width == 1 && captured->image.height == 2);
    // Upright 2x3 reds are {10, 0, 11, 1, 12, 2}; column x=1, rows y=1..2 gives {1, 2}.
    TEST_CHECK(channel(captured->image.rgba, 0) == std::vector<std::uint8_t>{1, 2});
  }

} // namespace

int main() {
  checkExtPreferredAnd10Bit();
  checkFormatPreferenceAndMidFlightConstraints();
  checkDmabufOnlyFallbackToWlr();
  checkDmabufOnlyFailsWithoutWlr();
  checkRegionCropAfterOrientationWithoutCursor();
  return 0;
}
