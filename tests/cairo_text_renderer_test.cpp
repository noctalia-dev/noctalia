#include "render/backend/render_backend.h"
#include "render/core/mat3.h"
#include "render/core/render_math.h"
#include "render/core/texture_manager.h"
#include "render/text/cairo_text_renderer.h"
#include "tests/test_check.h"

#include <array>
#include <cmath>
#include <memory>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <wayland-util.h>

namespace {

  class StubTextureManager final : public TextureManager {
  public:
    TextureHandle loadFromRgba(const std::uint8_t*, int, int, bool) override { return {}; }
    TextureHandle loadFromRaw(const std::uint8_t*, std::size_t, int, int, int, PixmapFormat, bool) override {
      return {};
    }
    TextureHandle
    loadFromPixels(const std::uint8_t*, int width, int height, TextureDataFormat, TextureFilter, bool) override {
      return TextureHandle{.id = TextureId{1}, .width = width, .height = height, .generation = 1};
    }
    TextureHandle createEmpty(int, int, TextureDataFormat, TextureFilter) override { return {}; }
    bool replace(TextureHandle&, const std::uint8_t*, int, int, TextureDataFormat, TextureFilter, bool) override {
      return false;
    }
    bool updateSubImage(TextureHandle&, const std::uint8_t*, int, int, int, int, TextureDataFormat) override {
      return false;
    }
    void unload(TextureHandle& handle) override { handle = {}; }
    void cleanup() override {}
    void abandonGpuResources() noexcept override {}
    void probeExtensions() override {}
  };

  class RecordingBackend final : public RenderBackend {
  public:
    explicit RecordingBackend(TextureManager& textures) : m_textures(textures) {}

    void initialize(GlSharedContext&) override {}
    void cleanup() override {}
    bool makeCurrent(RenderTarget&) override { return true; }
    bool makeCurrentNoSurface() override { return true; }
    bool beginFrame(RenderTarget&) override { return true; }
    void endFrame(RenderTarget&) override {}
    RenderGraphicsResetStatus graphicsResetStatus() override { return RenderGraphicsResetStatus::NoError; }
    void invalidateGpuResources() override {}
    void abandonAfterGraphicsReset() noexcept override {}
    std::unique_ptr<RenderSurfaceTarget> createSurfaceTarget(wl_surface*) override { return nullptr; }
    std::unique_ptr<RenderFramebuffer> createFramebuffer(std::uint32_t, std::uint32_t) override { return nullptr; }
    void bindFramebuffer(const RenderFramebuffer&) override {}
    void bindDefaultFramebuffer() override {}
    void setViewport(std::uint32_t, std::uint32_t) override {}
    void clear(Color) override {}
    void setBlendMode(RenderBlendMode) override {}
    int maxTextureSize() override { return 2048; }
    void setScissor(RenderScissor) override {}
    void disableScissor() override {}
    void drawRect(float, float, float, float, const RoundedRectStyle&, const Mat3&) override {}
    void drawImage(const RenderImageDraw&) override {}
    void drawGlyph(const RenderGlyphDraw& draw) override { lastGlyph = draw; }
    void drawSpinner(float, float, float, float, const SpinnerStyle&, const Mat3&) override {}
    void drawFullscreenTexture(TextureId, bool) override {}
    void drawFullscreenTint(Color) override {}
    void drawFramebufferBlur(TextureId, std::uint32_t, std::uint32_t, float, float, float) override {}
    TextureManager& textureManager() override { return m_textures; }

    std::optional<RenderGlyphDraw> lastGlyph;

  private:
    TextureManager& m_textures;
  };

  bool sameMetrics(const CairoTextRenderer::TextMetrics& lhs, const CairoTextRenderer::TextMetrics& rhs) {
    constexpr float epsilon = 0.0001F;
    return std::abs(lhs.width - rhs.width) < epsilon
        && std::abs(lhs.top - rhs.top) < epsilon
        && std::abs(lhs.bottom - rhs.bottom) < epsilon
        && lhs.lineCount == rhs.lineCount;
  }

