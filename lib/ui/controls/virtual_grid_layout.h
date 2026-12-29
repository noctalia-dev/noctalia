#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

// Item indices stay contiguous across sections. Each section starts a new grid
// row after its header.
class VirtualGridLayout {
public:
  struct Section {
    std::size_t firstIndex, endIndex, firstRow, rows;
    float top, itemsTop;
    bool operator==(const Section&) const = default;
  };

  void reset(
      std::size_t count, std::size_t columns, float cellHeight, float rowGap, std::span<const std::size_t> starts = {},
      float headerHeight = 0
  ) {
    if (columns == 0
        || !std::isfinite(cellHeight)
        || cellHeight < 0
        || !std::isfinite(rowGap)
        || rowGap < 0
        || !std::isfinite(headerHeight)
        || headerHeight < 0) {
      throw std::invalid_argument("invalid grid geometry");
    }
    if (!starts.empty() && (starts.front() != 0 || starts.back() >= count)) {
      throw std::invalid_argument("grid sections must start at zero and name existing items");
    }
    m_sections.clear();
    m_columns = columns;
    m_stride = cellHeight + rowGap;
    m_rows = 0;
    m_height = 0;
    m_grouped = !starts.empty();
    if (count == 0) {
      return;
    }
    const auto sections = starts.empty() ? 1UZ : starts.size();
    m_sections.reserve(sections);
    for (std::size_t i = 0; i < sections; ++i) {
      const auto begin = starts.empty() ? 0 : starts[i];
      const auto end = i + 1 == sections ? count : starts[i + 1];
      if (end <= begin) {
        throw std::invalid_argument("grid sections must be strictly increasing");
      }
      const auto rows = 1 + (end - begin - 1) / columns;
      const float itemsTop = m_height + (m_grouped ? headerHeight : 0);
      m_sections.push_back({begin, end, m_rows, rows, m_height, itemsTop});
      m_rows += rows;
      m_height = itemsTop + static_cast<float>(rows) * m_stride;
    }
    m_height -= rowGap;
  }

  bool grouped() const noexcept { return m_grouped; }
  std::size_t rowCount() const noexcept { return m_rows; }
  float height() const noexcept { return m_height; }
  const std::vector<Section>& sections() const noexcept { return m_sections; }
  const Section& sectionForRow(std::size_t row) const noexcept {
    return *std::prev(std::ranges::upper_bound(m_sections, row, {}, &Section::firstRow));
  }
  const Section& sectionForIndex(std::size_t index) const noexcept {
    return *std::prev(std::ranges::upper_bound(m_sections, index, {}, &Section::firstIndex));
  }
  std::size_t rowForIndex(std::size_t index) const noexcept {
    const auto& section = sectionForIndex(index);
    return section.firstRow + (index - section.firstIndex) / m_columns;
  }
  std::size_t columnForIndex(std::size_t index) const noexcept {
    return (index - sectionForIndex(index).firstIndex) % m_columns;
  }
  float rowTop(std::size_t row) const noexcept {
    const auto& section = sectionForRow(row);
    return section.itemsTop + static_cast<float>(row - section.firstRow) * m_stride;
  }
  // Headers map to the following item row; exact hit testing still rejects
  // their non-item area.
  std::size_t rowAt(float y) const noexcept {
    if (m_rows == 0 || m_stride <= 0) {
      return 0;
    }
    const auto after = std::ranges::upper_bound(m_sections, y, {}, &Section::top);
    const auto& section = after == m_sections.begin() ? m_sections.front() : *std::prev(after);
    const auto local = static_cast<std::size_t>(std::max(0.0F, std::floor((y - section.itemsTop) / m_stride)));
    return section.firstRow + std::min(local, section.rows - 1);
  }
  std::optional<std::size_t> indexAt(std::size_t row, std::size_t column) const noexcept {
    if (row >= m_rows || column >= m_columns) {
      return std::nullopt;
    }
    const auto& section = sectionForRow(row);
    const auto index = section.firstIndex + (row - section.firstRow) * m_columns + column;
    return index < section.endIndex ? std::optional(index) : std::nullopt;
  }

private:
  std::vector<Section> m_sections;
  std::size_t m_columns = 1, m_rows = 0;
  float m_stride = 1, m_height = 0;
  bool m_grouped = false;
};
