#include "shell/control_center/tabs/network_tab.h"

#include "core/ui_phase.h"
#include "dbus/modem/modem_manager_service.h"
#include "dbus/network/external_ip_service.h"
#include "dbus/network/inetwork_service.h"
#include "dbus/network/network_display.h"
#include "i18n/i18n.h"
#include "render/core/renderer.h"
#include "render/scene/input_area.h"
#include "shell/panel/panel_manager.h"
#include "ui/builders.h"
#include "ui/controls/collapsible.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace control_center;

namespace {

  constexpr float kRowMinHeight = Style::controlHeightLg;

  // Label and wire value in one row, so the visible dropdown order and the value
  // sent to NetworkManager cannot drift apart.
  struct EapOption {
    std::string_view label;
    network_enterprise::EapMethod method;
  };

  struct Phase2Option {
    std::string_view label;
    network_enterprise::Phase2Auth auth;
  };

  constexpr std::array kEapOptions{
      EapOption{"PEAP", network_enterprise::EapMethod::Peap},
      EapOption{"TTLS", network_enterprise::EapMethod::Ttls},
  };

  // MSCHAPv2 first: it is the only inner method PEAP accepts, and PEAP is the
  // default EAP method.
  constexpr std::array kPhase2Options{
      Phase2Option{"MSCHAPv2", network_enterprise::Phase2Auth::MsChapV2},
      Phase2Option{"PAP", network_enterprise::Phase2Auth::Pap},
      Phase2Option{"MSCHAP", network_enterprise::Phase2Auth::MsChap},
      Phase2Option{"CHAP", network_enterprise::Phase2Auth::Chap},
  };

  constexpr std::size_t phase2IndexOf(network_enterprise::Phase2Auth auth) {
    for (std::size_t index = 0U; index < kPhase2Options.size(); ++index) {
      if (kPhase2Options[index].auth == auth) {
        return index;
      }
    }
    return kPhase2Options.size();
  }

  // Both dropdowns open on their first option, and PEAP accepts MSCHAPv2 only, so
  // choosing PEAP pins the inner dropdown to this row.
  constexpr std::size_t kDefaultOptionIndex = 0U;
  constexpr std::size_t kPeapPhase2Index = phase2IndexOf(network_enterprise::Phase2Auth::MsChapV2);
  static_assert(kPeapPhase2Index < kPhase2Options.size());
  static_assert(kEapOptions[kDefaultOptionIndex].method == network_enterprise::EapMethod::Peap);
  static_assert(kPeapPhase2Index == kDefaultOptionIndex);

  template <typename Options> std::vector<std::string> optionLabels(const Options& options) {
    std::vector<std::string> labels;
    labels.reserve(options.size());
    for (const auto& option : options) {
      labels.emplace_back(option.label);
    }
    return labels;
  }

  // A Select with no selection reports npos; the first option is the documented
  // default for both dropdowns.
  template <typename Options> const auto& optionAt(const Options& options, std::size_t index) {
    return index < options.size() ? options[index] : options.front();
  }

  std::string validationMessage(network_enterprise::Validation problem) {
    switch (problem) {
    case network_enterprise::Validation::MissingIdentity:
      return i18n::tr("control-center.network.error-missing-identity");
    case network_enterprise::Validation::MissingPassword:
      return i18n::tr("control-center.network.error-missing-password");
    case network_enterprise::Validation::UnsupportedPhase2:
      return i18n::tr("control-center.network.error-unsupported-phase2");
    case network_enterprise::Validation::CaCertNotAbsolute:
      return i18n::tr("control-center.network.error-ca-not-absolute");
    case network_enterprise::Validation::Ok:
      break;
    }
    return {};
  }

  std::string currentTitle(const NetworkState& s, const CellularModemInfo* modem) {
    if (s.kind == NetworkConnectivity::Wireless && s.connected && !s.ssid.empty()) {
      return s.ssid;
    }
    if (s.kind == NetworkConnectivity::Wired && s.connected) {
      return s.interfaceName.empty() ? i18n::tr("control-center.network.wired-connection") : s.interfaceName;
    }
    if (s.kind == NetworkConnectivity::Cellular && s.connected) {
      if (modem != nullptr && !modem->operatorName.empty()) {
        return modem->operatorName;
      }
      return i18n::tr("control-center.network.cellular-connection");
    }
    return i18n::tr("control-center.network.not-connected");
  }

  std::string currentDetail(const NetworkState& s, const std::string& externalIp, const CellularModemInfo* modem) {
    if (!s.connected) {
      if (s.kind == NetworkConnectivity::Cellular && modem != nullptr) {
        return cellularStateText(modem->state);
      }
      return s.wirelessEnabled ? i18n::tr("control-center.network.wifi-on")
                               : i18n::tr("control-center.network.wifi-off");
    }
    std::string out;
    const auto append = [&out](std::string_view part) {
      if (!out.empty()) {
        out += "  •  ";
      }
      out += part;
    };
    if (!s.ipv4.empty()) {
      append(s.ipv4);
    }
    if (s.kind == NetworkConnectivity::Wireless) {
      if (s.signalStrength > 0) {
        append(std::to_string(static_cast<int>(s.signalStrength)) + "%");
      }
      if (const char* band = network_display::wifiFrequencyBandLabel(s.frequencyMhz); band != nullptr) {
        append(band);
      }
    }
    if (s.kind == NetworkConnectivity::Cellular && modem != nullptr) {
      if (!out.empty()) {
        out += "  •  ";
      }
      out += std::to_string(static_cast<int>(modem->signalQuality)) + "%";
      if (const char* tech = cellularAccessTechnologyName(modem->accessTechnologies); tech[0] != '\0') {
        out += "  •  ";
        out += tech;
      }
    }
    if (!externalIp.empty()) {
      append(i18n::tr("control-center.network.external-ip", "ip", externalIp));
    }
    return out;
  }

  const char* cellularGlyphFor(const CellularModemInfo& modem) {
    return modem.enabled() ? network_display::cellularGlyphForSignal(modem.signalQuality)
                           : network_display::cellularOffGlyph();
  }

  std::string cellularTitleFor(const CellularModemInfo& modem) {
    if (!modem.operatorName.empty()) {
      return modem.operatorName;
    }
    if (!modem.name.empty()) {
      return modem.name;
    }
    return i18n::tr("control-center.network.cellular");
  }

  std::string cellularDetailFor(const CellularModemInfo& modem) {
    std::string out = cellularStateText(modem.state);
    if (modem.enabled()) {
      if (const char* tech = cellularAccessTechnologyName(modem.accessTechnologies); tech[0] != '\0') {
        out += "  •  ";
        out += tech;
      }
      out += "  •  " + std::to_string(static_cast<int>(modem.signalQuality)) + "%";
    }
    return out;
  }

  std::string percentText(std::uint8_t percent) { return std::to_string(static_cast<int>(percent)) + "%"; }

  std::unique_ptr<Flex> makeWifiBucketHeaderRow(const std::string& title, float scale) {
    auto row = ui::row({
        .align = FlexAlign::Center,
    });

    auto pill = ui::row({
        .align = FlexAlign::Center,
        .paddingV = Style::spaceXs * 0.5F * scale,
        .paddingH = Style::spaceSm * scale,
        .fill = colorSpecFromRole(ColorRole::SurfaceContainer),
        .styleRadius = Style::radiusSm,
        .styleRadiusScale = scale,
    });
    pill->addChild(
        ui::label({
            .text = title,
            .fontSize = Style::fontSizeMini * scale,
            .fontWeight = FontWeight::Bold,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
        })
    );
    row->addChild(std::move(pill));
    return row;
  }

  // Active first, then by signal band, then by name. Ordering on the raw strength —
  // as the services do — reshuffles rows on every scan update, moving the row you are
  // aiming at out from under the pointer.
  std::vector<AccessPointInfo> sortedAccessPoints(std::vector<AccessPointInfo> aps) {
    std::ranges::sort(aps, [](const AccessPointInfo& a, const AccessPointInfo& b) {
      if (a.active != b.active) {
        return a.active;
      }
      const int bandA = network_display::wifiSignalBand(a.strength);
      const int bandB = network_display::wifiSignalBand(b.strength);
      if (bandA != bandB) {
        return bandA > bandB;
      }
      return a.ssid < b.ssid;
    });
    return aps;
  }

  std::string pathTail(std::string_view path) {
    const auto slash = path.find_last_of('/');
    if (slash == std::string_view::npos || slash + 1 >= path.size()) {
      return std::string{path};
    }
    return std::string{path.substr(slash + 1)};
  }

  std::string wiredTitleFor(const WiredDeviceInfo& device, bool duplicateInterfaceName) {
    std::string base = !device.interfaceName.empty() ? device.interfaceName : pathTail(device.path);
    if (base.empty()) {
      base = i18n::tr("control-center.network.wired-connection");
    }
    if (duplicateInterfaceName && !device.hardwareAddress.empty()) {
      return base + " (" + device.hardwareAddress + ")";
    }
    return base;
  }

  const char* wiredGlyphFor(const WiredDeviceInfo& device) noexcept {
    if (device.isConnected() || device.isConnecting() || (device.managed && device.carrier)) {
      return "ethernet";
    }
    return "ethernet-off";
  }

  ColorSpec wiredGlyphColorFor(const WiredDeviceInfo& device) noexcept {
    if (device.isConnected()) {
      return colorSpecFromRole(ColorRole::Primary);
    }
    if (device.isConnecting() || (device.managed && device.carrier)) {
      return colorSpecFromRole(ColorRole::OnSurface);
    }
    return colorSpecFromRole(ColorRole::OnSurfaceVariant);
  }

  std::string wiredSubtitleFor(const WiredDeviceInfo& device, std::string_view selectedProfileName) {
    std::string out;
    const auto append = [&out](std::string_view part) {
      if (part.empty()) {
        return;
      }
      if (!out.empty()) {
        out += "  •  ";
      }
      out += part;
    };

    switch (device.status) {
    case WiredDeviceStatus::Connected:
      append(i18n::tr("control-center.network.wired-connected"));
      break;
    case WiredDeviceStatus::Connecting:
      append(i18n::tr("control-center.network.wired-connecting"));
      append(device.activeProfileName);
      break;
    case WiredDeviceStatus::Disconnecting:
      append(i18n::tr("control-center.network.wired-disconnecting"));
      break;
    case WiredDeviceStatus::Disconnected:
      if (!device.carrier) {
        append(i18n::tr("control-center.network.wired-no-cable"));
      } else if (device.availableProfiles.empty()) {
        append(i18n::tr("control-center.network.wired-no-profile"));
      } else {
        append(i18n::tr("control-center.network.wired-available"));
        append(selectedProfileName);
      }
      break;
    case WiredDeviceStatus::Unavailable:
      append(
          device.carrier ? i18n::tr("control-center.network.wired-unavailable")
                         : i18n::tr("control-center.network.wired-no-cable")
      );
      break;
    case WiredDeviceStatus::Unmanaged:
      append(i18n::tr("control-center.network.wired-unmanaged"));
      break;
    case WiredDeviceStatus::Failed:
      append(i18n::tr("control-center.network.wired-failed"));
      if (!device.carrier) {
        append(i18n::tr("control-center.network.wired-no-cable"));
      }
      break;
    case WiredDeviceStatus::Unknown:
      append(i18n::tr("control-center.network.wired-unavailable"));
      break;
    }
    return out;
  }

