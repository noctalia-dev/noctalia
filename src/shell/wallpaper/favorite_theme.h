#pragma once

#include "config/config_types.h"
#include "i18n/i18n.h"

#include <filesystem>
#include <string>
#include <string_view>

namespace wallpaper {

  inline bool hasSavedTheme(const WallpaperFavorite* favorite) {
    return favorite != nullptr && (favorite->themeMode.has_value() || favorite->paletteSource.has_value());
  }

  inline std::string displayName(std::string_view path) {
    if (path.starts_with("color:")) {
      return std::string(path.substr(std::string_view("color:").size()));
    }
    const auto name = std::filesystem::path(path).filename();
    return name.empty() ? std::string(path) : name.string();
  }

  // Describe just the fields owned by the favorite, even when they match the global defaults.
  inline std::string savedThemeSummary(const WallpaperFavorite& favorite) {
    const auto label = [](const auto& options, auto value) {
      for (const auto& option : options) {
        if (option.value == value) {
          return i18n::tr(option.labelKey);
        }
      }
      return std::string{};
    };
    std::string summary;
    if (favorite.paletteSource) {
      std::string palette;
      switch (*favorite.paletteSource) {
      case PaletteSource::Builtin:
        palette = favorite.builtinPalette;
        break;
      case PaletteSource::Community:
        palette = favorite.communityPalette;
        break;
      case PaletteSource::Custom:
        palette = favorite.customPalette;
        break;
      case PaletteSource::Wallpaper:
        if (!favorite.wallpaperScheme.empty()) {
          palette = i18n::tr("theme.scheme." + favorite.wallpaperScheme);
        }
        break;
      }
      const auto source = label(kPaletteSources, *favorite.paletteSource);
      summary = palette.empty() ? i18n::tr("wallpaper.theme.source", "source", source)
                                : i18n::tr("wallpaper.theme.palette", "name", palette, "source", source);
    }
    if (favorite.themeMode) {
      if (!summary.empty()) {
        summary += "    ";
      }
      summary += i18n::tr("wallpaper.theme.mode", "mode", label(kThemeModes, *favorite.themeMode));
    }
    return summary;
  }

} // namespace wallpaper
