#pragma once

namespace scripting {

  // Pure-Luau `ui.*` vocabulary, executed in every plugin thread before the
  // entry script loads. Constructors are plain table-taggers — the host reads
  // the resulting tree from render(); no per-control C binding.
  // `key` inside props gives a child a stable identity for keyed reconciliation.
  // A callback prop may hold a function instead of the name of a plugin global;
  // the reader registers it and the tree carries the generated name.
  inline constexpr const char* kUiPrelude = R"luau(
ui = {}
local function ctor(t)
  return function(props, children)
    return { type = t, props = props or {}, children = children or {} }
  end
end
ui.column = ctor("column")
ui.row = ctor("row")
ui.box = ctor("box")
ui.label = ctor("label")
ui.fillLabel = ctor("fill_label")
ui.glyph = ctor("glyph")
ui.image = ctor("image")
ui.colorPicker = ctor("color_picker")
ui.pixelStream = ctor("pixel_stream")
ui.separator = ctor("separator")
ui.spacer = ctor("spacer")
ui.progress = ctor("progress")
ui.ring = ctor("ring")
ui.button = ctor("button")
ui.graph = ctor("graph")
ui.input = ctor("input")
ui.markdown = ctor("markdown")
ui.select = ctor("select")
ui.segmented = ctor("segmented")
ui.slider = ctor("slider")
ui.toggle = ctor("toggle")
ui.scroll = ctor("scroll")
ui.dragSource = ctor("drag_source")
ui.dropZone = ctor("drop_zone")
ui.gradient = ctor("gradient")
)luau";

} // namespace scripting
