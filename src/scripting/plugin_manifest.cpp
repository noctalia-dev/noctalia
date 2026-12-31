#include "scripting/plugin_manifest.h"

#include "config/toml.h" // IWYU pragma: keep
#include "core/input/key_chord.h"
#include "core/log.h"
#include "scripting/plugin_api.h"
#include "scripting/plugin_id.h"
#include "scripting/plugin_manifest_table.h"
#include "scripting/plugin_panel_shell.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <mutex>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>

namespace scripting {

  namespace {

    constexpr Logger kLog("plugin-manifest");

    std::optional<double> numericSetting(const WidgetSettingValue& value) {
      if (const auto* i = std::get_if<std::int64_t>(&value)) {
        return static_cast<double>(*i);
      }
      if (const auto* d = std::get_if<double>(&value)) {
        return *d;
      }
      return std::nullopt;
    }

    bool valueEqual(const WidgetSettingValue& a, const WidgetSettingValue& b) {
      const auto aNum = numericSetting(a);
      const auto bNum = numericSetting(b);
      if (aNum.has_value() || bNum.has_value()) {
        return aNum.has_value() && bNum.has_value() && *aNum == *bNum;
      }
      if (a.index() != b.index()) {
        return false;
      }
      return std::visit(
          [&](const auto& av) {
            using T = std::decay_t<decltype(av)>;
            const auto* bv = std::get_if<T>(&b);
            return bv != nullptr && av == *bv;
          },
          a
      );
    }

    // Each entry kind paired with its TOML array-table name.
    constexpr std::array<std::pair<PluginEntryKind, std::string_view>, 7> kEntryKinds{{
        {PluginEntryKind::Widget, "widget"},
        {PluginEntryKind::Panel, "panel"},
        {PluginEntryKind::Shortcut, "shortcut"},
        {PluginEntryKind::DesktopWidget, "desktop_widget"},
        {PluginEntryKind::LauncherProvider, "launcher_provider"},
        {PluginEntryKind::Service, "service"},
        {PluginEntryKind::Layer, "layer"},
    }};

    // Setting type names. An alias row names its canonical spelling: it still loads, but lint
    // reports it so manifests converge on one name.
    struct FieldTypeName {
      std::string_view name;
      ManifestFieldType type;
      std::string_view canonical;
    };

    constexpr std::array<FieldTypeName, 16> kFieldTypeNames{{
        {"string", ManifestFieldType::String, {}},
        {"string_list", ManifestFieldType::StringList, {}},
        {"string_map", ManifestFieldType::StringMap, {}},
        {"bool", ManifestFieldType::Bool, {}},
        {"int", ManifestFieldType::Int, {}},
        {"double", ManifestFieldType::Double, {}},
        {"select", ManifestFieldType::Select, {}},
        {"file", ManifestFieldType::File, {}},
        {"folder", ManifestFieldType::Folder, {}},
        {"glyph", ManifestFieldType::Glyph, {}},
        {"color", ManifestFieldType::Color, {}},
        {"boolean", ManifestFieldType::Bool, "bool"},
        {"integer", ManifestFieldType::Int, "int"},
        {"number", ManifestFieldType::Double, "double"},
        {"float", ManifestFieldType::Double, "double"},
        {"enum", ManifestFieldType::Select, "select"},
    }};

    std::string tableString(const ManifestTable& tbl, std::string_view key, std::string fallback = {}) {
      const auto node = tbl[key];
      if (auto value = node.value<std::string>()) {
        return *value;
      }
      if (node) {
        tbl.problem("{} must be a string", key);
      }
      return fallback;
    }

    bool tableBool(const ManifestTable& tbl, std::string_view key, bool fallback) {
      const auto node = tbl[key];
      if (node && !node.is_boolean()) {
        tbl.problem("{} must be a bool", key);
      }
      return node.value<bool>().value_or(fallback);
    }

    std::vector<std::string> tableStringArray(const ManifestTable& tbl, std::string_view key) {
      std::vector<std::string> out;
      const auto node = tbl[key];
      const auto* values = node.as_array();
      if (values == nullptr) {
        if (node) {
          tbl.problem("{} must be an array of strings", key);
        }
        return out;
      }
      for (const auto& item : *values) {
        if (auto value = item.value<std::string>()) {
          out.push_back(*value);
        } else {
          tbl.problem("{} must contain only strings", key);
        }
      }
      return out;
    }

    // A TOML number written as either an integer or a float.
    std::optional<double> tableNumber(const ManifestTable& tbl, std::string_view key) {
      const auto node = tbl[key];
      if (auto i = node.value<std::int64_t>()) {
        return static_cast<double>(*i);
      }
      if (auto d = node.value<double>()) {
        return d;
      }
      return std::nullopt;
    }

    // An unknown type loads as a string setting.
    ManifestFieldType parseFieldType(const ManifestTable& field) {
      const std::string name = tableString(field, "type", "string");
      const auto* const it = std::ranges::find(kFieldTypeNames, name, &FieldTypeName::name);
      if (it == kFieldTypeNames.end()) {
        field.problem("unknown type '{}'", name);
        return ManifestFieldType::String;
      }
      if (!it->canonical.empty()) {
        field.problem("type '{}' is an alias; use '{}'", name, it->canonical);
      }
      return it->type;
    }