  std::string wiredCardSummary(const std::vector<WiredDeviceInfo>& devices) {
    std::size_t connected = 0;
    std::size_t connecting = 0;
    std::size_t disconnecting = 0;
    std::size_t available = 0;
    std::size_t noCable = 0;
    for (const auto& device : devices) {
      if (device.isConnected()) {
        ++connected;
      } else if (device.isConnecting()) {
        ++connecting;
      } else if (device.isDisconnecting()) {
        ++disconnecting;
      } else if (device.canConnect()) {
        ++available;
      } else if (device.managed && !device.carrier) {
        ++noCable;
      }
    }
    if (connected > 0) {
      if (devices.size() == 1) {
        return i18n::tr("control-center.network.wired-connected");
      }
      return i18n::tr(
          "control-center.network.wired-summary-connected", "connected", std::to_string(connected), "total",
          std::to_string(devices.size())
      );
    }
    if (connecting > 0) {
      return i18n::tr("control-center.network.wired-connecting");
    }
    if (disconnecting > 0) {
      return i18n::tr("control-center.network.wired-disconnecting");
    }
    if (available > 0) {
      return i18n::tr("control-center.network.wired-available");
    }
    if (noCable == devices.size()) {
      return i18n::tr("control-center.network.wired-no-cable");
    }
    return i18n::tr("control-center.network.wired-unavailable");
  }

  std::vector<std::string> wiredProfileOptionLabels(const std::vector<WiredProfileInfo>& profiles) {
    std::unordered_map<std::string, int> nameCounts;
    for (const auto& profile : profiles) {
      ++nameCounts[profile.name];
    }
    std::vector<std::string> labels;
    labels.reserve(profiles.size());
    for (const auto& profile : profiles) {
      if (nameCounts[profile.name] > 1) {
        labels.push_back(profile.name + " (#" + pathTail(profile.path) + ")");
      } else {
        labels.push_back(profile.name);
      }
    }
    return labels;
  }

  // Wired detail line: natural-width key on the left, flex-growing value on the right
  // so long profile names, IPv4, speed, or MAC never crush the key or overflow the row.
  std::unique_ptr<Flex> makeWiredDetailRow(const std::string& label, std::unique_ptr<Node> valueControl, float scale) {
    if (valueControl != nullptr) {
      valueControl->setFlexGrow(1.0F);
    }
    auto row = ui::row(
        {.align = FlexAlign::Center, .gap = Style::spaceSm * scale},
        ui::label({
            .text = label,
            .fontSize = Style::fontSizeCaption * scale,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
            .maxLines = 1,
            .ellipsize = TextEllipsize::End,
        })
    );
    if (valueControl != nullptr) {
      row->addChild(std::move(valueControl));
    }
    return row;
  }

} // namespace

class AccessPointRow : public Collapsible {
public:
  AccessPointRow(
      float scale, AccessPointInfo ap, bool saved, std::optional<std::int32_t> priority,
      std::function<void(const AccessPointInfo&)> onActivate, std::function<void()> onDisconnect,
      std::function<void(const AccessPointInfo&)> onForget,
      std::function<void(const AccessPointInfo&, std::int32_t)> onPriority
  )
      : m_ap(std::move(ap)), m_onActivate(std::move(onActivate)), m_onDisconnect(std::move(onDisconnect)),
        m_onForget(std::move(onForget)), m_onPriority(std::move(onPriority)) {
    applyExpandableRowStyle(*this, scale);

    auto header = makeExpandableRowHeader(scale);
    header->addChild(
        ui::glyph({
            .out = &m_signalGlyph,
            .glyph = network_display::wifiGlyphForSignal(m_ap.strength),
            .glyphSize = Style::baseGlyphSize * scale,
            .color = colorSpecFromRole(ColorRole::OnSurface),
        })
    );
    header->addChild(
        ui::label({
            .text = m_ap.ssid,
            .fontSize = Style::fontSizeBody * scale,
            .fontWeight = m_ap.active ? FontWeight::Bold : FontWeight::Normal,
            .color = colorSpecFromRole(ColorRole::OnSurface),
            .flexGrow = 1.0F,
        })
    );
    if (m_ap.secured) {
      header->addChild(
          ui::glyph({
              .glyph = "lock",
              .glyphSize = Style::baseGlyphSize * scale,
              .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          })
      );
    }
    header->addChild(
        ui::label({
            .out = &m_signalValue,
            .text = percentText(m_ap.strength),
            .fontSize = Style::fontSizeCaption * scale,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
        })
    );

    if (m_ap.active) {
      header->addChild(makeRowActionButton("plug-off", ButtonVariant::Destructive, scale, [this] {
        if (m_onDisconnect) {
          m_onDisconnect();
        }
      }));
    } else {
      header->addChild(makeRowActionButton("plug", ButtonVariant::Default, scale, [this] {
        if (m_onActivate) {
          m_onActivate(m_ap);
        }
      }));
    }
    if (saved) {
      header->addChild(makeRowActionButton("trash", ButtonVariant::Ghost, scale, [this] {
        if (m_onForget) {
          m_onForget(m_ap);
        }
      }));
    }
    setHeader(std::move(header));

    if (priority.has_value()) {
      auto body = makeExpandableRowBody(scale);
      // NM's autoconnect-priority range; committed (not changed) so a held button writes once.
      body->addChild(makeExpandableRowDetail(
          i18n::tr("control-center.network.priority"),
          ui::stepper({
              .minValue = -999,
              .maxValue = 999,
              .step = 1,
              .value = priority,
              // Compact: sized to the small control height so it doesn't dominate the row.
              .scale = scale * (Style::controlHeightSm / Style::controlHeight),
              .onValueCommitted =
                  [this](int value) {
                    if (m_onPriority) {
                      m_onPriority(m_ap, value);
                    }
                  },
          }),
          scale
      ));
      setBody(std::move(body));
    }
  }

  const std::string& ssid() const noexcept { return m_ap.ssid; }

  // Refresh the values that move while a scan runs: the signal glyph and percent.
  // Everything else about the row is structural and belongs to the list key.
  // Returns true when a value actually changed, i.e. the row needs relayout.
  bool syncLiveMetrics(const AccessPointInfo& ap) {
    bool changed = false;
    if (m_signalGlyph != nullptr && m_signalGlyph->setGlyph(network_display::wifiGlyphForSignal(ap.strength))) {
      changed = true;
    }
    if (m_signalValue != nullptr && m_signalValue->setText(percentText(ap.strength))) {
      changed = true;
    }
    m_ap.strength = ap.strength;
    return changed;
  }

private:
  AccessPointInfo m_ap;
  std::function<void(const AccessPointInfo&)> m_onActivate;
  std::function<void()> m_onDisconnect;
  std::function<void(const AccessPointInfo&)> m_onForget;
  std::function<void(const AccessPointInfo&, std::int32_t)> m_onPriority;
  Glyph* m_signalGlyph = nullptr;
  Label* m_signalValue = nullptr;
};

namespace {

  class VpnConnectionRow : public Flex {
  public:
    VpnConnectionRow(
        float scale, VpnConnectionInfo vpn, std::function<void(const VpnConnectionInfo&)> onActivate,
        std::function<void(const VpnConnectionInfo&)> onDeactivate
    )
        : m_vpn(std::move(vpn)), m_onActivate(std::move(onActivate)), m_onDeactivate(std::move(onDeactivate)) {
      setDirection(FlexDirection::Horizontal);
      setAlign(FlexAlign::Center);
      setGap(Style::spaceSm * scale);
      setPadding(Style::spaceSm * scale, Style::spaceMd * scale);
      setMinHeight(kRowMinHeight * scale);
      setStyleRadius(Style::radiusMd, scale);
      setFill(colorSpecFromRole(ColorRole::Surface));
      clearBorder();

      addChild(
          ui::label({
              .out = &m_title,
              .text = m_vpn.name,
              .fontSize = Style::fontSizeBody * scale,
              .fontWeight = m_vpn.active ? FontWeight::Bold : FontWeight::Normal,
              .color = colorSpecFromRole(ColorRole::OnSurface),
              .flexGrow = 1.0F,
          })
      );

      addChild(
          ui::button({
              .out = &m_checkButton,
              .glyph = "check",
              .glyphSize = Style::baseGlyphSize * scale,
              .variant = ButtonVariant::Ghost,
              .padding = Style::spaceXs * scale,
              .styleRadius = Style::radiusSm,
              .styleRadiusScale = scale,
              .opacity = m_vpn.active ? 1.0F : 0.0F,
          })
      );

      addChild(
          ui::button({
              .out = &m_actionButton,
              .glyph = m_vpn.active ? "plug-off" : "plug",
              .glyphSize = Style::baseGlyphSize * scale,
              .variant = m_vpn.active ? ButtonVariant::Destructive : ButtonVariant::Default,
              .padding = Style::spaceXs * scale,
              .styleRadius = Style::radiusSm,
              .styleRadiusScale = scale,
              .onClick = [this] { triggerAction(); },
          })
      );

      auto area = ui::inputArea({});
      area->setPropagateEvents(true);
      area->setOnEnter([this](const InputArea::PointerData& /*data*/) { applyState(); });
      area->setOnLeave([this] { applyState(); });
      area->setOnPress([this](const InputArea::PointerData& /*data*/) { applyState(); });
      area->setOnClick([this](const InputArea::PointerData& /*data*/) { triggerAction(); });
      m_inputArea = static_cast<InputArea*>(addChild(std::move(area)));

      applyState();
      m_paletteConn = paletteChanged().connect([this] { applyState(); });
    }

    void doLayout(Renderer& renderer) override {
      if (m_inputArea == nullptr) {
        return;
      }
      m_inputArea->setVisible(false);
      Flex::doLayout(renderer);
      m_inputArea->setVisible(true);
      m_inputArea->setPosition(0.0F, 0.0F);
      m_inputArea->setSize(width(), height());
      if (m_actionButton != nullptr) {
        const float areaWidth = std::max(0.0F, m_actionButton->x() - gap());
        m_inputArea->setSize(areaWidth, height());
      }
      applyState();
    }

    LayoutSize doMeasure(Renderer& renderer, const LayoutConstraints& constraints) override {
      return measureByLayout(renderer, constraints);
    }

    void doArrange(Renderer& renderer, const LayoutRect& rect) override { arrangeByLayout(renderer, rect); }

  private:
    void triggerAction() {
      if (m_vpn.active) {
        if (m_onDeactivate) {
          m_onDeactivate(m_vpn);
        }
      } else {
        if (m_onActivate) {
          m_onActivate(m_vpn);
        }
      }
    }

    void applyState() {
      const bool hov = m_inputArea != nullptr && m_inputArea->hovered();
      const bool pressed = m_inputArea != nullptr && m_inputArea->pressed();
      if (pressed) {
        setFill(colorSpecFromRole(ColorRole::Primary));
        setBorder(colorSpecFromRole(ColorRole::Primary), Style::borderWidth);
        if (m_title != nullptr) {
          m_title->setColor(colorSpecFromRole(ColorRole::OnPrimary));
        }
        return;
      }
      setFill(colorSpecFromRole(ColorRole::Surface));
      if (hov) {
        setBorder(colorSpecFromRole(ColorRole::Hover), Style::borderWidth);
      } else {
        clearBorder();
      }
      if (m_title != nullptr) {
        m_title->setColor(colorSpecFromRole(ColorRole::OnSurface));
      }
    }

    VpnConnectionInfo m_vpn;
    std::function<void(const VpnConnectionInfo&)> m_onActivate;
    std::function<void(const VpnConnectionInfo&)> m_onDeactivate;
    Label* m_title = nullptr;
    Button* m_checkButton = nullptr;
    Button* m_actionButton = nullptr;
    InputArea* m_inputArea = nullptr;
    Signal<>::ScopedConnection m_paletteConn;
  };

} // namespace

