#include "render/core/renderer.h"
#include "render/core/texture_manager.h"
#include "shell/switcher/window_switcher_tile.h"
#include "shell/wayland/wayland_toplevels.h"
#include "tests/test_check.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace {
  class CountingTextureManager final : public TextureManager {
  public:
    int uploads = 0;
    int releases = 0;

    TextureHandle loadFromRgba(const std::uint8_t* /*data*/, int width, int height, bool /*mipmap*/) override {
      ++uploads;
      return TextureHandle(TextureId(++m_nextId), width, height);
    }

    TextureHandle loadFromRaw(
        const std::uint8_t* /*data*/, std::size_t /*size*/, int width, int height, int /*stride*/,
        PixmapFormat /*format*/, bool /*mipmap*/
    ) override {
      ++uploads;
      return TextureHandle(TextureId(++m_nextId), width, height);
    }

    TextureHandle loadFromPixels(
        const std::uint8_t* /*data*/, int width, int height, TextureDataFormat /*format*/, TextureFilter /*filter*/,
        bool /*mipmap*/
    ) override {
      ++uploads;
      return TextureHandle(TextureId(++m_nextId), width, height);
    }

    TextureHandle createEmpty(int width, int height, TextureDataFormat /*format*/, TextureFilter /*filter*/) override {
      ++uploads;
      return TextureHandle(TextureId(++m_nextId), width, height);
    }

    bool replace(
        TextureHandle& handle, const std::uint8_t* /*data*/, int width, int height, TextureDataFormat /*format*/,
        TextureFilter /*filter*/, bool /*mipmap*/
    ) override {
      if (handle.valid()) {
        ++releases;
      }
      ++uploads;
      handle = TextureHandle(TextureId(++m_nextId), width, height);
      return true;
    }

    bool updateSubImage(
        TextureHandle& /*handle*/, const std::uint8_t* /*data*/, int /*x*/, int /*y*/, int /*width*/, int /*height*/,
        TextureDataFormat /*format*/
    ) override {
      return true;
    }

    void unload(TextureHandle& handle) override {
      if (handle.valid()) {
        ++releases;
        handle = TextureHandle();
      }
    }

    void cleanup() override {}
    void abandonGpuResources() noexcept override {}
    void probeExtensions() override {}

  private:
    std::uint32_t m_nextId = 0;
  };

  class StubRenderer final : public Renderer {
  public:
    CountingTextureManager textures;

    TextMetrics measureText(
        std::string_view /*text*/, float /*fontSize*/, const TextFont& /*font*/, float /*maxWidth*/, int /*maxLines*/,
        TextAlign /*align*/, TextEllipsize /*ellipsize*/, bool /*useMarkup*/
    ) override {
      return {};
    }

    TextMetrics measureFont(float /*fontSize*/, const TextFont& /*font*/) override { return {}; }

    void measureTextCursorStops(
        std::string_view /*text*/, float /*fontSize*/, const std::vector<std::size_t>& /*byteOffsets*/,
        std::vector<float>& /*outStops*/, const TextFont& /*font*/
    ) override {}

    void measureTextCursorStopsWrapped(
        std::string_view /*text*/, float /*fontSize*/, const std::vector<std::size_t>& /*byteOffsets*/,
        float /*maxWidth*/, std::vector<TextCursorStop>& /*outStops*/, const TextFont& /*font*/
    ) override {}

    void measureTextCharSpans(
        std::string_view /*text*/, float /*fontSize*/, const std::vector<std::size_t>& /*byteOffsets*/,
        std::vector<TextCharSpan>& /*outSpans*/, const TextFont& /*font*/
    ) override {}

    TextMetrics measureGlyph(char32_t /*codepoint*/, float /*fontSize*/) override { return {}; }

    TextureManager& textureManager() override { return textures; }
    float renderScale() const noexcept override { return 1.0F; }
  };

  std::shared_ptr<ToplevelIconPixels> makePixels(std::uint64_t serial, std::uint8_t r) {
    return std::make_shared<ToplevelIconPixels>(ToplevelIconPixels{
        .rgba = {r, 0, 0, 255},
        .width = 1,
        .height = 1,
        .serial = serial,
    });
  }
} // namespace

int main() {
  StubRenderer renderer;
  WindowSwitcherTile tile(1.0F);
  tile.setCardSize(240.0F, 160.0F);

  WindowSwitcherEntry entry;
  entry.appId = "org.example.game";
  entry.title = "Game";
  entry.iconPixels = makePixels(1, 0xFF);

  tile.bind(
      renderer, entry, false, WindowSwitcherTileDepth::Selected, true, false, WindowSwitcherHorizontalPlacement::Left,
      WindowSwitcherHorizontalPlacement::Right
  );

  // Repeated layouts with the same raw icon must retain the uploaded texture.
  tile.layout(renderer);
  TEST_CHECK(renderer.textures.uploads == 1);
  TEST_CHECK(renderer.textures.releases == 0);

  tile.markLayoutDirty();
  tile.layout(renderer);
  TEST_CHECK(renderer.textures.uploads == 1);
  TEST_CHECK(renderer.textures.releases == 0);

  tile.markLayoutDirty();
  tile.layout(renderer);
  TEST_CHECK(renderer.textures.uploads == 1);
  TEST_CHECK(renderer.textures.releases == 0);

  // Replacing the raw icon with a new serial must release the old texture and upload the new one.
  entry.iconPixels = makePixels(2, 0x80);
  tile.bind(
      renderer, entry, false, WindowSwitcherTileDepth::Selected, true, false, WindowSwitcherHorizontalPlacement::Left,
      WindowSwitcherHorizontalPlacement::Right
  );
  tile.layout(renderer);
  TEST_CHECK(renderer.textures.uploads == 2);
  TEST_CHECK(renderer.textures.releases == 1);

  // Clearing the raw icon must release the texture without uploading a replacement.
  entry.iconPixels.reset();
  tile.bind(
      renderer, entry, false, WindowSwitcherTileDepth::Selected, true, false, WindowSwitcherHorizontalPlacement::Left,
      WindowSwitcherHorizontalPlacement::Right
  );
  tile.layout(renderer);
  TEST_CHECK(renderer.textures.uploads == 2);
  TEST_CHECK(renderer.textures.releases == 2);

  return 0;
}