    bool parseFieldDefault(const ManifestTable& field, ManifestField& out, std::string& error) {
      const auto node = field["default"];
      if (!node && out.type != ManifestFieldType::File && out.type != ManifestFieldType::Folder) {
        field.problem("default is required");
      }
      switch (out.type) {
      case ManifestFieldType::Bool:
        if (node && !node.is_boolean()) {
          field.problem("default must be a bool");
        }
        out.boolDefault = node.value<bool>().value_or(false);
        break;
      case ManifestFieldType::Int: {
        const auto value = node.value<std::int64_t>();
        if (!value.has_value()) {
          error = "setting '" + out.key + "' int default must be an integer";
          return false;
        }
        out.numberDefault = static_cast<double>(*value);
        break;
      }
      case ManifestFieldType::Double: {
        const auto value =
            node.value<std::int64_t>().transform(
                                          [](std::int64_t integer) { return static_cast<double>(integer); }
            ).or_else([&node] { return node.value<double>(); });
        if (!value.has_value() || !std::isfinite(*value)) {
          error = "setting '" + out.key + "' double default must be a finite number";
          return false;
        }
        out.numberDefault = *value;
        break;
      }
      case ManifestFieldType::StringList:
        if (const auto* values = node.as_array()) {
          for (const auto& valueNode : *values) {
            if (auto value = valueNode.value<std::string>()) {
              out.stringListDefault.push_back(*value);
            } else {
              field.problem("default must contain only strings");
            }
          }
        } else if (node) {
          field.problem("default must be an array of strings");
        }
        break;
      case ManifestFieldType::StringMap:
        if (const auto* values = node.as_table()) {
          for (const auto& [key, valueNode] : *values) {
            const auto value = valueNode.value<std::string>();
            if (!value.has_value()) {
              error = "setting '" + out.key + "' string_map default values must be strings";
              return false;
            }
            out.stringMapDefault.emplace(std::string(key.str()), *value);
          }
        } else if (node) {
          error = "setting '" + out.key + "' string_map default must be a table";
          return false;
        }
        break;
      default:
        if (auto value = node.value<std::string>()) {
          out.stringDefault = std::move(*value);
          if (out.stringDefault.empty()
              && (out.type == ManifestFieldType::Glyph || out.type == ManifestFieldType::Color)) {
            field.problem("default must not be empty");
          }
        } else if (node) {
          field.problem("default must be a string");
        }
        break;
      }
      return true;
    }

    bool parseFieldNumberOptions(const ManifestTable& field, ManifestField& out, std::string& error) {
      const bool isInteger = out.type == ManifestFieldType::Int;
      const bool isDouble = out.type == ManifestFieldType::Double;
      const bool isNumeric = isInteger || isDouble;

      const auto parseOption = [&](std::string_view key, std::optional<double>& destination) {
        if (!field.contains(key)) {
          return true;
        }
        if (!isNumeric) {
          error = "setting '" + out.key + "' " + std::string(key) + " is only valid for int or double";
          return false;
        }

        const auto node = field[key];
        std::optional<double> value;
        if (const auto integer = node.value<std::int64_t>()) {
          value = static_cast<double>(*integer);
        } else if (isDouble) {
          value = node.value<double>();
        }
        if (!value.has_value() || !std::isfinite(*value)) {
          error = "setting '"
              + out.key
              + "' "
              + std::string(key)
              + (isInteger ? " must be an integer" : " must be a finite number");
          return false;
        }
        destination = value;
        return true;
      };

      if (!parseOption("min", out.minValue) || !parseOption("max", out.maxValue)) {
        return false;
      }

      std::optional<double> step;
      if (!parseOption("step", step)) {
        return false;
      }
      if (step.has_value()) {
        if (*step <= 0.0) {
          error = "setting '" + out.key + "' step must be greater than zero";
          return false;
        }
        out.step = *step;
      }

      if (!isNumeric) {
        return true;
      }
      if (out.minValue.has_value() && out.maxValue.has_value() && *out.minValue > *out.maxValue) {
        error = "setting '" + out.key + "' min must be less than or equal to max";
        return false;
      }
      if (out.minValue.has_value() && out.numberDefault < *out.minValue) {
        error = "setting '" + out.key + "' default must be greater than or equal to min";
        return false;
      }
      if (out.maxValue.has_value() && out.numberDefault > *out.maxValue) {
        error = "setting '" + out.key + "' default must be less than or equal to max";
        return false;
      }
      return true;
    }

