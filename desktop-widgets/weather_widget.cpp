#include "weather_widget.h"

#include "ui/builders.h"
#include "ui/style.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace {
  constexpr float kMaxWidth = 180.0F;
  constexpr float kBaseHeight = 72.0F;
  constexpr float kGlyphTextGap = 13.0F;
  constexpr float kColumnGap = 8.0F;
  constexpr float kLineGap = 2.0F;
  constexpr float kForecastSectionGap = 6.0F;
  constexpr float kForecastRowHeight = 20.0F;
  constexpr float kForecastDayWidth = 34.0F;
  constexpr float kForecastGlyphSlotWidth = 24.0F;

  float temperatureFontSize(float contentScale) { return Style::fontSizeBody * 2.25F * contentScale; }
  float conditionFontSize(float contentScale) { return Style::fontSizeBody * contentScale; }
  float glyphFontSize(float contentScale) { return Style::fontSizeBody * 3.0F * contentScale; }
  float forecastFontSize(float contentScale) { return Style::fontSizeCaption * contentScale; }
  float forecastGlyphFontSize(float contentScale) { return Style::fontSizeBody * 1.25F * contentScale; }

} // namespace

namespace {
  constexpr float kShadowAlpha = 0.6F;
  constexpr float kShadowOffset = 1.5F;

} // namespace

DesktopWeather::DesktopWeather() {
  auto glyph = ui::glyph({
      .out = &m_glyph,
      .glyph = "weather-cloud",
      .glyphSize = glyphFontSize(m_contentScale),
      .color = m_color,
  });
  addChild(std::move(glyph));

  auto temperature = ui::label({
      .out = &m_temperature,
      .fontSize = temperatureFontSize(m_contentScale),
      .fontWeight = FontWeight::Bold,
      .color = m_color,
      .maxLines = 1,
      .textAlign = TextAlign::Start,
  });
  addChild(std::move(temperature));

  auto condition = ui::label({
      .out = &m_condition,
      .fontSize = conditionFontSize(m_contentScale),
      .color = m_color,
      .maxLines = 1,
      .textAlign = TextAlign::Start,
  });
  addChild(std::move(condition));

  for (auto& row : m_forecastRows) {
    auto day = ui::label({
        .out = &row.day,
        .fontSize = forecastFontSize(m_contentScale),
        .color = m_color,
        .maxLines = 1,
        .textAlign = TextAlign::Start,
        .visible = false,
    });
    addChild(std::move(day));

    auto forecastGlyph = ui::glyph({
        .out = &row.glyph,
        .glyph = "weather-cloud",
        .glyphSize = forecastGlyphFontSize(m_contentScale),
        .color = m_color,
        .visible = false,
    });
    addChild(std::move(forecastGlyph));

    auto minTemps = ui::label({
        .out = &row.minTemps,
        .fontSize = forecastFontSize(m_contentScale),
        .color = m_color,
        .maxLines = 1,
        .textAlign = TextAlign::Start,
        .visible = false,
    });
    addChild(std::move(minTemps));

    auto sep = ui::label({
        .out = &row.sep,
        .text = std::string("/"),
        .fontSize = forecastFontSize(m_contentScale),
        .color = m_color,
        .textAlign = TextAlign::Start,
        .visible = false,
    });
    addChild(std::move(sep));

    auto maxTemps = ui::label({
        .out = &row.maxTemps,
        .fontSize = forecastFontSize(m_contentScale),
        .color = m_color,
        .maxLines = 1,
        .textAlign = TextAlign::Start,
        .visible = false,
    });
    addChild(std::move(maxTemps));
  }

  m_temperature->setText(m_data.temperature);
  applyShadow();
}

void DesktopWeather::setContentScale(float scale) {
  if (m_contentScale == scale) {
    return;
  }
  m_contentScale = scale;
  markLayoutDirty();
}

void DesktopWeather::setShadow(bool enabled) {
  m_shadow = enabled;
  applyShadow();
  markLayoutDirty();
}

void DesktopWeather::setForecast(bool show, int days) {
  m_showForecast = show;
  m_forecastDays = std::clamp(days, 1, static_cast<int>(kMaxForecastRows));
  syncData();
  markLayoutDirty();
}

void DesktopWeather::setColor(const ColorSpec& color) {
  m_color = color;
  m_glyph->setColor(color);
  m_temperature->setColor(color);
  m_condition->setColor(color);
  for (auto& row : m_forecastRows) {
    row.day->setColor(color);
    row.glyph->setColor(color);
    row.minTemps->setColor(color);
    row.sep->setColor(color);
    row.maxTemps->setColor(color);
  }
}

