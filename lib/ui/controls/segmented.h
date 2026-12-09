#pragma once

#include "ui/controls/flex.h"
#include "ui/controls/roving_list_nav.h"
#include "ui/palette.h"

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

class Button;
class InputArea;
class Separator;

class Segmented : public Flex {
public:
  Segmented();

  std::size_t addOption(std::string_view label);
  std::size_t addOption(std::string_view label, std::string_view glyph);

  void setSelectedIndex(std::size_t index);
  void setSelectedIndexSilently(std::size_t index);
  std::size_t selectedIndex() const noexcept { return m_selected; }

  void setFontSize(float size);
  void setScale(float scale);

  void setOnChange(std::function<void(std::size_t)> callback);

  void setOptionTooltip(std::size_t index, std::string_view text);
  // A disabled option is dimmed and cannot be selected; the rest of the control stays usable.
  void setOptionEnabled(std::size_t index, bool enabled);
  void setCompact(bool compact);
  void clearOptions();

  void setPadding(float padding);
  void setPadding(float vertical, float horizontal);
  void setPadding(float top, float right, float bottom, float left);

  void setEnabled(bool enabled);
  void setSurfaceOpacity(float opacity);
  void setSurfaceRole(ColorRole role);
  bool enabled() const noexcept { return m_enabled; }

  // When true, each segment gets flexGrow 1 so the group fills the available width (e.g. full bar).
  void setEqualSegmentWidths(bool equalWidths);

  InputArea* focusArea() const noexcept { return m_focusArea; }
  // The segment button at `index`, for a host that needs to configure the glyph
  // slot beyond the string form (a rotated glyph or an image glyph, which need
  // a Renderer the control does not hold).
  Button* segmentButton(std::size_t index) const noexcept;
  // The glyph size a string-form option gets, so an object-form option can default to it.
  float glyphSize() const noexcept { return effectiveFontSize(); }

  void doLayout(Renderer& renderer) override;

private:
  [[nodiscard]] std::unique_ptr<Separator> makeSegmentSeparator();
  [[nodiscard]] std::unique_ptr<Button>
  makeSegmentButton(std::string_view label, std::string_view glyph, std::size_t index);
  void applyButtonMetrics(Button& button) const;
  void refreshVariants();
  [[nodiscard]] bool optionEnabled(std::size_t index) const noexcept;
  void applyOptionState(std::size_t index);
  void applyOuterStyle();
  void setSelectedIndexInternal(std::size_t index, bool notify);
  float effectiveFontSize() const noexcept;

  RovingListNavController m_rovingNav;
  std::vector<Separator*> m_separators;
  std::vector<Button*> m_buttons;
  InputArea* m_focusArea = nullptr;
  std::size_t m_selected = 0;
  std::function<void(std::size_t)> m_onChange;
  float m_fontSize = 0.0F;
  float m_scale = 1.0F;
  bool m_equalSegmentWidths = false;
  bool m_compact = false;
  float m_outerPadding = 0.0F;
  float m_surfaceOpacity = 1.0F;
  ColorRole m_surfaceRole = ColorRole::SurfaceContainer;
  bool m_enabled = true;
  std::vector<bool> m_disabledOptions;
  bool m_radiiMirrored = false;
};