    bool parseFieldOptions(const ManifestTable& field, ManifestField& out, std::string& error) {
      const auto optionsNode = field["options"];
      const auto* options = optionsNode.as_array();
      if (options == nullptr) {
        if (optionsNode) {
          field.problem("options must be an array of tables");
        } else if (out.type == ManifestFieldType::Select) {
          field.problem("select settings require options");
        }
        return true;
      }
      if (out.type != ManifestFieldType::Select) {
        field.problem("options is only valid for select settings");
      } else if (options->empty()) {
        field.problem("select settings require options");
      }
      for (const auto& node : *options) {
        const auto* rawOption = node.as_table();
        if (rawOption == nullptr) {
          error = "setting '" + out.key + "' option must be a table with value and label_key";
          return false;
        }
        ManifestTable optTable(*rawOption, field.problems());
        optTable.setContext("{} option #{}", field.context(), out.options.size() + 1);
        ManifestSelectOption opt;
        opt.value = tableString(optTable, "value");
        if (opt.value.empty()) {
          error = "setting '" + out.key + "' option is missing 'value'";
          return false;
        }
        optTable.setContext("{} option '{}'", field.context(), opt.value);
        if (optTable.contains("label")) {
          error = "setting '"
              + out.key
              + "' option '"
              + opt.value
              + "' uses 'label'; use 'label_key' that points to translation key instead";
          return false;
        }
        opt.labelKey = tableString(optTable, "label_key");
        if (opt.labelKey.empty()) {
          error = "setting '" + out.key + "' option '" + opt.value + "' is missing 'label_key'";
          return false;
        }
        optTable.reportUnknownKeys();
        out.options.push_back(std::move(opt));
      }
      return true;
    }

    void parseFieldExtensions(const ManifestTable& field, ManifestField& out) {
      if (out.type != ManifestFieldType::File && field["extensions"]) {
        field.problem("extensions is only valid for file settings");
      }
      out.extensions = tableStringArray(field, "extensions");
    }

    void parseFieldVisibility(const ManifestTable& field, ManifestField& out) {
      const auto visibleNode = field["visible_when"];
      const auto* rawVisible = visibleNode.as_table();
      if (rawVisible == nullptr) {
        if (visibleNode) {
          field.problem("visible_when must be a table");
        }
        return;
      }
      ManifestTable visible(*rawVisible, field.problems());
      visible.setContext("{} visible_when", field.context());
      ManifestVisibility vis;
      vis.key = tableString(visible, "key");
      if (vis.key.empty()) {
        visible.problem("key must be a non-empty string");
      }
      if (const auto* values = visible["values"].as_array()) {
        for (const auto& node : *values) {
          if (auto value = node.value<std::string>()) {
            vis.values.push_back(*value);
          } else if (auto boolean = node.value<bool>()) {
            vis.values.emplace_back(*boolean ? "true" : "false");
          } else {
            visible.problem("values must contain only strings or bools");
          }
        }
      }
      if (vis.values.empty()) {
        visible.problem("values must be a non-empty array");
      }
      visible.reportUnknownKeys();
      if (!vis.key.empty() && !vis.values.empty()) {
        out.visibleWhen = std::move(vis);
      }
    }

    // A setting without a key is skipped (returned with an empty key).
    std::optional<ManifestField>
    parseField(ManifestTable& field, std::string_view owner, std::uint32_t pluginApiVersion, std::string& error) {
      ManifestField out;
      out.key = tableString(field, "key");
      if (out.key.empty()) {
        field.problem("key must be a non-empty string");
        return out;
      }
      field.setContext("{}{}setting '{}'", owner, owner.empty() ? "" : " ", out.key);
      out.type = parseFieldType(field);
      if (out.type == ManifestFieldType::StringMap && pluginApiVersion < kStringMapSettingPluginApiVersion) {
        error = "setting '"
            + out.key
            + "' type 'string_map' requires plugin_api >= "
            + std::to_string(kStringMapSettingPluginApiVersion);
        return std::nullopt;
      }
      if (field.contains("label")) {
        error = "setting '" + out.key + "' uses 'label'; use 'label_key' that points to translation key instead";
        return std::nullopt;
      }
      if (field.contains("description")) {
        error = "setting '"
            + out.key
            + "' uses 'description'; use 'description_key' that points to translation key instead";
        return std::nullopt;
      }
      out.labelKey = tableString(field, "label_key");
      if (out.labelKey.empty()) {
        error = "setting '" + out.key + "' is missing 'label_key'";
        return std::nullopt;
      }
      out.descriptionKey = tableString(field, "description_key");
      out.advanced = tableBool(field, "advanced", false);
      if (field.contains("secret")) {
        if (pluginApiVersion < kSecretSettingPluginApiVersion) {
          error = "setting '"
              + out.key
              + "' key 'secret' requires plugin_api >= "
              + std::to_string(kSecretSettingPluginApiVersion);
          return std::nullopt;
        }
        out.secret = tableBool(field, "secret", false);
        if (out.secret
            && out.type != ManifestFieldType::String
            && out.type != ManifestFieldType::StringList
            && out.type != ManifestFieldType::StringMap) {
          error = "setting '" + out.key + "' secret = true requires type string, string_list, or string_map";
          return std::nullopt;
        }
      }
      if (!parseFieldDefault(field, out, error)) {
        return std::nullopt;
      }
      if (!parseFieldNumberOptions(field, out, error)) {
        return std::nullopt;
      }
      if (!parseFieldOptions(field, out, error)) {
        return std::nullopt;
      }
      if (out.type == ManifestFieldType::Select
          && !out.options.empty()
          && field["default"].is_string()
          && !std::ranges::contains(out.options, out.stringDefault, &ManifestSelectOption::value)) {
        field.problem("default '{}' is not one of the option values", out.stringDefault);
      }
      parseFieldExtensions(field, out);
      parseFieldVisibility(field, out);
      field.reportUnknownKeys();
      return out;
    }