bool DesktopWeather::setData(Data data) {
  if (m_data == data) {
    return false;
  }
  m_data = std::move(data);
  m_glyph->setGlyph(m_data.glyph);
  m_temperature->setText(m_data.temperature);
  m_condition->setText(m_data.condition);
  syncData();
  markLayoutDirty();
  return true;
}

void DesktopWeather::setFontFamily(const std::string& family) {
  if (m_temperature != nullptr) {
    m_temperature->setFontFamily(family);
  }
  if (m_condition != nullptr) {
    m_condition->setFontFamily(family);
  }
  for (const auto& row : m_forecastRows) {
    if (row.day != nullptr) {
      row.day->setFontFamily(family);
    }
    if (row.minTemps != nullptr) {
      row.minTemps->setFontFamily(family);
    }
    if (row.sep != nullptr) {
      row.sep->setFontFamily(family);
    }
    if (row.maxTemps != nullptr) {
      row.maxTemps->setFontFamily(family);
    }
  }
}

void DesktopWeather::doLayout(Renderer& renderer) {
  if (m_glyph == nullptr || m_temperature == nullptr || m_condition == nullptr) {
    return;
  }

  const float scale = m_contentScale;
  const float maxWidth = kMaxWidth * scale;
  const float currentHeight = kBaseHeight * scale;
  const int forecastRowCount = m_showForecast ? std::clamp(m_forecastDays, 1, static_cast<int>(kMaxForecastRows)) : 0;
  const float forecastHeight = forecastRowCount > 0
      ? (kForecastSectionGap + static_cast<float>(forecastRowCount) * kForecastRowHeight) * scale
      : 0.0F;
  const float height = currentHeight + forecastHeight;

  // Glyph::measure keeps an existing width, so size the box explicitly at every scale; otherwise
  // the glyph stays at its first-layout width and the scaled icon spills outside its box.
  const float glyphBox = std::round(glyphFontSize(scale));
  m_glyph->setGlyphSize(glyphBox);
  m_glyph->setSize(glyphBox, glyphBox);
  applyShadow();

  m_glyph->measure(renderer);

  const float textX = glyphBox + kGlyphTextGap * scale;
  const float textWidth = std::max(1.0F, maxWidth - textX);

  m_temperature->setFontSize(temperatureFontSize(scale));
  m_temperature->setMaxWidth(textWidth);
  m_temperature->setMaxLines(1);

  m_condition->setFontSize(conditionFontSize(scale));
  m_condition->setMaxWidth(textWidth);
  m_condition->setMaxLines(1);

  m_temperature->measure(renderer);
  m_condition->measure(renderer);

  const bool hasCondition = !m_condition->text().empty();
  const float lineGap = hasCondition ? kLineGap * scale : 0.0F;
  float textHeight = m_temperature->height();
  if (hasCondition) {
    textHeight += lineGap + m_condition->height();
  }
  float currentWidth = textX + m_temperature->width();
  if (hasCondition) {
    currentWidth = std::max(currentWidth, textX + m_condition->width());
  }

  const float dayWidth = kForecastDayWidth * scale;
  const float forecastGlyphSlot = kForecastGlyphSlotWidth * scale;
  const float tempsX = dayWidth + forecastGlyphSlot + kColumnGap * scale;
  float minColWidth = 0.0F;
  float sepWidth = 0.0F;
  float maxColWidth = 0.0F;
  for (int i = 0; i < forecastRowCount; ++i) {
    auto& row = m_forecastRows[static_cast<std::size_t>(i)];
    if (row.day == nullptr
        || row.glyph == nullptr
        || row.minTemps == nullptr
        || row.sep == nullptr
        || row.maxTemps == nullptr) {
      continue;
    }
    row.day->setFontSize(forecastFontSize(scale));
    row.day->setMaxWidth(dayWidth);
    row.minTemps->setFontSize(forecastFontSize(scale));
    row.sep->setFontSize(forecastFontSize(scale));
    row.maxTemps->setFontSize(forecastFontSize(scale));
    const float forecastGlyphBox = std::round(forecastGlyphFontSize(scale));
    row.glyph->setGlyphSize(forecastGlyphBox);
    row.glyph->setSize(forecastGlyphBox, forecastGlyphBox);
    row.day->measure(renderer);
    row.minTemps->measure(renderer);
    row.sep->measure(renderer);
    row.maxTemps->measure(renderer);
    row.glyph->measure(renderer);
    if (row.minTemps->visible()) {
      minColWidth = std::max(minColWidth, row.minTemps->width());
      sepWidth = std::max(sepWidth, row.sep->width());
      maxColWidth = std::max(maxColWidth, row.maxTemps->width());
    }
  }

  // Anchor the separator after the widest low and right-align the high temperatures so the
  // separator and unit form columns across rows regardless of sign or digit count.
  const float sepX = tempsX + minColWidth + kColumnGap * scale;
  const float maxTempsX = sepX + sepWidth + kColumnGap * scale;
  const float forecastWidth = minColWidth > 0.0F ? maxTempsX + maxColWidth : 0.0F;

  // Size to the drawn content and center each section in it, so neither the current conditions
  // nor the forecast rows leave a blank column on one side.
  const float width = std::max(currentWidth, forecastWidth);
  const float currentX = std::round((width - currentWidth) * 0.5F);
  const float forecastX = std::round((width - forecastWidth) * 0.5F);

  m_glyph->setPosition(currentX, std::round((currentHeight - m_glyph->height()) * 0.5F));

  float y = std::round((currentHeight - textHeight) * 0.5F);
  m_temperature->setPosition(currentX + textX, y);
  y += std::round(m_temperature->height() + lineGap);
  m_condition->setPosition(currentX + textX, y);

  const float rowHeight = kForecastRowHeight * scale;
  const float forecastStartY = currentHeight + kForecastSectionGap * scale;
  for (int i = 0; i < forecastRowCount; ++i) {
    auto& row = m_forecastRows[static_cast<std::size_t>(i)];
    if (row.day == nullptr
        || row.glyph == nullptr
        || row.minTemps == nullptr
        || row.sep == nullptr
        || row.maxTemps == nullptr) {
      continue;
    }
    const float rowY = forecastStartY + static_cast<float>(i) * rowHeight;
    row.day->setPosition(forecastX, std::round(rowY + (rowHeight - row.day->height()) * 0.5F));
    row.glyph->setPosition(
        forecastX + dayWidth + std::round((forecastGlyphSlot - row.glyph->width()) * 0.5F),
        std::round(rowY + (rowHeight - row.glyph->height()) * 0.5F)
    );
    row.minTemps->setPosition(
        forecastX + tempsX + minColWidth - row.minTemps->width(),
        std::round(rowY + (rowHeight - row.minTemps->height()) * 0.5F)
    );
    row.sep->setPosition(forecastX + sepX, std::round(rowY + (rowHeight - row.sep->height()) * 0.5F));
    row.maxTemps->setPosition(
        forecastX + maxTempsX + maxColWidth - row.maxTemps->width(),
        std::round(rowY + (rowHeight - row.maxTemps->height()) * 0.5F)
    );
  }

  // Include the shadow offset so a tight widget box fits the shadow instead of clipping it.
  const float shadowPad = m_shadow ? kShadowOffset * scale : 0.0F;
  setSize(std::round(width + shadowPad), height + shadowPad);
}

