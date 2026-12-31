#pragma once

#include "capture/screencopy_capture.h"
#include "render/core/render_styles.h"
#include "render/scene/input_area.h"
#include "shell/switcher/window_switcher_style.h"
#include "system/window_state.h"
#include "ui/palette.h"
#include "ui/signal.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

class Box;
class Button;
class Flex;
class Glyph;
class Image;
class Label;
class Renderer;
struct ToplevelIconPixels;

// Physical-pixel bounds requested for a window preview capture.
struct ThumbnailTarget {
  int width = 0;
  int height = 0;

  bool operator==(const ThumbnailTarget&) const = default;
};

struct WindowSwitcherEntry {
  // Switcher bookkeeping only; never pass this process-local key to compositor APIs.
  std::string identityKey;
  // Compositor-issued ID for direct actions. Empty for WLR-handle-only windows.
  std::string windowId;
  std::string title;
  std::string appId;
  std::string appLabel;
  std::string iconPath;
  std::shared_ptr<const ToplevelIconPixels> iconPixels;
  std::uintptr_t closeHandle = 0;
  std::uintptr_t captureHandle = 0;
  std::int32_t windowWidth = 0;
  std::int32_t windowHeight = 0;
  std::shared_ptr<const ScreencopyImage> thumbnail;
  int thumbnailTargetWidth = 0;
  int thumbnailTargetHeight = 0;
  std::optional<WindowMinimizeState> minimizeState;
};

// Preview card shared by window-switcher presentation styles.
class WindowSwitcherTile : public InputArea {
public:
  explicit WindowSwitcherTile(float contentScale);

  void setCardSize(float width, float height);
  void setShadowStyle(const RoundedRectStyle& style);
  void setShowCaption(bool show);
  void setIntegratedCaption(bool integrated);
  void setShowAppIcon(bool show);
  void setShowPreview(bool show);
  void setAppIconColorizeTint(std::optional<ColorSpec> tint) { m_appIconColorizeTint = tint; }
  void setOnInvalidate(std::function<void()> callback) { m_onInvalidate = std::move(callback); }
  void setOnActivate(std::function<void()> callback) { m_onActivate = std::move(callback); }
  void setOnClose(std::function<void()> callback) { m_onClose = std::move(callback); }
  void bind(
      Renderer& renderer, const WindowSwitcherEntry& entry, bool thumbnailPending, WindowSwitcherTileDepth depth,
      bool showCaption, bool wideCaption, WindowSwitcherHorizontalPlacement iconPlacement,
      WindowSwitcherHorizontalPlacement closePlacement
  );

private:
  bool refreshIcon(Renderer& renderer);
  void setPointerHovered(bool hovered);
  void applyVisualState();
  void applyPreviewRadius();
  void layoutContent(Renderer& renderer);

protected:
  void doLayout(Renderer& renderer) override;

  float m_contentScale = 1.0F;
  float m_cardWidth = 0.0F;
  float m_cardHeight = 0.0F;
  Signal<>::ScopedConnection m_radiusConn;

  Box* m_shadow = nullptr;
  Box* m_frame = nullptr;
  Box* m_previewHost = nullptr;
  Image* m_thumbnail = nullptr;
  Box* m_toneOverlay = nullptr;
  Box* m_minimizeIndicator = nullptr;
  Image* m_icon = nullptr;
  Glyph* m_fallbackGlyph = nullptr;
  Box* m_captionBadge = nullptr;
  Flex* m_caption = nullptr;
  Label* m_title = nullptr;
  Label* m_subtitle = nullptr;
  Button* m_close = nullptr;

  bool m_hasEntry = false;
  bool m_selected = false;
  bool m_pointerHovered = false;
  bool m_shadowConfigured = false;
  bool m_showCaption = true;
  bool m_captionVisible = false;
  bool m_wideCaption = false;
  bool m_integratedCaption = false;
  bool m_showAppIcon = true;
  bool m_showPreview = true;
  bool m_thumbnailPending = false;
  WindowSwitcherHorizontalPlacement m_iconPlacement = WindowSwitcherHorizontalPlacement::Left;
  WindowSwitcherHorizontalPlacement m_closePlacement = WindowSwitcherHorizontalPlacement::Right;
  WindowSwitcherTileDepth m_depth = WindowSwitcherTileDepth::Far;
  RoundedRectStyle m_shadowStyle;
  std::string m_iconPath;
  std::shared_ptr<const ToplevelIconPixels> m_iconPixels;
  std::shared_ptr<const ToplevelIconPixels> m_uploadedIconPixels;
  int m_iconTargetSize = 0;
  std::shared_ptr<const ScreencopyImage> m_thumbnailImage;
  std::optional<ColorSpec> m_appIconColorizeTint;
  std::function<void()> m_onInvalidate;
  std::function<void()> m_onActivate;
  std::function<void()> m_onClose;
};