    // Parses the [[setting]] array of the manifest root or of an entry into `out`.
    bool parseSettings(
        const ManifestTable& owner, std::uint32_t pluginApiVersion, std::vector<ManifestField>& out, std::string& error
    ) {
      const auto settingsNode = owner["setting"];
      const auto* settings = settingsNode.as_array();
      if (settings == nullptr) {
        if (settingsNode) {
          owner.problem("setting must be an array of tables");
        }
        return true;
      }
      std::size_t index = 0;
      for (const auto& node : *settings) {
        ++index;
        const auto* rawSetting = node.as_table();
        if (rawSetting == nullptr) {
          owner.problem("setting #{} must be a table", index);
          continue;
        }
        ManifestTable settingTable(*rawSetting, owner.problems());
        settingTable.setContext("{}{}setting #{}", owner.context(), owner.context().empty() ? "" : " ", index);
        auto field = parseField(settingTable, owner.context(), pluginApiVersion, error);
        if (!field.has_value()) {
          return false;
        }
        if (field->key.empty()) {
          continue;
        }
        if (std::ranges::contains(out, field->key, &ManifestField::key)) {
          settingTable.problem("duplicate setting key");
        }
        out.push_back(std::move(*field));
      }
      return true;
    }

    // Entry-level [[<entry>.setting]] is only honored for kinds that have a
    // settings editor: bar widgets and desktop widgets edit per-instance, panels
    // edit from the plugin page. Launcher providers, shortcuts, and services are
    // singletons with no settings surface; use a plugin-level [[setting]] instead.
    constexpr bool entryKindSupportsSettings(PluginEntryKind kind) {
      switch (kind) {
      case PluginEntryKind::Widget:
      case PluginEntryKind::DesktopWidget:
      case PluginEntryKind::Panel:
        return true;
      default:
        return false;
      }
    }