// Informational modem row: signal glyph, operator/modem name, and live status
// detail. It has no actions of its own; the card header carries the enable toggle.
class CellularRow : public Flex {
public:
  CellularRow(float scale, CellularModemInfo modem) : m_modem(std::move(modem)) {
    setDirection(FlexDirection::Horizontal);
    setAlign(FlexAlign::Center);
    setGap(Style::spaceSm * scale);
    setPadding(Style::spaceSm * scale, Style::spaceMd * scale);
    setMinHeight(kRowMinHeight * scale);
    setStyleRadius(Style::radiusMd, scale);
    setFill(colorSpecFromRole(ColorRole::Surface));
    clearBorder();

    addChild(
        ui::glyph({
            .out = &m_signalGlyph,
            .glyph = cellularGlyphFor(m_modem),
            .glyphSize = Style::baseGlyphSize * scale,
            .color = colorSpecFromRole(ColorRole::OnSurface),
        })
    );

    addChild(
        ui::label({
            .out = &m_title,
            .text = cellularTitleFor(m_modem),
            .fontSize = Style::fontSizeBody * scale,
            .color = colorSpecFromRole(ColorRole::OnSurface),
            .flexGrow = 1.0F,
        })
    );

    addChild(
        ui::label({
            .out = &m_detail,
            .text = cellularDetailFor(m_modem),
            .fontSize = Style::fontSizeCaption * scale,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
        })
    );
  }

  // Push live modem values into the row. Returns true when a value actually changed.
  bool syncLive(const CellularModemInfo& modem) {
    bool changed = false;
    if (m_signalGlyph != nullptr && m_signalGlyph->setGlyph(cellularGlyphFor(modem))) {
      changed = true;
    }
    if (m_title != nullptr && m_title->setText(cellularTitleFor(modem))) {
      changed = true;
    }
    if (m_detail != nullptr && m_detail->setText(cellularDetailFor(modem))) {
      changed = true;
    }
    m_modem = modem;
    return changed;
  }

private:
  CellularModemInfo m_modem;
  Glyph* m_signalGlyph = nullptr;
  Label* m_title = nullptr;
  Label* m_detail = nullptr;
};

class WiredDeviceRow : public Collapsible {
public:
  WiredDeviceRow(
      float scale, float surfaceOpacity, WiredDeviceInfo device, bool duplicateInterfaceName,
      std::string selectedProfilePath, bool actionEnabled,
      std::function<void(const WiredDeviceInfo&, const std::string&)> onConnect,
      std::function<void(const WiredDeviceInfo&)> onDisconnect,
      std::function<bool(const WiredDeviceInfo&, const std::string&)> onProfileSelected
  )
      : m_device(std::move(device)), m_selectedProfilePath(std::move(selectedProfilePath)),
        m_onConnect(std::move(onConnect)), m_onDisconnect(std::move(onDisconnect)),
        m_onProfileSelected(std::move(onProfileSelected)) {
    applyExpandableRowStyle(*this, scale);

    std::optional<std::size_t> selectedIndex;
    std::string selectedProfileName;
    for (std::size_t i = 0; i < m_device.availableProfiles.size(); ++i) {
      if (m_device.availableProfiles[i].path == m_selectedProfilePath) {
        selectedIndex = i;
        selectedProfileName = m_device.availableProfiles[i].name;
        break;
      }
    }
    const bool externalActiveProfile =
        !selectedIndex.has_value() && m_device.isActive() && !m_device.activeProfilePath.empty();
    if (!selectedIndex.has_value() && !externalActiveProfile && !m_device.availableProfiles.empty()) {
      selectedIndex = 0;
      m_selectedProfilePath = m_device.availableProfiles.front().path;
      selectedProfileName = m_device.availableProfiles.front().name;
    }

    auto header = makeExpandableRowHeader(scale);
    header->addChild(
        ui::glyph({
            .glyph = wiredGlyphFor(m_device),
            .glyphSize = Style::baseGlyphSize * scale,
            .color = wiredGlyphColorFor(m_device),
        })
    );

    auto titleCol = ui::column({
        .align = FlexAlign::Stretch,
        .gap = 2.0F * scale,
        .flexGrow = 1.0F,
    });
    titleCol->addChild(
        ui::label({
            .text = wiredTitleFor(m_device, duplicateInterfaceName),
            .fontSize = Style::fontSizeBody * scale,
            .fontWeight = m_device.isConnected() ? FontWeight::Bold : FontWeight::Normal,
            .color = colorSpecFromRole(ColorRole::OnSurface),
            .maxLines = 1,
            .ellipsize = TextEllipsize::End,
        })
    );
    titleCol->addChild(
        ui::label({
            .out = &m_subtitle,
            .text = wiredSubtitleFor(m_device, selectedProfileName),
            .fontSize = Style::fontSizeCaption * scale,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
            .maxLines = 1,
            .ellipsize = TextEllipsize::End,
        })
    );
    header->addChild(std::move(titleCol));

    if (m_device.canDisconnect()) {
      header->addChild(
          ui::button({
              .out = &m_actionButton,
              .glyph = "plug-off",
              .glyphSize = Style::fontSizeBody * scale,
              .enabled = actionEnabled,
              .variant = ButtonVariant::Destructive,
              .tooltip = i18n::tr("control-center.network.disconnect"),
              .minWidth = Style::controlHeightSm * scale,
              .minHeight = Style::controlHeightSm * scale,
              .padding = Style::spaceXs * scale,
              .styleRadius = Style::radiusSm,
              .styleRadiusScale = scale,
              .onClick = [this] {
                if (m_onDisconnect) {
                  m_onDisconnect(m_device);
                }
              },
          })
      );
    } else if (m_device.canConnect()) {
      header->addChild(
          ui::button({
              .out = &m_actionButton,
              .glyph = "plug",
              .glyphSize = Style::fontSizeBody * scale,
              .enabled = actionEnabled,
              .variant = ButtonVariant::Default,
              .tooltip = i18n::tr("control-center.network.connect"),
              .minWidth = Style::controlHeightSm * scale,
              .minHeight = Style::controlHeightSm * scale,
              .padding = Style::spaceXs * scale,
              .styleRadius = Style::radiusSm,
              .styleRadiusScale = scale,
              .onClick = [this] {
                if (m_onConnect) {
                  m_onConnect(m_device, m_selectedProfilePath);
                }
              },
          })
      );
    }
    setHeader(std::move(header));

    auto body = makeExpandableRowBody(scale);
    if (m_device.availableProfiles.size() > 1) {
      body->addChild(makeWiredDetailRow(
          i18n::tr("control-center.network.wired-profile"),
          ui::select({
              .out = &m_profileSelect,
              .options = wiredProfileOptionLabels(m_device.availableProfiles),
              .selectedIndex = selectedIndex,
              .clearSelection = externalActiveProfile,
              .placeholder = externalActiveProfile && !m_device.activeProfileName.empty()
                  ? std::optional<std::string>(m_device.activeProfileName)
                  : std::nullopt,
              .fontSize = Style::fontSizeCaption * scale,
              .controlHeight = Style::controlHeightSm * scale,
              .horizontalPadding = Style::spaceSm * scale,
              .glyphSize = Style::fontSizeBody * scale,
              .enabled = actionEnabled,
              .surfaceOpacity = surfaceOpacity,
              .onSelectionChanged =
                  [this](std::size_t index, std::string_view /*text*/) {
                    if (index >= m_device.availableProfiles.size()) {
                      return;
                    }
                    const auto& profile = m_device.availableProfiles[index];
                    const std::string previousPath = m_selectedProfilePath;
                    if (m_onProfileSelected && !m_onProfileSelected(m_device, profile.path)) {
                      if (m_profileSelect != nullptr) {
                        bool restored = false;
                        for (std::size_t i = 0; i < m_device.availableProfiles.size(); ++i) {
                          if (m_device.availableProfiles[i].path == previousPath) {
                            m_profileSelect->setSelectedIndexSilently(i);
                            restored = true;
                            break;
                          }
                        }
                        if (!restored) {
                          m_profileSelect->clearSelection();
                        }
                      }
                      return;
                    }
                    m_selectedProfilePath = profile.path;
                    if (m_subtitle != nullptr && !m_device.isActive()) {
                      m_subtitle->setText(wiredSubtitleFor(m_device, profile.name));
                      PanelManager::instance().requestLayout();
                      PanelManager::instance().requestRedraw();
                    }
                  },
          }),
          scale
      ));
    } else {
      const std::string profileLabel = !m_device.activeProfileName.empty()
          ? m_device.activeProfileName
          : (!m_device.availableProfiles.empty() ? m_device.availableProfiles.front().name : std::string{});
      if (!profileLabel.empty()) {
        body->addChild(makeWiredDetailRow(
            i18n::tr("control-center.network.wired-profile"),
            ui::label({
                .text = profileLabel,
                .fontSize = Style::fontSizeCaption * scale,
                .color = colorSpecFromRole(ColorRole::OnSurface),
                .maxLines = 1,
                .textAlign = TextAlign::End,
                .ellipsize = TextEllipsize::End,
            }),
            scale
        ));
      }
    }

    if (!m_device.ipv4.empty()) {
      body->addChild(makeWiredDetailRow(
          i18n::tr("control-center.network.wired-ipv4"),
          ui::label({
              .text = m_device.ipv4,
              .fontSize = Style::fontSizeCaption * scale,
              .color = colorSpecFromRole(ColorRole::OnSurface),
              .maxLines = 1,
              .textAlign = TextAlign::End,
              .ellipsize = TextEllipsize::End,
          }),
          scale
      ));
    }

    if (m_device.speedMbps > 0 && m_device.carrier) {
      body->addChild(makeWiredDetailRow(
          i18n::tr("control-center.network.wired-speed"),
          ui::label({
              .text = i18n::tr("control-center.network.wired-speed-mbps", "speed", std::to_string(m_device.speedMbps)),
              .fontSize = Style::fontSizeCaption * scale,
              .color = colorSpecFromRole(ColorRole::OnSurface),
              .maxLines = 1,
              .textAlign = TextAlign::End,
              .ellipsize = TextEllipsize::End,
          }),
          scale
      ));
    }

    if (!m_device.hardwareAddress.empty()) {
      body->addChild(makeWiredDetailRow(
          i18n::tr("control-center.network.wired-mac"),
          ui::label({
              .text = m_device.hardwareAddress,
              .fontSize = Style::fontSizeCaption * scale,
              .color = colorSpecFromRole(ColorRole::OnSurface),
              .maxLines = 1,
              .textAlign = TextAlign::End,
              .ellipsize = TextEllipsize::End,
          }),
          scale
      ));
    }

    if (!body->children().empty()) {
      setBody(std::move(body));
    }
  }

  const std::string& devicePath() const noexcept { return m_device.path; }

  void setActionEnabled(bool enabled) {
    if (m_actionButton != nullptr) {
      m_actionButton->setEnabled(enabled);
    }
    if (m_profileSelect != nullptr) {
      m_profileSelect->setEnabled(enabled);
    }
  }

  void setSurfaceOpacity(float opacity) {
    if (m_profileSelect != nullptr) {
      m_profileSelect->setSurfaceOpacity(opacity);
    }
  }

  bool hasOpenSelect() const noexcept { return m_profileSelect != nullptr && m_profileSelect->open(); }

private:
  WiredDeviceInfo m_device;
  std::string m_selectedProfilePath;
  std::function<void(const WiredDeviceInfo&, const std::string&)> m_onConnect;
  std::function<void(const WiredDeviceInfo&)> m_onDisconnect;
  std::function<bool(const WiredDeviceInfo&, const std::string&)> m_onProfileSelected;
  Label* m_subtitle = nullptr;
  Button* m_actionButton = nullptr;
  Select* m_profileSelect = nullptr;
};

