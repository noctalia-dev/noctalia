#include "fractional-scale-v1-client-protocol.h"
#include "render/backend/render_backend.h"
#include "render/render_context.h"
#include "render/render_target.h"
#include "tests/test_check.h"
#include "viewporter-client-protocol.h"
#include "wayland/surface.h"
#include "wayland/wayland_connection.h"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>
#include <vector>
#include <wayland-client.h>

class RenderContextTestAccess {
public:
  static void setBackend(RenderContext& context, std::unique_ptr<RenderBackend> backend) {
    context.m_backend = std::move(backend);
  }
  static void setGraphicsResetPending(RenderContext& context, bool pending) {
    context.m_graphicsResetPending = pending;
  }
};

class SurfaceTestAccess {
public:
  static void setProtocolObjects(
      Surface& surface, wl_surface* wlSurface, wp_viewport* viewport, wp_fractional_scale_v1* fractionalScale
  ) {
    surface.m_surface = wlSurface;
    surface.m_viewport = viewport;
    surface.m_fractionalScale = fractionalScale;
    surface.m_preferredScaleNumerator = 150;
  }
  static wl_fixed_t sourceWidth(const Surface& surface) { return surface.m_viewportSourceWidth; }
  static wl_fixed_t sourceHeight(const Surface& surface) { return surface.m_viewportSourceHeight; }
};

namespace {
  class TestSurface : public Surface {
  public:
    using Surface::onConfigure;
    using Surface::render;
    using Surface::setBufferScale;
    using Surface::Surface;
    bool initialize() override { return true; }
  };

  class TestSurfaceTarget : public RenderSurfaceTarget {
  public:
    void resize(std::uint32_t width, std::uint32_t height) override {
      bufferWidth = width;
      bufferHeight = height;
    }
    void destroy() override {}
    bool isReady() const noexcept override { return true; }
    std::uint32_t bufferWidth = 0;
    std::uint32_t bufferHeight = 0;
  };

  class TestBackend : public RenderBackend {
  public:
    bool beginSucceeds = true;
    bool swapSucceeds = true;
    int ends = 0;
    wl_surface* surface = nullptr;

    void initialize(GlSharedContext&) override {}
    void cleanup() override {}
    bool makeCurrent(RenderTarget&) override { return true; }
    bool makeCurrentNoSurface() override { return true; }
    bool beginFrame(RenderTarget&) override { return beginSucceeds; }
    bool endFrame(RenderTarget&) override {
      ++ends;
      if (swapSucceeds) {
        wl_surface_commit(surface);
      }
      return swapSucceeds;
    }
    RenderGraphicsResetStatus graphicsResetStatus() override { return RenderGraphicsResetStatus::NoError; }
    void invalidateGpuResources() override {}
    void abandonAfterGraphicsReset() noexcept override {}
    std::unique_ptr<RenderSurfaceTarget> createSurfaceTarget(wl_surface*) override {
      return std::make_unique<TestSurfaceTarget>();
    }
    std::unique_ptr<RenderFramebuffer> createFramebuffer(std::uint32_t, std::uint32_t) override { return nullptr; }
    void bindFramebuffer(const RenderFramebuffer&) override {}
    void bindDefaultFramebuffer() override {}
    void setViewport(std::uint32_t, std::uint32_t) override {}
    void clear(Color) override {}
    void setBlendMode(RenderBlendMode) override {}
    int maxTextureSize() override { return 0; }
    void setScissor(RenderScissor) override {}
    void disableScissor() override {}
    void drawRect(float, float, float, float, const RoundedRectStyle&, const Mat3&) override {}
    void drawImage(const RenderImageDraw&) override {}
    void drawGlyph(const RenderGlyphDraw&) override {}
    void drawSpinner(float, float, float, float, const SpinnerStyle&, const Mat3&) override {}
    void drawFullscreenTexture(TextureId, bool) override {}
    void drawFullscreenTint(Color) override {}
    void drawFramebufferBlur(TextureId, std::uint32_t, std::uint32_t, float, float, float) override {}
    TextureManager& textureManager() override { std::abort(); }
  };

