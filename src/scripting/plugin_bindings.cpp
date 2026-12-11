#include "scripting/plugin_bindings.h"

#include "core/log.h"
#include "lua.h"
#include "lualib.h"
#include "scripting/ui/ui_tree.h"
#include "scripting/ui_handler_table.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

  constexpr Logger kLog("plugin-bindings");
  constexpr const char* kWidgetKey = "__plugin_binding_context";

  scripting::PluginBindingContext* getContext(lua_State* L) {
    lua_getglobal(L, kWidgetKey);
    auto* context = static_cast<scripting::PluginBindingContext*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return context;
  }

  std::string_view optionalStringArg(lua_State* L, int index) {
    if (lua_gettop(L) < index || lua_isnil(L, index)) {
      return {};
    }
    return luaL_checkstring(L, index);
  }

  int luau_setText(lua_State* L) {
    size_t len = 0;
    const char* text = luaL_checklstring(L, 1, &len);
    if (auto* context = getContext(L)) {
      context->patch.text = std::string(text, len);
    }
    return 0;
  }

  int luau_setGlyph(lua_State* L) {
    size_t len = 0;
    const char* name = luaL_checklstring(L, 1, &len);
    if (auto* context = getContext(L)) {
      context->patch.glyph = std::string(name, len);
      context->patch.image.reset();
    }
    return 0;
  }

  int luau_setImage(lua_State* L) {
    size_t len = 0;
    const char* path = luaL_checklstring(L, 1, &len);
    const bool watch = lua_gettop(L) >= 2 && !lua_isnil(L, 2) && lua_toboolean(L, 2) != 0;
    float width = 0.0F;
    float height = 0.0F;
    if (lua_gettop(L) >= 3 && !lua_isnil(L, 3)) {
      width = static_cast<float>(luaL_checknumber(L, 3));
      height = width;
    }
    if (lua_gettop(L) >= 4 && !lua_isnil(L, 4)) {
      height = static_cast<float>(luaL_checknumber(L, 4));
    }
    if (auto* context = getContext(L)) {
      context->patch.image =
          scripting::ScriptImagePatch{.path = std::string(path, len), .watch = watch, .width = width, .height = height};
      context->patch.glyph.reset();
    }
    return 0;
  }

  std::string tableOptionalStringField(lua_State* L, int tableIndex, const char* key) {
    lua_getfield(L, tableIndex, key);
    std::string out;
    if (lua_isstring(L, -1)) {
      size_t len = 0;
      const char* value = lua_tolstring(L, -1, &len);
      out.assign(value, len);
    }
    lua_pop(L, 1);
    return out;
  }

  // Tri-state field reader for segmented option tables: an absent key,
  // a string, or a present wrong-typed value (reported, never coerced).
  struct OptionField {
    std::optional<std::string> value;
    bool invalid = false;
  };
  OptionField tableOptionField(lua_State* L, int tableIndex, const char* key) {
    OptionField field;
    lua_getfield(L, tableIndex, key);
    if (lua_type(L, -1) == LUA_TSTRING) {
      size_t len = 0;
      const char* value = lua_tolstring(L, -1, &len);
      field.value = std::string(value, len);
    } else if (!lua_isnil(L, -1)) {
      field.invalid = true;
    }
    lua_pop(L, 1);
    return field;
  }

  struct OptionNumberField {
    std::optional<double> value = std::nullopt;
    bool invalid = false;
  };
  OptionNumberField tableOptionNumberField(lua_State* L, int tableIndex, const char* key) {
    OptionNumberField field;
    lua_getfield(L, tableIndex, key);
    if (lua_isnumber(L, -1)) {
      field.value = lua_tonumber(L, -1);
    } else if (!lua_isnil(L, -1)) {
      field.invalid = true;
    }
    lua_pop(L, 1);
    return field;
  }

  // An option's `glyph` field: a string name, or a ui.glyph / ui.image node -
  // the object form, read like a button's object-form `glyph` (name and
  // rotation for a glyph, path, width, height and rotation for an image).
  struct OptionGlyphField {
    bool invalid = false;
    std::optional<std::string> name = std::nullopt;
    std::optional<ui::UiOption> object = std::nullopt;
  };
  OptionGlyphField tableOptionGlyphField(lua_State* L, int tableIndex) {
    OptionGlyphField field;
    lua_getfield(L, tableIndex, "glyph");
    if (lua_isstring(L, -1)) {
      size_t len = 0;
      const char* value = lua_tolstring(L, -1, &len);
      field.name = std::string(value, len);
    } else if (lua_istable(L, -1)) {
      const int nodeTable = lua_absindex(L, -1);
      const auto type = tableOptionField(L, nodeTable, "type");
      // The ui.* constructors return { type, props, children }, so the node's
      // fields live in its props table - read them there, exactly as
      // readUiTreeNode does for a button's object-form glyph.
      lua_getfield(L, nodeTable, "props");
      if (!lua_istable(L, -1)) {
        field.invalid = true; // a node without its props table has no name/path
        lua_pop(L, 1);
      } else {
        const int props = lua_gettop(L);
        const auto rotation = tableOptionNumberField(L, props, "rotation");
        if (type.invalid || rotation.invalid || !type.value.has_value()) {
          field.invalid = true;
        } else if (*type.value == "glyph") {
          const auto name = tableOptionField(L, props, "name");
          if (name.invalid || !name.value.has_value() || name.value->empty()) {
            field.invalid = true; // a glyph node without a name is not an icon
          } else {
            ui::UiOption object;
            object.glyphKind = "glyph";
            object.glyph = *name.value;
            field.name = *name.value;
            if (rotation.value.has_value()) {
              object.glyphRotation = *rotation.value;
            }
            field.object = std::move(object);
          }
        } else if (*type.value == "image") {
          const auto path = tableOptionField(L, props, "path");
          const auto width = tableOptionNumberField(L, props, "width");
          const auto height = tableOptionNumberField(L, props, "height");
          if (path.invalid || width.invalid || height.invalid || !path.value.has_value() || path.value->empty()) {
            field.invalid = true; // an image node without a path is not an icon
          } else {
            ui::UiOption object;
            object.glyphKind = "image";
            object.glyphImagePath = *path.value;
            if (width.value.has_value()) {
              object.glyphImageWidth = *width.value;
            }
            if (height.value.has_value()) {
              object.glyphImageHeight = *height.value;
            }
            if (rotation.value.has_value()) {
              object.glyphRotation = *rotation.value;
            }
            field.object = std::move(object);
          }
        } else {
          field.invalid = true; // a node that is neither a glyph nor an image
        }
        lua_pop(L, 1);
      }
    } else if (!lua_isnil(L, -1)) {
      field.invalid = true;
    }
    lua_pop(L, 1);
    return field;
  }

  std::optional<std::string> tableStringField(lua_State* L, int tableIndex, const char* key) {
    lua_getfield(L, tableIndex, key);
    std::optional<std::string> out;
    if (lua_isstring(L, -1)) {
      size_t len = 0;
      const char* value = lua_tolstring(L, -1, &len);
      out = std::string(value, len);
    }
    lua_pop(L, 1);
    return out;
  }

  std::string tableOptionalStringIndex(lua_State* L, int tableIndex, int rawIndex) {
    lua_rawgeti(L, tableIndex, rawIndex);
    std::string out;
    if (lua_isstring(L, -1)) {
      size_t len = 0;
      const char* value = lua_tolstring(L, -1, &len);
      out.assign(value, len);
    }
    lua_pop(L, 1);
    return out;
  }

  scripting::ScriptTooltipRowPatch tooltipRowFromLuaTable(lua_State* L, int rowIndex) {
    scripting::ScriptTooltipRowPatch row;
    row.key = tableOptionalStringField(L, rowIndex, "key");
    row.value = tableOptionalStringField(L, rowIndex, "value");
    if (row.key.empty()) {
      row.key = tableOptionalStringIndex(L, rowIndex, 1);
    }
    if (row.value.empty()) {
      row.value = tableOptionalStringIndex(L, rowIndex, 2);
    }
    return row;
  }

  int luau_setTooltip(lua_State* L) {
    scripting::ScriptTooltipPatch patch;
    if (lua_isnoneornil(L, 1)) {
      patch.clear = true;
    } else if (lua_isstring(L, 1)) {
      size_t len = 0;
      const char* text = lua_tolstring(L, 1, &len);
      patch.text.assign(text, len);
      patch.clear = patch.text.empty();
    } else if (lua_istable(L, 1)) {
      auto singleRow = tooltipRowFromLuaTable(L, 1);
      if (!singleRow.key.empty() || !singleRow.value.empty()) {
        patch.rows.push_back(std::move(singleRow));
      } else {
        const int rowCount = lua_objlen(L, 1);
        patch.rows.reserve(static_cast<std::size_t>(std::max(0, rowCount)));
        for (int i = 1; i <= rowCount; ++i) {
          lua_rawgeti(L, 1, i);
          if (lua_istable(L, -1)) {
            auto row = tooltipRowFromLuaTable(L, lua_gettop(L));
            if (!row.key.empty() || !row.value.empty()) {
              patch.rows.push_back(std::move(row));
            }
          }
          lua_pop(L, 1);
        }
      }
      patch.clear = patch.rows.empty();
    } else {
      luaL_argerror(L, 1, "expected string, row table, or nil");
      return 0;
    }

    if (auto* context = getContext(L)) {
      context->patch.tooltip = std::move(patch);
    }
    return 0;
  }

  int luau_clearTooltip(lua_State* L) {
    if (auto* context = getContext(L)) {
      scripting::ScriptTooltipPatch patch;
      patch.clear = true;
      context->patch.tooltip = std::move(patch);
    }
    return 0;
  }

  int luau_setFont(lua_State* L) {
    size_t len = 0;
    const char* family = luaL_checklstring(L, 1, &len);
    if (auto* context = getContext(L)) {
      context->patch.fontFamily = std::string(family, len);
      const std::string_view baseline = optionalStringArg(L, 2);
      if (!baseline.empty()) {
        context->patch.fontBaseline = std::string(baseline);
      }
    }
    return 0;
  }

  int luau_setColor(lua_State* L) {
    size_t len = 0;
    const char* role = luaL_checklstring(L, 1, &len);
    if (auto* context = getContext(L)) {
      context->patch.textColor =
          scripting::ScriptColorPatch{.role = std::string(role, len), .mode = std::string(optionalStringArg(L, 2))};
    }
    return 0;
  }

  int luau_setGlyphColor(lua_State* L) {
    size_t len = 0;
    const char* role = luaL_checklstring(L, 1, &len);
    if (auto* context = getContext(L)) {
      context->patch.glyphColor =
          scripting::ScriptColorPatch{.role = std::string(role, len), .mode = std::string(optionalStringArg(L, 2))};
    }
    return 0;
  }

  int luau_isVertical(lua_State* L) {
    auto* context = getContext(L);
    lua_pushboolean(L, context != nullptr && context->snapshot.isVertical ? 1 : 0);
    return 1;
  }

  int luau_outputName(lua_State* L) {
    auto* context = getContext(L);
    if (context == nullptr || context->snapshot.outputName.empty()) {
      lua_pushnil(L);
      return 1;
    }
    lua_pushlstring(L, context->snapshot.outputName.data(), context->snapshot.outputName.size());
    return 1;
  }

  int luau_setVisible(lua_State* L) {
    bool visible = lua_toboolean(L, 1) != 0;
    if (auto* context = getContext(L)) {
      context->patch.visible = visible;
    }
    return 0;
  }

  // Shared render(tree) binding for bar widgets, desktop widgets, and panels
  // (defined after readUiTreeNode below).
  int luau_ui_render(lua_State* L);

  const luaL_Reg kWidgetLib[] = {
      {"setText", luau_setText},
      {"setGlyph", luau_setGlyph},
      {"setImage", luau_setImage},
      {"setTooltip", luau_setTooltip},
      {"clearTooltip", luau_clearTooltip},
      {"setFont", luau_setFont},
      {"setColor", luau_setColor},
      {"setGlyphColor", luau_setGlyphColor},
      {"isVertical", luau_isVertical},
      {"outputName", luau_outputName},
      {"setVisible", luau_setVisible},
      {"render", luau_ui_render},
      {nullptr, nullptr},
  };

  // ── shortcut.* — control-center quick-toggle tile presentation ──

  int luau_shortcut_setLabel(lua_State* L) {
    size_t len = 0;
    const char* label = luaL_checklstring(L, 1, &len);
    if (auto* context = getContext(L)) {
      context->patch.label = std::string(label, len);
    }
    return 0;
  }

  int luau_shortcut_setIcon(lua_State* L) {
    size_t onLen = 0;
    const char* on = luaL_checklstring(L, 1, &onLen);
    if (auto* context = getContext(L)) {
      context->patch.iconOn = std::string(on, onLen);
      // Optional second arg: a distinct "off" icon; defaults to the same glyph.
      if (lua_gettop(L) >= 2 && lua_isstring(L, 2)) {
        size_t offLen = 0;
        const char* off = lua_tolstring(L, 2, &offLen);
        context->patch.iconOff = std::string(off, offLen);
      } else {
        context->patch.iconOff = std::string(on, onLen);
      }
    }
    return 0;
  }

  int luau_shortcut_setActive(lua_State* L) {
    const bool active = lua_toboolean(L, 1) != 0;
    if (auto* context = getContext(L)) {
      context->patch.active = active;
    }
    return 0;
  }

  int luau_shortcut_setEnabled(lua_State* L) {
    const bool enabled = lua_toboolean(L, 1) != 0;
    if (auto* context = getContext(L)) {
      context->patch.enabled = enabled;
    }
    return 0;
  }

  const luaL_Reg kShortcutLib[] = {
      {"setLabel", luau_shortcut_setLabel},
      {"setIcon", luau_shortcut_setIcon},
      {"setActive", luau_shortcut_setActive},
      {"setEnabled", luau_shortcut_setEnabled},
      {nullptr, nullptr},
  };

  // ── launcher.* — launcher-provider results ──

  // launcher.setResults(query, results) — replaces this provider's result set.
  // `query` echoes the text passed to onQuery so late async results map back to the
  // right query. Each result is a table { id, title, subtitle?, glyph?, icon?,
  // badge?, category?, presentation?, score?, query? }. `category` matches a label
  // declared by a [[launcher_provider.category]] manifest entry, letting the
  // launcher's category filter bar narrow this provider's results. A result's
  // optional `query` rewrites the input to this provider's prefix + that sub-query
  // when activated (staying in the provider), the declarative form of setQuery. An
  // empty array clears the provider's results.
  int luau_launcher_setResults(lua_State* L) {
    size_t queryLen = 0;
    const char* query = luaL_checklstring(L, 1, &queryLen);
    luaL_checktype(L, 2, LUA_TTABLE);
    auto* context = getContext(L);
    if (context == nullptr) {
      return 0;
    }
    scripting::ScriptLauncherResultSet set;
    set.query.assign(query, queryLen);
    const int count = lua_objlen(L, 2);
    set.results.reserve(static_cast<std::size_t>(std::max(0, count)));
    for (int i = 1; i <= count; ++i) {
      lua_rawgeti(L, 2, i);
      if (lua_istable(L, -1)) {
        const int row = lua_gettop(L);
        scripting::ScriptLauncherResult result;
        result.id = tableOptionalStringField(L, row, "id");
        result.title = tableOptionalStringField(L, row, "title");
        result.subtitle = tableOptionalStringField(L, row, "subtitle");
        result.glyph = tableOptionalStringField(L, row, "glyph");
        result.icon = tableOptionalStringField(L, row, "icon");
        result.badge = tableOptionalStringField(L, row, "badge");
        result.category = tableOptionalStringField(L, row, "category");
        result.presentation = tableOptionalStringField(L, row, "presentation");
        result.query = tableStringField(L, row, "query");
        lua_getfield(L, row, "score");
        if (lua_isnumber(L, -1)) {
          result.score = lua_tonumber(L, -1);
        }
        lua_pop(L, 1);
        if (!result.id.empty() || !result.title.empty()) {
          set.results.push_back(std::move(result));
        }
      }
      lua_pop(L, 1);
    }
    context->patch.launcherResults = std::move(set);
    return 0;
  }

  // launcher.setQuery(text) — sets the launcher input to this provider's query.
  // The host prepends the provider's resolved prefix, so `text` is the sub-query
  // after the prefix (e.g. setQuery("fruits ")) and the panel stays in this provider
  // regardless of the configured prefix. setQuery("") returns to the provider root.
  int luau_launcher_setQuery(lua_State* L) {
    size_t queryLen = 0;
    const char* query = luaL_checklstring(L, 1, &queryLen);
    if (auto* context = getContext(L)) {
      context->patch.launcherQuery = std::string(query, queryLen);
    }
    return 0;
  }

  const luaL_Reg kLauncherLib[] = {
      {"setResults", luau_launcher_setResults},
      {"setQuery", luau_launcher_setQuery},
      {nullptr, nullptr},
  };

  // ── desktopWidget.* — declarative UI tree + tick opt-ins ──

  constexpr int kUiTreeMaxDepth = 32;
  constexpr int kUiTreeMaxChildren = 256;

  // Reads the value at `index` into a UiTreeValue. A table is read as a number
  // array (graph data) or a string array (select options) - its element type is
  // decided by the first element and must be uniform; any other shape is
  // rejected. The segmented `options` prop is the one exception: it mixes bare
  // strings with { label, value?, glyph? } tables in a single array.
  bool
  readUiTreeValue(lua_State* L, int index, std::string_view nodeType, std::string_view propName, ui::UiTreeValue& out) {
    switch (lua_type(L, index)) {
    case LUA_TBOOLEAN:
      out = lua_toboolean(L, index) != 0;
      return true;
    case LUA_TNUMBER:
      out = lua_tonumber(L, index);
      return true;
    case LUA_TSTRING: {
      size_t len = 0;
      const char* value = lua_tolstring(L, index, &len);
      out = std::string(value, len);
      return true;
    }
    case LUA_TTABLE: {
      const int count = lua_objlen(L, index);
      if (nodeType == "segmented" && propName == "options") {
        std::vector<ui::UiOption> options;
        for (int i = 1; i <= count; ++i) {
          lua_rawgeti(L, index, i);
          ui::UiOption option;
          if (lua_type(L, -1) == LUA_TSTRING) {
            size_t len = 0;
            const char* value = lua_tolstring(L, -1, &len);
            option.label.assign(value, len);
            if (option.label.empty()) {
              lua_pop(L, 1);
              return false; // a blank segment: the label-or-glyph rule applies to strings too
            }
            option.value = option.label;
          } else if (lua_istable(L, -1)) {
            const auto label = tableOptionField(L, -1, "label");
            const auto valueField = tableOptionField(L, -1, "value");
            const auto glyph = tableOptionGlyphField(L, -1);
            const auto tooltip = tableOptionField(L, -1, "tooltip");
            if (label.invalid || valueField.invalid || glyph.invalid || tooltip.invalid) {
              lua_pop(L, 1);
              return false; // wrong-typed field: reject loudly, never coerce it
            }
            option.label = label.value.value_or(std::string{});
            option.glyph = glyph.name.value_or(std::string{});
            option.tooltip = tooltip.value.value_or(std::string{});
            // An object-form glyph counts as a glyph even when it has no name
            // (an image), so a label-less image option is not "neither".
            const bool hasOptionGlyph = !option.glyph.empty() || glyph.object.has_value();
            if (glyph.object.has_value()) {
              option.glyphKind = glyph.object->glyphKind;
              option.glyphImagePath = glyph.object->glyphImagePath;
              option.glyphRotation = glyph.object->glyphRotation;
              option.glyphImageWidth = glyph.object->glyphImageWidth;
              option.glyphImageHeight = glyph.object->glyphImageHeight;
            }
            if (option.label.empty()) {
              // Glyph-only options stay glyph-only (no label backfill) and must
              // carry an explicit value and a tooltip explaining the option;
              // neither label nor glyph is invalid.
              if (!hasOptionGlyph
                  || !valueField.value.has_value()
                  || valueField.value->empty()
                  || option.tooltip.empty()) {
                lua_pop(L, 1);
                return false;
              }
              option.value = *valueField.value;
            } else {
              option.value = valueField.value.value_or(option.label); // absent value defaults to label
            }
          } else {
            lua_pop(L, 1);
            return false;
          }
          options.push_back(std::move(option));
          lua_pop(L, 1);
        }
        out = std::move(options);
        return true;
      }
      // An empty Luau table is shapeless while UiTreeValue holds exactly one
      // array type, so the element type must be decided here at read time:
      // empty tables default to graph data (numbers), except the drop-zone
      // `accepts` prop, whose contract is a string array (empty = accepts
      // nothing) and which would otherwise fail its type validation.
      lua_rawgeti(L, index, 1);
      const bool stringArray = (count == 0 && propName == "accepts") || (count > 0 && lua_type(L, -1) == LUA_TSTRING);
      lua_pop(L, 1);
      if (stringArray) {
        std::vector<std::string> strings;
        strings.reserve(static_cast<std::size_t>(count));
        for (int i = 1; i <= count; ++i) {
          lua_rawgeti(L, index, i);
          if (lua_type(L, -1) != LUA_TSTRING) {
            lua_pop(L, 1);
            return false;
          }
          size_t len = 0;
          const char* value = lua_tolstring(L, -1, &len);
          strings.emplace_back(value, len);
          lua_pop(L, 1);
        }
        out = std::move(strings);
        return true;
      }
      std::vector<double> numbers;
      numbers.reserve(static_cast<std::size_t>(std::max(0, count)));
      for (int i = 1; i <= count; ++i) {
        lua_rawgeti(L, index, i);
        if (!lua_isnumber(L, -1)) {
          lua_pop(L, 1);
          return false;
        }
        numbers.push_back(lua_tonumber(L, -1));
        lua_pop(L, 1);
      }
      out = std::move(numbers);
      return true;
    }
    default:
      return false;
    }
  }

  // One render's read state: who is rendering, and the absolute stack index of
  // the table its function-valued props are registered into.
  struct UiTreeRead {
    std::string_view ownerId;
    int handlers = 0;
  };

  // The identity a node's generated handler names are derived from: the chain of
  // ancestor keys down to this node, using the position for unkeyed nodes. Keyed
  // nodes keep their handler names across renders, so an unchanged re-render
  // still compares equal to the retained tree and skips reconciliation.
  std::string uiNodePath(std::string_view parentPath, std::string_view key, int position) {
    std::string path(parentPath);
    path += '/';
    path += key.empty() ? std::to_string(position) : std::string(key);
    return path;
  }

  // Moves the function on the top of the stack into the render's handler table
  // and returns the name the tree carries in its place.
  std::string registerUiHandler(lua_State* L, const UiTreeRead& read, std::string_view path, std::string_view prop) {
    std::string name(scripting::kUiHandlerPrefix);
    name += path;
    name += '#';
    name += prop;
    lua_pushvalue(L, -1);
    lua_setfield(L, read.handlers, name.c_str());
    return name;
  }

  // The `glyph` prop of a ui.button: a table carrying a string `type` is an
  // inline ui.glyph / ui.image sub-control (the object form of the prop);
  // any other prop value that is a table is an array.
  bool uiNodePropIsNode(lua_State* L, int index, std::string_view propName) {
    if (propName != "glyph" || !lua_istable(L, index)) {
      return false;
    }
    lua_getfield(L, index, "type");
    const bool isNode = lua_type(L, -1) == LUA_TSTRING;
    lua_pop(L, 1);
    return isNode;
  }

  // Recursively reads a ui.* node table { type, props, children } at `index`.
  // `parentPath`/`position` locate the node in the tree, naming the handlers it
  // registers. Malformed input is loud: the offending node/prop is logged and
  // skipped.
  bool readUiTreeNode(
      lua_State* L, int index, ui::UiTreeNode& out, int depth, const UiTreeRead& read, std::string_view parentPath,
      int position
  ) {
    if (depth > kUiTreeMaxDepth) {
      kLog.warn("plugin {}: ui tree deeper than {} levels, subtree dropped", read.ownerId, kUiTreeMaxDepth);
      return false;
    }
    if (!lua_istable(L, index)) {
      kLog.warn("plugin {}: ui tree node is not a table", read.ownerId);
      return false;
    }
    const int node = lua_absindex(L, index);

    out.type = tableOptionalStringField(L, node, "type");
    if (out.type.empty()) {
      kLog.warn("plugin {}: ui tree node without a type, dropped", read.ownerId);
      return false;
    }

    lua_getfield(L, node, "props");
    const int props = lua_gettop(L);
    const bool hasProps = lua_istable(L, props);
    if (hasProps) {
      // `key` is read before the rest of the props: it names this node's path,
      // and every handler registered below is named after that path.
      lua_getfield(L, props, "key");
      if (lua_type(L, -1) == LUA_TSTRING) {
        size_t keyLen = 0;
        const char* key = lua_tolstring(L, -1, &keyLen);
        out.key.assign(key, keyLen);
      }
      lua_pop(L, 1);
    }
    const std::string path = uiNodePath(parentPath, out.key, position);
    if (hasProps) {
      lua_pushnil(L);
      while (lua_next(L, props) != 0) {
        if (lua_isstring(L, -2)) {
          size_t keyLen = 0;
          const char* key = lua_tolstring(L, -2, &keyLen);
          const std::string_view propName(key, keyLen);
          if (propName == "key") {
            lua_pop(L, 1);
            continue;
          }
          if (lua_isfunction(L, -1)) {
            out.props.emplace(std::string(propName), registerUiHandler(L, read, path, propName));
          } else if (uiNodePropIsNode(L, -1, propName)) {
            ui::UiTreeNode nested;
            std::string nestedPath(path);
            nestedPath += '#';
            nestedPath += propName;
            if (readUiTreeNode(L, lua_absindex(L, -1), nested, depth + 1, read, nestedPath, 0)) {
              out.props.emplace(std::string(propName), std::move(nested));
            } else {
              kLog.warn(
                  "plugin {}: ui node '{}' prop '{}' has a malformed inline node", read.ownerId, out.type, propName
              );
            }
          } else {
            ui::UiTreeValue value;
            if (readUiTreeValue(L, -1, out.type, propName, value)) {
              out.props.emplace(std::string(propName), std::move(value));
            } else {
              kLog.warn(
                  "plugin {}: ui node '{}' prop '{}' has an unsupported value type", read.ownerId, out.type, propName
              );
            }
          }
        }
        lua_pop(L, 1);
      }
    }
    lua_pop(L, 1);

    lua_getfield(L, node, "children");
    if (lua_istable(L, -1)) {
      const int children = lua_gettop(L);
      const int count = std::min(lua_objlen(L, children), kUiTreeMaxChildren);
      if (lua_objlen(L, children) > kUiTreeMaxChildren) {
        kLog.warn(
            "plugin {}: ui node '{}' has more than {} children, extra dropped", read.ownerId, out.type,
            kUiTreeMaxChildren
        );
      }
      out.children.reserve(static_cast<std::size_t>(std::max(0, count)));
      for (int i = 1; i <= count; ++i) {
        lua_rawgeti(L, children, i);
        ui::UiTreeNode child;
        if (readUiTreeNode(L, lua_gettop(L), child, depth + 1, read, path, i - 1)) {
          out.children.push_back(std::move(child));
        }
        lua_pop(L, 1);
      }
    }
    lua_pop(L, 1);

    return true;
  }

  // render(tree) — replaces the entry's declarative control tree. Shared by
  // barWidget.render, desktopWidget.render, and panel.render.
  int luau_ui_render(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    auto* context = getContext(L);
    if (context == nullptr) {
      return 0;
    }
    // Function-valued props are registered into a fresh table that becomes the
    // live one only once the whole tree has read back cleanly.
    lua_newtable(L);
    const UiTreeRead read{.ownerId = context->ownerId, .handlers = lua_gettop(L)};
    ui::UiTreeNode tree;
    if (readUiTreeNode(L, 1, tree, 0, read, {}, 0)) {
      context->patch.uiTree = std::move(tree);
      lua_pushvalue(L, read.handlers);
      lua_setglobal(L, scripting::kUiHandlerTable);
    }
    lua_pop(L, 1);
    return 0;
  }

  // setWantsSecondTicks(bool) / setNeedsFrameTick(bool) — shared by
  // desktopWidget.* and panel.*.
  int luau_ui_setWantsSecondTicks(lua_State* L) {
    const bool wants = lua_toboolean(L, 1) != 0;
    if (auto* context = getContext(L)) {
      context->patch.wantsSecondTicks = wants;
    }
    return 0;
  }

  int luau_ui_setNeedsFrameTick(lua_State* L) {
    const bool needs = lua_toboolean(L, 1) != 0;
    if (auto* context = getContext(L)) {
      context->patch.needsFrameTick = needs;
    }
    return 0;
  }

  const luaL_Reg kDesktopWidgetLib[] = {
      {"render", luau_ui_render},
      {"setWantsSecondTicks", luau_ui_setWantsSecondTicks},
      {"setNeedsFrameTick", luau_ui_setNeedsFrameTick},
      {"setVisible", luau_setVisible},
      {nullptr, nullptr},
  };

  // layer.*: declarative UI tree for a [[layer]] entry. One runtime runs per output, and
  // outputName() names the output this instance draws on.
  const luaL_Reg kLayerLib[] = {
      {"render", luau_ui_render},
      {"setNeedsFrameTick", luau_ui_setNeedsFrameTick},
      {"outputName", luau_outputName},
      {nullptr, nullptr},
  };

  // ── panel.* — declarative UI tree for a [[panel]] entry ──

  // panel.close() — request the host close this panel.
  int luau_panel_close(lua_State* L) {
    if (auto* context = getContext(L)) {
      context->patch.requestClose = true;
    }
    return 0;
  }

  constexpr int kContextMenuMaxItems = 64;
  constexpr int kContextMenuMaxVisible = 30;
  constexpr std::size_t kContextMenuMaxIdBytes = 128;
  constexpr std::size_t kContextMenuMaxLabelBytes = 512;
  constexpr std::size_t kContextMenuMaxCallbackBytes = 128;

  std::string requiredExactStringField(
      lua_State* L, int tableIndex, const char* field, std::size_t maxBytes, std::string_view description
  ) {
    lua_getfield(L, tableIndex, field);
    if (lua_type(L, -1) != LUA_TSTRING) {
      luaL_error(
          L, "panel.openContextMenu: %.*s must be a string", static_cast<int>(description.size()), description.data()
      );
    }
    std::size_t len = 0;
    const char* value = lua_tolstring(L, -1, &len);
    if (len == 0 || len > maxBytes) {
      luaL_error(
          L, "panel.openContextMenu: %.*s must contain 1..%zu bytes", static_cast<int>(description.size()),
          description.data(), maxBytes
      );
    }
    std::string out(value, len);
    lua_pop(L, 1);
    return out;
  }

  int luau_panel_openContextMenu(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);

    scripting::ScriptContextMenuRequest request;
    request.onActivate = requiredExactStringField(L, 1, "onActivate", kContextMenuMaxCallbackBytes, "onActivate");

    lua_getfield(L, 1, "maxVisible");
    if (!lua_isnil(L, -1)) {
      const double value = luaL_checknumber(L, -1);
      if (!std::isfinite(value)
          || std::trunc(value) != value
          || value < 1.0
          || value > static_cast<double>(kContextMenuMaxVisible)) {
        luaL_error(L, "panel.openContextMenu: maxVisible must be an integer between 1 and %d", kContextMenuMaxVisible);
      }
      const int integer = static_cast<int>(value);
      request.maxVisible = static_cast<std::size_t>(integer);
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "context");
    switch (lua_type(L, -1)) {
    case LUA_TNIL:
      break;
    case LUA_TBOOLEAN:
      request.context = lua_toboolean(L, -1) != 0;
      break;
    case LUA_TNUMBER:
      request.context = lua_tonumber(L, -1);
      break;
    case LUA_TSTRING: {
      std::size_t len = 0;
      const char* value = lua_tolstring(L, -1, &len);
      request.context = std::string(value, len);
      break;
    }
    default:
      luaL_error(L, "panel.openContextMenu: context must be a string, number, boolean, or nil");
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "items");
    if (!lua_istable(L, -1)) {
      luaL_error(L, "panel.openContextMenu: items must be an array");
    }
    const int itemTable = lua_gettop(L);
    const int itemCount = lua_objlen(L, itemTable);
    if (itemCount < 1 || itemCount > kContextMenuMaxItems) {
      luaL_error(L, "panel.openContextMenu: items must contain 1..%d entries", kContextMenuMaxItems);
    }

    std::set<std::string, std::less<>> ids;
    bool hasActionableItem = false;
    request.items.reserve(static_cast<std::size_t>(itemCount));
    for (int i = 1; i <= itemCount; ++i) {
      lua_rawgeti(L, itemTable, i);
      if (!lua_istable(L, -1)) {
        luaL_error(L, "panel.openContextMenu: items[%d] must be a table", i);
      }
      const int itemIndex = lua_gettop(L);
      scripting::ScriptContextMenuItem item;

      lua_getfield(L, itemIndex, "kind");
      if (!lua_isnil(L, -1)) {
        if (lua_type(L, -1) != LUA_TSTRING) {
          luaL_error(L, "panel.openContextMenu: items[%d].kind must be a string", i);
        }
        const std::string_view kind = lua_tostring(L, -1);
        if (kind == "item") {
          item.kind = scripting::ScriptContextMenuItemKind::Action;
        } else if (kind == "separator") {
          item.kind = scripting::ScriptContextMenuItemKind::Separator;
          item.enabled = false;
        } else if (kind == "header") {
          item.kind = scripting::ScriptContextMenuItemKind::Header;
          item.enabled = false;
        } else {
          luaL_error(L, "panel.openContextMenu: items[%d].kind must be 'item', 'separator', or 'header'", i);
        }
      }
      lua_pop(L, 1);

      if (item.kind == scripting::ScriptContextMenuItemKind::Action) {
        item.id = requiredExactStringField(L, itemIndex, "id", kContextMenuMaxIdBytes, std::format("items[{}].id", i));
        item.label = requiredExactStringField(
            L, itemIndex, "label", kContextMenuMaxLabelBytes, std::format("items[{}].label", i)
        );
        if (!ids.insert(item.id).second) {
          luaL_error(L, "panel.openContextMenu: duplicate item id '%s'", item.id.c_str());
        }
        lua_getfield(L, itemIndex, "enabled");
        if (!lua_isnil(L, -1)) {
          if (lua_type(L, -1) != LUA_TBOOLEAN) {
            luaL_error(L, "panel.openContextMenu: items[%d].enabled must be a boolean", i);
          }
          item.enabled = lua_toboolean(L, -1) != 0;
        }
        lua_pop(L, 1);
        hasActionableItem = hasActionableItem || item.enabled;
      } else if (item.kind == scripting::ScriptContextMenuItemKind::Header) {
        item.label = requiredExactStringField(
            L, itemIndex, "label", kContextMenuMaxLabelBytes, std::format("items[{}].label", i)
        );
      }
      request.items.push_back(std::move(item));
      lua_pop(L, 1);
    }
    lua_pop(L, 1);

    if (!hasActionableItem) {
      luaL_error(L, "panel.openContextMenu: items must contain at least one enabled action");
    }

    auto* context = getContext(L);
    if (context == nullptr
        || !context->snapshot.pointerContext.has_value()
        || context->snapshot.pointerContext->serial == 0) {
      lua_pushboolean(L, 0);
      return 1;
    }
    request.pointer = *context->snapshot.pointerContext;
    context->contextMenuRequest = std::move(request);
    lua_pushboolean(L, 1);
    return 1;
  }

  const luaL_Reg kPanelLib[] = {
      {"render", luau_ui_render},
      {"close", luau_panel_close},
      {"openContextMenu", luau_panel_openContextMenu},
      {"setWantsSecondTicks", luau_ui_setWantsSecondTicks},
      {"setNeedsFrameTick", luau_ui_setNeedsFrameTick},
      {nullptr, nullptr},
  };

  void pushTomlNode(lua_State* L, const toml::node& node) {
    luaL_checkstack(L, 4, "noctalia.getSetting");
    if (const auto* table = node.as_table()) {
      lua_createtable(L, 0, static_cast<int>(table->size()));
      for (const auto& [key, value] : *table) {
        lua_pushlstring(L, key.str().data(), key.str().size());
        pushTomlNode(L, value);
        lua_settable(L, -3);
      }
    } else if (const auto* array = node.as_array()) {
      lua_createtable(L, static_cast<int>(array->size()), 0);
      int index = 1;
      for (const auto& value : *array) {
        pushTomlNode(L, value);
        lua_rawseti(L, -2, index++);
      }
    } else if (const auto* str = node.as_string()) {
      lua_pushlstring(L, str->get().data(), str->get().size());
    } else if (const auto* integer = node.as_integer()) {
      lua_pushnumber(L, static_cast<double>(integer->get()));
    } else if (const auto* floating = node.as_floating_point()) {
      lua_pushnumber(L, floating->get());
    } else if (const auto* boolean = node.as_boolean()) {
      lua_pushboolean(L, boolean->get() ? 1 : 0);
    } else {
      // config_export::serialize never emits TOML date/time values.
      lua_pushnil(L);
    }
  }
} // namespace

