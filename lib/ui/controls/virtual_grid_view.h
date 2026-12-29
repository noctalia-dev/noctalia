#pragma once

#include "core/timer_manager.h"
#include "render/scene/node.h"
#include "render/scene/tooltip_content.h"
#include "ui/controls/flex.h"
#include "ui/controls/virtual_grid_layout.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

class InputArea;
class ScrollView;
class Box;
struct ScrollViewState;

struct VirtualGridDecorationLayout {
  std::size_t firstIndex = 0, itemCount = 0, columns = 0;
  float cellWidth = 0, cellHeight = 0, columnGap = 0, rowGap = 0;
  bool rtl = false;
};

// Adapter that drives a VirtualGridView from an external data source.
//
// The grid only ever materializes a small pool of tiles (sized to the
// visible rows + a small overscan). Tiles are created once via createTile()
// and recycled via bindTile() as the user scrolls or the data changes.
//
// Designed so a future Lua-backed adapter can wrap script callbacks: every
// method takes/returns POD-ish data (indices, plain bools), and createTile()
// would map to a "tile template" callback in script land.
class VirtualGridAdapter {
public:
  virtual ~VirtualGridAdapter() = default;

  // Total number of logical items currently in the data source.
  virtual std::size_t itemCount() const = 0;

  // Strictly increasing item indices starting at zero. Each section starts a
  // new row after a noninteractive header. Empty means an ordinary grid.
  // Borrowed data only needs to survive the current Layout call.
  virtual std::span<const std::size_t> sectionStarts() const { return {}; }
  virtual float sectionHeaderHeight() const { return 32.0F; }
  virtual std::unique_ptr<Node> createSectionHeader() { return {}; }
  virtual void bindSectionHeader(Node&, std::size_t /*section*/) {}

  // Build one fresh tile node. Called lazily as the visible window grows.
  // Returned node becomes a child of the grid; do not retain ownership.
  [[nodiscard]] virtual std::unique_ptr<Node> createTile() = 0;

  // Bind item `index` into an existing pool tile. Implementations should
  // mutate controls inside `tile` only; never reparent or rebuild the subtree.
  virtual void bindTile(Node& tile, std::size_t index, bool selected, bool hovered) = 0;
  // Layout-time retirement of an inactive pooled tile. bindTile must replace
  // any previous binding; tile destruction remains responsible for final
  // cleanup.
  virtual void releaseTile(Node& /*tile*/, Renderer& /*renderer*/) {}
  // Called before binding/layout with actual viewport visibility, excluding
  // overscan.
  virtual void setTileVisible(Node&, bool) {}
  // Called just before the grid destroys a pooled tile, so state keyed by the
  // tile can be dropped.
  virtual void destroyTile(Node& /*tile*/) {}

  // Optional: respond to an activation gesture (click). The grid still
  // updates its own selection state and fires onSelectionChanged.
  virtual void onActivate(std::size_t /*index*/) {}

  // Optional tooltip for the item under the pointer.
  virtual std::string itemTooltip(std::size_t /*index*/) const { return {}; }

  // Optional bounds, relative to a cell, for anchoring the item or hovered
  // overlay tooltip.
  virtual std::optional<TooltipAnchorInsets> itemTooltipAnchorInsets(
      std::size_t /*index*/, float /*cellWidth*/, float /*cellHeight*/, bool /*overlayHovered*/
  ) const {
    return std::nullopt;
  }

  // Return true when an overlay consumed the press.
  virtual bool onPointerPress(
      std::size_t /*index*/, float /*cellLocalX*/, float /*cellLocalY*/, float /*cellWidth*/, float /*cellHeight*/
  ) {
    return false;
  }

  // Called while an adapter-consumed primary-button press is held. Returns true
  // when the adapter changed tile state and needs the visible pool rebound.
  virtual bool onPointerDrag(
      std::optional<std::size_t> /*index*/, float /*localX*/, float /*localY*/, float /*cellWidth*/,
      float /*cellHeight*/
  ) {
    return false;
  }

  struct PointerReleaseResult {
    // The visible pool needs rebinding.
    bool rebind = false;
    // Item to activate. The view activates it after rebinding, as its last
    // action, because activation may destroy the view.
    std::optional<std::size_t> activateIndex;
  };

  // Called when an adapter-consumed primary-button press is released. Must not
  // activate items itself; return the index in activateIndex instead.
  virtual PointerReleaseResult onPointerRelease(std::optional<std::size_t> /*index*/) { return {}; }
  virtual void onPointerCancel() {}
  // Optional noninteractive artwork behind the bounded visible/overscan region.
  // Application selection policy and contour generation stay in the adapter.
  virtual std::unique_ptr<Node> createDecoration() { return {}; }
  virtual void bindDecoration(Node&, const VirtualGridDecorationLayout&) {}