  // Wrapping-boundary cache correctness: a cached measurement at one width must
  // not reuse metrics computed for a different width.
  void wrappingBoundaryCase(CairoTextRenderer& renderer) {
    constexpr std::string_view text =
        "Error: Error while parsing table header: expected a comment or whitespace, saw 't'";
    constexpr float fontSize = 14.0F;
    const float naturalWidth = renderer.measure(1.0F, text, fontSize).width;
    constexpr std::array deltas{0.0005F, 0.001F, 0.002F, 0.003F, 0.004F, 0.006F};

    bool boundaryFound = false;
    for (const float delta : deltas) {
      renderer.notifyFontConfigChanged();
      const auto above = renderer.measure(1.0F, text, fontSize, {FontWeight::Normal}, naturalWidth + delta, 3);
      renderer.notifyFontConfigChanged();
      const auto expectedBelow = renderer.measure(1.0F, text, fontSize, {FontWeight::Normal}, naturalWidth - delta, 3);
      if (above.lineCount == expectedBelow.lineCount) {
        continue;
      }

      renderer.notifyFontConfigChanged();
      [[maybe_unused]] const auto cachedAbove =
          renderer.measure(1.0F, text, fontSize, {FontWeight::Normal}, naturalWidth + delta, 3);
      const auto cachedBelow = renderer.measure(1.0F, text, fontSize, {FontWeight::Normal}, naturalWidth - delta, 3);
      // The cached measurement below the boundary must not reuse metrics from above it.
      TEST_CHECK(cachedBelow.lineCount == expectedBelow.lineCount);
      boundaryFound = true;
      break;
    }

    TEST_CHECK(boundaryFound);
  }

  // The metrics cache is keyed by content scale: interleaving 1.0x and 1.25x
  // measurements of the same text must return per-scale-repeatable results, and
  // an intervening call at the other scale must not corrupt the cached result.
  void scaleKeyedCacheCase(CairoTextRenderer& renderer) {
    constexpr std::string_view text = "The quick brown fox";
    constexpr float fontSize = 16.0F;

    const auto oneA = renderer.measure(1.0F, text, fontSize);
    const auto hiA = renderer.measure(1.25F, text, fontSize);
    const auto oneB = renderer.measure(1.0F, text, fontSize); // cache hit at 1.0x
    const auto hiB = renderer.measure(1.25F, text, fontSize); // cache hit at 1.25x

    TEST_CHECK(sameMetrics(oneA, oneB));
    TEST_CHECK(sameMetrics(hiA, hiB));
  }

  void middleEllipsisSpacingCase(CairoTextRenderer& renderer) {
    const TextFont font{.family = "monospace"};
    for (const float scale : {1.0F, 1.25F, 1.5F, 2.0F}) {
      const auto retained = renderer.measure(scale, "MMM…MMM", 14.0F, font);
      const auto glyph = renderer.measure(scale, "M", 14.0F, font);
      const float budget = retained.width + glyph.width * 0.5F;
      const auto text = std::string(40, 'M');
      const auto compact =
          renderer.measure(scale, text, 14.0F, font, budget, 1, TextAlign::Start, TextEllipsize::Middle);
      TEST_CHECK(std::abs(compact.width - retained.width) < 0.01F);
      TEST_CHECK(compact.lineCount == 1);
      TEST_CHECK(sameMetrics(
          compact, renderer.measure(scale, text, 14.0F, font, budget, 1, TextAlign::Start, TextEllipsize::Middle)
      ));
      for (const auto mode : {TextEllipsize::Start, TextEllipsize::End}) {
        const auto normal = renderer.measure(scale, text, 14.0F, font, budget, 1, TextAlign::Start, mode);
        TEST_CHECK(std::abs(normal.width - budget) < 0.01F);
      }
      const auto spaces = renderer.measure(scale, "MMM MMM", 14.0F, font);
      const auto unchanged = renderer.measure(
          scale, "MMM MMM", 14.0F, font, spaces.width + 20.0F, 1, TextAlign::Start, TextEllipsize::Middle
      );
      TEST_CHECK(sameMetrics(spaces, unchanged));
    }
  }

