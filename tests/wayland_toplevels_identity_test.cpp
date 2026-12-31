#include "shell/wayland/wayland_protocol_policy.h"
#include "system/internal_app_metadata.h"
#include "tests/test_check.h"
#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#define private public
#include "shell/wayland/ext_foreign_toplevels.h"
#include "shell/wayland/wayland_toplevels.h"
#undef private

namespace internal_apps {

  const InternalAppDefinition* appDefinitionForWindowTitle(std::string_view /*windowTitle*/) { return nullptr; }

  std::optional<AppMetadata> metadataForAppId(std::string_view /*appId*/) { return std::nullopt; }

  void applyMetadataToDesktopEntry(DesktopEntry& /*entry*/) {}

} // namespace internal_apps

int main() {
  using compositors::CompositorKind;
  using wayland_protocol_policy::shouldBindExtForeignToplevelList;

  TEST_CHECK(shouldBindExtForeignToplevelList(CompositorKind::Niri));
  TEST_CHECK(shouldBindExtForeignToplevelList(CompositorKind::Hyprland));
  TEST_CHECK(shouldBindExtForeignToplevelList(CompositorKind::Kde));
  TEST_CHECK(shouldBindExtForeignToplevelList(CompositorKind::Unknown));
  TEST_CHECK(shouldBindExtForeignToplevelList(CompositorKind::Sway));
  TEST_CHECK(shouldBindExtForeignToplevelList(CompositorKind::Labwc));
  TEST_CHECK(shouldBindExtForeignToplevelList(CompositorKind::Mango));
  TEST_CHECK(toplevel_identity::wlr(0).empty());
  TEST_CHECK(toplevel_identity::wlr(42) == "wlr:42");
  TEST_CHECK(toplevel_identity::isWlr("wlr:42"));
  TEST_CHECK(!toplevel_identity::isWlr("42"));

  WaylandToplevels toplevels;
  auto* handle = reinterpret_cast<zwlr_foreign_toplevel_handle_v1*>(0x1);
  auto [it, inserted] = toplevels.m_handles.try_emplace(handle, WaylandToplevels::ToplevelState{});
  TEST_CHECK(inserted);
  it->second.title = "Sample Chat";
  it->second.appId = "Sample.ChatDesktop";
  it->second.order = toplevels.m_nextOrder++;

  const auto windows = toplevels.windowsForApp("sample-chat-desktop", "samplechat");

  TEST_CHECK(windows.size() == 1);
  TEST_CHECK(windows[0].handle == handle);
  TEST_CHECK(windows[0].appId == "Sample.ChatDesktop");
  TEST_CHECK(toplevels.containsWlrHandle(handle));
  TEST_CHECK(!toplevels.containsWlrHandle(reinterpret_cast<zwlr_foreign_toplevel_handle_v1*>(0x2)));
  // Never announced an output (compositor omitted output_enter): matches any filter, and reports the
  // output as unannounced so the platform layer can scope it.
  auto* someOutput = reinterpret_cast<wl_output*>(0x10);
  auto* otherOutput = reinterpret_cast<wl_output*>(0x20);
  const auto unscoped = toplevels.windowsForApp("sample-chat-desktop", "samplechat", someOutput);
  TEST_CHECK(unscoped.size() == 1);
  TEST_CHECK(!unscoped[0].outputAnnounced);

  // Announced a different output: excluded there, present on its own output.
  toplevels.onHandleOutputEnter(handle, otherOutput);
  TEST_CHECK(toplevels.windowsForApp("sample-chat-desktop", "samplechat", someOutput).empty());
  const auto scoped = toplevels.windowsForApp("sample-chat-desktop", "samplechat", otherOutput);
  TEST_CHECK(scoped.size() == 1);
  TEST_CHECK(scoped[0].outputAnnounced);

  // Announced an output, then left all of them: still excluded.
  toplevels.onHandleOutputLeave(handle, otherOutput);
  TEST_CHECK(it->second.output == nullptr);
  TEST_CHECK(toplevels.windowsForApp("sample-chat-desktop", "samplechat", someOutput).empty());

  int wlrChanges = 0;
  toplevels.setChangeCallback([&] { ++wlrChanges; });
  TEST_CHECK(!toplevels.minimized(handle).has_value());
  std::uint32_t minimizedFlag = ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED;
  wl_array minimizedState{
      .size = sizeof(minimizedFlag),
      .alloc = sizeof(minimizedFlag),
      .data = &minimizedFlag,
  };
  toplevels.onHandleState(handle, &minimizedState);
  TEST_CHECK(!toplevels.windowsForApp("sample-chat-desktop", "samplechat")[0].minimizeState.has_value());
  toplevels.onHandleDone(handle);
  TEST_CHECK(wlrChanges == 1);
  const auto minimizedWindows = toplevels.windowsForApp("sample-chat-desktop", "samplechat");
  TEST_CHECK(minimizedWindows.size() == 1);
  TEST_CHECK(minimizedWindows[0].handle == handle);
  TEST_CHECK(minimizedWindows[0].order == windows[0].order);
  TEST_CHECK(minimizedWindows[0].minimizeState.has_value());
  TEST_CHECK(minimizedWindows[0].minimizeState->minimized);
  TEST_CHECK(toplevels.minimized(handle) == true);

  wl_array restoredState{};
  toplevels.onHandleState(handle, &restoredState);
  TEST_CHECK(toplevels.minimized(handle) == true);
  toplevels.onHandleDone(handle);
  TEST_CHECK(wlrChanges == 2);
  TEST_CHECK(toplevels.minimized(handle) == false);
  TEST_CHECK(!toplevels.windowsForApp("sample-chat-desktop", "samplechat")[0].minimizeState->minimized);
  TEST_CHECK(!toplevels.minimized(nullptr).has_value());
  TEST_CHECK(!toplevels.minimizeHandle(nullptr));

  WaylandExtForeignToplevels extToplevels;
  int changeCount = 0;
  extToplevels.setChangeCallback([&] { ++changeCount; });

  auto* extHandle = reinterpret_cast<ext_foreign_toplevel_handle_v1*>(0x30);
  auto [extIt, extInserted] =
      extToplevels.m_handles.try_emplace(extHandle, WaylandExtForeignToplevels::ToplevelState{});
  TEST_CHECK(extInserted);
  extIt->second.order = extToplevels.m_nextOrder++;

  extToplevels.onHandleTitle(extHandle, "noctalia");
  extToplevels.onHandleAppId(extHandle, "com.mitchellh.ghostty");
  extToplevels.onHandleIdentifier(extHandle, "49");

  // Initial properties are an atomic batch and remain hidden until `done`.
  TEST_CHECK(extToplevels.allAppIds().empty());
  TEST_CHECK(extToplevels.windowsForApp("com.mitchellh.ghostty", "ghostty").empty());
  std::size_t visited = 0;
  extToplevels.visitExtHandles([&](ext_foreign_toplevel_handle_v1*) { ++visited; });
  TEST_CHECK(visited == 0);

  extToplevels.onHandleDone(extHandle);
  TEST_CHECK(changeCount == 1);
  TEST_CHECK(extToplevels.allAppIds() == std::vector<std::string>{"com.mitchellh.ghostty"});
  auto extWindows = extToplevels.windowsForApp("com.mitchellh.ghostty", "ghostty");
  TEST_CHECK(extWindows.size() == 1);
  TEST_CHECK(extWindows[0].identifier == "49");
  TEST_CHECK(extWindows[0].title == "noctalia");
  visited = 0;
  extToplevels.visitExtHandles([&](ext_foreign_toplevel_handle_v1* current) {
    TEST_CHECK(current == extHandle);
    ++visited;
  });
  TEST_CHECK(visited == 1);

  // Exact identifier join reads committed state only
  TEST_CHECK(extToplevels.extHandleForIdentifier("49") == extHandle);
  TEST_CHECK(extToplevels.extHandleForIdentifier("50") == nullptr);
  TEST_CHECK(extToplevels.extHandleForIdentifier("999") == nullptr);
  TEST_CHECK(extToplevels.extHandleForIdentifier("") == nullptr);

  // Later property batches also remain hidden until their own `done`.
  extToplevels.onHandleTitle(extHandle, "renamed");
  extToplevels.onHandleIdentifier(extHandle, "50");
  extWindows = extToplevels.windowsForApp("com.mitchellh.ghostty", "ghostty");
  TEST_CHECK(extWindows.size() == 1);
  TEST_CHECK(extWindows[0].identifier == "49");
  TEST_CHECK(extWindows[0].title == "noctalia");

  extToplevels.onHandleDone(extHandle);
  TEST_CHECK(changeCount == 2);
  extWindows = extToplevels.windowsForApp("com.mitchellh.ghostty", "ghostty");
  TEST_CHECK(extWindows.size() == 1);
  TEST_CHECK(extWindows[0].identifier == "50");
  TEST_CHECK(extWindows[0].title == "renamed");

  // Identical presentation metadata never collapses distinct exact identities.
  auto* duplicateHandle = reinterpret_cast<ext_foreign_toplevel_handle_v1*>(0x31);
  auto [duplicateIt, duplicateInserted] =
      extToplevels.m_handles.try_emplace(duplicateHandle, WaylandExtForeignToplevels::ToplevelState{});
  TEST_CHECK(duplicateInserted);
  duplicateIt->second.order = extToplevels.m_nextOrder++;
  extToplevels.onHandleTitle(duplicateHandle, "renamed");
  extToplevels.onHandleAppId(duplicateHandle, "com.mitchellh.ghostty");
  extToplevels.onHandleIdentifier(duplicateHandle, "52");
  extToplevels.onHandleDone(duplicateHandle);

  extWindows = extToplevels.windowsForApp("com.mitchellh.ghostty", "ghostty");
  TEST_CHECK(extWindows.size() == 2);
  TEST_CHECK(extWindows[0].identifier == "50");
  TEST_CHECK(extWindows[1].identifier == "52");
  TEST_CHECK(extToplevels.extHandleForIdentifier("50") == extHandle);
  TEST_CHECK(extToplevels.extHandleForIdentifier("52") == duplicateHandle);

  // State removal is safe for both ready and not-yet-ready handles.
  extToplevels.removeHandle(duplicateHandle);
  TEST_CHECK(changeCount == 4);
  TEST_CHECK(extToplevels.windowsForApp("com.mitchellh.ghostty", "ghostty").size() == 1);
  TEST_CHECK(extToplevels.extHandleForIdentifier("52") == nullptr);
  auto* pendingHandle = reinterpret_cast<ext_foreign_toplevel_handle_v1*>(0x32);
  extToplevels.m_handles.try_emplace(pendingHandle, WaylandExtForeignToplevels::ToplevelState{});
  extToplevels.removeHandle(pendingHandle);
  TEST_CHECK(changeCount == 5);
  TEST_CHECK(!extToplevels.m_handles.contains(pendingHandle));

  // Icon pixel conversion: opaque ARGB8888, translucent premultiplied ARGB8888, zero-alpha ARGB8888, and XRGB8888.
  constexpr std::uint32_t kDrmFormatArgb8888 = 0x34325241U;
  constexpr std::uint32_t kDrmFormatXrgb8888 = 0x34325258U;
  // Little-endian BGRA pixels:
  // 0: opaque (R=0x11, G=0x22, B=0x33, A=0xFF)
  // 1: half-transparent red premultiplied (R=128, G=0, B=0, A=128) -> straight (255, 0, 0, 128)
  // 2: half-transparent 50% gray premultiplied (R=64, G=64, B=64, A=128) -> straight (128, 128, 128, 128)
  // 3: zero alpha with non-zero channels (R=100, G=50, B=25, A=0) -> straight (0, 0, 0, 0)
  const std::vector<std::uint8_t> argbRow = {
      0x33, 0x22, 0x11, 0xFF, // pixel 0
      0x00, 0x00, 0x80, 0x80, // pixel 1
      0x40, 0x40, 0x40, 0x80, // pixel 2
      0x19, 0x32, 0x64, 0x00, // pixel 3
  };
  const auto argbOut = convertToplevelIconPixelsToStraightRgba(argbRow, 4, 1, 16, kDrmFormatArgb8888);
  const std::vector<std::uint8_t> expectedArgb = {
      0x11, 0x22, 0x33, 0xFF, // pixel 0
      0xFF, 0x00, 0x00, 0x80, // pixel 1
      0x80, 0x80, 0x80, 0x80, // pixel 2
      0x00, 0x00, 0x00, 0x00, // pixel 3
  };
  TEST_CHECK(argbOut == expectedArgb);

  const std::vector<std::uint8_t> xrgbRow = {
      0x33,
      0x22,
      0x11,
      0x00, // X byte ignored, alpha forced opaque
  };
  const auto xrgbOut = convertToplevelIconPixelsToStraightRgba(xrgbRow, 1, 1, 4, kDrmFormatXrgb8888);
  const std::vector<std::uint8_t> expectedXrgb = {0x11, 0x22, 0x33, 0xFF};
  TEST_CHECK(xrgbOut == expectedXrgb);

  // Opaque corners: a 3x2 straight RGBA image is opaque at its corners until any one corner carries alpha.
  std::vector<std::uint8_t> cornerRgba(3U * 2U * 4U, 0xFFU);
  TEST_CHECK(toplevelIconHasOpaqueCorners(cornerRgba, 3, 2));
  for (const std::size_t corner : {0U, 2U, 3U, 5U}) {
    auto transparentCorner = cornerRgba;
    transparentCorner[corner * 4U + 3U] = 0xFEU;
    TEST_CHECK(!toplevelIconHasOpaqueCorners(transparentCorner, 3, 2));
  }
  auto transparentMiddle = cornerRgba;
  transparentMiddle[1U * 4U + 3U] = 0U;
  TEST_CHECK(toplevelIconHasOpaqueCorners(transparentMiddle, 3, 2));
  TEST_CHECK(!toplevelIconHasOpaqueCorners(std::span(cornerRgba).first(20), 3, 2));
  TEST_CHECK(!toplevelIconHasOpaqueCorners({}, 0, 0));

  return 0;
}