  // Opt in to empty-space clicks and rectangle selection. Indices are current
  // layout indices.
  virtual bool onBackgroundPointerPress() { return false; }
  // False retires the gesture when its source identities are no longer valid.
  virtual bool onAreaSelection(const std::vector<std::size_t>&) { return false; }
  virtual bool areaSelectionCurrent() const { return true; }
  virtual bool itemHitTest(std::size_t, float, float, float, float) const { return true; }

  virtual bool overlayHitTest(
      std::size_t /*index*/, float /*cellLocalX*/, float /*cellLocalY*/, float /*cellWidth*/, float /*cellHeight*/
  ) const {
    return false;
  }

  virtual void applyOverlayHover(Node& /*tile*/, bool /*hovered*/) {}

  // Optional tooltip shown instead of itemTooltip() while the item's overlay is
  // hovered. Anchored by itemTooltipAnchorInsets().
  virtual std::string overlayTooltip(std::size_t /*index*/) const { return {}; }

  // Optional: secondary button press (e.g. context menu). Anchor coordinates
  // are in the panel scene graph (surface-local).
  virtual void onSecondaryActivate(std::size_t /*index*/, float /*anchorX*/, float /*anchorY*/) {}
  virtual void onBackgroundSecondaryActivate(float, float) {}
};

class VirtualGridView : public Flex {
public:
  VirtualGridView();
  ~VirtualGridView() override;

  InputArea* focusArea() const noexcept { return m_inputArea; }

  // Adapter is non-owning and must outlive the grid.
  void setAdapter(VirtualGridAdapter* adapter);
  // State is non-owning and must outlive the grid.
  void bindScrollState(ScrollViewState* state);

  // Notify the grid that the adapter's item count or contents changed.
  void notifyDataChanged();
  // Rebind a single tile if it is currently in the visible window.
  void notifyItemChanged(std::size_t index);

  void setColumns(std::size_t columns); // 0 = auto from minCellWidth.
  void setMinCellWidth(float width);    // Used when columns == 0.
  void setCellHeight(float height);     // Required unless squareCells is set.
  void setSquareCells(bool square);     // Cell height tracks cell width.
  void setColumnGap(float gap);
  void setRowGap(float gap);
  // Empty space before the first and after the last column; presses there count
  // as background.
  void setContentInsetH(float inset);
  void setOverscanRows(std::size_t rows);
  // wp_cursor_shape value applied while the pointer is over a cell (0 =
  // inherit).
  void setItemCursorShape(std::uint32_t shape);
  // Content scale of the hosting surface: sets the scrollbar geometry scale and
  // the pointer travel threshold that separates a click from a drag on an
  // adapter-consumed press.
  void setScale(float scale);
  // Cross-axis extent/offset supplied by an owner synchronizing a details
  // header.
  void setHorizontalOverflow(float width, float offset);

  // Default: minimal reveal. alignToTop restores a row and its pixel scroll
  // offset.
  void scrollToIndex(std::size_t index, bool alignToTop = false, float withinRow = 0);
  float firstVisibleOffset() const;
  std::optional<std::size_t> firstVisibleIndex() const noexcept;
  // Pointer selection can keep the viewport stable until release.
  void setSelectedIndex(std::optional<std::size_t> index, bool scrollToSelection = true);
  std::optional<std::size_t> selectedIndex() const noexcept { return m_selectedIndex; }
  // Surface-local anchor point for item `index` (cell center). False when
  // layout metrics are unavailable or the index is out of range.
  bool absoluteAnchorForIndex(std::size_t index, float& outX, float& outY) const noexcept;
  // Scene coordinates, clipped to the content viewport; itemAtScene uses full
  // cells for drop targets rather than the adapter's narrower pointer
  // itemHitTest.
  std::optional<std::size_t> itemAtScene(float x, float y) const noexcept;
  std::optional<LayoutRect> itemRect(std::size_t index) const noexcept;
  // Items to move for a Page Up/Down step (one viewport of rows, at least one
  // item).
  std::size_t pageItemStride() const noexcept;
  // Column count from the most recent layout pass (for keyboard navigation).
  std::size_t layoutColumnCount() const noexcept { return m_layoutColumns; }
  // Vertical keyboard movement preserves the item's column across partial
  // section rows. A page step uses the viewport height, including headers; item
  // indices never include headers or empty trailing cells.
  std::size_t verticalIndex(std::size_t index, int direction, bool page = false) const noexcept;

  void setOnSelectionChanged(std::function<void(std::optional<std::size_t>)> callback);