NetworkTab::NetworkTab(
    INetworkService* network, NetworkSecretAgent* secrets, ExternalIpService* externalIp, ModemManagerService* modem
)
    : m_network(network), m_secrets(secrets), m_externalIpService(externalIp), m_modem(modem) {
  if (m_secrets != nullptr) {
    m_secrets->setRequestCallback([this](const NetworkSecretAgent::SecretRequest& request) {
      showPasswordPrompt(request);
      // NM may ask with the panel closed (autoconnect, a VPN's second challenge
      // after the user moved on), and the request waits until answered, so bring
      // the prompt up rather than leave it hidden. Closing the panel again leaves
      // the request pending: the panel closes on any outside click, e.g. to go and
      // look up the code being asked for, and NM gives up on its own eventually.
      PanelManager::instance().showPanel("control-center", PanelOpenRequest{.context = "network"});
    });
  }
}

NetworkTab::~NetworkTab() {
  if (m_secrets != nullptr) {
    m_secrets->setRequestCallback(nullptr);
    m_secrets->cancelSecret();
  }
}

std::unique_ptr<Flex> NetworkTab::create() {
  const float scale = contentScale();

  auto tab = ui::column({
      .out = &m_rootLayout,
      .align = FlexAlign::Stretch,
      .gap = Style::spaceMd * scale,
  });

  auto currentCard = ui::column({
      .out = &m_currentCard,
      .configure = [scale, opacity = panelCardOpacity()](Flex& card) { applySectionCardStyle(card, scale, opacity); },
  });
  addTitle(*currentCard, i18n::tr("control-center.network.current-connection"), scale);

  auto connRow = ui::row(
      {.out = &m_currentRow, .align = FlexAlign::Center, .gap = Style::spaceSm * scale},
      ui::label({
          .out = &m_currentTitle,
          .fontSize = Style::fontSizeBody * scale,
          .fontWeight = FontWeight::Bold,
          .color = colorSpecFromRole(ColorRole::OnSurface),
      }),
      ui::label({
          .out = &m_currentDetail,
          .fontSize = Style::fontSizeCaption * scale,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          .flexGrow = 1.0F,
      }),
      ui::button({
          .out = &m_disconnectButton,
          .glyph = "plug-off",
          .glyphSize = Style::baseGlyphSize * scale,
          .variant = ButtonVariant::Destructive,
          .tooltip = i18n::tr("control-center.network.disconnect"),
          .padding = Style::spaceXs * scale,
          .styleRadius = Style::radiusSm,
          .styleRadiusScale = scale,
          .visible = false,
          .onClick = [this] {
            if (m_network == nullptr || m_pendingAction != PendingAction::None || !m_network->state().connected) {
              return;
            }
            m_network->disconnect();
            beginPendingAction(PendingAction::Disconnect);
            PanelManager::instance().refresh();
          },
      })
  );
  currentCard->addChild(std::move(connRow));

  tab->addChild(std::move(currentCard));

  auto passwordCard = ui::column({
      .out = &m_passwordCard,
      .visible = false,
      .configure = [scale, opacity = panelCardOpacity()](Flex& card) {
        applySectionCardStyle(card, scale, opacity);
        card.setGap(Style::spaceMd * scale);
      },
  });

  passwordCard->addChild(
      ui::label({
          .out = &m_passwordTitle,
          .fontSize = Style::fontSizeBody * scale,
          .fontWeight = FontWeight::Bold,
          .color = colorSpecFromRole(ColorRole::OnSurface),
      })
  );

  passwordCard->addChild(
      ui::label({
          .out = &m_credentialError,
          .fontSize = Style::fontSizeCaption * scale,
          .color = colorSpecFromRole(ColorRole::Error),
          .maxLines = 4,
          .visible = false,
      })
  );

  passwordCard->addChild(
      ui::label({
          .out = &m_passwordMessage,
          .fontSize = Style::fontSizeCaption * scale,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          .maxLines = 6,
          .visible = false,
      })
  );

  const auto submitFromForm = [this](const std::string& /*value*/) {
    submitPasswordPrompt(m_passwordInput != nullptr ? m_passwordInput->value() : std::string{});
  };

  auto enterpriseFields = ui::column({
      .out = &m_enterpriseFields,
      // Flex defaults to Center on the cross axis, which collapses each field to
      // its natural width. The card itself stretches via applySectionCardStyle();
      // this nested column has to say so for itself.
      .align = FlexAlign::Stretch,
      .visible = false,
      .configure = [scale](Flex& column) { column.setGap(Style::spaceSm * scale); },
  });

  enterpriseFields->addChild(
      ui::row(
          {.align = FlexAlign::Center, .gap = Style::spaceSm * scale},
          ui::select({
              .out = &m_eapSelect,
              .options = optionLabels(kEapOptions),
              .selectedIndex = std::size_t{0},
              .placeholder = i18n::tr("control-center.network.eap-method"),
              .surfaceOpacity = panelCardOpacity(),
              .flexGrow = 1.0F,
              .onSelectionChanged =
                  [this](std::size_t index, std::string_view /*text*/) {
                    // PEAP tunnels MSCHAPv2 only. Pinning and locking the inner method
                    // beats letting the user assemble a pair that cannot authenticate
                    // and only fails later, at association time.
                    if (m_phase2Select == nullptr) {
                      return;
                    }
                    const bool pinsInnerMethod =
                        optionAt(kEapOptions, index).method == network_enterprise::EapMethod::Peap;
                    if (pinsInnerMethod) {
                      m_phase2Select->setSelectedIndexSilently(kPeapPhase2Index);
                    }
                    m_phase2Select->setEnabled(!pinsInnerMethod);
                  },
          }),
          ui::select({
              .out = &m_phase2Select,
              .options = optionLabels(kPhase2Options),
              .selectedIndex = kPeapPhase2Index,
              .placeholder = i18n::tr("control-center.network.phase2-auth"),
              .enabled = false,
              .surfaceOpacity = panelCardOpacity(),
              .flexGrow = 1.0F,
          })
      )
  );

  enterpriseFields->addChild(
      ui::input({
          .out = &m_identityInput,
          .placeholder = i18n::tr("control-center.network.identity"),
          .surfaceOpacity = panelCardOpacity(),
          .surfaceRole = ColorRole::Surface,
          .onSubmit = submitFromForm,
      })
  );

  enterpriseFields->addChild(
      ui::input({
          .out = &m_anonymousIdentityInput,
          .placeholder = i18n::tr("control-center.network.anonymous-identity"),
          .surfaceOpacity = panelCardOpacity(),
          .surfaceRole = ColorRole::Surface,
          .onSubmit = submitFromForm,
      })
  );

  enterpriseFields->addChild(
      ui::input({
          .out = &m_domainMatchInput,
          .placeholder = i18n::tr("control-center.network.domain-suffix-match"),
          .surfaceOpacity = panelCardOpacity(),
          .surfaceRole = ColorRole::Surface,
          .onSubmit = submitFromForm,
      })
  );

  enterpriseFields->addChild(
      ui::input({
          .out = &m_caCertInput,
          .placeholder = i18n::tr("control-center.network.ca-certificate"),
          .surfaceOpacity = panelCardOpacity(),
          .surfaceRole = ColorRole::Surface,
          .onSubmit = submitFromForm,
      })
  );

  passwordCard->addChild(std::move(enterpriseFields));

  passwordCard->addChild(
      ui::column({
          .out = &m_vpnFields,
          .align = FlexAlign::Stretch,
          .visible = false,
          .configure = [scale](Flex& column) { column.setGap(Style::spaceSm * scale); },
      })
  );
  // A prompt pending from before the panel was (re)opened needs its inputs back.
  m_vpnFieldsDirty = !m_pendingVpnFields.empty();

  auto inputRow = ui::row(
      {.align = FlexAlign::Center, .gap = Style::spaceSm * scale},
      ui::input({
          .out = &m_passwordInput,
          .placeholder = i18n::tr("control-center.network.password"),
          .passwordMode = true,
          .surfaceOpacity = panelCardOpacity(),
          .surfaceRole = ColorRole::Surface,
          .flexGrow = 1.0F,
          .onSubmit = [this](const std::string& value) { submitPasswordPrompt(value); },
      }),
      ui::button({
          .out = &m_passwordRevealButton,
          .glyph = "eye",
          .glyphSize = Style::baseGlyphSize * scale,
          .variant = ButtonVariant::Ghost,
          .minWidth = Style::controlHeightSm * scale,
          .minHeight = Style::controlHeightSm * scale,
          .padding = Style::spaceXs * scale,
          .styleRadius = Style::radiusMd,
          .styleRadiusScale = scale,
          .onClick =
              [this] {
                if (m_passwordInput == nullptr) {
                  return;
                }
                const bool revealed = !m_passwordInput->passwordRevealed();
                m_passwordInput->setPasswordRevealed(revealed);
                if (m_passwordRevealButton != nullptr) {
                  m_passwordRevealButton->setGlyph(revealed ? "eye-off" : "eye");
                }
              },
      }),
      ui::button({
          .text = i18n::tr("control-center.network.connect"),
          .variant = ButtonVariant::Default,
          .onClick =
              [this] { submitPasswordPrompt(m_passwordInput != nullptr ? m_passwordInput->value() : std::string{}); },
      }),
      ui::button({
          .text = i18n::tr("common.actions.cancel"),
          .variant = ButtonVariant::Ghost,
          .onClick = [this] { cancelPasswordPrompt(); },
      })
  );

  passwordCard->addChild(std::move(inputRow));

  auto listScroll = ui::scrollView({
      .out = &m_listScroll,
      .contentScale = contentScale(),
      .scrollbarVisible = true,
      .viewportPaddingH = 0.0F,
      .viewportPaddingV = 0.0F,
      .flexGrow = 1.0F,
      .configure = [](ScrollView& scrollView) {
        scrollView.clearFill();
        scrollView.clearBorder();
      },
  });
  // The password card scrolls with the list so a tall 802.1X form stays reachable.
  // m_list is a separate column because rebuildApList() clears all of its children.
  Flex* scrollContent = listScroll->content();
  scrollContent->setDirection(FlexDirection::Vertical);
  scrollContent->setAlign(FlexAlign::Stretch);
  scrollContent->setGap(Style::spaceMd * scale);
  scrollContent->addChild(std::move(passwordCard));
  scrollContent->addChild(
      ui::column({
          .out = &m_list,
          .align = FlexAlign::Stretch,
          .gap = Style::spaceMd * scale,
      })
  );

  tab->addChild(std::move(listScroll));
  return tab;
}

std::unique_ptr<Flex> NetworkTab::createHeaderActions() { return nullptr; }

void NetworkTab::setActive(bool active) {
  if (m_active == active) {
    return;
  }
  m_active = active;
  if (m_active && m_network != nullptr) {
    m_network->requestScan();
  }
  // A prompt that arrived while the tab was hidden gets focus once it is shown.
  if (m_active && m_hasPendingSecret) {
    m_focusPasswordPrompt = true;
  }
}

void NetworkTab::doLayout(Renderer& renderer, float contentWidth, float bodyHeight) {
  if (m_rootLayout == nullptr) {
    return;
  }
  m_rootLayout->setSize(contentWidth, bodyHeight);
  m_rootLayout->layout(renderer);
  syncPasswordCard();
  reconcilePendingWiredActions();
  rebuildApList(renderer);
  syncApRows();
  syncWiredCard();
  syncCellularCard();
  syncCurrentCard();
  m_rootLayout->layout(renderer);
}

