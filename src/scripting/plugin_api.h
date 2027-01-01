#pragma once

#include <cstdint>

namespace scripting {

  inline constexpr std::uint32_t kOldestSupportedPluginApiVersion = 3;
  inline constexpr std::uint32_t kStringMapSettingPluginApiVersion = 6;
  inline constexpr std::uint32_t kAllowInsecureTlsPluginApiVersion = 7;
  inline constexpr std::uint32_t kPanelDismissOnOutsideClickPluginApiVersion = 8;
  inline constexpr std::uint32_t kUiCallbackClosurePluginApiVersion = 9;
  inline constexpr std::uint32_t kPanelKeyboardFocusPluginApiVersion = 10;
  inline constexpr std::uint32_t kPersistentPanelPluginApiVersion = 11;
  inline constexpr std::uint32_t kSystemStatsPluginApiVersion = 12;
  inline constexpr std::uint32_t kPanelCaptureKeysPluginApiVersion = 13;
  inline constexpr std::uint32_t kWidgetGestureActionsPluginApiVersion = 14;
  inline constexpr std::uint32_t kOpenSettingsPluginApiVersion = 15;
  inline constexpr std::uint32_t kExtendedSystemStatsPluginApiVersion = 16;
  inline constexpr std::uint32_t kServiceLifecyclePluginApiVersion = 17;
  inline constexpr std::uint32_t kPanelFrameTickPluginApiVersion = 18;
  inline constexpr std::uint32_t kFormatTimeTimezonePluginApiVersion = 19;
  inline constexpr std::uint32_t kSoundPluginApiVersion = 20;
  inline constexpr std::uint32_t kPluginUiPropsPluginApiVersion = 21;
  inline constexpr std::uint32_t kModuleRequirePluginApiVersion = 22;
  inline constexpr std::uint32_t kAsyncFileReadPluginApiVersion = 23;
  inline constexpr std::uint32_t kDirectArgvPluginApiVersion = 24;
  inline constexpr std::uint32_t kWallpaperMaskPluginApiVersion = 25;
  inline constexpr std::uint32_t kGetSettingPluginApiVersion = 26;
  inline constexpr std::uint32_t kInputFrameVisibilityPluginApiVersion = 27;
  inline constexpr std::uint32_t kPanelContextMenuPluginApiVersion = 28;
  inline constexpr std::uint32_t kGraphPointerTrackingPluginApiVersion = 29;
  inline constexpr std::uint32_t kPanelLayerPluginApiVersion = 30;
  inline constexpr std::uint32_t kGetColorPluginApiVersion = 31;
  inline constexpr std::uint32_t kContainerTooltipPluginApiVersion = 32;
  inline constexpr std::uint32_t kScrollRevealKeyPluginApiVersion = 33;
  inline constexpr std::uint32_t kWidgetHoverHighlightPluginApiVersion = 34;
  inline constexpr std::uint32_t kIdleWatchPluginApiVersion = 35;
  inline constexpr std::uint32_t kLayerEntryPluginApiVersion = 36;
  inline constexpr std::uint32_t kCalendarEventsPluginApiVersion = 37;
  inline constexpr std::uint32_t kBarDragAndDropPluginApiVersion = 38;
  inline constexpr std::uint32_t kOsdPluginApiVersion = 39;
  inline constexpr std::uint32_t kPixelStreamPluginApiVersion = 40;
  inline constexpr std::uint32_t kColorPickerPluginApiVersion = 41;
  inline constexpr std::uint32_t kPanelContentHeightPluginApiVersion = 42;
  inline constexpr std::uint32_t kContainerColorRolesPluginApiVersion = 43;
  inline constexpr std::uint32_t kPaletteFormat2PluginApiVersion = 44;
  inline constexpr std::uint32_t kUmbrielActionPluginApiVersion = 45;
  inline constexpr std::uint32_t kGpuMonitoringPluginApiVersion = 46;
  inline constexpr std::uint32_t kSecretSettingPluginApiVersion = 47;
  inline constexpr std::uint32_t kSleepCallbacksPluginApiVersion = 48;
  inline constexpr std::uint32_t kPanelLayerFollowPluginApiVersion = 49;
  inline constexpr std::uint32_t kPixelStreamFitPluginApiVersion = 50;
  inline constexpr std::uint32_t kMediaPlayerPluginApiVersion = 51;
  inline constexpr std::uint32_t kDeclarativeCompositingPluginApiVersion = 52;
  inline constexpr std::uint32_t kNightLightPluginApiVersion = 53;
  inline constexpr std::uint32_t kCompositorSubscribePluginApiVersion = 54;
  inline constexpr std::uint32_t kRingPluginApiVersion = 55;
  inline constexpr std::uint32_t kNotificationActionsPluginApiVersion = 56;
  inline constexpr std::uint32_t kPanelCaptureKeysRepeatPluginApiVersion = 57;
  inline constexpr std::uint32_t kNightLightTemperaturePluginApiVersion = 58;
  inline constexpr std::uint32_t kOutputPixelSizePluginApiVersion = 59;
  inline constexpr std::uint32_t kUiSegmentedPluginApiVersion = 60;
  inline constexpr std::uint32_t kInputSelectAllPluginApiVersion = 61;
  inline constexpr std::uint32_t kImageColorizePluginApiVersion = 62;
  inline constexpr std::uint32_t kUiGlyphObjectPluginApiVersion = 63;
  inline constexpr std::uint32_t kNativeGradientUiPluginApiVersion = 64;
  inline constexpr std::uint32_t kGradientTextUiPluginApiVersion = 65;
  inline constexpr std::uint32_t kCurrentPluginApiVersion = kGradientTextUiPluginApiVersion;

  static_assert(kOldestSupportedPluginApiVersion <= kCurrentPluginApiVersion);

  constexpr bool supportsPluginApiVersion(std::uint32_t version) {
    return version >= kOldestSupportedPluginApiVersion && version <= kCurrentPluginApiVersion;
  }

} // namespace scripting
