#pragma once

#include "shell/settings/settings_content.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

class Button;
class Flex;
class Input;
class ListEditor;
class Node;
class Stepper;
class Toggle;

namespace settings {

  using ListChangedCallback = std::function<void(const std::vector<std::string>&)>;

  // Builds the override-backed settings controls (rows, toggles, sliders, selects, color
  // pickers, list editors, ...). Owns a copy of the SettingsContentContext so it can be
  // constructed once and reused across independent render passes — both the main settings
  // list and the bar-widget inspector popup build their controls through one of these.
  class SettingsControlFactory {
  public:
    explicit SettingsControlFactory(SettingsContentContext ctx);

    const SettingsContentContext& context() const noexcept { return m_ctx; }
    float scale() const noexcept { return m_scale; }

    [[nodiscard]] std::unique_ptr<Button> makeResetButton(const std::vector<std::string>& path);
    // Same button, but the confirmed click runs `onConfirmed` instead of clearing `path`.
    [[nodiscard]] std::unique_ptr<Button>
    makeResetButton(const std::vector<std::string>& path, std::function<void()> onConfirmed);

    void makeRow(Flex& section, const SettingEntry& entry, std::unique_ptr<Node> control);

    [[nodiscard]] std::unique_ptr<Toggle> makeToggle(
        bool checked, bool enabled, const std::vector<std::string>& path,
        std::optional<bool> clearWhenValue = std::nullopt
    );

    [[nodiscard]] std::unique_ptr<Node> makeSelect(const SelectSetting& setting, const std::vector<std::string>& path);

    // Filterable search-picker button (opens the search popup). `title` is the popup heading.
    [[nodiscard]] std::unique_ptr<Node>
    makeSearchPicker(const SearchPickerSetting& setting, std::string title, std::vector<std::string> path);

    // One gesture binding: a picker over Default / Disabled / every bindable command / a free-form
    // shell command, plus an argument field when the choice takes one. Shared by every surface that
    // binds gestures (bar widgets, the bar dead zone), so they all behave identically.
    [[nodiscard]] std::unique_ptr<Node> makeGestureActionRow(
        const GestureActionSetting& setting, const std::string& title, const std::vector<std::string>& path
    );

    [[nodiscard]] std::unique_ptr<Flex> makeSlider(
        double value, double minValue, double maxValue, double step, const std::vector<std::string>& path,
        bool integerValue = false,
        const std::function<std::vector<std::pair<std::vector<std::string>, ConfigOverrideValue>>(double)>&
            linkedCommit = {},
        std::string valueSuffix = {}, SliderSetting::InvertSlot invertSlot = SliderSetting::InvertSlot::None,
        bool invertEnabled = true, const std::function<void(double)>& preview = {}, bool percentageDisplay = false
    );

    [[nodiscard]] std::unique_ptr<Flex>
    makeRangeSlider(const RangeSliderSetting& setting, const std::vector<std::string>& lowPath);

    [[nodiscard]] std::unique_ptr<Input> makeText(
        const std::string& value, const std::string& placeholder, const std::vector<std::string>& path,
        float width = 0.0F
    );

    [[nodiscard]] std::unique_ptr<Node> makePathBrowse(const TextSetting& setting, std::vector<std::string> path);

    [[nodiscard]] std::unique_ptr<Input>
    makeOptionalNumber(const OptionalNumberSetting& setting, const std::vector<std::string>& path);

    [[nodiscard]] std::unique_ptr<Stepper>
    makeStepper(const StepperSetting& setting, const std::vector<std::string>& path);

    [[nodiscard]] std::unique_ptr<Flex>
    makeOptionalStepper(const OptionalStepperSetting& setting, const std::vector<std::string>& path);

    [[nodiscard]] std::unique_ptr<Flex> makeLength(const LengthSetting& setting, const std::vector<std::string>& path);

    [[nodiscard]] std::unique_ptr<Node>
    makeColorSpecPicker(const ColorSpecPickerSetting& setting, const std::vector<std::string>& path);

    [[nodiscard]] std::unique_ptr<Flex> makeCollectionBlock(
        const SettingEntry& entry, bool overridden, bool reserveTitleHeight = false, bool titleMaxTwoLines = false,
        bool fillWidth = false, bool flexGrow = false, bool compactTitleDescription = false
    );

    void makeListBlock(Flex& section, const SettingEntry& entry, const ListSetting& list);
    void makeShortcutListBlock(Flex& section, const SettingEntry& entry, const ShortcutListSetting& shortcuts);
    [[nodiscard]] std::unique_ptr<ListEditor> makeListEditor(
        std::vector<std::string> items, std::vector<SelectOption> suggestedOptions, std::size_t maxItems,
        const ListChangedCallback& onChanged, const std::string& title, const std::vector<std::string>& path
    );
    void makeStringMapBlock(Flex& section, const SettingEntry& entry, const StringMapSetting& map);

    [[nodiscard]] std::unique_ptr<Flex> makeOverrideResetActions(const std::vector<std::string>& path);

  private:
    [[nodiscard]] std::unique_ptr<Flex>
    makeStatusBadge(std::string_view label, const ColorSpec& fill, const ColorSpec& color, bool matchResetHeight);
    [[nodiscard]] std::unique_ptr<Flex> makeOverrideBadge();
    [[nodiscard]] std::unique_ptr<Flex> makeAdvancedBadge();
    // Resets several config paths as one setting (e.g. a range slider's low + high paths).
    [[nodiscard]] std::unique_ptr<Button>
    makeGroupedResetButton(std::vector<std::vector<std::string>> paths, std::function<void()> onConfirmed = nullptr);
    static bool isTemplateEnableTogglePath(const std::vector<std::string>& path);

    SettingsContentContext m_ctx;
    float m_scale;
  };

} // namespace settings