namespace scripting {

  int luau_getConfig(lua_State* L) {
    const char* key = luaL_checkstring(L, 1);
    auto* context = getContext(L);
    if (context == nullptr || context->settings == nullptr) {
      lua_pushnil(L);
      return 1;
    }

    auto it = context->settings->find(key);
    if (it == context->settings->end()) {
      kLog.warn("plugin {} read undeclared setting '{}'", context->ownerId, key);
      lua_pushnil(L);
      return 1;
    }

    std::visit(
        [L](const auto& val) {
          using T = std::decay_t<decltype(val)>;
          if constexpr (std::is_same_v<T, bool>) {
            lua_pushboolean(L, val ? 1 : 0);
          } else if constexpr (std::is_same_v<T, std::int64_t>) {
            lua_pushnumber(L, static_cast<double>(val));
          } else if constexpr (std::is_same_v<T, double>) {
            lua_pushnumber(L, val);
          } else if constexpr (std::is_same_v<T, std::string>) {
            lua_pushlstring(L, val.data(), val.size());
          } else if constexpr (std::is_same_v<T, std::vector<std::string>>) {
            lua_createtable(L, static_cast<int>(val.size()), 0);
            for (size_t i = 0; i < val.size(); ++i) {
              lua_pushlstring(L, val[i].data(), val[i].size());
              lua_rawseti(L, -2, static_cast<int>(i + 1));
            }
          } else if constexpr (std::is_same_v<T, WidgetSettingStringMap>) {
            lua_createtable(L, 0, static_cast<int>(val.size()));
            for (const auto& [mapKey, value] : val) {
              lua_pushlstring(L, value.data(), value.size());
              lua_setfield(L, -2, mapKey.c_str());
            }
          } else {
            lua_pushnil(L);
          }
        },
        it->second
    );
    return 1;
  }

  int pushConfigSetting(lua_State* L, const toml::table& config, std::string_view path) {
    const auto view = config.at_path(path);
    if (!view.node()) {
      lua_pushnil(L);
      return 1;
    }
    pushTomlNode(L, *view.node());
    return 1;
  }

  void registerPluginBindings(lua_State* L, PluginBindingContext* context) {
    lua_pushlightuserdata(L, context);
    lua_setglobal(L, kWidgetKey);

    luaL_register(L, "barWidget", kWidgetLib);
    lua_pop(L, 1);
    luaL_register(L, "shortcut", kShortcutLib);
    lua_pop(L, 1);
    luaL_register(L, "launcher", kLauncherLib);
    lua_pop(L, 1);
    luaL_register(L, "desktopWidget", kDesktopWidgetLib);
    lua_pop(L, 1);
    luaL_register(L, "panel", kPanelLib);
    lua_pop(L, 1);
    luaL_register(L, "layer", kLayerLib);
    lua_pop(L, 1);
  }

} // namespace scripting