    bool parseEntries(
        const ManifestTable& root, PluginEntryKind kind, std::string_view tableName, PluginManifest& manifest,
        std::string& error
    ) {
      const auto entriesNode = root[tableName];
      const auto* entries = entriesNode.as_array();
      if (entries == nullptr) {
        if (entriesNode) {
          root.problem("{} must be an array of tables", tableName);
        }
        return true;
      }
      std::size_t index = 0;
      for (const auto& node : *entries) {
        ++index;
        const auto* rawEntry = node.as_table();
        if (rawEntry == nullptr) {
          root.problem("{} #{} must be a table", tableName, index);
          continue;
        }
        ManifestTable entryTable(*rawEntry, root.problems());
        entryTable.setContext("{} #{}", tableName, index);
        PluginEntry entry;
        entry.kind = kind;
        entry.id = tableString(entryTable, "id");
        entry.entry = tableString(entryTable, "entry");
        if (entry.id.empty()) {
          entryTable.problem("id must be a non-empty string");
          continue;
        }
        entryTable.setContext("{} entry '{}'", tableName, entry.id);
        if (entry.entry.empty()) {
          entryTable.problem("entry must be a non-empty string");
        }
        if (entryTable["setting"].as_array() != nullptr && !entryKindSupportsSettings(kind)) {
          error = "entry '"
              + entry.id
              + "' of kind '"
              + std::string(tableName)
              + "' declares [["
              + std::string(tableName)
              + ".setting]], but entry-level settings are only supported for widget, desktop_widget, and panel "
                "entries; move it to a plugin-level [[setting]]";
          return false;
        }
        if (!parseSettings(entryTable, manifest.pluginApiVersion, entry.settings, error)) {
          return false;
        }
        if (kind == PluginEntryKind::Panel) {
          // width/height: absent = host default, positive number = logical px,
          // the literal string "fill" = span the output's available extent on
          // that axis. Anything else is a manifest error, never a default.
          const auto parsePanelExtent = [&](const char* key, double& outSize, bool& outFill) -> bool {
            const auto extentNode = entryTable[key];
            if (!extentNode) {
              return true;
            }
            if (const auto* str = extentNode.as_string()) {
              if (str->get() == "fill") {
                outFill = true;
                return true;
              }
            } else if (
                const auto number = tableNumber(entryTable, key);
                number.has_value() && std::isfinite(*number) && *number > 0.0
            ) {
              outSize = *number;
              return true;
            }
            error = "panel entry '"
                + entry.id
                + "': "
                + key
                + (std::string_view(key) == "height" ? R"( must be a positive number, "fill", or "content")"
                                                     : R"( must be a positive number or "fill")");
            return false;
          };
          // height = "content" fits the panel to its rendered tree, up to max_height.
          if (const auto* height = entryTable["height"].as_string(); height != nullptr && height->get() == "content") {
            if (manifest.pluginApiVersion < kPanelContentHeightPluginApiVersion) {
              error = "panel entry '"
                  + entry.id
                  + R"(': height = "content" requires plugin_api >= )"
                  + std::to_string(kPanelContentHeightPluginApiVersion);
              return false;
            }
            entry.panelHeightContent = true;
          } else if (!parsePanelExtent("height", entry.panelHeight, entry.panelHeightFill)) {
            return false;
          }
          if (!parsePanelExtent("width", entry.panelWidth, entry.panelWidthFill)) {
            return false;
          }
          if (entryTable["max_height"]) {
            const auto maxHeight = tableNumber(entryTable, "max_height");
            if (!entry.panelHeightContent) {
              error = "panel entry '" + entry.id + R"(': max_height requires height = "content")";
              return false;
            }
            if (!maxHeight.has_value() || !std::isfinite(*maxHeight) || *maxHeight <= 0.0) {
              error = "panel entry '" + entry.id + "': max_height must be a positive number";
              return false;
            }
            entry.panelMaxHeight = *maxHeight;
          } else if (entry.panelHeightContent) {
            // The surface is allocated at the maximum for as long as the panel is open.
            error = "panel entry '" + entry.id + R"(': height = "content" requires max_height)";
            return false;
          }
          if (const std::string placement = tableString(entryTable, "placement"); !placement.empty()) {
            if (!enumFromKey(kPanelPlacements, placement).has_value()) {
              entryTable.problem(R"(placement must be "attached" or "floating")");
            }
            entry.panelPlacementDefault = placement;
          }
          if ((entry.panelWidthFill || entry.panelHeightFill) && entry.panelPlacementDefault != "floating") {
            error = "panel entry '" + entry.id + R"(': width/height "fill" requires placement = "floating")";
            return false;
          }
          if (const std::string position = tableString(entryTable, "position"); !position.empty()) {
            if (!isValidPanelPosition(position)) {
              entryTable.problem("unknown position '{}'", position);
            }
            entry.panelPositionDefault = position;
          }
          if (const auto openNearClick = entryTable["open_near_click"];
              const auto* value = openNearClick.as_boolean()) {
            entry.panelOpenNearClickDefault = value->get();
          } else if (openNearClick) {
            entryTable.problem("open_near_click must be a bool");
          }
          if (entryTable["layer"]) {
            if (manifest.pluginApiVersion < kPanelLayerPluginApiVersion) {
              error = "panel entry '"
                  + entry.id
                  + "': layer requires plugin_api >= "
                  + std::to_string(kPanelLayerPluginApiVersion);
              return false;
            }
            const auto* layer = entryTable["layer"].as_string();
            if (layer == nullptr || !isValidPanelLayer(layer->get())) {
              error = "panel entry '" + entry.id + R"(': layer must be "follow", "top" or "overlay")";
              return false;
            }
            if (panelLayerFollowsFloating(layer->get())
                && manifest.pluginApiVersion < kPanelLayerFollowPluginApiVersion) {
              error = "panel entry '"
                  + entry.id
                  + "': layer \"follow\" requires plugin_api >= "
                  + std::to_string(kPanelLayerFollowPluginApiVersion);
              return false;
            }
            entry.panelLayerDefault = layer->get();
          }
          if (entryTable["dismiss_on_outside_click"]) {
            if (manifest.pluginApiVersion < kPanelDismissOnOutsideClickPluginApiVersion) {
              error = "panel entry '"
                  + entry.id
                  + "': dismiss_on_outside_click requires plugin_api >= "
                  + std::to_string(kPanelDismissOnOutsideClickPluginApiVersion);
              return false;
            }
            if (const auto* dismissOutside = entryTable["dismiss_on_outside_click"].as_boolean()) {
              entry.panelDismissOnOutsideClick = dismissOutside->get();
            } else {
              error = "panel entry '" + entry.id + "': dismiss_on_outside_click must be a bool";
              return false;
            }
          }
          if (entryTable["keyboard_focus"]) {
            if (manifest.pluginApiVersion < kPanelKeyboardFocusPluginApiVersion) {
              error = "panel entry '"
                  + entry.id
                  + "': keyboard_focus requires plugin_api >= "
                  + std::to_string(kPanelKeyboardFocusPluginApiVersion);
              return false;
            }
            const auto* keyboardFocus = entryTable["keyboard_focus"].as_string();
            if (keyboardFocus == nullptr || !isValidPanelKeyboardFocus(keyboardFocus->get())) {
              error = "panel entry '" + entry.id + R"(': keyboard_focus must be "on_demand", "exclusive" or "none")";
              return false;
            }
            entry.panelKeyboardFocus = keyboardFocus->get();
            // Outside-click dismissal is served either by the click shield (which
            // swallows the click meant for the app below) or by a compositor focus
            // grab (which takes keyboard focus). Neither is compatible with a panel
            // that must never touch focus.
            if (entry.panelKeyboardFocus == "none" && entry.panelDismissOnOutsideClick) {
              error = "panel entry '"
                  + entry.id
                  + R"(': keyboard_focus = "none" requires dismiss_on_outside_click = false)";
              return false;
            }
          }
          if (entryTable["persistent"]) {
            if (manifest.pluginApiVersion < kPersistentPanelPluginApiVersion) {
              error = "panel entry '"
                  + entry.id
                  + "': persistent requires plugin_api >= "
                  + std::to_string(kPersistentPanelPluginApiVersion);
              return false;
            }
            const auto* persistent = entryTable["persistent"].as_boolean();
            if (persistent == nullptr) {
              error = "panel entry '" + entry.id + "': persistent must be a bool";
              return false;
            }
            entry.panelPersistent = persistent->get();
          }
          if (entryTable["modal"]) {
            // No plugin_api gate: older shells ignore the key, so a plugin can set it
            // without raising its minimum.
            const auto* modal = entryTable["modal"].as_boolean();
            if (modal == nullptr) {
              error = "panel entry '" + entry.id + "': modal must be a bool";
              return false;
            }
            entry.panelModal = modal->get();
          }
          if (entry.panelPersistent && entry.panelModal) {
            error = "panel entry '" + entry.id + "': modal = true is not supported with persistent = true";
            return false;
          }
          if (entry.panelModal && entry.panelKeyboardFocus == "none") {
            error = "panel entry '" + entry.id + R"(': modal = true is incompatible with keyboard_focus = "none")";
            return false;
          }
          if (entry.panelPersistent && entry.panelHeightContent) {
            error = "panel entry '" + entry.id + R"(': height = "content" is not supported with persistent = true)";
            return false;
          }
          if (entry.panelPersistent) {
            // A persistent panel has neither click shield nor focus grab.
            if (entry.panelDismissOnOutsideClick) {
              error = "panel entry '" + entry.id + "': persistent = true requires dismiss_on_outside_click = false";
              return false;
            }
            // Exclusive keyboard focus on a surface that is never dismissed would
            // hold the keyboard away from every other window for good.
            if (entry.panelKeyboardFocus == "exclusive") {
              error = "panel entry '"
                  + entry.id
                  + R"(': persistent = true is incompatible with keyboard_focus = "exclusive")";
              return false;
            }
            // Attached placement is resolved pre-commit against a live bar, which a
            // panel outside the active-panel slot has no relationship to.
            if (entry.panelPlacementDefault == "attached") {
              error = "panel entry '" + entry.id + R"(': persistent = true requires placement = "floating")";
              return false;
            }
          }
          if (entryTable["capture_keys"]) {
            if (manifest.pluginApiVersion < kPanelCaptureKeysPluginApiVersion) {
              error = "panel entry '"
                  + entry.id
                  + "': capture_keys requires plugin_api >= "
                  + std::to_string(kPanelCaptureKeysPluginApiVersion);
              return false;
            }
            if (entryTable["capture_keys"].as_array() == nullptr) {
              error = "panel entry '" + entry.id + "': capture_keys must be an array of key chord strings";
              return false;
            }
            entry.panelCaptureKeys = tableStringArray(entryTable, "capture_keys");
            for (const std::string& spec : entry.panelCaptureKeys) {
              // parseKeyChordSpec throws on a Super-family modifier, which belongs to the
              // compositor rather than to a panel.
              bool parsed = false;
              try {
                parsed = parseKeyChordSpec(spec).has_value();
              } catch (const std::exception& e) {
                error = "panel entry '" + entry.id + "': capture_keys entry '" + spec + "': " + e.what();
                return false;
              }
              if (!parsed) {
                error = "panel entry '" + entry.id + "': capture_keys entry '" + spec + "' is not a valid key chord";
                return false;
              }
            }
            // A panel that never takes focus never receives a key to capture.
            if (entry.panelKeyboardFocus == "none") {
              error =
                  "panel entry '" + entry.id + R"(': capture_keys requires keyboard_focus "on_demand" or "exclusive")";
              return false;
            }
          }
          injectStandardPanelShellSettings(entry);
        }
        if (kind == PluginEntryKind::Widget) {
          if (entryTable["actions"]) {
            if (manifest.pluginApiVersion < kWidgetGestureActionsPluginApiVersion) {
              error = "widget entry '"
                  + entry.id
                  + "': actions requires plugin_api >= "
                  + std::to_string(kWidgetGestureActionsPluginApiVersion);
              return false;
            }
            if (entryTable["actions"].as_table() == nullptr) {
              error = "widget entry '" + entry.id + "': actions must be a table of gesture bindings";
              return false;
            }
          }
          if (const auto* actionsTable = entryTable["actions"].as_table()) {
            for (const auto& [gestureKey, actionNode] : *actionsTable) {
              const auto action = actionNode.value<std::string>();
              if (!action.has_value()) {
                error =
                    "widget entry '" + entry.id + "': actions." + std::string(gestureKey.str()) + " must be a string";
                return false;
              }
              entry.widgetActions.emplace_back(std::string(gestureKey.str()), *action);
            }
          }
          if (entryTable["hover_highlight"]) {
            if (manifest.pluginApiVersion < kWidgetHoverHighlightPluginApiVersion) {
              error = "widget entry '"
                  + entry.id
                  + "': hover_highlight requires plugin_api >= "
                  + std::to_string(kWidgetHoverHighlightPluginApiVersion);
              return false;
            }
            const auto* hoverHighlight = entryTable["hover_highlight"].as_boolean();
            if (hoverHighlight == nullptr) {
              error = "widget entry '" + entry.id + "': hover_highlight must be a bool";
              return false;
            }
            entry.widgetHoverHighlight = hoverHighlight->get();
          }
        }
        if (kind == PluginEntryKind::Layer) {
          if (manifest.pluginApiVersion < kLayerEntryPluginApiVersion) {
            error =
                "layer entry '" + entry.id + "' requires plugin_api >= " + std::to_string(kLayerEntryPluginApiVersion);
            return false;
          }
          std::string layerError;
          if (!parsePluginLayerTable(entryTable, entry.layerConfig, layerError)) {
            error = "layer entry '" + entry.id + "': " + layerError;
            return false;
          }
          if (const auto visible = entryTable["visible"]) {
            if (visible.as_boolean() == nullptr) {
              error = "layer entry '" + entry.id + "': visible must be a bool";
              return false;
            }
            entry.layerVisible = visible.as_boolean()->get();
          }
        }
        if (kind == PluginEntryKind::LauncherProvider) {
          entry.launcherPrefix = tableString(entryTable, "prefix");
          entry.launcherGlyph = tableString(entryTable, "glyph");
          entry.launcherGlobalSearch = tableBool(entryTable, "include_in_global_search", false);
          entry.launcherDebounceMs =
              std::max(0, static_cast<int>(tableNumber(entryTable, "debounce_ms").value_or(0.0)));
          if (const auto debounce = entryTable["debounce_ms"];
              debounce && (!debounce.is_integer() || debounce.as_integer()->get() < 0)) {
            entryTable.problem("debounce_ms must be a non-negative integer");
          }
          const auto categoriesNode = entryTable["category"];
          if (const auto* cats = categoriesNode.as_array()) {
            std::size_t categoryIndex = 0;
            for (const auto& catNode : *cats) {
              ++categoryIndex;
              const auto* rawCategory = catNode.as_table();
              if (rawCategory == nullptr) {
                entryTable.problem("category #{} must be a table", categoryIndex);
                continue;
              }
              ManifestTable catTable(*rawCategory, entryTable.problems());
              catTable.setContext("{} category #{}", entryTable.context(), categoryIndex);
              ManifestLauncherCategory cat;
              cat.label = tableString(catTable, "label");
              cat.glyph = tableString(catTable, "glyph");
              catTable.reportUnknownKeys();
              if (cat.label.empty()) {
                catTable.problem("label must be a non-empty string");
                continue;
              }
              entry.launcherCategories.push_back(std::move(cat));
            }
          } else if (categoriesNode) {
            entryTable.problem("category must be an array of tables");
          }
        }
        entryTable.reportUnknownKeys();
        manifest.entries.push_back(std::move(entry));
      }
      return true;
    }

  } // namespace

