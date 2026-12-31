#include "shell/bar/widgets/power_profile_widget_definition.h"

const noctalia::bar::WidgetDefinition<PowerProfileWidget::Options>& powerProfileWidgetDefinition() {
  using Options = PowerProfileWidget::Options;
  using noctalia::bar::field;
  static const noctalia::bar::WidgetDefinition<PowerProfileWidget::Options> definition{
      .type = "power_profile",
      .fields =
          {field<&Options::showGlyph>({.key = "show_glyph"}), field<&Options::showLabel>({.key = "show_label"}),
           field<&Options::format>({.key = "profile_format"})},
      .validateOptions = [](const Options& options) -> std::optional<std::string> {
        if (!options.showGlyph && !options.showLabel) {
          return "show_glyph and show_label cannot both be false";
        }
        return std::nullopt;
      },
  };
  return definition;
}