void NetworkTab::doUpdate(Renderer& renderer) {
  syncPasswordCard();
  focusPendingPasswordPrompt();
  reconcilePendingWiredActions();
  rebuildApList(renderer);
  // A signal percent's text changes its width, so the list has to be laid out again.
  bool listChanged = syncApRows();
  listChanged = syncWiredCard() || listChanged;
  listChanged = syncCellularCard() || listChanged;
  if (listChanged && m_list != nullptr) {
    m_list->layout(renderer);
  }
  if (syncCurrentCard() && m_currentCard != nullptr) {
    m_currentCard->layout(renderer);
  }
}

void NetworkTab::onClose() {
  m_rootLayout = nullptr;
  m_currentCard = nullptr;
  m_currentTitle = nullptr;
  m_currentDetail = nullptr;
  m_passwordCard = nullptr;
  m_passwordTitle = nullptr;
  m_passwordInput = nullptr;
  m_passwordRevealButton = nullptr;
  m_enterpriseFields = nullptr;
  m_eapSelect = nullptr;
  m_phase2Select = nullptr;
  m_identityInput = nullptr;
  m_anonymousIdentityInput = nullptr;
  m_caCertInput = nullptr;
  m_domainMatchInput = nullptr;
  m_credentialError = nullptr;
  m_passwordMessage = nullptr;
  m_vpnFields = nullptr;
  m_vpnInputs.clear();
  m_listScroll = nullptr;
  m_list = nullptr;
  m_rescanButton = nullptr;
  m_wifiToggle = nullptr;
  m_scanSpinner = nullptr;
  m_currentRow = nullptr;
  m_disconnectButton = nullptr;
  m_wiredCardCollapsible = nullptr;
  m_wiredRebuildDeferred = false;
  m_wiredRows.clear();
  m_pendingWiredActions.clear();
  m_wiredPendingTimer.stop();
  m_cellularToggle = nullptr;
  m_cellularRows.clear();
  m_cellularTogglePending = false;
  m_cellularTogglePendingTimer.stop();
  m_apRows.clear();
  m_lastStructureKey.clear();
  m_lastListWidth = -1.0F;
  m_pendingAccessPoint.reset();
  m_active = false;
  m_pendingAction = PendingAction::None;
  m_pendingBaselineKind = NetworkConnectivity::Unknown;
  m_pendingBaselineInterface.clear();
  m_pendingBaselineSsid.clear();
  m_actionPendingTimer.stop();
  m_wifiTogglePending = false;
  m_wifiToggleWriteComplete = false;
  m_wifiToggleTargetObserved = false;
  ++m_wifiToggleRequestGeneration;
}

void NetworkTab::syncPasswordCard() {
  if (m_hasPendingSecret
      && !m_pendingAccessPoint.has_value()
      && m_secrets != nullptr
      && !m_secrets->hasPendingRequest()) {
    clearPasswordPrompt();
  }
  if (m_passwordCard == nullptr) {
    return;
  }
  if (m_vpnFieldsDirty) {
    rebuildVpnFields();
  }
  m_passwordCard->setVisible(m_hasPendingSecret);
  if (m_enterpriseFields != nullptr) {
    m_enterpriseFields->setVisible(m_hasPendingSecret && m_pendingEnterprise);
  }
  if (m_vpnFields != nullptr) {
    m_vpnFields->setVisible(m_hasPendingSecret && m_pendingVpn);
  }
  // A VPN's fields replace the shared password input; the buttons beside it stay.
  if (m_passwordInput != nullptr) {
    m_passwordInput->setVisible(!m_pendingVpn);
  }
  if (m_passwordRevealButton != nullptr) {
    m_passwordRevealButton->setVisible(!m_pendingVpn);
  }
  if (m_passwordMessage != nullptr) {
    m_passwordMessage->setText(m_pendingMessage);
    m_passwordMessage->setVisible(m_hasPendingSecret && !m_pendingMessage.empty());
  }
  if (m_hasPendingSecret && m_passwordTitle != nullptr) {
    if (m_pendingSsid.empty()) {
      m_passwordTitle->setText(i18n::tr("control-center.network.password-prompt"));
    } else if (m_pendingEnterprise || m_pendingVpn) {
      m_passwordTitle->setText(i18n::tr("control-center.network.enterprise-prompt-for", "ssid", m_pendingSsid));
    } else {
      m_passwordTitle->setText(i18n::tr("control-center.network.password-prompt-for", "ssid", m_pendingSsid));
    }
  }
}

void NetworkTab::rebuildVpnFields() {
  if (m_vpnFields == nullptr) {
    return;
  }
  m_vpnFieldsDirty = false;
  m_vpnInputs.clear();
  while (!m_vpnFields->children().empty()) {
    m_vpnFields->removeChild(m_vpnFields->children().front().get());
  }
  for (const auto& field : m_pendingVpnFields) {
    Input* input = nullptr;
    m_vpnFields->addChild(
        ui::input({
            .out = &input,
            .value = field.value,
            .placeholder = field.label,
            .passwordMode = field.secret && !field.echo,
            .surfaceOpacity = panelCardOpacity(),
            .surfaceRole = ColorRole::Surface,
            .onSubmit = [this](const std::string& /*value*/) { submitPasswordPrompt({}); },
        })
    );
    m_vpnInputs.push_back(input);
  }
}

void NetworkTab::focusPendingPasswordPrompt() {
  if (!std::exchange(m_focusPasswordPrompt, false) || !m_hasPendingSecret) {
    return;
  }
  // The enterprise form starts with the identity; a VPN with its first field; a
  // plain prompt only has the password.
  Input* target = m_pendingEnterprise ? m_identityInput : m_passwordInput;
  if (m_pendingVpn) {
    target = m_vpnInputs.empty() ? nullptr : m_vpnInputs.front();
  }
  if (target != nullptr) {
    PanelManager::instance().focusArea(target->inputArea());
  }
}

void NetworkTab::setCredentialError(const std::string& message) {
  if (m_credentialError == nullptr) {
    return;
  }
  m_credentialError->setText(message);
  m_credentialError->setVisible(!message.empty());
  // Showing or hiding the message changes the card's height, and the card is
  // above the network list.
  PanelManager::instance().requestLayout();
}

network_enterprise::EnterpriseCredentials NetworkTab::collectEnterpriseCredentials(const std::string& password) const {
  const auto selectedIndexOf = [](const Select* select) -> std::size_t {
    return select != nullptr ? select->selectedIndex() : kDefaultOptionIndex;
  };
  const auto valueOf = [](const Input* input) -> std::string {
    return input != nullptr ? input->value() : std::string{};
  };

  network_enterprise::EnterpriseCredentials credentials;
  credentials.eap = optionAt(kEapOptions, selectedIndexOf(m_eapSelect)).method;
  credentials.phase2 = optionAt(kPhase2Options, selectedIndexOf(m_phase2Select)).auth;
  credentials.identity = valueOf(m_identityInput);
  credentials.anonymousIdentity = valueOf(m_anonymousIdentityInput);
  credentials.password = password;
  credentials.caCertPath = valueOf(m_caCertInput);
  credentials.domainSuffixMatch = valueOf(m_domainMatchInput);
  return credentials;
}

std::string NetworkTab::enterpriseBlockReason(const AccessPointInfo& ap) const {
  if (m_network == nullptr || !m_network->supportsEnterprise()) {
    return i18n::tr("control-center.network.error-enterprise-unsupported");
  }
  if (!network_enterprise::passwordAuthUsable(ap.keyManagement)) {
    return i18n::tr("control-center.network.error-certificate-required");
  }
  return {};
}

void NetworkTab::showPasswordPrompt(const NetworkSecretAgent::SecretRequest& request) {
  // A form the user is filling outranks NM's own secret request: letting it
  // through would replace the card mid-typing and discard what has been entered.
  // Decline instead, so NM stops waiting rather than blocking on a prompt that
  // will never be answered.
  if (m_hasPendingSecret && m_pendingAccessPoint.has_value()) {
    if (m_secrets != nullptr) {
      m_secrets->cancelSecret();
    }
    return;
  }

  clearPasswordPrompt();
  m_hasPendingSecret = true;
  m_pendingSsid = request.isVpn() ? request.connectionName : request.ssid;
  // NM is asking for one secret against a profile it already holds, so only the
  // password is missing; the rest of the 802.1X form would have nothing to fill.
  m_pendingEnterprise = false;
  m_pendingVpn = request.isVpn();
  m_pendingMessage = request.message;
  m_pendingVpnFields = request.fields;
  m_vpnFieldsDirty = true;
  m_focusPasswordPrompt = m_active;
  PanelManager::instance().requestLayout();
}

void NetworkTab::showPasswordPrompt(const AccessPointInfo& ap) {
  clearPasswordPrompt();
  m_hasPendingSecret = true;
  m_pendingSsid = ap.ssid;
  m_pendingAccessPoint = ap;
  m_pendingEnterprise = ap.isEnterprise();
  m_focusPasswordPrompt = m_active;
  if (m_pendingEnterprise) {
    // Say up front when this network cannot be joined with a password, rather
    // than after the user has filled in the whole form.
    setCredentialError(enterpriseBlockReason(ap));
  }
  if (m_listScroll != nullptr) {
    m_listScroll->setScrollOffset(0.0F);
  }
  PanelManager::instance().requestLayout();
}

void NetworkTab::submitPasswordPrompt(const std::string& value) {
  if (m_pendingAccessPoint.has_value() && m_pendingEnterprise) {
    if (m_network == nullptr) {
      return;
    }
    // Every rejection below leaves the card open with a reason showing, so the
    // user can fix the field rather than watch the prompt close and nothing happen.
    if (const auto blocked = enterpriseBlockReason(*m_pendingAccessPoint); !blocked.empty()) {
      setCredentialError(blocked);
      PanelManager::instance().refresh();
      return;
    }
    const auto credentials = collectEnterpriseCredentials(value);
    const auto problem = network_enterprise::validate(credentials);
    if (problem != network_enterprise::Validation::Ok) {
      setCredentialError(validationMessage(problem));
      PanelManager::instance().refresh();
      return;
    }
    m_network->activateEnterpriseAccessPoint(*m_pendingAccessPoint, credentials);
  } else if (m_pendingAccessPoint.has_value()) {
    if (value.empty()) {
      return;
    }
    if (m_network != nullptr) {
      m_network->activateAccessPoint(*m_pendingAccessPoint, value);
    }
  } else if (m_pendingVpn) {
    if (m_secrets != nullptr) {
      std::map<std::string, std::string> values;
      for (std::size_t i = 0; i < m_pendingVpnFields.size() && i < m_vpnInputs.size(); ++i) {
        values.emplace(m_pendingVpnFields[i].key, m_vpnInputs[i]->value());
      }
      m_secrets->submitSecrets(values);
    }
  } else if (m_secrets != nullptr) {
    m_secrets->submitSecret(value);
  }
  clearPasswordPrompt();
  PanelManager::instance().refresh();
}

void NetworkTab::cancelPasswordPrompt() {
  if (!m_pendingAccessPoint.has_value() && m_secrets != nullptr) {
    m_secrets->cancelSecret();
  }
  clearPasswordPrompt();
  PanelManager::instance().refresh();
}

void NetworkTab::clearPasswordPrompt() {
  m_hasPendingSecret = false;
  m_pendingEnterprise = false;
  m_pendingSsid.clear();
  m_pendingAccessPoint.reset();
  m_pendingVpn = false;
  m_pendingMessage.clear();
  m_pendingVpnFields.clear();
  for (Input* input : m_vpnInputs) {
    input->setValue("");
  }
  m_vpnFieldsDirty = !m_vpnInputs.empty();
  if (m_passwordInput != nullptr) {
    m_passwordInput->setValue("");
    m_passwordInput->setPasswordRevealed(false);
  }
  if (m_passwordRevealButton != nullptr) {
    m_passwordRevealButton->setGlyph("eye");
  }
  for (Input* input : {m_identityInput, m_anonymousIdentityInput, m_caCertInput, m_domainMatchInput}) {
    if (input != nullptr) {
      input->setValue("");
    }
  }
  if (m_eapSelect != nullptr) {
    m_eapSelect->setSelectedIndexSilently(kDefaultOptionIndex);
  }
  if (m_phase2Select != nullptr) {
    m_phase2Select->setSelectedIndexSilently(kPeapPhase2Index);
    m_phase2Select->setEnabled(false); // PEAP is the default, and it pins MSCHAPv2.
  }
  setCredentialError({});
}