  WidgetSettingValue ManifestField::defaultValue() const {
    switch (type) {
    case ManifestFieldType::Bool:
      return WidgetSettingValue{boolDefault};
    case ManifestFieldType::Int:
      return WidgetSettingValue{static_cast<std::int64_t>(numberDefault)};
    case ManifestFieldType::Double:
      return WidgetSettingValue{numberDefault};
    case ManifestFieldType::StringList:
      return WidgetSettingValue{stringListDefault};
    case ManifestFieldType::StringMap:
      return WidgetSettingValue{stringMapDefault};
    default:
      return WidgetSettingValue{stringDefault};
    }
  }

  const PluginEntry* PluginManifest::findEntry(std::string_view entryId) const {
    const auto it = std::ranges::find(entries, entryId, &PluginEntry::id);
    return it != entries.end() ? &*it : nullptr;
  }

  bool isValidPluginVersion(std::string_view version) {
    std::size_t componentStart = 0;
    for (std::size_t componentIndex = 0; componentIndex < 3; ++componentIndex) {
      const bool isLast = componentIndex == 2;
      const std::size_t separator = version.find('.', componentStart);
      if ((isLast && separator != std::string_view::npos) || (!isLast && separator == std::string_view::npos)) {
        return false;
      }

      const std::string_view component =
          version.substr(componentStart, isLast ? std::string_view::npos : separator - componentStart);
      if (component.empty()
          || (component.size() > 1 && component.front() == '0')
          || !std::ranges::all_of(component, [](char ch) { return ch >= '0' && ch <= '9'; })) {
        return false;
      }
      if (!isLast) {
        componentStart = separator + 1;
      }
    }
    return true;
  }

