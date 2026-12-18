#pragma once

#include "core/timer_manager.h"
#include "ui/controls/color_swatch_preview.h"
#include "ui/controls/flex.h"
#include "ui/controls/virtual_list_view.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

class Input;
class InputArea;
class Label;

struct SearchPickerOption {
  std::string value;
  std::string label;
  std::string description;
  // Options sharing a non-empty group collapse under one expandable row while the filter is empty.
  std::string group;
  bool enabled = true;
  std::string icon;
  ColorSwatchPreview preview = {};
};

class SearchPicker : public Flex, private VirtualListAdapter {
public:
  SearchPicker();

  void setOptions(std::vector<SearchPickerOption> options);
  void setPlaceholder(std::string_view placeholder);
  void setEmptyText(std::string_view text);
  void setSelectedValue(std::string_view value);
  void setOnActivated(std::function<void(const SearchPickerOption&)> callback);
  void setOnCancel(std::function<void()> callback);

  void setEnabled(bool enabled);
  bool enabled() const noexcept { return m_enabled; }

  const std::string& filter() const noexcept { return m_filter; }
  InputArea* filterInputArea() const noexcept;

private:
  void doLayout(Renderer& renderer) override;
  LayoutSize doMeasure(Renderer& renderer, const LayoutConstraints& constraints) override;
  void doArrange(Renderer& renderer, const LayoutRect& rect) override;
  std::size_t itemCount() const override;
  std::uint64_t itemKey(std::size_t index) const override;
  std::uint64_t itemRevision(std::size_t index) const override;
  bool itemInteractive(std::size_t index) const override;
  float measureItem(Renderer& renderer, std::size_t index, float width) override;
  [[nodiscard]] std::unique_ptr<Node> createItem() override;
  void bindItem(Renderer& renderer, Node& item, std::size_t index, float width, bool hovered) override;
  void onActivate(std::size_t index) override;

  struct Group {
    std::string name;
    std::vector<std::size_t> members;
    bool expanded = false;
  };
  enum class RowKind : std::uint8_t { Option, Group };
  struct Row {
    RowKind kind = RowKind::Option;
    std::size_t index = 0; // option index or group index
    bool child = false;
  };
  static constexpr std::size_t kNoGroup = static_cast<std::size_t>(-1);

  void buildGroups();
  bool expandSelectedGroup();
  void rebuildRows();
  void toggleGroup(std::size_t groupIndex);
  void activateRow(std::size_t visibleIndex);
  [[nodiscard]] const SearchPickerOption* rowOption(std::size_t visibleIndex) const;
  [[nodiscard]] bool groupContainsSelected(const Group& group) const;
  void applyFilter();
  void setHighlightedVisibleIndex(std::size_t index);
  void moveHighlight(int delta);
  void activateHighlighted();
  void ensureHighlightedVisible();
  void notifyHighlightedChanged(std::size_t previous, std::size_t next);
  double matchScore(const SearchPickerOption& option, std::string_view query) const;

  Input* m_input = nullptr;
  Label* m_emptyLabel = nullptr;
  VirtualListView* m_list = nullptr;
  // Detached row reused to measure the same content as the visible rows.
  std::unique_ptr<Flex> m_measurementRow;
  std::vector<SearchPickerOption> m_options;
  std::vector<Group> m_groups;
  std::vector<std::size_t> m_optionGroup;
  std::vector<Row> m_visible;
  std::string m_filter;
  std::string m_emptyText;
  std::string m_selectedValue;
  std::size_t m_highlightedVisibleIndex = 0;
  std::uint64_t m_revision = 0;
  Timer m_filterDebounceTimer;
  std::function<void(const SearchPickerOption&)> m_onActivated;
  std::function<void()> m_onCancel;
  bool m_enabled = true;
};

namespace ui {

  struct SearchPickerProps {
    SearchPicker** out = nullptr;
    std::optional<std::string> placeholder = std::nullopt;
    std::optional<std::string> emptyText = std::nullopt;
    std::optional<std::string> selectedValue = std::nullopt;
    std::optional<std::vector<SearchPickerOption>> options = std::nullopt;
    std::optional<bool> enabled = std::nullopt;
    std::optional<float> width = std::nullopt;
    std::optional<float> height = std::nullopt;
    std::optional<float> flexGrow = std::nullopt;
    std::optional<float> opacity = std::nullopt;
    std::optional<bool> visible = std::nullopt;
    std::optional<bool> participatesInLayout = std::nullopt;
    std::function<void(const SearchPickerOption&)> onActivated = nullptr;
    std::function<void()> onCancel = nullptr;
    std::function<void(SearchPicker&)> configure = nullptr;
  };

  [[nodiscard]] std::unique_ptr<SearchPicker> searchPicker(SearchPickerProps props);

} // namespace ui