  ScrollView& scrollView() noexcept { return *m_scroll; }
  void cancelPointerGesture();
  void scrollDuringDrag(float delta) {
    m_externalDragScrollDelta += delta;
    markLayoutDirty();
  }

protected:
  void doLayout(Renderer& renderer) override;
  LayoutSize doMeasure(Renderer& renderer, const LayoutConstraints& constraints) override;
  void doArrange(Renderer& renderer, const LayoutRect& rect) override;

private:
  class Canvas;

  void onScrollChanged(float offset);
  void onPointerEnter(float localX, float localY);
  void onPointerMotion(float localX, float localY);
  void onPointerLeave();
  void onPointerPress(float localX, float localY);
  void onPointerRelease(float localX, float localY);
  void onPoolTooltipMotion(std::size_t slot, float localX, float localY);
  void onPoolTooltipLeave(std::size_t slot);
  void onSecondaryPointerPress(float localX, float localY);
  std::optional<std::size_t> indexAt(float localX, float localY, bool contentOnly = true) const noexcept;
  void cellLocalAt(float localX, float localY, std::size_t index, float& cellLocalX, float& cellLocalY) const noexcept;
  std::size_t visualCol(std::size_t col) const noexcept { return Style::rtl() ? m_layoutColumns - 1 - col : col; }
  void setOverlayHoveredForIndex(std::size_t index, bool hovered);
  void updateTooltipAnchor(std::size_t slot, std::size_t index, bool overlayHovered);
  void updateAreaSelection(float localX, float localY);
  void updateAreaScroll();
  void stopAreaScroll();
  void tickAreaScroll();

  ScrollView* m_scroll = nullptr;
  Canvas* m_canvas = nullptr;
  InputArea* m_inputArea = nullptr;
  Box* m_selectionBox = nullptr;
  Node* m_decoration = nullptr;

  VirtualGridAdapter* m_adapter = nullptr;
  std::vector<Node*> m_pool;
  std::vector<InputArea*> m_poolTooltipAreas;
  std::vector<std::optional<std::size_t>> m_slotBoundIndex;
  std::vector<bool> m_slotBoundSelected;
  std::vector<bool> m_slotBoundHovered;
  std::vector<bool> m_slotBoundOverlayHovered;

  std::size_t m_columns = 0;
  float m_minCellWidth = 96.0F;
  float m_horizontalWidth = 0.0F;
  float m_horizontalOffset = 0.0F;
  float m_cellHeight = 96.0F;
  bool m_squareCells = true;
  float m_columnGap = 4.0F;
  float m_contentInsetH = 0.0F;
  float m_rowGap = 4.0F;
  std::size_t m_overscanRows = 2;
  std::uint32_t m_itemCursorShape = 0;
  float m_scale = 1.0F;

  std::optional<std::size_t> m_selectedIndex;
  std::optional<std::size_t> m_hoveredIndex;
  std::optional<std::size_t> m_hoveredOverlayIndex;
  std::function<void(std::optional<std::size_t>)> m_onSelectionChanged;

  // Most recent layout snapshot, used by hit-testing and scrollToIndex
  // without rerunning measurement.
  std::size_t m_layoutColumns = 1;
  float m_cellWidth = 0.0F;
  float m_cellHeightResolved = 0.0F;
  float m_virtualWidth = 0.0F;
  float m_virtualHeight = 0.0F;
  std::size_t m_visibleStartIndex = 0;
  std::size_t m_itemCount = 0;
  VirtualGridLayout m_geometry;
  struct SectionNodes {
    Node* header = nullptr;
    Node* decoration = nullptr;
  };
  std::vector<SectionNodes> m_sectionNodes;
  bool m_pendingScrollToIndex = false;
  bool m_pendingScrollAlignTop = false;
  float m_pendingScrollWithinRow = 0;
  std::size_t m_pendingScrollIndex = 0;
  bool m_adapterPointerCapture = false;
  bool m_areaPointerCapture = false;
  LayoutRect m_selectionRect{};
  float m_areaViewportX = 0.0F;
  float m_areaViewportY = 0.0F;
  float m_areaScrollSpeed = 0.0F;
  float m_areaScrollDelta = 0.0F;
  bool m_applyingAreaScroll = false;
  bool m_applyingExternalDragScroll = false;
  float m_externalDragScrollDelta = 0;
  Timer m_areaScrollTimer;
  std::chrono::steady_clock::time_point m_areaScrollTick;
  // Press point of the captured press, and whether the pointer has travelled
  // far enough since for the gesture to count as a drag. Only meaningful while
  // m_adapterPointerCapture holds, and both are set when capture begins.
  float m_pressLocalX = 0.0F;
  float m_pressLocalY = 0.0F;
  bool m_dragThresholdPassed = false;
  // Hides the hovered item's tooltip after an adapter-consumed press, until the
  // hover target changes.
  bool m_tooltipSuppressed = false;
};