  std::unordered_map<std::string, WidgetSettingValue>
  seedEntrySettings(const PluginEntry& entry, const std::unordered_map<std::string, WidgetSettingValue>& overrides) {
    std::unordered_map<std::string, WidgetSettingValue> seeded;
    seeded.reserve(entry.settings.size());
    for (const ManifestField& field : entry.settings) {
      if (const auto it = overrides.find(field.key); it != overrides.end()) {
        seeded.emplace(field.key, it->second);
      } else {
        seeded.emplace(field.key, field.defaultValue());
      }
    }
    return seeded;
  }

  namespace {

    // `text` holds the file contents; std::nullopt parses from disk to keep toml++'s open-error text.
    std::optional<PluginManifest> parseManifest(
        const std::filesystem::path& manifestPath, const std::optional<std::string>& text, std::string* error,
        std::vector<std::string>* problems
    ) {
      const auto fail = [error](std::string message) -> std::optional<PluginManifest> {
        if (error != nullptr) {
          *error = std::move(message);
        }
        return std::nullopt;
      };

      toml::table rootTable;
      try {
        rootTable =
            text.has_value() ? toml::parse(*text, manifestPath.string()) : toml::parse_file(manifestPath.string());
      } catch (const toml::parse_error& e) {
        return fail(std::string("parse error: ") + e.description().data());
      }
      const ManifestTable root(rootTable, problems);

      PluginManifest manifest;
      manifest.id = tableString(root, "id");
      if (manifest.id.empty()) {
        return fail("missing mandatory key 'id'");
      }
      if (!isValidPluginId(manifest.id)) {
        return fail("invalid plugin id '" + manifest.id + "' (expected author/plugin)");
      }
      manifest.name = tableString(root, "name");
      if (manifest.name.empty()) {
        return fail("missing mandatory key 'name'");
      }
      if (!root.contains("version")) {
        return fail("missing mandatory key 'version'");
      }
      manifest.version = tableString(root, "version");
      if (!isValidPluginVersion(manifest.version)) {
        return fail("invalid 'version' (expected MAJOR.MINOR.PATCH)");
      }
      if (!root.contains("plugin_api")) {
        return fail("missing mandatory key 'plugin_api'");
      }
      const auto pluginApiVersion = root["plugin_api"].value<std::int64_t>();
      if (!pluginApiVersion.has_value()
          || *pluginApiVersion <= 0
          || static_cast<std::uint64_t>(*pluginApiVersion) > std::numeric_limits<std::uint32_t>::max()) {
        return fail("invalid 'plugin_api' (expected a positive integer)");
      }
      manifest.pluginApiVersion = static_cast<std::uint32_t>(*pluginApiVersion);

      manifest.author = tableString(root, "author");
      manifest.license = tableString(root, "license", "MIT");
      manifest.deprecated = tableBool(root, "deprecated", false);
      manifest.icon = tableString(root, "icon");
      manifest.description = tableString(root, "description");
      manifest.tags = tableStringArray(root, "tags");
      manifest.dependencies = tableStringArray(root, "dependencies");

      std::string manifestError;
      for (const auto& [kind, tableName] : kEntryKinds) {
        if (!parseEntries(root, kind, tableName, manifest, manifestError)) {
          return fail(manifestError);
        }
      }

      if (!parseSettings(root, manifest.pluginApiVersion, manifest.settings, manifestError)) {
        return fail(manifestError);
      }
      root.reportUnknownKeys();

      std::unordered_set<std::string> seenEntryIds;
      for (const auto& entry : manifest.entries) {
        if (!seenEntryIds.insert(entry.id).second) {
          return fail("duplicate entry id '" + entry.id + "'");
        }
      }

      std::unordered_set<std::string> pluginLevelKeys;
      for (const auto& field : manifest.settings) {
        pluginLevelKeys.insert(field.key);
      }
      for (const auto& entry : manifest.entries) {
        for (const auto& field : entry.settings) {
          if (pluginLevelKeys.contains(field.key)) {
            kLog.warn(
                "plugin '{}' entry '{}' setting '{}' shadows a plugin-level setting; entry value wins", manifest.id,
                entry.id, field.key
            );
          }
        }
      }

      return manifest;
    }