void DesktopWeather::applyShadow() {
  const ColorSpec shadow = colorSpecFromRole(ColorRole::Shadow, kShadowAlpha);
  const auto applyToLabel = [this, shadow](Label* label) {
    if (label == nullptr) {
      return;
    }
    if (m_shadow) {
      const float offset = kShadowOffset * m_contentScale;
      label->setShadow(shadow, offset, offset);
    } else {
      label->clearShadow();
    }
  };

  if (m_glyph == nullptr || m_temperature == nullptr || m_condition == nullptr) {
    return;
  }
  if (m_shadow) {
    const float offset = kShadowOffset * m_contentScale;
    m_glyph->setShadow(shadow, offset, offset);
    m_temperature->setShadow(shadow, offset, offset);
    m_condition->setShadow(shadow, offset, offset);
  } else {
    m_glyph->clearShadow();
    m_temperature->clearShadow();
    m_condition->clearShadow();
  }

  for (const auto& row : m_forecastRows) {
    applyToLabel(row.day);
    applyToLabel(row.minTemps);
    applyToLabel(row.sep);
    applyToLabel(row.maxTemps);
    if (row.glyph != nullptr) {
      if (m_shadow) {
        const float offset = kShadowOffset * m_contentScale;
        row.glyph->setShadow(shadow, offset, offset);
      } else {
        row.glyph->clearShadow();
      }
    }
  }
}

void DesktopWeather::syncData() {
  for (std::size_t i = 0; i < kMaxForecastRows; ++i) {
    auto& row = m_forecastRows[i];
    const bool visible = m_showForecast && i < static_cast<std::size_t>(m_forecastDays) && i < m_data.forecast.size();
    row.day->setVisible(visible);
    row.glyph->setVisible(visible);
    row.minTemps->setVisible(visible);
    row.sep->setVisible(visible);
    row.maxTemps->setVisible(visible);
    if (visible) {
      const auto& day = m_data.forecast[i];
      row.day->setText(day.day);
      row.glyph->setGlyph(day.glyph);
      row.minTemps->setText(day.minTemperature);
      row.maxTemps->setText(day.maxTemperature);
    }
  }
}