bool NetworkTab::networkAvailable() const noexcept { return m_network != nullptr && m_network->available(); }

bool NetworkTab::syncCurrentCard() {
  if (m_currentTitle == nullptr || m_currentDetail == nullptr) {
    return false;
  }
  bool layoutChanged = false;
  if (!networkAvailable()) {
    layoutChanged = m_currentTitle->setText(i18n::tr("control-center.network.unavailable-title")) || layoutChanged;
    layoutChanged = m_currentDetail->setText(i18n::tr("control-center.network.unavailable-detail")) || layoutChanged;
    if (m_currentRow != nullptr && m_currentRow->visible()) {
      m_currentRow->setVisible(false);
      layoutChanged = true;
    }
    return layoutChanged;
  }
  if (m_currentRow != nullptr && !m_currentRow->visible()) {
    m_currentRow->setVisible(true);
    layoutChanged = true;
  }
  const NetworkState& s = m_network->state();
  if (m_pendingAction != PendingAction::None) {
    const bool completed = m_pendingAction == PendingAction::Disconnect
        && (!s.connected
            || s.kind != m_pendingBaselineKind
            || s.interfaceName != m_pendingBaselineInterface
            || s.ssid != m_pendingBaselineSsid);
    const bool timedOut = std::chrono::steady_clock::now() - m_actionPendingSince > kActionPendingTimeout;
    if (completed || timedOut) {
      m_pendingAction = PendingAction::None;
      m_actionPendingTimer.stop();
    }
  }
  if (m_wifiTogglePending) {
    if (s.wirelessEnabled == m_wifiToggleTarget) {
      m_wifiToggleTargetObserved = true;
    }
    if (m_wifiToggleWriteComplete && m_wifiToggleTargetObserved) {
      m_wifiTogglePending = false;
      m_wifiToggleWriteComplete = false;
      m_wifiToggleTargetObserved = false;
    }
  }
  static const std::string kNoExternalIp;
  const std::string& externalIp = m_externalIpService != nullptr ? m_externalIpService->externalIp() : kNoExternalIp;
  const CellularModemInfo* modem = m_modem != nullptr ? m_modem->primaryModem() : nullptr;
  layoutChanged = m_currentTitle->setText(currentTitle(s, modem)) || layoutChanged;
  layoutChanged = m_currentDetail->setText(currentDetail(s, externalIp, modem)) || layoutChanged;
  const bool actionPending = m_pendingAction != PendingAction::None;
  if (m_disconnectButton != nullptr) {
    const bool showDisconnect = s.connected || m_pendingAction == PendingAction::Disconnect;
    if (m_disconnectButton->visible() != showDisconnect) {
      m_disconnectButton->setVisible(showDisconnect);
      layoutChanged = true;
    }
    m_disconnectButton->setEnabled(!actionPending);
  }
  if (m_wifiToggle != nullptr) {
    m_wifiToggle->setChecked(m_wifiTogglePending ? m_wifiToggleTarget : s.wirelessEnabled);
    m_wifiToggle->setEnabled(!m_wifiTogglePending);
  }
  if (m_scanSpinner != nullptr) {
    m_scanSpinner->setVisible(s.scanning);
    if (s.scanning && !m_scanSpinner->spinning()) {
      m_scanSpinner->start();
    } else if (!s.scanning && m_scanSpinner->spinning()) {
      m_scanSpinner->stop();
    }
  }
  return layoutChanged;
}

void NetworkTab::beginPendingAction(PendingAction action) {
  m_pendingAction = action;
  if (m_network != nullptr) {
    const NetworkState& s = m_network->state();
    m_pendingBaselineKind = s.kind;
    m_pendingBaselineInterface = s.interfaceName;
    m_pendingBaselineSsid = s.ssid;
  } else {
    m_pendingBaselineKind = NetworkConnectivity::Unknown;
    m_pendingBaselineInterface.clear();
    m_pendingBaselineSsid.clear();
  }
  m_actionPendingSince = std::chrono::steady_clock::now();
  m_actionPendingTimer.start(kActionPendingTimeout + std::chrono::milliseconds(50), [] {
    PanelManager::instance().requestUpdateOnly();
    PanelManager::instance().requestRedraw();
  });
  if (m_disconnectButton != nullptr) {
    m_disconnectButton->setEnabled(false);
  }
}

void NetworkTab::requestWirelessEnabled(bool enabled) {
  m_wifiTogglePending = true;
  m_wifiToggleTarget = enabled;
  m_wifiToggleWriteComplete = false;
  m_wifiToggleTargetObserved = false;
  const std::uint64_t generation = ++m_wifiToggleRequestGeneration;
  if (m_wifiToggle != nullptr) {
    m_wifiToggle->setEnabled(false);
  }
  if (m_network == nullptr) {
    handleWirelessEnabledCompletion(generation, false);
    return;
  }
  m_network->setWirelessEnabled(enabled, [this, generation](bool success) {
    handleWirelessEnabledCompletion(generation, success);
  });
}

void NetworkTab::handleWirelessEnabledCompletion(std::uint64_t generation, bool success) {
  if (!m_wifiTogglePending || generation != m_wifiToggleRequestGeneration) {
    return;
  }
  m_wifiToggleWriteComplete = success;
  if (!success) {
    m_wifiTogglePending = false;
    m_wifiToggleTargetObserved = false;
  }
  PanelManager::instance().requestUpdateOnly();
  PanelManager::instance().requestRedraw();
}

// Identity of the built list: which rows exist, in which order, which controls
// each carries, and how each activates. The signal strength is absent by design —
// it refreshes in place through syncApRows(), so a scan update no longer tears the
// list down. Access points arrive sorted, so a change in row order changes the key.
std::string NetworkTab::structureKey(
    const std::vector<AccessPointInfo>& aps, const std::vector<VpnConnectionInfo>& vpns,
    const std::vector<WiredDeviceInfo>& wiredDevices
) const {
  std::string key;
  for (const auto& ap : aps) {
    key += ap.ssid;
    key.push_back(':');
    key += ap.secured ? '1' : '0';
    key.push_back(':');
    key += static_cast<char>('0' + static_cast<int>(ap.keyManagement));
    key.push_back(':');
    key += ap.active ? '1' : '0';
    key.push_back(':');
    key += (m_network != nullptr && m_network->hasSavedConnection(ap.ssid)) ? '1' : '0';
    if (const auto priority = m_network != nullptr ? m_network->connectionPriority(ap.ssid) : std::nullopt) {
      key.push_back(':');
      key += std::to_string(*priority);
    }
    key.push_back('\n');
  }
  key += "---\n";
  for (const auto& vpn : vpns) {
    key += vpn.path;
    key.push_back(':');
    key += vpn.name;
    key.push_back(':');
    key += vpn.active ? '1' : '0';
    key.push_back('\n');
  }
  const bool wirelessEnabled = m_network != nullptr && m_network->state().wirelessEnabled;
  const bool scanning = m_network != nullptr && m_network->state().scanning;
  key += "avail:";
  key += networkAvailable() ? '1' : '0';
  key += "\nvis:";
  key += m_vpnVisible ? '1' : '0';
  key += "\nwifi:";
  key += wirelessEnabled ? '1' : '0';
  key += "\nscan:";
  key += scanning ? '1' : '0';
  key += "\nhotspot:";
  key += (m_network != nullptr && m_network->state().hotspotActive) ? '1' : '0';
  // Cellular rows live-sync their state/signal, so only the structural
  // identity (which modems exist) belongs to the key.
  key += "\nwired:\n";
  for (const auto& dev : wiredDevices) {
    key += dev.path;
    key.push_back(':');
    key += dev.interfaceName;
    key.push_back(':');
    key += dev.hardwareAddress;
    key.push_back(':');
    key += std::to_string(static_cast<int>(dev.status));
    key.push_back(':');
    key += dev.managed ? '1' : '0';
    key += dev.carrier ? '1' : '0';
    key.push_back(':');
    key += dev.activeProfilePath;
    key.push_back(':');
    key += dev.activeProfileName;
    key.push_back(':');
    key += dev.ipv4;
    key.push_back(':');
    key += std::to_string(dev.speedMbps);
    key.push_back(':');
    key += resolvedWiredProfilePath(dev);
    for (const auto& profile : dev.availableProfiles) {
      key.push_back('|');
      key += profile.path;
      key.push_back('=');
      key += profile.name;
    }
    key.push_back('\n');
  }
  key += "\ncellular:\n";
  if (m_modem != nullptr) {
    for (const auto& modem : m_modem->modems()) {
      key += modem.path;
      key.push_back(':');
      key += modem.name;
      key.push_back('\n');
    }
  }
  return key;
}