    // Config validation, the plugin registry and the plugin manager each rescan every manifest on
    // each config reload. Reading a manifest is cheap; parsing it is not, so reuse the parse while
    // the file's contents are unchanged.
    struct ManifestCacheEntry {
      std::string contents;
      std::optional<PluginManifest> manifest;
      std::string error;
    };

    std::mutex& manifestCacheMutex() {
      static std::mutex mutex;
      return mutex;
    }

    std::unordered_map<std::string, ManifestCacheEntry>& manifestCache() {
      static std::unordered_map<std::string, ManifestCacheEntry> cache;
      return cache;
    }

  } // namespace

  std::optional<PluginManifest> parsePluginManifest(
      const std::filesystem::path& manifestPath, std::string* error, std::vector<std::string>* problems
  ) {
    std::ifstream file(manifestPath, std::ios::binary);
    if (!file || problems != nullptr) {
      return parseManifest(manifestPath, std::nullopt, error, problems);
    }
    std::string contents{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};

    const std::string key = manifestPath.string();
    {
      std::scoped_lock lock(manifestCacheMutex());
      if (const auto it = manifestCache().find(key); it != manifestCache().end() && it->second.contents == contents) {
        if (!it->second.manifest.has_value() && error != nullptr) {
          *error = it->second.error;
        }
        return it->second.manifest;
      }
    }

    std::string parseError;
    auto manifest = parseManifest(manifestPath, contents, &parseError, nullptr);
    {
      std::scoped_lock lock(manifestCacheMutex());
      manifestCache().insert_or_assign(
          key, ManifestCacheEntry{.contents = std::move(contents), .manifest = manifest, .error = parseError}
      );
    }
    if (!manifest.has_value() && error != nullptr) {
      *error = std::move(parseError);
    }
    return manifest;
  }

  void mergePluginSettings(
      const PluginManifest& manifest, const std::unordered_map<std::string, WidgetSettingValue>& pluginOverrides,
      std::unordered_map<std::string, WidgetSettingValue>& seeded
  ) {
    for (const ManifestField& field : manifest.settings) {
      if (seeded.contains(field.key)) {
        continue; // entry-level setting declared the same key; entry wins
      }
      const auto it = pluginOverrides.find(field.key);
      seeded.emplace(field.key, it != pluginOverrides.end() ? it->second : field.defaultValue());
    }
  }

  bool settingsEqual(
      const std::unordered_map<std::string, WidgetSettingValue>& a,
      const std::unordered_map<std::string, WidgetSettingValue>& b
  ) {
    if (a.size() != b.size()) {
      return false;
    }
    return std::ranges::all_of(a, [&](const auto& entry) {
      const auto& [key, value] = entry;
      const auto it = b.find(key);
      return it != b.end() && valueEqual(value, it->second);
    });
  }

} // namespace scripting