  struct Source {
    wl_fixed_t x = wl_fixed_from_int(-1);
    wl_fixed_t y = wl_fixed_from_int(-1);
    wl_fixed_t width = wl_fixed_from_int(-1);
    wl_fixed_t height = wl_fixed_from_int(-1);
    bool operator==(const Source&) const = default;
  };

  class Wire {
  public:
    Wire() {
      int sockets[2];
      TEST_CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0);
      m_peer = sockets[0];
      m_display = wl_display_connect_to_fd(sockets[1]);
      TEST_CHECK(m_display != nullptr);
      m_registry = wl_display_get_registry(m_display);
    }
    ~Wire() {
      wl_registry_destroy(m_registry);
      wl_display_disconnect(m_display);
      close(m_peer);
    }
    template <typename T> T* bind(const wl_interface& interface, std::uint32_t name) {
      return static_cast<T*>(wl_registry_bind(m_registry, name, &interface, 1));
    }
    void track(wl_surface* surface, wp_viewport* viewport) {
      m_surfaceId = wl_proxy_get_id(reinterpret_cast<wl_proxy*>(surface));
      m_viewportId = wl_proxy_get_id(reinterpret_cast<wl_proxy*>(viewport));
    }
    void pump() {
      TEST_CHECK(wl_display_flush(m_display) >= 0);
      std::array<char, 4096> buffer{};
      for (;;) {
        const auto count = recv(m_peer, buffer.data(), buffer.size(), MSG_DONTWAIT);
        if (count < 0) {
          TEST_CHECK(errno == EAGAIN || errno == EWOULDBLOCK);
          break;
        }
        TEST_CHECK(count > 0);
        m_bytes.insert(m_bytes.end(), buffer.begin(), buffer.begin() + count);
      }
      std::size_t offset = 0;
      while (offset + 8 <= m_bytes.size()) {
        std::uint32_t id = 0, header = 0;
        std::memcpy(&id, m_bytes.data() + offset, 4);
        std::memcpy(&header, m_bytes.data() + offset + 4, 4);
        const std::uint32_t size = header >> 16;
        const std::uint32_t opcode = header & 0xffff;
        TEST_CHECK(size >= 8);
        if (offset + size > m_bytes.size()) {
          break;
        }
        if (id == m_viewportId && opcode == WP_VIEWPORT_SET_SOURCE) {
          TEST_CHECK(size == 24);
          std::memcpy(&pending, m_bytes.data() + offset + 8, 16);
          sources.push_back(pending);
          ++sourceRequests;
        } else if (id == m_viewportId && opcode == WP_VIEWPORT_SET_DESTINATION) {
          TEST_CHECK(size == 16);
          std::memcpy(&destinationWidth, m_bytes.data() + offset + 8, 4);
          std::memcpy(&destinationHeight, m_bytes.data() + offset + 12, 4);
        } else if (id == m_surfaceId && opcode == WL_SURFACE_COMMIT) {
          committed = pending;
          ++commits;
        }
        offset += size;
      }
      m_bytes.erase(m_bytes.begin(), m_bytes.begin() + static_cast<std::ptrdiff_t>(offset));
    }
    Source pending;
    Source committed;
    std::vector<Source> sources;
    std::int32_t destinationWidth = 0;
    std::int32_t destinationHeight = 0;
    int sourceRequests = 0;
    int commits = 0;

  private:
    int m_peer = -1;
    wl_display* m_display = nullptr;
    wl_registry* m_registry = nullptr;
    std::uint32_t m_surfaceId = 0;
    std::uint32_t m_viewportId = 0;
    std::vector<char> m_bytes;
  };
} // namespace