void NetworkTab::rebuildApList(Renderer& renderer) {
  uiAssertNotRendering("NetworkTab::rebuildApList");
  if (m_list == nullptr || m_listScroll == nullptr) {
    return;
  }
  const float listWidth = m_listScroll->contentViewportWidth();
  if (listWidth <= 0.0F) {
    return;
  }

  std::vector<AccessPointInfo> aps;
  if (m_network != nullptr) {
    aps = sortedAccessPoints(m_network->accessPoints());
  }
  static const std::vector<VpnConnectionInfo> kNoVpns;
  static const std::vector<WiredDeviceInfo> kNoWired;
  const auto& vpns = m_network != nullptr ? m_network->vpnConnections() : kNoVpns;
  const auto& wiredDevices = m_network != nullptr ? m_network->wiredDevices() : kNoWired;
  const std::string nextStructure = structureKey(aps, vpns, wiredDevices);
  if (listWidth == m_lastListWidth && nextStructure == m_lastStructureKey) {
    return;
  }
  if (anyWiredSelectOpen()) {
    m_wiredRebuildDeferred = true;
    scheduleNextWiredPendingTimeout();
    return;
  }
  m_lastListWidth = listWidth;
  m_lastStructureKey = nextStructure;
  const float scale = contentScale();

  // Rebuilds (e.g. a priority change or live status update) must not fold open cards/rows.
  std::unordered_set<std::string> expandedSsids;
  for (const auto& [ssid, row] : m_apRows) {
    if (row->expanded()) {
      expandedSsids.insert(ssid);
    }
  }
  if (m_wiredCardCollapsible != nullptr) {
    m_wiredExpanded = m_wiredCardCollapsible->expanded();
  }
  for (const auto& [devicePath, row] : m_wiredRows) {
    if (row->expanded()) {
      m_expandedWiredDevices.insert(devicePath);
    } else {
      m_expandedWiredDevices.erase(devicePath);
    }
  }
  const auto hasWiredDevice = [&wiredDevices](const std::string& path) {
    return std::ranges::any_of(wiredDevices, [&path](const WiredDeviceInfo& dev) { return dev.path == path; });
  };
  std::erase_if(m_expandedWiredDevices, [&hasWiredDevice](const std::string& path) { return !hasWiredDevice(path); });
  std::erase_if(m_selectedWiredProfiles, [&hasWiredDevice](const auto& entry) { return !hasWiredDevice(entry.first); });

  auto buildApRows = [&] {
    auto container = ui::column({
        .align = FlexAlign::Stretch,
        .gap = Style::spaceSm * scale,
    });
    if (aps.empty()) {
      const bool hotspotActive = m_network != nullptr && m_network->state().hotspotActive;
      const bool wirelessEnabled = m_network != nullptr && m_network->state().wirelessEnabled;
      // An empty scan list means different things: a running hotspot, a radio the user turned off,
      // or simply no access points in range. Only the last one is a genuine "no networks" result.
      std::string emptyText = i18n::tr("control-center.network.no-networks");
      if (hotspotActive) {
        emptyText = i18n::tr("control-center.network.hotspot-active");
      } else if (!wirelessEnabled) {
        emptyText = i18n::tr("control-center.network.wifi-off");
      }
      container->addChild(
          ui::label({
              .text = std::move(emptyText),
              .fontSize = Style::fontSizeBody * scale,
              .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          })
      );
    } else {
      std::vector<AccessPointInfo> activeAps;
      std::vector<AccessPointInfo> savedAps;
      std::vector<AccessPointInfo> availableAps;
      activeAps.reserve(aps.size());
      savedAps.reserve(aps.size());
      availableAps.reserve(aps.size());

      for (const auto& ap : aps) {
        const bool saved = m_network != nullptr && m_network->hasSavedConnection(ap.ssid);
        if (ap.active) {
          activeAps.push_back(ap);
        } else if (saved) {
          savedAps.push_back(ap);
        } else {
          availableAps.push_back(ap);
        }
      }

      auto addRows = [&](Flex& parent, const std::vector<AccessPointInfo>& bucket) {
        if (bucket.empty()) {
          return;
        }
        for (const auto& ap : bucket) {
          const bool saved = m_network != nullptr && m_network->hasSavedConnection(ap.ssid);
          auto row = std::make_unique<AccessPointRow>(
              scale, ap, saved, m_network != nullptr ? m_network->connectionPriority(ap.ssid) : std::nullopt,
              [this](const AccessPointInfo& clicked) {
                if (clicked.active || m_network == nullptr) {
                  return;
                }
                if (clicked.requiresCredentials() && !m_network->hasSavedConnection(clicked.ssid)) {
                  showPasswordPrompt(clicked);
                  PanelManager::instance().refresh();
                  return;
                }
                m_network->activateAccessPoint(clicked);
              },
              [this] {
                if (m_network == nullptr || m_pendingAction != PendingAction::None) {
                  return;
                }
                m_network->disconnect();
                beginPendingAction(PendingAction::Disconnect);
                PanelManager::instance().refresh();
              },
              [this](const AccessPointInfo& clicked) {
                if (m_network != nullptr) {
                  m_network->forgetSsid(clicked.ssid);
                }
                PanelManager::instance().refresh();
              },
              [this](const AccessPointInfo& clicked, std::int32_t priority) {
                if (m_network != nullptr) {
                  m_network->setConnectionPriority(clicked.ssid, priority);
                }
              }
          );
          auto* rowPtr = row.get();
          parent.addChild(std::move(row));
          rowPtr->setExpandedImmediate(expandedSsids.contains(ap.ssid));
          m_apRows.emplace(rowPtr->ssid(), rowPtr);
        }
      };

      addRows(*container, activeAps);

      auto addBucket = [&](const std::string& title, const std::vector<AccessPointInfo>& bucket) {
        if (bucket.empty()) {
          return;
        }
        auto group = ui::column({
            .align = FlexAlign::Stretch,
            .gap = Style::spaceXs * scale,
        });
        group->addChild(makeWifiBucketHeaderRow(title, scale));
        addRows(*group, bucket);
        container->addChild(std::move(group));
      };

      addBucket(i18n::tr("control-center.network.saved"), savedAps);
      addBucket(i18n::tr("control-center.network.available"), availableAps);
    }
    return container;
  };

  m_wifiToggle = nullptr;
  m_scanSpinner = nullptr;
  m_rescanButton = nullptr;
  m_wiredCardCollapsible = nullptr;
  m_wiredRows.clear();
  m_cellularToggle = nullptr;
  m_cellularRows.clear();
  m_apRows.clear();

  while (!m_list->children().empty()) {
    m_list->removeChild(m_list->children().front().get());
  }

  if (!networkAvailable()) {
    m_list->addChild(
        ui::label({
            .text = i18n::tr("control-center.network.unavailable-title"),
            .fontSize = Style::fontSizeBody * scale,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
        })
    );
  } else {
    const float opacity = panelCardOpacity();

    if (!vpns.empty()) {
      auto vpnCard = ui::column({
          .configure = [scale, opacity](Flex& card) { applySectionCardStyle(card, scale, opacity); },
      });

      auto vpnHeader = makeCardHeaderRow(i18n::tr("control-center.network.vpns"), scale);
      vpnHeader->addChild(
          ui::toggle({
              .checkedImmediate = m_vpnVisible,
              .toggleSize = ToggleSize::Medium,
              .scale = scale,
              .onChange = [this, vpns](bool checked) {
                if (!checked && m_network != nullptr) {
                  for (const auto& vpn : vpns) {
                    if (vpn.active) {
                      m_network->deactivateVpnConnection(vpn);
                    }
                  }
                }
                m_vpnVisible = checked;
                PanelManager::instance().refresh();
              },
          })
      );
      vpnCard->addChild(std::move(vpnHeader));

      if (m_vpnVisible) {
        for (const auto& vpn : vpns) {
          auto row = std::make_unique<VpnConnectionRow>(
              scale, vpn,
              [this](const VpnConnectionInfo& clicked) {
                if (m_network != nullptr) {
                  m_network->activateVpnConnection(clicked);
                }
                PanelManager::instance().refresh();
              },
              [this](const VpnConnectionInfo& clicked) {
                if (m_network != nullptr) {
                  m_network->deactivateVpnConnection(clicked);
                }
                PanelManager::instance().refresh();
              }
          );
          vpnCard->addChild(std::move(row));
        }
      }

      m_list->addChild(std::move(vpnCard));
    }

    if (m_modem != nullptr && !m_modem->modems().empty()) {
      auto cellularCard = ui::column({
          .configure = [scale, opacity](Flex& card) { applySectionCardStyle(card, scale, opacity); },
      });

      auto cellularHeader = makeCardHeaderRow(i18n::tr("control-center.network.cellular"), scale);
      cellularHeader->addChild(
          ui::toggle({
              .out = &m_cellularToggle,
              .checkedImmediate = cellularToggleDisplayChecked(),
              .toggleSize = ToggleSize::Medium,
              .scale = scale,
              .onChange = [this](bool checked) { requestCellularEnabled(checked); },
          })
      );
      cellularCard->addChild(std::move(cellularHeader));

      for (const auto& modem : m_modem->modems()) {
        auto row = std::make_unique<CellularRow>(scale, modem);
        m_cellularRows.push_back(row.get());
        cellularCard->addChild(std::move(row));
      }

      m_list->addChild(std::move(cellularCard));
    }

    if (!wiredDevices.empty()) {
      auto wiredCard = ui::column({
          .configure = [scale, opacity](Flex& card) { applySectionCardStyle(card, scale, opacity); },
      });

      const bool anyWiredConnected =
          std::ranges::any_of(wiredDevices, [](const WiredDeviceInfo& dev) { return dev.isConnected(); });
      const bool anyWiredLink = std::ranges::any_of(wiredDevices, [](const WiredDeviceInfo& dev) {
        return dev.isConnected() || dev.isConnecting() || (dev.managed && dev.carrier);
      });
      auto wiredHeader = ui::row({
          .align = FlexAlign::Center,
          .gap = Style::spaceSm * scale,
          .minHeight = Style::controlHeightSm * scale,
      });
      wiredHeader->addChild(
          ui::glyph({
              .glyph = anyWiredLink ? "ethernet" : "ethernet-off",
              .glyphSize = Style::baseGlyphSize * scale,
              .color = colorSpecFromRole(
                  anyWiredConnected ? ColorRole::Primary
                                    : (anyWiredLink ? ColorRole::OnSurface : ColorRole::OnSurfaceVariant)
              ),
          })
      );
      wiredHeader->addChild(
          ui::label({
              .text = i18n::tr("control-center.network.wired"),
              .fontSize = Style::fontSizeBody * scale,
              .fontWeight = FontWeight::Bold,
              .color = colorSpecFromRole(ColorRole::OnSurface),
              .maxLines = 1,
              .ellipsize = TextEllipsize::End,
              .flexGrow = 1.0F,
          })
      );
      wiredHeader->addChild(
          ui::label({
              .text = wiredCardSummary(wiredDevices),
              .fontSize = Style::fontSizeCaption * scale,
              .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
              .maxLines = 1,
              .ellipsize = TextEllipsize::End,
          })
      );

      auto wiredBody = ui::column({
          .align = FlexAlign::Stretch,
          .gap = Style::spaceSm * scale,
          .configure = [scale](Flex& col) { col.setPadding(Style::spaceSm * scale, 0.0F, 0.0F, 0.0F); },
      });

      std::unordered_map<std::string, int> ifaceCounts;
      for (const auto& device : wiredDevices) {
        ++ifaceCounts[device.interfaceName];
      }

      for (const auto& device : wiredDevices) {
        const bool duplicateName = ifaceCounts[device.interfaceName] > 1;
        const bool actionEnabled = !m_pendingWiredActions.contains(device.path);
        auto row = std::make_unique<WiredDeviceRow>(
            scale, opacity, device, duplicateName, resolvedWiredProfilePath(device), actionEnabled,
            [this](const WiredDeviceInfo& clicked, const std::string& profilePath) {
              requestWiredDeviceConnect(clicked, profilePath);
            },
            [this](const WiredDeviceInfo& clicked) { requestWiredDeviceDisconnect(clicked); },
            [this](const WiredDeviceInfo& clicked, const std::string& profilePath) -> bool {
              if (clicked.isActive() && profilePath != clicked.activeProfilePath) {
                return requestWiredDeviceConnect(clicked, profilePath);
              }
              m_selectedWiredProfiles[clicked.path] = profilePath;
              return true;
            }
        );
        WiredDeviceRow* rowPtr = row.get();
        rowPtr->setOnToggle([this, devicePath = device.path](bool expanded) {
          if (expanded) {
            m_expandedWiredDevices.insert(devicePath);
          } else {
            m_expandedWiredDevices.erase(devicePath);
          }
          PanelManager::instance().requestLayout();
          PanelManager::instance().requestRedraw();
        });
        wiredBody->addChild(std::move(row));
        rowPtr->setExpandedImmediate(m_expandedWiredDevices.contains(device.path));
        m_wiredRows.emplace(rowPtr->devicePath(), rowPtr);
      }

      auto wiredCollapsible = std::make_unique<Collapsible>();
      wiredCollapsible->setScale(scale);
      wiredCollapsible->setHeaderPadding(0.0F, 0.0F);
      wiredCollapsible->setHeader(std::move(wiredHeader));
      wiredCollapsible->setBody(std::move(wiredBody));
      wiredCollapsible->setExpandedImmediate(m_wiredExpanded);
      wiredCollapsible->setOnToggle([this](bool expanded) {
        m_wiredExpanded = expanded;
        PanelManager::instance().requestLayout();
        PanelManager::instance().requestRedraw();
      });
      m_wiredCardCollapsible = static_cast<Collapsible*>(wiredCard->addChild(std::move(wiredCollapsible)));

      m_list->addChild(std::move(wiredCard));
    }

    {
      auto wifiCard = ui::column({
          .configure = [scale, opacity](Flex& card) { applySectionCardStyle(card, scale, opacity); },
      });

      auto wifiHeader = makeCardHeaderRow(i18n::tr("control-center.network.wifi"), scale);
      wifiHeader->addChild(
          ui::spinner({
              .out = &m_scanSpinner,
              .color = colorSpecFromRole(ColorRole::Primary),
              .spinnerSize = Style::baseGlyphSize * scale,
              .visible = false,
          })
      );

      wifiHeader->addChild(
          ui::button({
              .out = &m_rescanButton,
              .glyph = "refresh",
              .glyphSize = Style::baseGlyphSize * scale,
              .variant = ButtonVariant::Ghost,
              .padding = Style::spaceXs * scale,
              .styleRadius = Style::radiusSm,
              .styleRadiusScale = scale,
              .onClick = [this] {
                if (m_network != nullptr) {
                  m_network->requestScan();
                }
              },
          })
      );

      wifiHeader->addChild(
          ui::toggle({
              .out = &m_wifiToggle,
              .checkedImmediate = m_network->state().wirelessEnabled,
              .toggleSize = ToggleSize::Medium,
              .scale = scale,
              .onChange = [this](bool checked) { requestWirelessEnabled(checked); },
          })
      );
      wifiCard->addChild(std::move(wifiHeader));

      wifiCard->addChild(buildApRows());

      m_list->addChild(std::move(wifiCard));

      // Live state (spinner visibility/animation, toggle checked) is owned by
      // syncCurrentCard(), which runs every frame after the card is attached.
      // rebuildApList() builds structure only and must not drive animations.
    }
  }
  m_list->layout(renderer);
}

