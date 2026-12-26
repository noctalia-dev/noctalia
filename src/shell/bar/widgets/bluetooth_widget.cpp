#include "shell/bar/widgets/bluetooth_widget.h"

#include "dbus/bluetooth/obex_agent.h"
#include "i18n/i18n.h"
#include "render/scene/input_area.h"
#include "render/scene/node.h"
#include "ui/builders.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <algorithm>
#include <cmath>
#include <memory>

namespace {

  const char* glyphForState(const BluetoothState& s, int connectedCount) {
    if (!s.adapterPresent || !s.powered) {
      return "bluetooth-off";
    }
    if (connectedCount > 0) {
      return "bluetooth-connected";
    }
    return "bluetooth";
  }

  std::string firstConnectedAlias(const std::vector<BluetoothDeviceInfo>& devices) {
    for (const auto& d : devices) {
      if (d.connected) {
        return d.alias;
      }
    }
    return {};
  }

  int connectedCount(const std::vector<BluetoothDeviceInfo>& devices) {
    int count = 0;
    for (const auto& d : devices) {
      if (d.connected) {
        ++count;
      }
    }
    return count;
  }

} // namespace

BluetoothWidget::BluetoothWidget(
    BluetoothService* bluetooth, ObexAgent* obexAgent, wl_output* /*output*/, Options options
)
    : m_bluetooth(bluetooth), m_obexAgent(obexAgent), m_showLabel(options.showLabel),
      m_hideWhenAdapterOff(options.hideWhenAdapterOff), m_hideWhenNoConnectedDevice(options.hideWhenNoConnectedDevice),
      m_glyphPosition(options.glyphPosition) {
  setPeek(options.peek, options.peekDelayMs);
  if (m_obexAgent != nullptr) {
    m_obexChangeToken = m_obexAgent->addChangeCallback([this] { requestUpdate(); });
  }
}

BluetoothWidget::~BluetoothWidget() {
  if (m_obexAgent != nullptr && m_obexChangeToken >= 0) {
    m_obexAgent->removeChangeCallback(m_obexChangeToken);
  }
}

void BluetoothWidget::create() {
  auto area = ui::inputArea({});

  area->addChild(
      ui::glyph({
          .out = &m_glyph,
          .glyph = "bluetooth",
          .glyphSize = Style::baseGlyphSize * m_contentScale,
          .color = widgetIconColorOr(colorSpecFromRole(ColorRole::OnSurface)),
      })
  );

  if (m_showLabel) {
    area->addChild(
        ui::label({
            .out = &m_label,
            .fontSize = Style::fontSizeBody * fontScale(),
            .fontWeight = labelFontWeight(),
            .fontFamily = labelFontFamily(),
            .maxLines = 1,
        })
    );
  }

  setRoot(std::move(area));
}

void BluetoothWidget::doLayout(Renderer& renderer, float containerWidth, float containerHeight) {
  auto* rootNode = root();
  if (m_glyph == nullptr || rootNode == nullptr) {
    return;
  }
  const bool isVertical = containerHeight > containerWidth;
  syncState(renderer);

  m_glyph->measure(renderer);
  if (m_label != nullptr) {
    m_label->setMaxWidth(isVertical ? containerWidth : 0.0F);
    m_label->setTextAlign(isVertical ? TextAlign::Center : TextAlign::Start);
    m_label->measure(renderer);
  }

  layoutGlyphValue({
      .glyph = m_glyph,
      .value = m_label != nullptr && m_label->width() > 0.0F ? m_label : nullptr,
      .glyphPosition = m_glyphPosition,
      .vertical = isVertical,
      .horizontalGap = Style::spaceXs,
  });
}

void BluetoothWidget::doUpdate(Renderer& renderer) { syncState(renderer); }

void BluetoothWidget::syncWidgetVisibility(bool showWidget) {
  if (Node* rootNode = root();
      rootNode != nullptr && (rootNode->visible() != showWidget || rootNode->participatesInLayout() != showWidget)) {
    rootNode->setVisible(showWidget);
    rootNode->setParticipatesInLayout(showWidget);
    requestUpdate();
  }
}

void BluetoothWidget::syncState(Renderer& renderer) {
  if (m_glyph == nullptr || m_bluetooth == nullptr) {
    return;
  }

  const auto& s = m_bluetooth->state();
  const auto& devices = m_bluetooth->devices();
  const int numConnected = connectedCount(devices);

  int obexPercent = -1;
  std::string receivingName;
  if (m_obexAgent != nullptr) {
    for (const auto& t : m_obexAgent->activeTransfers()) {
      if (!t.authorized) {
        continue;
      }
      const int percent = t.size > 0 ? static_cast<int>(std::min<std::uint64_t>(100, t.transferred * 100 / t.size)) : 0;
      if (percent > obexPercent) {
        obexPercent = percent;
        receivingName = t.name;
      }
    }
  }
  const bool receiving = obexPercent >= 0;

  const std::string alias =
      m_showLabel ? (receiving ? std::to_string(obexPercent) + "%" : firstConnectedAlias(devices)) : std::string{};

  if (m_haveLastState
      && s == m_lastState
      && numConnected == m_lastConnectedCount
      && alias == m_lastConnectedAlias
      && obexPercent == m_lastObexPercent) {
    return;
  }
  m_lastState = s;
  m_haveLastState = true;
  m_lastConnectedCount = numConnected;
  m_lastConnectedAlias = alias;
  m_lastObexPercent = obexPercent;

  const bool hasConnectedDevice = numConnected > 0;
  const bool showWidget = s.adapterPresent
      && (!m_hideWhenAdapterOff || s.powered)
      && (!m_hideWhenNoConnectedDevice || hasConnectedDevice || receiving);
  syncWidgetVisibility(showWidget);
  if (!showWidget) {
    if (Node* rootNode = root(); rootNode != nullptr) {
      rootNode->setOpacity(1.0F);
      if (s.adapterPresent) {
        static_cast<InputArea*>(rootNode)->clearTooltip();
      }
    }
    return;
  }

  auto* rootNode = root();

  if (rootNode != nullptr) {
    rootNode->setOpacity(1.0F);
  }

  m_glyph->setGlyph(glyphForState(s, numConnected));
  m_glyph->setGlyphSize(Style::baseGlyphSize * m_contentScale);
  m_glyph->setColor(widgetIconColorOr(colorSpecFromRole(ColorRole::OnSurface)));
  m_glyph->measure(renderer);

  if (m_label != nullptr) {
    m_label->setText(alias);
    m_label->setColor(widgetForegroundOr(colorSpecFromRole(ColorRole::OnSurface)));
    m_label->measure(renderer);
  }

  if (rootNode != nullptr) {
    std::vector<TooltipRow> rows;
    if (receiving) {
      rows.push_back(
          TooltipRow{
              receivingName.empty() ? i18n::tr("bar.widgets.bluetooth.receiving") : receivingName,
              std::to_string(obexPercent) + "%",
          }
      );
    }
    for (const auto& d : devices) {
      if (d.connected) {
        std::string value =
            d.hasBattery ? std::to_string(d.batteryPercent) + "%" : i18n::tr("bar.widgets.bluetooth.connected");
        rows.push_back({d.alias, std::move(value)});
      }
    }
    if (!rows.empty()) {
      static_cast<InputArea*>(rootNode)->setTooltip(std::move(rows));
    } else {
      static_cast<InputArea*>(rootNode)->clearTooltip();
    }
  }

  requestRedraw();
}