int main() {
  Wire wire;
  auto* wlSurface = wire.bind<wl_surface>(wl_surface_interface, 1);
  auto* viewport = wire.bind<wp_viewport>(wp_viewport_interface, 2);
  auto* fractionalScale = wire.bind<wp_fractional_scale_v1>(wp_fractional_scale_v1_interface, 3);
  wire.track(wlSurface, viewport);

  WaylandConnection connection;
  RenderContext context;
  RenderTarget unusedTarget;
  TEST_CHECK(!context.renderScene(unusedTarget, nullptr));
  auto backend = std::make_unique<TestBackend>();
  auto* backendPtr = backend.get();
  backendPtr->surface = wlSurface;
  RenderContextTestAccess::setBackend(context, std::move(backend));
  RenderContextTestAccess::setGraphicsResetPending(context, true);
  TEST_CHECK(!context.renderScene(unusedTarget, nullptr));
  TEST_CHECK(backendPtr->ends == 0);
  RenderContextTestAccess::setGraphicsResetPending(context, false);
  {
    TestSurface surface(connection);
    SurfaceTestAccess::setProtocolObjects(surface, wlSurface, viewport, fractionalScale);
    surface.setRenderContext(&context);
    surface.onConfigure(3, 2);
    TEST_CHECK(surface.renderTarget().bufferWidth() == 128);
    TEST_CHECK(surface.renderTarget().bufferHeight() == 3);
    auto* target = static_cast<TestSurfaceTarget*>(surface.renderTarget().surfaceTarget());
    TEST_CHECK(target->bufferWidth == 128);
    TEST_CHECK(target->bufferHeight == 3);
    wire.pump();
    TEST_CHECK(wire.destinationWidth == 3);
    TEST_CHECK(wire.destinationHeight == 2);

    backendPtr->beginSucceeds = false;
    surface.render();
    wl_surface_commit(wlSurface);
    wire.pump();
    TEST_CHECK(backendPtr->ends == 0);
    TEST_CHECK(wire.sourceRequests == 2);
    TEST_CHECK(wire.committed == Source{});
    const Source first{
        wl_fixed_from_int(0), wl_fixed_from_int(0), wl_fixed_from_double(3.75), wl_fixed_from_double(2.5)
    };
    TEST_CHECK(wire.sources[0] == first);
    TEST_CHECK(wire.sources[1] == Source{});
    TEST_CHECK(SurfaceTestAccess::sourceWidth(surface) == 0);
    TEST_CHECK(SurfaceTestAccess::sourceHeight(surface) == 0);

    surface.render();
    wl_surface_commit(wlSurface);
    wire.pump();
    TEST_CHECK(wire.sourceRequests == 4);
    TEST_CHECK(wire.sources[2] == first);
    TEST_CHECK(wire.sources[3] == Source{});
    TEST_CHECK(wire.committed == Source{});
    TEST_CHECK(SurfaceTestAccess::sourceWidth(surface) == 0);
    TEST_CHECK(SurfaceTestAccess::sourceHeight(surface) == 0);

    backendPtr->beginSucceeds = true;
    backendPtr->swapSucceeds = false;
    surface.render();
    wl_surface_commit(wlSurface);
    wire.pump();
    TEST_CHECK(wire.sourceRequests == 6);
    TEST_CHECK(wire.sources[4] == first);
    TEST_CHECK(wire.sources[5] == Source{});
    TEST_CHECK(wire.committed == Source{});
    TEST_CHECK(SurfaceTestAccess::sourceWidth(surface) == 0);
    TEST_CHECK(SurfaceTestAccess::sourceHeight(surface) == 0);

    backendPtr->swapSucceeds = true;
    surface.render();
    wire.pump();
    TEST_CHECK(wire.committed == first);
    TEST_CHECK(SurfaceTestAccess::sourceWidth(surface) == first.width);
    TEST_CHECK(SurfaceTestAccess::sourceHeight(surface) == first.height);

    surface.onConfigure(9, 3);
    TEST_CHECK(surface.renderTarget().bufferWidth() == 128);
    TEST_CHECK(surface.renderTarget().bufferHeight() == 4);
    backendPtr->beginSucceeds = false;
    const int requestsBeforeFailure = wire.sourceRequests;
    surface.render();
    wl_surface_commit(wlSurface);
    wire.pump();
    const Source second{
        wl_fixed_from_int(0), wl_fixed_from_int(0), wl_fixed_from_double(11.25), wl_fixed_from_double(3.75)
    };
    TEST_CHECK(wire.sourceRequests == requestsBeforeFailure + 2);
    TEST_CHECK(wire.sources[requestsBeforeFailure] == second);
    TEST_CHECK(wire.sources[requestsBeforeFailure + 1] == first);
    TEST_CHECK(wire.committed == first);
    TEST_CHECK(SurfaceTestAccess::sourceWidth(surface) == first.width);
    TEST_CHECK(SurfaceTestAccess::sourceHeight(surface) == first.height);

    backendPtr->beginSucceeds = true;
    backendPtr->swapSucceeds = false;
    surface.render();
    wl_surface_commit(wlSurface);
    wire.pump();
    TEST_CHECK(wire.committed == first);
    TEST_CHECK(SurfaceTestAccess::sourceWidth(surface) == first.width);
    TEST_CHECK(SurfaceTestAccess::sourceHeight(surface) == first.height);

    RenderContextTestAccess::setGraphicsResetPending(context, true);
    surface.render();
    wl_surface_commit(wlSurface);
    wire.pump();
    TEST_CHECK(wire.committed == first);
    TEST_CHECK(SurfaceTestAccess::sourceWidth(surface) == first.width);
    TEST_CHECK(SurfaceTestAccess::sourceHeight(surface) == first.height);
    RenderContextTestAccess::setGraphicsResetPending(context, false);

    const int requests = wire.sourceRequests;
    surface.onConfigure(3, 2);
    surface.render();
    wire.pump();
    TEST_CHECK(wire.sourceRequests == requests);

    surface.onConfigure(9, 3);
    backendPtr->swapSucceeds = true;
    surface.render();
    wire.pump();
    TEST_CHECK(wire.committed == second);
    TEST_CHECK(SurfaceTestAccess::sourceWidth(surface) == second.width);
    TEST_CHECK(SurfaceTestAccess::sourceHeight(surface) == second.height);

    surface.onPreferredFractionalScale(120);
    surface.onConfigure(276, 62);
    TEST_CHECK(surface.bufferWidthFor(276) == 276);
    TEST_CHECK(surface.renderTarget().bufferWidth() == 384);
    TEST_CHECK(target->bufferWidth == 384);
    TEST_CHECK(target->bufferHeight == 62);
    surface.render();
    wire.pump();
    const Source osd{0, 0, 276 * 256, 62 * 256};
    TEST_CHECK(wire.committed == osd);
    TEST_CHECK(wire.destinationWidth == 276);
    TEST_CHECK(wire.destinationHeight == 62);

    surface.onConfigure(128, 62);
    TEST_CHECK(target->bufferWidth == 128);
    surface.onConfigure(129, 62);
    TEST_CHECK(target->bufferWidth == 256);
    surface.onPreferredFractionalScale(150);
    surface.onConfigure(276, 62);
    TEST_CHECK(target->bufferWidth == 384);
    TEST_CHECK(target->bufferHeight == 78);
    surface.render();
    wire.pump();
    const Source fractional{0, 0, 345 * 256, 19840};
    TEST_CHECK(wire.committed == fractional);
    TEST_CHECK(wire.destinationWidth == 276);
    TEST_CHECK(wire.destinationHeight == 62);
  }
  {
    TestSurface surface(connection);
    auto* unscaledSurface = wire.bind<wl_surface>(wl_surface_interface, 4);
    SurfaceTestAccess::setProtocolObjects(surface, unscaledSurface, nullptr, nullptr);
    surface.setBufferScale(2);
    surface.setRenderContext(&context);
    surface.onConfigure(276, 62);
    auto* target = static_cast<TestSurfaceTarget*>(surface.renderTarget().surfaceTarget());
    TEST_CHECK(target->bufferWidth == 552);
    TEST_CHECK(target->bufferHeight == 124);
  }
  return 0;
}