bool NetworkTab::syncApRows() {
  if (m_network == nullptr || m_apRows.empty()) {
    return false;
  }
  bool changed = false;
  for (const auto& ap : m_network->accessPoints()) {
    const auto it = m_apRows.find(ap.ssid);
    if (it != m_apRows.end() && it->second->syncLiveMetrics(ap)) {
      changed = true;
    }
  }
  return changed;
}

std::string NetworkTab::resolvedWiredProfilePath(const WiredDeviceInfo& device) const {
  if (device.availableProfiles.empty()) {
    return {};
  }
  const auto hasProfile = [&device](const std::string& path) {
    return !path.empty()
        && std::ranges::any_of(device.availableProfiles, [&path](const WiredProfileInfo& p) { return p.path == path; });
  };
  if (const auto pendingIt = m_pendingWiredActions.find(device.path); pendingIt != m_pendingWiredActions.end()
      && pendingIt->second.kind == PendingWiredAction::Kind::Connect
      && hasProfile(pendingIt->second.targetProfilePath)) {
    return pendingIt->second.targetProfilePath;
  }
  if (device.isActive()) {
    if (hasProfile(device.activeProfilePath)) {
      return device.activeProfilePath;
    }
    if (!device.activeProfilePath.empty()) {
      return {};
    }
  }
  if (const auto it = m_selectedWiredProfiles.find(device.path);
      it != m_selectedWiredProfiles.end() && hasProfile(it->second)) {
    return it->second;
  }
  return device.availableProfiles.front().path;
}

void NetworkTab::reconcilePendingWiredActions() {
  if (anyWiredSelectOpen()) {
    if (m_wiredRebuildDeferred) {
      scheduleNextWiredPendingTimeout();
    }
    return;
  }
  const bool wasDeferred = std::exchange(m_wiredRebuildDeferred, false);
  if (m_network == nullptr || m_pendingWiredActions.empty()) {
    if (m_pendingWiredActions.empty()) {
      m_wiredPendingTimer.stop();
    }
    return;
  }
  const auto& wiredDevices = m_network->wiredDevices();
  const auto now = std::chrono::steady_clock::now();

  const std::size_t beforeCount = m_pendingWiredActions.size();
  std::erase_if(m_pendingWiredActions, [&wiredDevices, now](const auto& entry) {
    const auto& [devicePath, pending] = entry;
    const auto it = std::ranges::find(wiredDevices, devicePath, &WiredDeviceInfo::path);
    if (it == wiredDevices.end()) {
      return true;
    }
    const WiredDeviceInfo& dev = *it;
    if (now - pending.startedAt > kActionPendingTimeout) {
      return true;
    }
    if (pending.kind == PendingWiredAction::Kind::Connect) {
      if (!dev.managed
          || !dev.carrier
          || dev.status == WiredDeviceStatus::Unavailable
          || dev.status == WiredDeviceStatus::Failed) {
        return true;
      }
      if (dev.isConnected()) {
        return pending.targetProfilePath.empty() || dev.activeProfilePath == pending.targetProfilePath;
      }
      return false;
    }
    return !dev.isActive();
  });

  if (m_pendingWiredActions.empty()) {
    m_wiredPendingTimer.stop();
  } else if (wasDeferred || m_pendingWiredActions.size() != beforeCount) {
    scheduleNextWiredPendingTimeout();
  }
}

void NetworkTab::scheduleNextWiredPendingTimeout() {
  if (m_pendingWiredActions.empty() && !m_wiredRebuildDeferred) {
    m_wiredPendingTimer.stop();
    return;
  }
  std::chrono::milliseconds delay = std::chrono::milliseconds::max();
  if (m_wiredRebuildDeferred) {
    delay = std::min(delay, kWiredSelectDeferredPoll);
  }
  if (!m_pendingWiredActions.empty()) {
    const auto now = std::chrono::steady_clock::now();
    auto earliestDeadline = std::chrono::steady_clock::time_point::max();
    for (const auto& [devicePath, pending] : m_pendingWiredActions) {
      (void)devicePath;
      earliestDeadline = std::min(earliestDeadline, pending.startedAt + kActionPendingTimeout);
    }
    const auto remaining = earliestDeadline > now
        ? std::chrono::duration_cast<std::chrono::milliseconds>(earliestDeadline - now)
        : std::chrono::milliseconds(0);
    delay = std::min(delay, remaining + std::chrono::milliseconds(50));
  }
  m_wiredPendingTimer.start(delay, [] {
    PanelManager::instance().requestUpdateOnly();
    PanelManager::instance().requestRedraw();
  });
}

bool NetworkTab::anyWiredSelectOpen() const noexcept {
  return std::ranges::any_of(m_wiredRows, [](const auto& entry) {
    return entry.second != nullptr && entry.second->hasOpenSelect();
  });
}

bool NetworkTab::syncWiredCard() {
  if (m_network == nullptr || anyWiredSelectOpen() || m_wiredRebuildDeferred) {
    return false;
  }
  for (const auto& [devicePath, row] : m_wiredRows) {
    if (row != nullptr) {
      row->setActionEnabled(!m_pendingWiredActions.contains(devicePath));
    }
  }
  return false;
}

bool NetworkTab::requestWiredDeviceConnect(const WiredDeviceInfo& device, const std::string& profilePath) {
  if (m_network == nullptr || m_pendingWiredActions.contains(device.path)) {
    return false;
  }
  const std::string chosenProfile = profilePath.empty() ? resolvedWiredProfilePath(device) : profilePath;
  if (!m_network->activateWiredDevice(device.path, chosenProfile)) {
    return false;
  }
  if (!chosenProfile.empty()) {
    m_selectedWiredProfiles[device.path] = chosenProfile;
  }
  beginPendingWiredAction(
      device.path,
      PendingWiredAction{
          .kind = PendingWiredAction::Kind::Connect,
          .targetProfilePath = chosenProfile,
          .startedAt = std::chrono::steady_clock::now(),
      }
  );
  PanelManager::instance().refresh();
  return true;
}

void NetworkTab::requestWiredDeviceDisconnect(const WiredDeviceInfo& device) {
  if (m_network == nullptr || m_pendingWiredActions.contains(device.path) || !device.canDisconnect()) {
    return;
  }
  if (!m_network->disconnectWiredDevice(device.path)) {
    return;
  }
  beginPendingWiredAction(
      device.path,
      PendingWiredAction{
          .kind = PendingWiredAction::Kind::Disconnect,
          .startedAt = std::chrono::steady_clock::now(),
      }
  );
  PanelManager::instance().refresh();
}

void NetworkTab::beginPendingWiredAction(const std::string& devicePath, PendingWiredAction action) {
  m_pendingWiredActions[devicePath] = std::move(action);
  scheduleNextWiredPendingTimeout();
  if (const auto it = m_wiredRows.find(devicePath); it != m_wiredRows.end() && it->second != nullptr) {
    it->second->setActionEnabled(false);
  }
}

bool NetworkTab::syncCellularCard() {
  if (m_modem == nullptr) {
    return false;
  }
  if (m_cellularTogglePending) {
    // Bringing mobile data up walks Enabling -> Searching -> Registered ->
    // Connecting, so the requested position is held instead of snapping back
    // while the modem works. Give up once it lands or the request times out.
    const bool reached = cellularToggleChecked() == m_cellularToggleTarget;
    const bool timedOut = std::chrono::steady_clock::now() - m_cellularTogglePendingSince > kCellularPendingTimeout;
    if (reached || timedOut) {
      m_cellularTogglePending = false;
      m_cellularTogglePendingTimer.stop();
    }
  }
  const auto& modems = m_modem->modems();
  bool changed = false;
  const std::size_t count = std::min(m_cellularRows.size(), modems.size());
  for (std::size_t i = 0; i < count; ++i) {
    if (m_cellularRows[i] != nullptr && m_cellularRows[i]->syncLive(modems[i])) {
      changed = true;
    }
  }
  if (m_cellularToggle != nullptr) {
    m_cellularToggle->setChecked(cellularToggleDisplayChecked());
  }
  return changed;
}

bool NetworkTab::cellularToggleChecked() const {
  if (m_network != nullptr && m_network->canActivateCellularConnection()) {
    return m_network->state().cellularActive;
  }
  if (m_modem != nullptr) {
    return std::ranges::any_of(m_modem->modems(), [](const CellularModemInfo& modem) { return modem.enabled(); });
  }
  return false;
}

// The requested position while a toggle request is in flight, the observed one
// otherwise.
bool NetworkTab::cellularToggleDisplayChecked() const {
  return m_cellularTogglePending ? m_cellularToggleTarget : cellularToggleChecked();
}

void NetworkTab::requestCellularEnabled(bool enabled) {
  const bool nmCellular = m_network != nullptr && m_network->canActivateCellularConnection();
  if (enabled) {
    // GNOME parity: powering the modem is a prerequisite; the gsm connection is
    // what actually brings up mobile data.
    if (m_modem != nullptr) {
      m_modem->setAllModemsEnabled(true);
    }
    if (nmCellular) {
      m_network->activateCellularConnection();
    }
  } else {
    // Data off while the modem stays registered, like GNOME's mobile-data
    // switch. Without an NM gsm profile there is only modem power to cut.
    if (nmCellular) {
      m_network->deactivateCellularConnection();
    } else if (m_modem != nullptr) {
      m_modem->setAllModemsEnabled(false);
    }
  }
  m_cellularTogglePending = true;
  m_cellularToggleTarget = enabled;
  m_cellularTogglePendingSince = std::chrono::steady_clock::now();
  // Nothing else wakes the panel if the request never changes any state.
  m_cellularTogglePendingTimer.start(kCellularPendingTimeout + std::chrono::milliseconds(50), [] {
    PanelManager::instance().requestUpdateOnly();
    PanelManager::instance().requestRedraw();
  });
}

void NetworkTab::onPanelCardOpacityChanged(float opacity) {
  if (m_passwordInput != nullptr) {
    m_passwordInput->setSurfaceOpacity(opacity);
  }
  for (Input* input : m_vpnInputs) {
    input->setSurfaceOpacity(opacity);
  }
  for (const auto& [devicePath, row] : m_wiredRows) {
    (void)devicePath;
    if (row != nullptr) {
      row->setSurfaceOpacity(opacity);
    }
  }
}