  // A word far wider than the line fills every line with as many characters as fit, however long it is.
  void longWordWrapsEvenlyCase(CairoTextRenderer& renderer) {
    const TextFont font{.family = "monospace"};
    constexpr std::size_t kColumns = 60;
    const float width = renderer.measure(1.0F, std::string(kColumns, 'x'), 14.0F, font).width + 1.0F;
    for (const std::size_t length : {std::size_t{600}, std::size_t{8193}, std::size_t{20000}}) {
      const auto metrics = renderer.measure(1.0F, std::string(length, 'x'), 14.0F, font, width);
      TEST_CHECK(metrics.lineCount == static_cast<int>((length + kColumns - 1) / kColumns));
      TEST_CHECK(metrics.width <= width);
    }
  }

  // Ceiled buffer extents paired with uniform renderScale projection keep
  // fixed logical positions on identical buffer pixels across resize steps.
  void fractionalScaleResizeStabilityCase() {
    constexpr std::uint32_t kDenom = 120U;
    constexpr std::array<std::uint32_t, 4> kNumerators{140U, 150U, 160U, 180U};
    constexpr float kFixedY = 24.3F;

    for (const std::uint32_t num : kNumerators) {
      const float scale = static_cast<float>(num) / static_cast<float>(kDenom);
      const double exactScale = static_cast<double>(num) / static_cast<double>(kDenom);
      float expectedBufferY = -1.0F;
      for (std::uint32_t logicalH = 500U; logicalH <= 520U; ++logicalH) {
        const auto bh = static_cast<std::uint32_t>(
            (static_cast<std::uint64_t>(logicalH) * static_cast<std::uint64_t>(num) + (kDenom - 1U)) / kDenom
        );
        TEST_CHECK(static_cast<double>(bh) >= static_cast<double>(logicalH) * exactScale);
        const wl_fixed_t srcH = wl_fixed_from_double(static_cast<double>(logicalH) * exactScale);
        TEST_CHECK(srcH <= wl_fixed_from_int(static_cast<int>(bh)));

        const float projH = static_cast<float>(bh) / scale;
        const float snappedLogicalY = snapToBufferPixel(kFixedY, scale);
        const float bufferY = (snappedLogicalY / projH) * static_cast<float>(bh);
        if (expectedBufferY < 0.0F) {
          expectedBufferY = bufferY;
        } else {
          TEST_CHECK(std::abs(bufferY - expectedBufferY) < 0.001F);
        }
      }
    }
  }

  int gradientColorGlyphOpacityCase() {
    StubTextureManager textures;
    RecordingBackend backend(textures);
    CairoTextRenderer renderer;
    renderer.initialize(&backend, &textures);

    TextGradientStyle gradient;
    gradient.enabled = true;
    for (auto& stop : gradient.stops) {
      stop.color = rgba(1.0F, 1.0F, 1.0F, 0.5F);
    }
    renderer.draw(
        1.0F, 200.0F, 100.0F, 0.0F, 0.0F, "😀", 16.0F, rgba(1.0F, 1.0F, 1.0F, 0.25F), Mat3::identity(),
        TextFont{.weight = FontWeight::Normal}, 0.0F, 0, TextAlign::Start, TextEllipsize::End, false, {}, &gradient
    );

    if (!backend.lastGlyph.has_value()) {
      std::println(stderr, "cairo_text_renderer_test: FAIL: gradient color glyph emitted no draw");
      return 1;
    }
    if (std::abs(backend.lastGlyph->opacity - 1.0F) > 0.0001F) {
      std::println(
          stderr, "cairo_text_renderer_test: FAIL: gradient color glyph reused solid opacity ({})",
          backend.lastGlyph->opacity
      );
      return 1;
    }
    return 0;
  }

} // namespace

int main() {
  CairoTextRenderer renderer;
  renderer.initialize(nullptr, nullptr);

  scaleKeyedCacheCase(renderer);
  wrappingBoundaryCase(renderer);
  middleEllipsisSpacingCase(renderer);
  longWordWrapsEvenlyCase(renderer);
  fractionalScaleResizeStabilityCase();
  return gradientColorGlyphOpacityCase();
}
