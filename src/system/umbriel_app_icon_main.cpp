// umbriel-app-icon: prints application icons for the Umbriel compositor, which runs it for windows that supply none.
//
// Usage: umbriel-app-icon (<size> <app-id> <icon>)...
//
// `icon` is an icon theme name or a file path, and may be empty. Writes size * size native-endian premultiplied ARGB
// pixels to stdout for each request in turn, as soon as they are ready. An unknown application gets a generic icon.

#include "app/shell_identity.h"
#include "render/codecs/codecs.h"
#include "render/codecs/svg_rasterizer.h"
#include "render/core/image_decoder.h"
#include "system/app_identity.h"
#include "system/desktop_entry.h"
#include "system/icon_resolver.h"

#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

  constexpr int kMaxSize = 1024;
  constexpr const char* kGenericIcon = "application-x-executable";
  // For themes without a generic application icon, such as hicolor.
  constexpr std::string_view kBuiltinIcon =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="48" height="48">)"
      R"(<rect x="4" y="7" width="40" height="34" rx="5" fill="#5b6270"/>)"
      R"(<path d="M4 17v-5a5 5 0 0 1 5-5h30a5 5 0 0 1 5 5v5z" fill="#8f98a8"/></svg>)";

  std::string iconPath(IconResolver& resolver, const std::string& icon, int size) {
    if (icon.starts_with("~/")) {
      const char* home = std::getenv("HOME");
      return home != nullptr ? home + icon.substr(1) : std::string{};
    }
    return icon.starts_with('/') ? icon : resolver.resolve(icon, size);
  }

  std::optional<LoadedImageFile> loadIcon(IconResolver& resolver, const std::string& icon, int size) {
    const std::string path = icon.empty() ? std::string{} : iconPath(resolver, icon, size);
    if (path.empty()) {
      return std::nullopt;
    }
    auto image = loadImageFile(path, size);
    if (!image || image->width <= 0 || image->height <= 0 || image->width > size || image->height > size) {
      return std::nullopt;
    }
    return std::move(*image);
  }

  // Shares one scan of the icon theme and the desktop entries between all requests.
  class IconFinder {
  public:
    std::optional<LoadedImageFile> find(const std::string& appId, const std::string& icon, int size) {
      if (auto image = loadIcon(m_resolver, icon, size)) {
        return image;
      }
      if (!appId.empty()) {
        const DesktopEntry entry = app_identity::resolveRunningDesktopEntry(appId, desktopEntries());
        if (auto image = loadIcon(m_resolver, entry.icon, size)) {
          return image;
        }
        if (auto image = loadIcon(m_resolver, appId, size)) {
          return image;
        }
      }
      if (auto image = loadIcon(m_resolver, kGenericIcon, size)) {
        return image;
      }
      const std::span svg(reinterpret_cast<const std::uint8_t*>(kBuiltinIcon.data()), kBuiltinIcon.size());
      auto image = codecs::rasterizeSvg(svg, size, {});
      return image ? std::optional(std::move(*image)) : std::nullopt;
    }

  private:
    const std::vector<DesktopEntry>& desktopEntries() {
      if (!m_desktopEntries) {
        m_desktopEntries = scanDesktopEntries();
      }
      return *m_desktopEntries;
    }

    IconResolver m_resolver;
    std::optional<std::vector<DesktopEntry>> m_desktopEntries;
  };

  std::optional<int> parseSize(std::string_view text) {
    int size = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), size);
    if (error != std::errc{} || end != text.data() + text.size() || size < 1 || size > kMaxSize) {
      return std::nullopt;
    }
    return size;
  }

  std::vector<std::uint32_t> centeredPixels(const LoadedImageFile& image, int size) {
    std::vector<std::uint32_t> pixels(static_cast<std::size_t>(size) * static_cast<std::size_t>(size));
    const int left = (size - image.width) / 2;
    const int top = (size - image.height) / 2;
    const std::uint8_t* source = image.rgba.data();
    for (int y = 0; y < image.height; ++y) {
      auto* row = pixels.data() + static_cast<std::ptrdiff_t>(top + y) * size + left;
      for (int x = 0; x < image.width; ++x, source += 4) {
        const std::uint32_t alpha = source[3];
        const auto premultiply = [alpha](std::uint32_t channel) { return (channel * alpha + 127) / 255; };
        row[x] = alpha << 24 | premultiply(source[0]) << 16 | premultiply(source[1]) << 8 | premultiply(source[2]);
      }
    }
    return pixels;
  }

} // namespace

int main(int argc, char** argv) {
  constexpr int kRequestArguments = 3;
  if (argc < 1 + kRequestArguments || (argc - 1) % kRequestArguments != 0) {
    std::fputs("usage: umbriel-app-icon (<size> <app-id> <icon>)...\n", stderr);
    return EXIT_FAILURE;
  }

  setApplicationIdentity(shellApplicationIdentity());
  codecs::installImageDecoder();
  IconFinder finder;
  for (int i = 1; i < argc; i += kRequestArguments) {
    const auto size = parseSize(argv[i]);
    if (!size) {
      std::fputs("umbriel-app-icon: invalid size\n", stderr);
      return EXIT_FAILURE;
    }
    const auto image = finder.find(argv[i + 1], argv[i + 2], *size);
    if (!image) {
      return EXIT_FAILURE;
    }
    const auto pixels = centeredPixels(*image, *size);
    if (std::fwrite(pixels.data(), sizeof(pixels[0]), pixels.size(), stdout) != pixels.size()
        || std::fflush(stdout) != 0) {
      return EXIT_FAILURE;
    }
  }
  return EXIT_SUCCESS;
}
