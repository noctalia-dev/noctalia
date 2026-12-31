#include "dbus/tray/tray_service.h"

#include "core/deferred_call.h"
#include "core/log.h"
#include "core/timer_manager.h"
#include "dbus/session_bus.h"
#include "util/string_utils.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string_view>
#include <unistd.h>

namespace {

  const sdbus::ServiceName kWatcherBusName{"org.kde.StatusNotifierWatcher"};
  const sdbus::ObjectPath kWatcherObjectPath{"/StatusNotifierWatcher"};
  constexpr auto kWatcherInterface = "org.kde.StatusNotifierWatcher";
  // kded6 claims the watcher name for plasma-workspace's statusnotifierwatcher module
  // (X-KDE-DBus-ServiceName) but loads that module only on demand, which calls to
  // /StatusNotifierWatcher do not trigger. Outside Plasma the name is then owned while
  // nothing serves it, and every item registration fails.
  const sdbus::ServiceName kKdedBusName{"org.kde.kded6"};
  const sdbus::ObjectPath kKdedObjectPath{"/kded"};
  constexpr auto kKdedInterface = "org.kde.kded6";
  constexpr auto kKdedWatcherModule = "statusnotifierwatcher";

  const sdbus::ServiceName kDbusName{"org.freedesktop.DBus"};
  const sdbus::ObjectPath kDbusPath{"/org/freedesktop/DBus"};
  constexpr auto kDbusInterface = "org.freedesktop.DBus";
  constexpr auto kItemInterface = "org.kde.StatusNotifierItem";
  constexpr auto kMenuInterface = "com.canonical.dbusmenu";
  const sdbus::ServiceName kWarpBusName{"com.cloudflare.WarpTaskbar"};
  const sdbus::ObjectPath kWarpAppPath{"/com/cloudflare/WarpTaskbar"};
  constexpr auto kDefaultItemPath = "/StatusNotifierItem";
  constexpr auto kAyatanaItemPath = "/org/ayatana/NotificationItem";
  // SNI GetAll often carries IconPixmap; 200 ms drops slow-but-valid clients.
  constexpr auto kItemPropertyTimeout = std::chrono::milliseconds(3000);
  constexpr auto kWatcherTimeout = std::chrono::milliseconds(1000);
  constexpr int kBusOnlyRegistrationProbeAttempts = 5;
  constexpr auto kBusOnlyRegistrationProbeBackoff = std::chrono::milliseconds(250);

  bool isStatusNotifierItemBusName(std::string_view value) {
    // Different implementations use different bus-name prefixes for SNI items.
    return value.starts_with("org.kde.StatusNotifierItem-")
        || value.starts_with("org.freedesktop.StatusNotifierItem-")
        || value.starts_with("org.ayatana.StatusNotifierItem-");
  }

  bool starts_with_slash(std::string_view value) { return !value.empty() && value.front() == '/'; }

  bool looks_like_dbus_name(std::string_view value) { return !value.empty() && value != "__path_only__"; }

  std::pair<std::string, std::string> parseRegisteredItemId(const std::string& service) {
    if (starts_with_slash(service)) {
      return {"__path_only__", service};
    }
    const auto slash = service.find('/');
    if (slash != std::string::npos && slash > 0) {
      return {service.substr(0, slash), service.substr(slash)};
    }
    return {service, std::string(kDefaultItemPath)};
  }

  void invokeSharedCallback(const std::shared_ptr<std::function<void()>>& callback) {
    if (callback == nullptr || !*callback) {
      return;
    }

    auto retained = *callback;
    retained();
  }

  bool isGenericProcessName(std::string_view value) {
    if (value.empty()) {
      return true;
    }
    const auto lower = StringUtils::toLower(value);
    return lower == "electron" || lower == "xdg-dbus-proxy";
  }

  std::string basenameFromPath(std::string value) {
    if (value.empty()) {
      return {};
    }
    if (const auto slash = value.find_last_of('/'); slash != std::string::npos && slash + 1 < value.size()) {
      value = value.substr(slash + 1);
    }
    return value;
  }

  std::string processNameForPid(std::uint32_t pid) {
    if (pid == 0) {
      return {};
    }

    const std::filesystem::path procDir = std::filesystem::path("/proc") / std::to_string(pid);
    std::string argv0;
    {
      std::ifstream cmdline(procDir / "cmdline", std::ios::binary);
      std::getline(cmdline, argv0, '\0');
      argv0 = basenameFromPath(StringUtils::trim(argv0));
    }

    std::error_code ec;
    const auto exe = std::filesystem::read_symlink(procDir / "exe", ec);
    if (!ec && !exe.empty()) {
      auto exeName = exe.filename().string();
      if (!isGenericProcessName(exeName) || argv0.empty()) {
        return exeName;
      }
      return argv0;
    }

    std::ifstream comm(procDir / "comm");
    std::string name;
    if (std::getline(comm, name)) {
      return StringUtils::trim(name);
    }
    return {};
  }

  std::vector<std::string> path_name_hints(std::string_view objectPath) {
    std::vector<std::string> hints;
    if (objectPath.empty()) {
      return hints;
    }

    auto push = [&hints](std::string value) {
      if (value.empty()) {
        return;
      }
      value = StringUtils::toLower(value);
      if (!std::ranges::contains(hints, value)) {
        hints.push_back(std::move(value));
      }
    };

    std::string tail(objectPath);
    if (const auto slash = tail.find_last_of('/'); slash != std::string::npos && slash + 1 < tail.size()) {
      tail = tail.substr(slash + 1);
    }

    push(tail);

    std::string dashed = tail;
    std::ranges::replace(dashed, '_', '-');
    push(dashed);

    std::string underscored = tail;
    std::ranges::replace(underscored, '-', '_');
    push(underscored);

    for (const auto& suffix : {"_client", "-client", ".desktop"}) {
      for (const auto& candidate : std::vector<std::string>{tail, dashed, underscored}) {
        if (candidate.size() > std::char_traits<char>::length(suffix) && candidate.ends_with(suffix)) {
          push(candidate.substr(0, candidate.size() - std::char_traits<char>::length(suffix)));
        }
      }
    }

    return hints;
  }

  std::string stripMnemonicUnderscores(std::string label) {
    std::string out;
    out.reserve(label.size());
    for (std::size_t i = 0; i < label.size(); ++i) {
      if (label[i] == '_') {
        if (i + 1 < label.size() && label[i + 1] == '_') {
          out.push_back('_');
          ++i;
        }
        continue;
      }
      out.push_back(label[i]);
    }
    return out;
  }

  const sdbus::Variant*
  findProperty(const std::map<std::string, sdbus::Variant>& properties, std::string_view propertyName) {
    const auto it = properties.find(std::string(propertyName));
    if (it == properties.end()) {
      return nullptr;
    }
    return &it->second;
  }

  std::string get_item_property_string_from(
      const std::map<std::string, sdbus::Variant>& properties, std::string_view propertyName, std::string fallback
  ) {
    const auto* value = findProperty(properties, propertyName);
    if (value == nullptr) {
      return fallback;
    }
    try {
      return value->get<std::string>();
    } catch (const sdbus::Error&) {
    }
    try {
      return value->get<sdbus::ObjectPath>();
    } catch (const sdbus::Error&) {
    }
    return fallback;
  }

  using IconPixmapTuple = std::tuple<std::int32_t, std::int32_t, std::vector<std::uint8_t>>;
  using IconPixmapStruct = sdbus::Struct<std::int32_t, std::int32_t, std::vector<std::uint8_t>>;
  using StatusNotifierTextTuple = std::tuple<std::string, std::vector<IconPixmapTuple>, std::string, std::string>;
  using StatusNotifierTextStruct = sdbus::Struct<std::string, std::vector<IconPixmapStruct>, std::string, std::string>;
  using DbusMenuLayout =
      sdbus::Struct<std::int32_t, std::map<std::string, sdbus::Variant>, std::vector<sdbus::Variant>>;
  using DbusMenuItemProperties = sdbus::Struct<std::int32_t, std::map<std::string, sdbus::Variant>>;

  std::optional<std::string> stringFromVariant(const sdbus::Variant& value) {
    try {
      return value.get<std::string>();
    } catch (const sdbus::Error&) {
    }
    return std::nullopt;
  }

  std::optional<bool> boolFromVariant(const sdbus::Variant& value) {
    try {
      return value.get<bool>();
    } catch (const sdbus::Error&) {
    }
    return std::nullopt;
  }

  std::optional<std::int32_t> int32FromVariant(const sdbus::Variant& value) {
    try {
      return value.get<std::int32_t>();
    } catch (const sdbus::Error&) {
    }
    try {
      return static_cast<std::int32_t>(value.get<std::uint32_t>());
    } catch (const sdbus::Error&) {
    }
    return std::nullopt;
  }

  bool hasInt32ChildrenInVariant(const sdbus::Variant& value) {
    if (value.containsValueOfType<std::vector<std::int32_t>>()) {
      return !value.get<std::vector<std::int32_t>>().empty();
    }
    if (value.containsValueOfType<std::vector<std::uint32_t>>()) {
      return !value.get<std::vector<std::uint32_t>>().empty();
    }
    if (value.containsValueOfType<std::vector<sdbus::Variant>>()) {
      return !value.get<std::vector<sdbus::Variant>>().empty();
    }
    return false;
  }

  std::vector<std::uint8_t> bytesFromVariant(const sdbus::Variant& value) {
    try {
      return value.get<std::vector<std::uint8_t>>();
    } catch (const sdbus::Error&) {
    }
    return {};
  }

  void resetMenuEntryProperty(TrayMenuEntry& out, std::string_view property) {
    if (property == "label") {
      out.label.clear();
    } else if (property == "icon-name") {
      out.iconName.clear();
    } else if (property == "icon-data") {
      out.iconData.clear();
    } else if (property == "enabled") {
      out.enabled = true;
    } else if (property == "visible") {
      out.visible = true;
    } else if (property == "type") {
      out.separator = false;
    } else if (property == "children-display") {
      out.hasSubmenu = false;
    } else if (property == "toggle-type") {
      out.checkmark = false;
      out.radio = false;
    } else if (property == "toggle-state") {
      out.toggleState = -1;
    }
  }

  bool propertyRemoved(const std::vector<std::string>& removed, std::string_view property) {
    return std::ranges::contains(removed, property);
  }

  void applyMenuEntryProperties(
      TrayMenuEntry& out, const std::map<std::string, sdbus::Variant>& props, bool resetMissing = false,
      const std::vector<std::string>& removed = {}
  ) {
    if (const auto it = props.find("label"); it != props.end()) {
      if (const auto value = stringFromVariant(it->second); value.has_value()) {
        out.label = stripMnemonicUnderscores(*value);
      }
    } else if (resetMissing || propertyRemoved(removed, "label")) {
      resetMenuEntryProperty(out, "label");
    }

    if (const auto it = props.find("icon-name"); it != props.end()) {
      if (const auto value = stringFromVariant(it->second); value.has_value()) {
        out.iconName = *value;
      }
    } else if (resetMissing || propertyRemoved(removed, "icon-name")) {
      resetMenuEntryProperty(out, "icon-name");
    }

    if (const auto it = props.find("icon-data"); it != props.end()) {
      out.iconData = bytesFromVariant(it->second);
    } else if (resetMissing || propertyRemoved(removed, "icon-data")) {
      resetMenuEntryProperty(out, "icon-data");
    }

    if (const auto it = props.find("enabled"); it != props.end()) {
      if (const auto value = boolFromVariant(it->second); value.has_value()) {
        out.enabled = *value;
      }
    } else if (resetMissing || propertyRemoved(removed, "enabled")) {
      resetMenuEntryProperty(out, "enabled");
    }

    if (const auto it = props.find("visible"); it != props.end()) {
      if (const auto value = boolFromVariant(it->second); value.has_value()) {
        out.visible = *value;
      }
    } else if (resetMissing || propertyRemoved(removed, "visible")) {
      resetMenuEntryProperty(out, "visible");
    }

    if (const auto it = props.find("type"); it != props.end()) {
      if (const auto value = stringFromVariant(it->second); value.has_value()) {
        out.separator = (*value == "separator");
      }
    } else if (resetMissing || propertyRemoved(removed, "type")) {
      resetMenuEntryProperty(out, "type");
    }

    if (const auto it = props.find("children-display"); it != props.end()) {
      if (const auto value = stringFromVariant(it->second); value.has_value()) {
        out.hasSubmenu = (*value == "submenu");
      }
    } else if (resetMissing || propertyRemoved(removed, "children-display")) {
      resetMenuEntryProperty(out, "children-display");
    }

    // Some providers omit children-display but still populate children ids.
    // Treat a non-empty children vector as submenu-capable to match qs behavior.
    if (const auto it = props.find("children"); it != props.end() && hasInt32ChildrenInVariant(it->second)) {
      out.hasSubmenu = true;
    }

    if (const auto it = props.find("toggle-type"); it != props.end()) {
      if (const auto value = stringFromVariant(it->second); value.has_value()) {
        out.checkmark = (*value == "checkmark");
        out.radio = (*value == "radio");
      }
    } else if (resetMissing || propertyRemoved(removed, "toggle-type")) {
      resetMenuEntryProperty(out, "toggle-type");
    }

    if (const auto it = props.find("toggle-state"); it != props.end()) {
      if (const auto value = int32FromVariant(it->second); value.has_value()) {
        out.toggleState = *value;
      }
    } else if (resetMissing || propertyRemoved(removed, "toggle-state")) {
      resetMenuEntryProperty(out, "toggle-state");
    }
  }

  TrayMenuEntry decodeMenuEntry(const DbusMenuLayout& entryLayout) {
    TrayMenuEntry out;
    out.id = std::get<0>(entryLayout);
    const auto& props = std::get<1>(entryLayout);
    applyMenuEntryProperties(out, props, true);

    return out;
  }

  bool displayableMenuEntry(const TrayMenuEntry& entry) {
    if (entry.id <= 0 || !entry.visible) {
      return false;
    }
    if (entry.label.empty()
        && !entry.separator
        && !entry.hasSubmenu
        && entry.iconName.empty()
        && entry.iconData.empty()) {
      return false;
    }
    return true;
  }

  const std::vector<std::string>& requestedMenuProperties() {
    // Per dbusmenu protocol, an empty property list means "all available properties".
    static const std::vector<std::string> kRequestedMenuProperties = {};
    return kRequestedMenuProperties;
  }

  std::vector<std::int32_t> int32ListFromVariant(const sdbus::Variant& value) {
    try {
      return value.get<std::vector<std::int32_t>>();
    } catch (const sdbus::Error&) {
    }

    try {
      const auto unsignedValues = value.get<std::vector<std::uint32_t>>();
      std::vector<std::int32_t> out;
      out.reserve(unsignedValues.size());
      for (const auto entry : unsignedValues) {
        out.push_back(static_cast<std::int32_t>(entry));
      }
      return out;
    } catch (const sdbus::Error&) {
    }

    try {
      const auto variants = value.get<std::vector<sdbus::Variant>>();
      std::vector<std::int32_t> out;
      out.reserve(variants.size());
      for (const auto& variant : variants) {
        try {
          out.push_back(variant.get<std::int32_t>());
          continue;
        } catch (const sdbus::Error&) {
        }
        try {
          out.push_back(static_cast<std::int32_t>(variant.get<std::uint32_t>()));
        } catch (const sdbus::Error&) {
        }
      }
      return out;
    } catch (const sdbus::Error&) {
    }

    return {};
  }

  std::vector<std::int32_t> childIdsFromLayoutProperties(const DbusMenuLayout& layout) {
    const auto& props = std::get<1>(layout);
    const auto it = props.find("children");
    if (it == props.end()) {
      return {};
    }
    return int32ListFromVariant(it->second);
  }

  std::vector<IconPixmapTuple> iconPixmapsFromVariant(const sdbus::Variant& value) {
    try {
      return value.get<std::vector<IconPixmapTuple>>();
    } catch (const sdbus::Error&) {
    }

    try {
      const auto structs = value.get<std::vector<IconPixmapStruct>>();
      std::vector<IconPixmapTuple> out;
      out.reserve(structs.size());
      for (const auto& entry : structs) {
        out.emplace_back(std::get<0>(entry), std::get<1>(entry), std::get<2>(entry));
      }
      return out;
    } catch (const sdbus::Error&) {
    }

    try {
      const auto single = value.get<IconPixmapTuple>();
      return {single};
    } catch (const sdbus::Error&) {
    }

    try {
      const auto single = value.get<IconPixmapStruct>();
      return {IconPixmapTuple{std::get<0>(single), std::get<1>(single), std::get<2>(single)}};
    } catch (const sdbus::Error&) {
    }

    return {};
  }

  std::vector<IconPixmapTuple> get_icon_pixmaps_from(
      const std::map<std::string, sdbus::Variant>& properties, std::string_view propertyName,
      const std::vector<IconPixmapTuple>& fallback
  ) {
    const auto* value = findProperty(properties, propertyName);
    if (value == nullptr) {
      return fallback;
    }
    auto decoded = iconPixmapsFromVariant(*value);
    if (!decoded.empty()) {
      return decoded;
    }
    return fallback;
  }

  std::pair<std::string, std::string> get_status_notifier_text_from(
      const std::map<std::string, sdbus::Variant>& properties, std::string fallbackTitle,
      std::string fallbackDescription
  ) {
    const auto* value = findProperty(properties, "ToolTip");
    if (value != nullptr) {
      try {
        const auto text = value->get<StatusNotifierTextTuple>();
        return {std::get<2>(text), std::get<3>(text)};
      } catch (const sdbus::Error&) {
      }
      try {
        const auto text = value->get<StatusNotifierTextStruct>();
        return {std::get<2>(text), std::get<3>(text)};
      } catch (const sdbus::Error&) {
      }
    }

    return {std::move(fallbackTitle), std::move(fallbackDescription)};
  }

  bool pickBestPixmap(
      const std::vector<IconPixmapTuple>& pixmaps, std::vector<std::uint8_t>& outArgb, std::int32_t& outW,
      std::int32_t& outH
  ) {
    auto bestIndex = static_cast<std::size_t>(-1);
    std::int64_t bestArea = -1;

    for (std::size_t i = 0; i < pixmaps.size(); ++i) {
      const auto& [w, h, data] = pixmaps[i];
      if (w <= 0 || h <= 0 || data.empty()) {
        continue;
      }
      if (static_cast<std::size_t>(w * h * 4) > data.size()) {
        continue;
      }

      const std::int64_t area = static_cast<std::int64_t>(w) * static_cast<std::int64_t>(h);
      if (area > bestArea) {
        bestArea = area;
        bestIndex = i;
      }
    }

    if (bestIndex == static_cast<std::size_t>(-1)) {
      outArgb.clear();
      outW = 0;
      outH = 0;
      return false;
    }

    const auto& [w, h, data] = pixmaps[bestIndex];
    outW = w;
    outH = h;
    outArgb = data;
    return true;
  }

  constexpr Logger kLog("tray");

} // namespace

TrayService::TrayService(SessionBus& bus) : m_bus(bus) {}

void TrayService::start() {
  if (m_started) {
    return;
  }

  // Another watcher may already own the name on any desktop, not just KDE: kded6 is
  // commonly run outside a Plasma session. Become its client if so, own it otherwise.
  startWithWatcherDetection();

  m_started = true;
}

void TrayService::startWithWatcherDetection() {
  m_dbusProxy = sdbus::createProxy(m_bus.connection(), kDbusName, kDbusPath);
  m_dbusProxy->uponSignal("NameOwnerChanged")
      .onInterface(kDbusInterface)
      .call([this](const std::string& name, const std::string& old_owner, const std::string& new_owner) {
        if (name == std::string{kWatcherBusName}) {
          m_dormantWatcherHandled = false;
          if (m_watcherRole == WatcherRole::Client) {
            if (!old_owner.empty()) {
              disconnectExternalWatcher();
            }
            DeferredCall::callLater([this] {
              if (m_watcherRole != WatcherRole::Client) {
                return;
              }
              if (externalWatcherHasOwner()) {
                connectToExternalWatcher();
                return;
              }
              try {
                startAsWatcherOwner();
              } catch (const sdbus::Error& e) {
                kLog.warn("tray failed to take over {}: {}", std::string{kWatcherBusName}, e.what());
                m_watcherObject.reset();
                m_watcherRole = WatcherRole::Client;
                m_hostRegistered = false;
              }
            });
          }
          return;
        }

        if (old_owner.empty() && !new_owner.empty() && isStatusNotifierItemBusName(name)) {
          DeferredCall::callLater([this, name] { tryRegisterItemForBusName(name); });
        }
        if (!old_owner.empty() && new_owner.empty()) {
          removeItemsForBusName(name);
        }
        if (!old_owner.empty() && !new_owner.empty()) {
          for (const auto& [id, item] : m_items) {
            if (item.busName == name) {
              m_itemOwners[id] = new_owner;
            }
          }
        }
      });

  const bool useClientMode = externalWatcherHasOwner();
  if (useClientMode) {
    startAsWatcherClient();
  } else {
    startAsWatcherOwner();
  }
}

bool TrayService::externalWatcherHasOwner() const {
  if (m_dbusProxy == nullptr) {
    return false;
  }
  try {
    bool hasOwner = false;
    m_dbusProxy->callMethod("NameHasOwner")
        .onInterface(kDbusInterface)
        .withTimeout(kWatcherTimeout)
        .withArguments(std::string(kWatcherBusName))
        .storeResultsTo(hasOwner);
    return hasOwner;
  } catch (const sdbus::Error& e) {
    kLog.debug("tray watcher NameHasOwner failed: {}", e.what());
    return false;
  }
}

std::string TrayService::nameOwner(const std::string& name) const {
  if (m_dbusProxy == nullptr) {
    return {};
  }
  try {
    std::string owner;
    m_dbusProxy->callMethod("GetNameOwner")
        .onInterface(kDbusInterface)
        .withTimeout(kWatcherTimeout)
        .withArguments(name)
        .storeResultsTo(owner);
    return owner;
  } catch (const sdbus::Error& e) {
    kLog.debug("tray GetNameOwner({}) failed: {}", name, e.what());
    return {};
  }
}

// The external watcher owns the name but serves no watcher object. When that owner is
// kded6, loading its watcher module brings the object up under the name it already
// holds; any other owner is reported, since the shell cannot take the name from it.
void TrayService::handleDormantExternalWatcher() {
  if (m_watcherRole != WatcherRole::Client || m_dormantWatcherHandled) {
    return;
  }
  m_dormantWatcherHandled = true;

  const std::string watcherOwner = nameOwner(std::string{kWatcherBusName});
  if (watcherOwner.empty()) {
    return;
  }
  // Compared by unique name: asking org.kde.kded6 when it is not the owner would
  // D-Bus-activate a kded6 that is not running.
  if (watcherOwner != nameOwner(std::string{kKdedBusName})) {
    kLog.warn(
        "tray: {} is owned by {} (pid {}) without a watcher object; tray items cannot register",
        std::string{kWatcherBusName}, watcherOwner, connectionPidForBusName(watcherOwner)
    );
    return;
  }

  kLog.info("tray: kded6 owns {} without loading its watcher module, loading it", std::string{kWatcherBusName});
  try {
    m_kdedProxy = sdbus::createProxy(m_bus.connection(), kKdedBusName, kKdedObjectPath);
    m_kdedProxy->callMethodAsync("loadModule")
        .onInterface(kKdedInterface)
        .withArguments(std::string{kKdedWatcherModule})
        // sdbus-c++ recognizes the error parameter only when it is passed by value.
        .uponReplyInvoke(
            [this](std::optional<sdbus::Error> error, bool loaded) { // NOLINT(performance-unnecessary-value-param)
              if (error.has_value() || !loaded) {
                kLog.warn(
                    "tray: kded6 could not load {}: {}", kKdedWatcherModule,
                    error.has_value() ? error->what() : "loadModule returned false"
                );
                return;
              }
              kLog.info("tray: kded6 watcher module loaded, reconnecting");
              DeferredCall::callLater([this] {
                if (m_watcherRole != WatcherRole::Client) {
                  return;
                }
                disconnectExternalWatcher();
                connectToExternalWatcher();
              });
            }
        );
  } catch (const sdbus::Error& e) {
    kLog.warn("tray: asking kded6 to load {} failed: {}", kKdedWatcherModule, e.what());
    m_kdedProxy.reset();
  }
}

void TrayService::startAsWatcherOwner() {
  m_watcherRole = WatcherRole::Owner;
  m_hostRegistered = true;

  m_watcherObject = sdbus::createObject(m_bus.connection(), kWatcherObjectPath);

  auto regItem = sdbus::registerMethod("RegisterStatusNotifierItem").withInputParamNames("service");
  regItem.inputSignature = "s";
  regItem.callbackHandler = [this](sdbus::MethodCall msg) {
    std::string serviceOrPath;
    msg >> serviceOrPath;
    const char* sender = msg.getSender();
    msg.createReply().send();
    DeferredCall::callLater([this, serviceOrPath = std::move(serviceOrPath),
                             senderBusName = std::string(sender != nullptr ? sender : "")] {
      onRegisterStatusNotifierItem(serviceOrPath, senderBusName);
    });
  };

  m_watcherObject
      ->addVTable(
          std::move(regItem),

          sdbus::registerMethod("RegisterStatusNotifierHost")
              .withInputParamNames("service")
              .implementedAs([this](const std::string& host) { onRegisterStatusNotifierHost(host); }),

          sdbus::registerMethod("GetRegisteredItems").withOutputParamNames("items").implementedAs([this] {
            return registeredItems();
          }),

          sdbus::registerProperty("RegisteredStatusNotifierItems").withGetter([this] { return registeredItems(); }),
          sdbus::registerProperty("IsStatusNotifierHostRegistered").withGetter([this] { return m_hostRegistered; }),
          sdbus::registerProperty("ProtocolVersion").withGetter([] { return static_cast<std::int32_t>(0); }),

          sdbus::registerSignal("StatusNotifierItemRegistered").withParameters<std::string>("service"),
          sdbus::registerSignal("StatusNotifierItemUnregistered").withParameters<std::string>("service"),
          sdbus::registerSignal("StatusNotifierHostRegistered").withParameters<>()
      )
      .forInterface(kWatcherInterface);

  try {
    m_bus.connection().requestName(kWatcherBusName);
  } catch (const sdbus::Error& e) {
    // Only a genuine name race means another watcher owns the name now. Any other
    // failure such as a disconnected bus or a permission error must keep the
    // original startup failure path, or the tray stays enabled without a watcher.
    if (!externalWatcherHasOwner()) {
      kLog.warn("tray failed to claim {}: {}", std::string{kWatcherBusName}, e.what());
      throw;
    }
    kLog.debug("tray watcher claim lost to another owner, switching to client: {}", e.what());
    m_watcherObject.reset();
    startAsWatcherClient();
    return;
  }

  kLog.debug("tray watcher active on {}", std::string{kWatcherBusName});

  m_watcherObject->emitSignal("StatusNotifierHostRegistered").onInterface(kWatcherInterface);
  DeferredCall::callLater([this] { discoverExistingItems(); });
  DeferredCall::callLater([this] { discoverExistingItems(); });
}

void TrayService::startAsWatcherClient() {
  m_watcherRole = WatcherRole::Client;
  m_hostRegistered = false;

  m_hostBusName = "org.kde.StatusNotifierHost-" + std::to_string(getpid());
  try {
    m_bus.connection().requestName(sdbus::ServiceName{m_hostBusName});
  } catch (const sdbus::Error& e) {
    kLog.debug("tray host bus name request failed: {}", e.what());
    m_hostBusName.clear();
  }

  kLog.debug("tray using external StatusNotifierWatcher");
  if (externalWatcherHasOwner()) {
    // Deferred so a watcher that is already running does not deliver its items
    // before the shell UI that consumes them has been initialized.
    DeferredCall::callLater([this] { connectToExternalWatcher(); });
  }
  DeferredCall::callLater([this] { discoverExistingItems(); });
  DeferredCall::callLater([this] { discoverExistingItems(); });
}

void TrayService::connectToExternalWatcher() {
  if (m_externalWatcherConnected) {
    return;
  }

  try {
    m_watcherProxy = sdbus::createProxy(m_bus.connection(), kWatcherBusName, kWatcherObjectPath);

    // Both watcher calls are asynchronous with the default timeout: a busy watcher (kded6
    // loading modules at login) must neither stall the main loop nor fail the connection.
    // Pending calls are cancelled when m_watcherProxy is destroyed.
    if (!m_hostBusName.empty()) {
      m_watcherProxy->callMethodAsync("RegisterStatusNotifierHost")
          .onInterface(kWatcherInterface)
          .withArguments(m_hostBusName)
          .uponReplyInvoke([](std::optional<sdbus::Error> error) {
            if (error.has_value()) {
              kLog.debug("tray external watcher host registration failed: {}", error->what());
            }
          });
    }

    m_watcherProxy->uponSignal("StatusNotifierItemRegistered")
        .onInterface(kWatcherInterface)
        .call([this](const std::string& service) { onExternalItemRegistered(service); });

    m_watcherProxy->uponSignal("StatusNotifierItemUnregistered")
        .onInterface(kWatcherInterface)
        .call([this](const std::string& service) { onExternalItemUnregistered(service); });

    m_watcherProxy->getPropertyAsync("RegisteredStatusNotifierItems")
        .onInterface(kWatcherInterface)
        .uponReplyInvoke([this](std::optional<sdbus::Error> error, const sdbus::Variant& value) {
          if (error.has_value()) {
            kLog.debug("tray external watcher item list failed: {}", error->what());
            const std::string errorName = error->getName();
            if (errorName == "org.freedesktop.DBus.Error.UnknownObject"
                || errorName == "org.freedesktop.DBus.Error.UnknownInterface"
                || errorName == "org.freedesktop.DBus.Error.UnknownMethod"
                || errorName == "org.freedesktop.DBus.Error.UnknownProperty") {
              DeferredCall::callLater([this] { handleDormantExternalWatcher(); });
            }
            return;
          }
          try {
            const auto registered = value.get<std::vector<std::string>>();
            for (const auto& service : registered) {
              onExternalItemRegistered(service);
            }
            kLog.debug("tray external watcher reported {} items", registered.size());
          } catch (const sdbus::Error& e) {
            kLog.debug("tray external watcher item list malformed: {}", e.what());
          }
        });

    m_externalWatcherConnected = true;
    kLog.debug("tray connected to external watcher");
  } catch (const sdbus::Error& e) {
    kLog.debug("tray external watcher connect failed: {}", e.what());
    m_watcherProxy.reset();
    m_externalWatcherConnected = false;
  }
}

void TrayService::disconnectExternalWatcher() {
  if (!m_externalWatcherConnected) {
    return;
  }

  std::vector<std::string> itemIds;
  itemIds.reserve(m_items.size());
  for (const auto& [id, _] : m_items) {
    (void)_;
    itemIds.push_back(id);
  }
  for (const auto& itemId : itemIds) {
    removeItemById(itemId);
  }

  m_watcherProxy.reset();
  m_externalWatcherConnected = false;
  kLog.debug("tray disconnected from external watcher");
}

void TrayService::onExternalItemRegistered(const std::string& service) {
  const auto [busName, objectPath] = parseRegisteredItemId(service);
  registerOrRefreshItem(busName, objectPath);
}

void TrayService::onExternalItemUnregistered(const std::string& service) {
  const auto [busName, objectPath] = parseRegisteredItemId(service);
  removeItemById(canonicalItemId(busName, objectPath));
}

void TrayService::notifyWatcherItemRegistered(const std::string& itemId) {
  if (m_watcherRole != WatcherRole::Owner || m_watcherObject == nullptr) {
    return;
  }
  m_watcherObject->emitSignal("StatusNotifierItemRegistered").onInterface(kWatcherInterface).withArguments(itemId);
  m_watcherObject->emitPropertiesChangedSignal(
      kWatcherInterface, std::vector<sdbus::PropertyName>{sdbus::PropertyName{"RegisteredStatusNotifierItems"}}
  );
}

void TrayService::notifyWatcherItemUnregistered(const std::string& itemId) {
  if (m_watcherRole != WatcherRole::Owner || m_watcherObject == nullptr) {
    return;
  }
  m_watcherObject->emitSignal("StatusNotifierItemUnregistered").onInterface(kWatcherInterface).withArguments(itemId);
  m_watcherObject->emitPropertiesChangedSignal(
      kWatcherInterface, std::vector<sdbus::PropertyName>{sdbus::PropertyName{"RegisteredStatusNotifierItems"}}
  );
}

void TrayService::removeItemById(const std::string& itemId) {
  if (!m_items.contains(itemId)) {
    return;
  }

  m_items.erase(itemId);
  m_itemProxies.erase(itemId);
  m_itemOwners.erase(itemId);
  m_menuCache.erase(itemId);
  kLog.debug("item unregistered: {}", itemId);
  notifyWatcherItemUnregistered(itemId);
  emitChanged();
}

TrayService::~TrayService() = default;

void TrayService::setChangeCallback(ChangeCallback callback) { m_changeCallback = std::move(callback); }

void TrayService::setMenuToggleCallback(MenuToggleCallback callback) { m_menuToggleCallback = std::move(callback); }

void TrayService::setActivationTokenProvider(ActivationTokenProvider provider) {
  m_activationTokenProvider = std::move(provider);
}

void TrayService::requestMenuToggle(const std::string& itemId) const {
  if (m_menuToggleCallback) {
    m_menuToggleCallback(itemId);
  }
}

std::size_t TrayService::itemCount() const noexcept { return m_items.size(); }

std::vector<TrayItemInfo> TrayService::items() const {
  std::vector<TrayItemInfo> out;
  out.reserve(m_items.size());
  for (const auto& [_, item] : m_items) {
    out.push_back(item);
  }
  std::ranges::sort(out, {}, &TrayItemInfo::id);
  return out;
}

bool TrayService::itemUsesDBusMenu(const std::string& itemId) const {
  const auto it = m_items.find(itemId);
  if (it == m_items.end()) {
    return false;
  }
  const std::string_view menuPath = it->second.menuObjectPath;
  return !menuPath.empty() && menuPath != "/NO_DBUSMENU";
}

namespace {

  // Recursively decode a DbusMenuLayout into retained item + child-id maps.
  // Visibility is applied when entries are read for display, not while storing,
  // so later ItemsPropertiesUpdated patches can reveal previously hidden rows.
  void ingestLayoutNode(
      const DbusMenuLayout& node, std::unordered_map<std::int32_t, TrayMenuEntry>& entriesById,
      std::unordered_map<std::int32_t, std::vector<std::int32_t>>& childrenByParent
  ) {
    const auto nodeId = std::get<0>(node);
    const auto& children = std::get<2>(node);

    std::vector<std::int32_t> childIds;
    childIds.reserve(children.size());
    for (const auto& childValue : children) {
      try {
        const auto child = childValue.get<DbusMenuLayout>();
        auto entry = decodeMenuEntry(child);
        const auto entryId = entry.id;
        if (entryId > 0) {
          entriesById[entryId] = std::move(entry);
          childIds.push_back(entryId);
        }
        ingestLayoutNode(child, entriesById, childrenByParent);
      } catch (const sdbus::Error&) {
      }
    }
    childrenByParent[nodeId] = std::move(childIds);
  }

  std::vector<TrayMenuEntry> entriesForParent(
      const std::unordered_map<std::int32_t, TrayMenuEntry>& entriesById,
      const std::unordered_map<std::int32_t, std::vector<std::int32_t>>& childrenByParent, std::int32_t parentId
  ) {
    std::vector<TrayMenuEntry> out;
    const auto childrenIt = childrenByParent.find(parentId);
    if (childrenIt == childrenByParent.end()) {
      return out;
    }

    out.reserve(childrenIt->second.size());
    for (const auto childId : childrenIt->second) {
      const auto entryIt = entriesById.find(childId);
      if (entryIt == entriesById.end() || !displayableMenuEntry(entryIt->second)) {
        continue;
      }
      out.push_back(entryIt->second);
    }
    return out;
  }

} // namespace

void TrayService::fetchMenuProperties(
    const std::string& itemId, const std::vector<std::int32_t>& entryIds, std::function<void(bool)> callback
) {
  if (entryIds.empty()) {
    callback(false);
    return;
  }

  auto cacheIt = m_menuCache.find(itemId);
  if (cacheIt == m_menuCache.end() || cacheIt->second.proxy == nullptr) {
    callback(false);
    return;
  }
  auto& cache = cacheIt->second;

  try {
    cache.proxy->callMethodAsync("GetGroupProperties")
        .onInterface(kMenuInterface)
        .withTimeout(std::chrono::milliseconds(1000))
        .withArguments(entryIds, requestedMenuProperties())
        .uponReplyInvoke([this, itemId, entryIds, callback = std::move(callback)](
                             std::optional<sdbus::Error> error, const std::vector<DbusMenuItemProperties>& properties
                         ) {
          auto replyCacheIt = m_menuCache.find(itemId);
          if (replyCacheIt == m_menuCache.end() || replyCacheIt->second.proxy == nullptr) {
            callback(false);
            return;
          }
          auto& replyCache = replyCacheIt->second;

          if (error.has_value()) {
            kLog.debug("GetGroupProperties failed id={} entries={} err={}", itemId, entryIds.size(), error->what());
            callback(false);
            return;
          }

          std::unordered_map<std::int32_t, std::map<std::string, sdbus::Variant>> propertiesById;
          propertiesById.reserve(properties.size());
          for (const auto& itemProperties : properties) {
            propertiesById.emplace(std::get<0>(itemProperties), std::get<1>(itemProperties));
          }

          bool hasDisplayable = false;
          for (const auto entryId : entryIds) {
            TrayMenuEntry entry;
            entry.id = entryId;
            if (const auto propsIt = propertiesById.find(entryId); propsIt != propertiesById.end()) {
              applyMenuEntryProperties(entry, propsIt->second, true);
            }
            // Note: This write is intentionally generation-agnostic. If the cache's generation has changed,
            // a new layout fetch will soon clear or overwrite entriesById. The caller checks generation before acting.
            replyCache.entriesById[entryId] = entry;
            hasDisplayable = hasDisplayable || displayableMenuEntry(entry);
          }

          callback(hasDisplayable);
        });
  } catch (const sdbus::Error& e) {
    kLog.debug("GetGroupProperties failed id={} entries={} err={}", itemId, entryIds.size(), e.what());
    callback(false);
  }
}

void TrayService::requestMenuSubtree(const std::string& itemId, std::int32_t parentId, bool force) {
  auto cacheIt = m_menuCache.find(itemId);
  if (cacheIt == m_menuCache.end() || cacheIt->second.proxy == nullptr) {
    return;
  }
  auto& cache = cacheIt->second;

  if (!force && cache.loadedParents.contains(parentId)) {
    return;
  }
  if (cache.loadingParents.contains(parentId)) {
    return;
  }

  const auto now = std::chrono::steady_clock::now();
  if (const auto retryIt = cache.nextRetryAt.find(parentId);
      retryIt != cache.nextRetryAt.end() && now < retryIt->second) {
    return;
  }

  cache.loadingParents.insert(parentId);
  const auto generation = cache.generation;

  if (parentId == 0) {
    requestMenuLayoutAfterAboutToShow(itemId, parentId, generation);
    return;
  }

  try {
    cache.proxy->callMethodAsync("AboutToShow")
        .onInterface(kMenuInterface)
        .withTimeout(std::chrono::milliseconds(500))
        .withArguments(parentId)
        .uponReplyInvoke([this, itemId, parentId, generation](std::optional<sdbus::Error> error, bool /*needsUpdate*/) {
          if (error.has_value()) {
            kLog.debug("AboutToShow failed id={} parent={} err={}", itemId, parentId, error->what());
          }
          requestMenuLayoutAfterAboutToShow(itemId, parentId, generation);
        });
  } catch (const sdbus::Error& e) {
    cache.loadingParents.erase(parentId);
    kLog.debug("AboutToShow async setup failed id={} parentId={} err={}", itemId, parentId, e.what());
  }
}

void TrayService::requestMenuLayoutAfterAboutToShow(
    const std::string& itemId, std::int32_t parentId, std::uint64_t generation
) {
  auto cacheIt = m_menuCache.find(itemId);
  if (cacheIt == m_menuCache.end() || cacheIt->second.proxy == nullptr) {
    return;
  }
  auto& cache = cacheIt->second;
  if (cache.generation != generation) {
    return;
  }

  try {
    cache.proxy->callMethodAsync("GetLayout")
        .onInterface(kMenuInterface)
        .withTimeout(std::chrono::milliseconds(2000))
        .withArguments(parentId, static_cast<std::int32_t>(-1), requestedMenuProperties())
        .uponReplyInvoke([this, itemId, parentId, generation](
                             std::optional<sdbus::Error> error, std::uint32_t revision, DbusMenuLayout layout
                         ) {
          auto replyCacheIt = m_menuCache.find(itemId);
          if (replyCacheIt == m_menuCache.end() || replyCacheIt->second.proxy == nullptr) {
            return;
          }
          auto& replyCache = replyCacheIt->second;
          if (replyCache.generation != generation) {
            return;
          }

          const auto before = entriesForParent(replyCache.entriesById, replyCache.childrenByParent, parentId);
          replyCache.loadingParents.erase(parentId);
          if (parentId == 0 && replyCache.rootRefreshPending) {
            // Coalesce updates that raced the previous layout request.
            replyCache.rootRefreshPending = false;
            if (!error.has_value()) {
              requestMenuSubtree(itemId, 0, true);
            }
          }

          if (error.has_value()) {
            std::uint8_t& streak = replyCache.failureStreak[parentId];
            streak = static_cast<std::uint8_t>(std::min<int>(4, static_cast<int>(streak) + 1));
            const int exponent = std::min<int>(4, static_cast<int>(streak));
            const auto backoff = std::chrono::milliseconds(250 * (1 << exponent));
            replyCache.nextRetryAt[parentId] = std::chrono::steady_clock::now() + backoff;
            kLog.debug(
                "GetLayout failed id={} parent={} err={} streak={} backoffMs={}", itemId, parentId, error->what(),
                streak, backoff.count()
            );
            return;
          }

          replyCache.failureStreak.erase(parentId);
          replyCache.nextRetryAt.erase(parentId);

          replyCache.revision = revision;
          ingestLayoutNode(layout, replyCache.entriesById, replyCache.childrenByParent);

          const auto layoutRootId = std::get<0>(layout);
          if (layoutRootId != parentId) {
            if (const auto rootChildrenIt = replyCache.childrenByParent.find(layoutRootId);
                rootChildrenIt != replyCache.childrenByParent.end()) {
              replyCache.childrenByParent[parentId] = rootChildrenIt->second;
            }
          }

          auto after = entriesForParent(replyCache.entriesById, replyCache.childrenByParent, parentId);
          const bool needsPropertyFallback = after.empty();
          std::vector<std::int32_t> layoutChildIds;
          if (needsPropertyFallback) {
            layoutChildIds = childIdsFromLayoutProperties(layout);
          }

          replyCache.loadedParents.insert(parentId);
          if (parentId == 0) {
            replyCache.rootLoaded = true;
          }

          if (needsPropertyFallback && !layoutChildIds.empty()) {
            replyCache.childrenByParent[parentId] = layoutChildIds;
            fetchMenuProperties(itemId, layoutChildIds, [this, itemId, parentId, generation, before](bool fetched) {
              auto postFetchCacheIt = m_menuCache.find(itemId);
              if (postFetchCacheIt == m_menuCache.end() || postFetchCacheIt->second.proxy == nullptr) {
                return;
              }
              auto& postFetchCache = postFetchCacheIt->second;
              if (postFetchCache.generation != generation) {
                return;
              }

              const auto afterFallback =
                  entriesForParent(postFetchCache.entriesById, postFetchCache.childrenByParent, parentId);
              if (fetched) {
                kLog.debug(
                    "dbusmenu children-property fallback id={} parentId={} children={} entries={}", itemId, parentId,
                    postFetchCache.childrenByParent[parentId].size(), afterFallback.size()
                );
              }
              if (before != afterFallback) {
                emitChanged();
              }
            });
            return;
          }

          if (before != after) {
            emitChanged();
          }
        });
  } catch (const sdbus::Error& e) {
    cache.loadingParents.erase(parentId);
    kLog.debug("GetLayout async setup failed id={} parentId={} err={}", itemId, parentId, e.what());
  }
}

std::vector<TrayMenuEntry> TrayService::menuEntries(const std::string& itemId) {
  if (!ensureItemProxy(itemId)) {
    kLog.debug("menuEntries: no proxy for id={}", itemId);
    return {};
  }
  const auto itemIt = m_items.find(itemId);
  if (itemIt == m_items.end()) {
    kLog.debug("menuEntries: item not found id={}", itemId);
    return {};
  }
  if (itemIt->second.busName.empty() || itemIt->second.menuObjectPath.empty()) {
    kLog.debug(
        "menuEntries: missing bus/menu path id={} bus='{}' menu='{}'", itemId, itemIt->second.busName,
        itemIt->second.menuObjectPath
    );
    return {};
  }

  ensureMenuCache(itemId, itemIt->second.busName, itemIt->second.menuObjectPath);
  auto cacheIt = m_menuCache.find(itemId);
  if (cacheIt == m_menuCache.end() || cacheIt->second.proxy == nullptr) {
    return {};
  }

  auto entries = entriesForParent(cacheIt->second.entriesById, cacheIt->second.childrenByParent, 0);

  // If we already have root entries, keep showing them even when a provider
  // emits noisy root invalidations.
  if (!cacheIt->second.rootLoaded && entries.empty()) {
    requestMenuSubtree(itemId, 0);
  }

  if (entries.empty() && !cacheIt->second.loadingParents.contains(0)) {
    requestMenuSubtree(itemId, 0, true);
  }
  return entries;
}

std::vector<TrayMenuEntry> TrayService::menuEntriesForParent(const std::string& itemId, std::int32_t parentId) {
  auto cacheIt = m_menuCache.find(itemId);
  if (cacheIt == m_menuCache.end() || cacheIt->second.proxy == nullptr) {
    // Fall back to opening the root cache path — if a caller asks for a submenu
    // before the root was fetched we have no idea if the parent is valid.
    menuEntries(itemId);
    cacheIt = m_menuCache.find(itemId);
    if (cacheIt == m_menuCache.end() || cacheIt->second.proxy == nullptr) {
      return {};
    }
  }

  auto& cache = cacheIt->second;
  auto entries = entriesForParent(cache.entriesById, cache.childrenByParent, parentId);
  if (!entries.empty()) {
    return entries;
  }

  // Parent's children weren't populated by the recursive root fetch (some apps
  // populate submenus lazily on AboutToShow). Request the subtree and let the
  // tray menu refresh when the async reply arrives.
  if (!cache.loadingParents.contains(parentId)) {
    requestMenuSubtree(itemId, parentId, true);
  }
  return entries;
}

void TrayService::ensureMenuCache(const std::string& itemId, const std::string& busName, const std::string& menuPath) {
  if (busName.empty() || menuPath.empty()) {
    return;
  }
  const auto existing = m_menuCache.find(itemId);
  if (existing != m_menuCache.end() && existing->second.proxy != nullptr) {
    return;
  }

  try {
    auto proxy = sdbus::createProxy(m_bus.connection(), sdbus::ServiceName{busName}, sdbus::ObjectPath{menuPath});

    // LayoutUpdated(rev, parent): server is telling us the subtree rooted at
    // `parent` changed. Invalidate incrementally to avoid feedback loops where
    // providers emit many LayoutUpdated signals while we're already loading.
    proxy->uponSignal("LayoutUpdated")
        .onInterface(kMenuInterface)
        .call([this, itemId](std::uint32_t revision, std::int32_t parent) {
          if (auto it = m_menuCache.find(itemId); it != m_menuCache.end()) {
            auto& cache = it->second;

            if (parent <= 0 && cache.rootLoaded && cache.revision == revision) {
              return;
            }

            if (const auto revIt = cache.lastLayoutUpdatedRevisionByParent.find(parent);
                revIt != cache.lastLayoutUpdatedRevisionByParent.end() && revIt->second == revision) {
              return;
            }
            cache.lastLayoutUpdatedRevisionByParent[parent] = revision;
            cache.revision = revision;

            // While root is loading or not yet established, suppress all
            // layout-updated churn. The in-flight root fetch will converge us.
            if (cache.loadingParents.contains(0) || !cache.rootLoaded) {
              return;
            }

            if (parent <= 0) {
              const bool hadVisibleRootEntries =
                  !entriesForParent(cache.entriesById, cache.childrenByParent, 0).empty();

              // Soft-invalidate root: keep current snapshot visible and let the
              // next normal menu pull refresh it. Avoid force-refresh here,
              // which can cause redraw loops on noisy providers.
              cache.loadedParents.erase(0);
              cache.loadingParents.erase(0);
              cache.nextRetryAt.erase(0);
              cache.failureStreak.erase(0);
              cache.rootLoaded = false;

              if (hadVisibleRootEntries) {
                return;
              }
            } else {
              // Invalidate only the changed subtree parent so we don't discard
              // an otherwise usable root snapshot.
              cache.loadedParents.erase(parent);
              cache.loadingParents.erase(parent);
              cache.nextRetryAt.erase(parent);
              cache.failureStreak.erase(parent);
            }
          }
          emitChanged();
        });

    // ItemsPropertiesUpdated(updated, removed): fine-grained property changes.
    // Patch retained rows in place. This keeps checked/radio/visible state in
    // sync without forcing another GetLayout round-trip for every state change.
    // Signature matches the dbusmenu spec (a(ia{sv}) + a(ias)).
    using PropertiesUpdate = std::vector<sdbus::Struct<std::int32_t, std::map<std::string, sdbus::Variant>>>;
    using PropertiesRemoved = std::vector<sdbus::Struct<std::int32_t, std::vector<std::string>>>;
    proxy->uponSignal("ItemsPropertiesUpdated")
        .onInterface(kMenuInterface)
        .call([this, itemId](const PropertiesUpdate& updated, const PropertiesRemoved& removed) {
          auto it = m_menuCache.find(itemId);
          if (it == m_menuCache.end()) {
            return;
          }

          bool changed = false;
          for (const auto& itemProperties : updated) {
            const auto entryId = std::get<0>(itemProperties);
            if (entryId <= 0) {
              continue;
            }
            auto& entry = it->second.entriesById[entryId];
            if (entry.id == 0) {
              entry.id = entryId;
            }
            const auto before = entry;
            applyMenuEntryProperties(entry, std::get<1>(itemProperties), false);
            changed = changed || before != entry;
          }

          for (const auto& removedProperties : removed) {
            const auto entryId = std::get<0>(removedProperties);
            auto entryIt = it->second.entriesById.find(entryId);
            if (entryIt == it->second.entriesById.end()) {
              continue;
            }
            const auto before = entryIt->second;
            applyMenuEntryProperties(entryIt->second, {}, false, std::get<1>(removedProperties));
            changed = changed || before != entryIt->second;
          }

          if (changed) {
            if (it->second.loadingParents.contains(0) && !it->second.rootLoaded) {
              // During initial root hydration, providers can emit many partial
              // property updates; emitting here causes redraw storms.
              return;
            }
            emitChanged();
          }
        });

    MenuCache cache;
    cache.proxy = std::move(proxy);
    cache.generation = 1;
    m_menuCache[itemId] = std::move(cache);
  } catch (const sdbus::Error& e) {
    kLog.debug("menuCache: failed to create proxy for id={} err={}", itemId, e.what());
  }
}

void TrayService::dropMenuCache(const std::string& itemId) { m_menuCache.erase(itemId); }

void TrayService::sendMenuEvent(const std::string& itemId, std::int32_t entryId, const std::string& eventName) {
  auto it = m_menuCache.find(itemId);
  if (it == m_menuCache.end() || it->second.proxy == nullptr) {
    return;
  }
  const auto timestamp = static_cast<std::uint32_t>(
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count()
  );
  try {
    it->second.proxy->callMethodAsync("Event")
        .onInterface(kMenuInterface)
        .withTimeout(std::chrono::milliseconds(500))
        .withArguments(entryId, eventName, sdbus::Variant{std::int32_t{0}}, timestamp)
        .uponReplyInvoke([itemId, entryId, eventName](std::optional<sdbus::Error> error) {
          if (error.has_value()) {
            kLog.debug(
                "dbusmenu Event failed id={} entryId={} event={} err={}", itemId, entryId, eventName, error->what()
            );
          }
        });
  } catch (const sdbus::Error& e) {
    kLog.debug("dbusmenu Event dispatch failed id={} entryId={} event={} err={}", itemId, entryId, eventName, e.what());
  }
}

void TrayService::notifyMenuOpened(const std::string& itemId, std::int32_t entryId) {
  const auto itemIt = m_items.find(itemId);
  if (itemIt == m_items.end()) {
    return;
  }
  ensureMenuCache(itemId, itemIt->second.busName, itemIt->second.menuObjectPath);
  sendMenuEvent(itemId, entryId, "opened");
  if (entryId != 0) {
    requestMenuSubtree(itemId, entryId, true);
    return;
  }

  const auto it = m_menuCache.find(itemId);
  if (it == m_menuCache.end() || !it->second.proxy) {
    return;
  }

  // Some providers serve GetLayout but never answer AboutToShow. Fetch a missing
  // root immediately and keep the open notification separate from cache reads.
  requestMenuSubtree(itemId, 0);
  try {
    it->second.proxy->callMethodAsync("AboutToShow")
        .onInterface(kMenuInterface)
        .withTimeout(std::chrono::milliseconds(500))
        .withArguments(entryId)
        .uponReplyInvoke([this, itemId,
                          generation = it->second.generation](std::optional<sdbus::Error> error, bool needsUpdate) {
          if (error.has_value()) {
            kLog.debug("root AboutToShow failed id={} err={}", itemId, error->what());
            return;
          }
          const auto current = m_menuCache.find(itemId);
          if (current == m_menuCache.end() || current->second.generation != generation) {
            return;
          }
          auto& cache = current->second;
          // Providers can send LayoutUpdated and return false. Property-only
          // changes are already applied by ItemsPropertiesUpdated.
          if (!needsUpdate && cache.rootLoaded) {
            return;
          }
          if (cache.loadingParents.contains(0)) {
            cache.rootRefreshPending = true;
            return;
          }
          requestMenuSubtree(itemId, 0, true);
        });
  } catch (const sdbus::Error& e) {
    kLog.debug("root AboutToShow async setup failed id={} err={}", itemId, e.what());
  }
}

void TrayService::notifyMenuClosed(const std::string& itemId, std::int32_t entryId) {
  sendMenuEvent(itemId, entryId, "closed");
}

void TrayService::provideActivationToken(const std::string& itemId, std::uint32_t activationSerial) {
  if (activationSerial == 0 || !m_activationTokenProvider || !ensureItemProxy(itemId)) {
    return;
  }
  const std::string token = m_activationTokenProvider(activationSerial);
  if (token.empty()) {
    return;
  }
  const auto it = m_itemProxies.find(itemId);
  if (it == m_itemProxies.end() || it->second == nullptr) {
    return;
  }
  try {
    it->second->callMethodAsync("ProvideXdgActivationToken")
        .onInterface(kItemInterface)
        .withTimeout(std::chrono::milliseconds(1000))
        .withArguments(token)
        .uponReplyInvoke([itemId](std::optional<sdbus::Error> error) {
          if (error.has_value()) {
            kLog.debug("provide activation token failed id={} err={}", itemId, error->what());
          }
        });
  } catch (const sdbus::Error& e) {
    kLog.debug("provide activation token dispatch failed id={} err={}", itemId, e.what());
  }
}

bool TrayService::activateMenuEntry(const std::string& itemId, std::int32_t entryId, std::uint32_t activationSerial) {
  if (const auto it = m_menuCache.find(itemId); it == m_menuCache.end() || it->second.proxy == nullptr) {
    return false;
  }

  // Forward a fresh activation token on org.kde.StatusNotifierItem before
  // dispatching com.canonical.dbusmenu.Event("clicked") on the same D-Bus
  // connection so strict compositors honour focus requests from menu actions.
  provideActivationToken(itemId, activationSerial);

  const auto it = m_menuCache.find(itemId);
  if (it == m_menuCache.end() || it->second.proxy == nullptr) {
    return false;
  }
  const auto timestamp = static_cast<std::uint32_t>(
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count()
  );
  try {
    it->second.proxy->callMethodAsync("Event")
        .onInterface(kMenuInterface)
        .withTimeout(std::chrono::milliseconds(1000))
        .withArguments(entryId, std::string("clicked"), sdbus::Variant{std::int32_t{0}}, timestamp)
        .uponReplyInvoke([itemId, entryId](std::optional<sdbus::Error> error) {
          if (error.has_value()) {
            kLog.debug("dbusmenu clicked failed id={} entryId={} err={}", itemId, entryId, error->what());
          }
        });
    // Async call: true means dispatch succeeded locally, not remote activation completion.
    return true;
  } catch (const sdbus::Error& e) {
    kLog.debug("dbusmenu clicked dispatch failed id={} entryId={} err={}", itemId, entryId, e.what());
    return false;
  }
}

std::vector<std::string> TrayService::registeredItems() const {
  std::vector<std::string> items;
  items.reserve(m_items.size());
  for (const auto& [id, _] : m_items) {
    items.push_back(id);
  }
  std::ranges::sort(items);
  return items;
}

bool TrayService::activateItem(
    const std::string& itemId, std::int32_t x, std::int32_t y, std::uint32_t activationSerial,
    ActivateReplyCallback onReply
) {
  if (!ensureItemProxy(itemId)) {
    return false;
  }
  if (!m_itemProxies.contains(itemId)) {
    return false;
  }

  // Minting the activation token round-trips the Wayland display, which must not
  // happen inside the pointer-frame dispatch that called us. Defer the whole
  // activation so the token can be bound to the click serial safely.
  DeferredCall::callLater([this, itemId, x, y, activationSerial, onReply = std::move(onReply)] mutable {
    provideActivationToken(itemId, activationSerial);

    const auto it = m_itemProxies.find(itemId);
    if (it == m_itemProxies.end() || it->second == nullptr) {
      return;
    }

    try {
      it->second->callMethodAsync("Activate")
          .onInterface(kItemInterface)
          .withTimeout(std::chrono::milliseconds(1000))
          .withArguments(x, y)
          .uponReplyInvoke([this, itemId, onReply = std::move(onReply)](std::optional<sdbus::Error> error) {
            const bool unknownMethod =
                error.has_value() && error->getName() == sdbus::Error::Name{"org.freedesktop.DBus.Error.UnknownMethod"};
            if (unknownMethod && activateWarpWindow(itemId, onReply)) {
              return;
            }
            if (error.has_value()) {
              kLog.debug("activate failed id={} err={}", itemId, error->what());
            }
            if (onReply) {
              onReply(unknownMethod);
            }
          });
    } catch (const sdbus::Error& e) {
      kLog.debug("activate dispatch failed id={} err={}", itemId, e.what());
    }
  });

  return true;
}

bool TrayService::activateWarpWindow(const std::string& itemId, const ActivateReplyCallback& onReply) {
  const auto item = m_items.find(itemId);
  if (item == m_items.end() || item->second.processName != "warp-taskbar") {
    return false;
  }

  // WARP exports its window action on the GTK application object.
  try {
    if (m_warpApplicationProxy == nullptr) {
      m_warpApplicationProxy = sdbus::createProxy(m_bus.connection(), kWarpBusName, kWarpAppPath);
    }
    m_warpApplicationProxy->callMethodAsync("Activate")
        .onInterface("org.freedesktop.Application")
        .withTimeout(std::chrono::milliseconds(1000))
        .withArguments(std::map<std::string, sdbus::Variant>{})
        .uponReplyInvoke([itemId, onReply](std::optional<sdbus::Error> error) {
          if (error.has_value()) {
            kLog.debug("WARP application activation failed id={} err={}", itemId, error->what());
          }
          if (onReply) {
            onReply(error.has_value());
          }
        });
    return true;
  } catch (const sdbus::Error& e) {
    kLog.debug("WARP application activation dispatch failed id={} err={}", itemId, e.what());
    return false;
  }
}

bool TrayService::openContextMenu(const std::string& itemId, std::int32_t x, std::int32_t y) {
  if (!ensureItemProxy(itemId)) {
    return false;
  }
  const auto it = m_itemProxies.find(itemId);
  if (it == m_itemProxies.end()) {
    return false;
  }

  try {
    it->second->callMethodAsync("ContextMenu")
        .onInterface(kItemInterface)
        .withTimeout(std::chrono::milliseconds(1000))
        .withArguments(x, y)
        .uponReplyInvoke([itemId](std::optional<sdbus::Error> error) {
          if (error.has_value()) {
            kLog.debug("context menu failed id={} err={}", itemId, error->what());
          }
        });
    return true;
  } catch (const sdbus::Error& e) {
    kLog.debug("context menu dispatch failed id={} err={}", itemId, e.what());
    return false;
  }
}

void TrayService::onRegisterStatusNotifierItem(const std::string& serviceOrPath, const std::string& senderBusName) {
  const auto t0 = std::chrono::steady_clock::now();
  if (serviceOrPath.empty()) {
    kLog.debug("register item ignored: empty service/path");
    return;
  }

  std::string busName;
  std::string objectPath;
  bool busOnlyRegistration = false;

  if (starts_with_slash(serviceOrPath)) {
    // Path-only registration: use the sender's unique bus name directly instead of
    // deferring to lazy probing. The sender is the process that registered the item,
    // so its unique name (:1.xxx) is always correct.
    objectPath = serviceOrPath;
    busName = looks_like_dbus_name(senderBusName) ? senderBusName : "__path_only__";
  } else {
    busName = serviceOrPath;
    objectPath = kDefaultItemPath;
    if (const auto slash = serviceOrPath.find('/'); slash != std::string::npos && slash > 0) {
      busName = serviceOrPath.substr(0, slash);
      objectPath = serviceOrPath.substr(slash);
    } else {
      busOnlyRegistration = true;
    }
  }

  if (busName.empty() || objectPath.empty()) {
    kLog.debug("register item ignored: invalid id ({})", serviceOrPath);
    return;
  }

  if (busOnlyRegistration) {
    // The item probe checks reachability and retries until the item is ready.
    // A separate short owner check can expire while a startup frame is rendering.
    scheduleBusOnlyRegistrationProbe(busName, kBusOnlyRegistrationProbeAttempts);
    return;
  }

  // Metadata refresh is async; NameOwnerChanged removes items whose owner exits.
  registerOrRefreshItem(busName, objectPath);
  const auto elapsedMs =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
  kLog.debug(
      "tray register service/path='{}' sender='{}' -> bus='{}' objectPath='{}' elapsed={}ms", serviceOrPath,
      senderBusName, busName, objectPath, elapsedMs
  );
}

void TrayService::onRegisterStatusNotifierHost(const std::string& host) {
  if (m_watcherRole != WatcherRole::Owner || m_hostRegistered) {
    return;
  }
  m_hostRegistered = true;

  kLog.debug("host registered: {}", host);
  if (m_watcherObject != nullptr) {
    m_watcherObject->emitSignal("StatusNotifierHostRegistered").onInterface(kWatcherInterface);
    m_watcherObject->emitPropertiesChangedSignal(
        kWatcherInterface, std::vector<sdbus::PropertyName>{sdbus::PropertyName{"IsStatusNotifierHostRegistered"}}
    );
  }
  emitChanged();
  DeferredCall::callLater([this] { discoverExistingItems(); });
}

void TrayService::discoverExistingItems() {
  try {
    m_dbusProxy->callMethodAsync("ListNames")
        .onInterface(kDbusInterface)
        .withTimeout(kItemPropertyTimeout)
        .uponReplyInvoke([this](std::optional<sdbus::Error> error, const std::vector<std::string>& names) {
          if (error.has_value()) {
            kLog.debug("tray discover failed: {}", error->what());
            return;
          }

          for (const auto& name : names) {
            if (isStatusNotifierItemBusName(name)) {
              tryRegisterItemForBusName(name);
            }
          }
        });
  } catch (const sdbus::Error& e) {
    kLog.debug("tray discover dispatch failed: {}", e.what());
  }
}

void TrayService::tryRegisterItemForBusName(const std::string& busName, std::function<void(bool)> callback) {
  const auto t0 = std::chrono::steady_clock::now();
  if (!looks_like_dbus_name(busName)) {
    if (callback) {
      callback(false);
    }
    return;
  }

  const std::array<std::string_view, 2> candidatePaths = {kDefaultItemPath, kAyatanaItemPath};
  auto pending = std::make_shared<std::size_t>(candidatePaths.size());
  auto registeredAny = std::make_shared<bool>(false);

  auto finish = std::make_shared<std::function<void()>>();
  *finish = [this, busName, t0, pending, registeredAny, callback = std::move(callback)] mutable {
    if (*pending != 0) {
      return;
    }

    if (*registeredAny) {
      emitChanged();
    } else {
      const auto elapsedMs =
          std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
      kLog.debug("tray probe exhausted bus='{}' elapsed={}ms", busName, elapsedMs);
    }

    if (callback) {
      callback(*registeredAny);
    }
  };

  // Note: This lambda captures 'this' without a lifetime guard. TrayService is application-lifetime,
  // so this is safe in practice, but if that ever changes, a guard is needed to avoid use-after-free.
  for (const auto candidatePath : candidatePaths) {
    const auto candidatePathString = std::string(candidatePath);
    try {
      auto probe = std::shared_ptr<sdbus::IProxy>(
          sdbus::createProxy(m_bus.connection(), sdbus::ServiceName{busName}, sdbus::ObjectPath{candidatePathString})
      );
      probe->callMethodAsync("GetAll")
          .onInterface("org.freedesktop.DBus.Properties")
          .withTimeout(kItemPropertyTimeout)
          .withArguments(kItemInterface)
          .uponReplyInvoke([this, busName, candidatePathString, pending, registeredAny, finish, probe](
                               std::optional<sdbus::Error> error,
                               const std::map<std::string, sdbus::Variant>& properties
                           ) {
            if (error.has_value()) {
              kLog.debug("tray probe failed bus='{}' path='{}' err={}", busName, candidatePathString, error->what());
            } else if (properties.empty()) {
              kLog.debug("tray probe ignored bus='{}' path='{}': no item properties", busName, candidatePathString);
            } else {
              registerOrRefreshItem(busName, candidatePathString);
              *registeredAny = true;
            }
            if (*pending > 0) {
              --(*pending);
            }
            (*finish)();
          });
    } catch (const sdbus::Error& e) {
      kLog.debug("tray probe dispatch failed bus='{}' path='{}' err={}", busName, candidatePathString, e.what());
      if (*pending > 0) {
        --(*pending);
      }
      (*finish)();
    }
  }
}

void TrayService::scheduleBusOnlyRegistrationProbe(const std::string& busName, int retriesRemaining) {
  if (retriesRemaining <= 0 || busName.empty()) {
    return;
  }
  // First attempt is immediate; later attempts back off so a slow SNI can answer.
  const int attemptIndex = kBusOnlyRegistrationProbeAttempts - retriesRemaining;
  const auto delay = kBusOnlyRegistrationProbeBackoff * std::max(0, attemptIndex);
  TimerManager::instance().start(0, delay, [this, busName, retriesRemaining] {
    tryRegisterItemForBusName(busName, [this, busName, retriesRemaining](bool registered) {
      if (!registered) {
        scheduleBusOnlyRegistrationProbe(busName, retriesRemaining - 1);
      }
    });
  });
}

void TrayService::scheduleMetadataRefreshRetry(const std::string& itemId, int retriesRemaining) {
  if (retriesRemaining <= 0 || itemId.empty()) {
    return;
  }

  // Let the in-flight GetAll finish (or time out) before judging readiness.
  const auto delay = kItemPropertyTimeout + std::chrono::milliseconds(100);
  TimerManager::instance().start(0, delay, [this, itemId, retriesRemaining] {
    auto it = m_items.find(itemId);
    if (it == m_items.end()) {
      return;
    }
    if (isMetadataReady(it->second)) {
      return;
    }
    refreshItemMetadata(itemId);
    scheduleMetadataRefreshRetry(itemId, retriesRemaining - 1);
  });
}

bool TrayService::isMetadataReady(const TrayItemInfo& item) const {
  if (!item.iconName.empty() || !item.attentionIconName.empty() || !item.overlayIconName.empty()) {
    return true;
  }
  if (!item.iconArgb32.empty() || !item.attentionArgb32.empty() || !item.overlayArgb32.empty()) {
    return true;
  }
  if (!item.itemName.empty()
      || !item.title.empty()
      || !item.statusNotifierTitle.empty()
      || !item.statusNotifierDescription.empty()) {
    return true;
  }
  return false;
}

void TrayService::requestProcessNameForItem(const std::string& itemId, const std::string& busName) {
  if (itemId.empty() || busName.empty() || m_dbusProxy == nullptr || !looks_like_dbus_name(busName)) {
    return;
  }

  try {
    m_dbusProxy->callMethodAsync("GetConnectionUnixProcessID")
        .onInterface(kDbusInterface)
        .withTimeout(std::chrono::milliseconds(200))
        .withArguments(busName)
        .uponReplyInvoke([this, itemId, busName](
                             std::optional<sdbus::Error> error, // NOLINT(performance-unnecessary-value-param)
                             std::uint32_t pid
                         ) {
          if (error.has_value()) {
            return;
          }

          auto itemIt = m_items.find(itemId);
          if (itemIt == m_items.end() || itemIt->second.busName != busName) {
            return;
          }

          const auto processName = processNameForPid(pid);
          if (!processName.empty() && processName != itemIt->second.processName) {
            itemIt->second.processName = processName;
            emitChanged();
          }
        });
  } catch (const sdbus::Error& e) {
    kLog.debug("process-name dispatch failed item={} bus={} err={}", itemId, busName, e.what());
  }
}

std::uint32_t TrayService::connectionPidForBusName(const std::string& busName) const {
  if (busName.empty() || m_dbusProxy == nullptr || !looks_like_dbus_name(busName)) {
    return 0;
  }

  try {
    std::uint32_t pid = 0;
    m_dbusProxy->callMethod("GetConnectionUnixProcessID")
        .onInterface(kDbusInterface)
        .withTimeout(std::chrono::milliseconds(200))
        .withArguments(busName)
        .storeResultsTo(pid);
    return pid;
  } catch (const sdbus::Error& e) {
    kLog.debug("pid lookup failed bus={} err={}", busName, e.what());
    return 0;
  }
}

std::string TrayService::busNameFromItemId(const std::string& itemId) {
  if (itemId.empty()) {
    return {};
  }

  if (starts_with_slash(itemId)) {
    return {};
  }

  const auto slash = itemId.find('/');
  if (slash == std::string::npos) {
    return itemId;
  }
  if (slash == 0) {
    return {};
  }
  return itemId.substr(0, slash);
}

std::string TrayService::canonicalItemId(const std::string& busName, const std::string& objectPath) {
  return busName + objectPath;
}

void TrayService::registerOrRefreshItem(const std::string& busName, const std::string& objectPath) {
  const std::string itemId = canonicalItemId(busName, objectPath);
  if (itemId.empty()) {
    return;
  }

  if (!m_items.contains(itemId)) {
    const auto pid = connectionPidForBusName(busName);
    if (pid != 0) {
      for (const auto& [existingId, existingItem] : m_items) {
        if (existingItem.objectPath == objectPath && connectionPidForBusName(existingItem.busName) == pid) {
          kLog.debug(
              "tray item duplicate ignored id={} existing={} bus='{}' path='{}'", itemId, existingId, busName,
              objectPath
          );
          return;
        }
      }
    }

    kLog.debug("tray item registered id={} bus='{}' path='{}'", itemId, busName, objectPath);
    m_items.emplace(
        itemId,
        TrayItemInfo{
            .id = itemId,
            .busName = busName,
            .objectPath = objectPath,
            .iconName = {},
            .iconThemePath = {},
            .overlayIconName = {},
            .attentionIconName = {},
            .menuObjectPath = {},
            .itemName = {},
            .processName = {},
            .title = {},
            .statusNotifierTitle = {},
            .statusNotifierDescription = {},
            .status = {},
            .iconArgb32 = {},
            .iconWidth = 0,
            .iconHeight = 0,
            .overlayArgb32 = {},
            .overlayWidth = 0,
            .overlayHeight = 0,
            .attentionArgb32 = {},
            .attentionWidth = 0,
            .attentionHeight = 0,
            .needsAttention = false,
        }
    );

    if (looks_like_dbus_name(busName)) {
      auto [proxyIt, _] = m_itemProxies.emplace(
          itemId, sdbus::createProxy(m_bus.connection(), sdbus::ServiceName{busName}, sdbus::ObjectPath{objectPath})
      );
      attachItemProxySignals(itemId, *proxyIt->second);
    }

    notifyWatcherItemRegistered(itemId);
    emitChanged();
  }

  if (looks_like_dbus_name(busName)) {
    requestProcessNameForItem(itemId, busName);
    DeferredCall::callLater([this, itemId] { refreshItemMetadata(itemId); });
    scheduleMetadataRefreshRetry(itemId, 4);
  }
}

void TrayService::attachItemProxySignals(const std::string& itemId, sdbus::IProxy& proxy) {
  if (const auto itemIt = m_items.find(itemId); itemIt != m_items.end()) {
    resolveItemOwner(itemId, itemIt->second.busName);
  }

  auto refreshFromOwner = [this, itemId, &proxy] {
    if (isSignalFromItemOwner(itemId, proxy)) {
      refreshItemMetadata(itemId);
    }
  };
  proxy.uponSignal("NewIcon").onInterface(kItemInterface).call(refreshFromOwner);
  proxy.uponSignal("NewAttentionIcon").onInterface(kItemInterface).call(refreshFromOwner);
  proxy.uponSignal("NewOverlayIcon").onInterface(kItemInterface).call(refreshFromOwner);
  proxy.uponSignal("NewToolTip").onInterface(kItemInterface).call(refreshFromOwner);
  proxy.uponSignal("NewStatus").onInterface(kItemInterface).call([refreshFromOwner](const std::string& /*status*/) {
    refreshFromOwner();
  });
  proxy.uponSignal("NewTitle").onInterface(kItemInterface).call([refreshFromOwner](const std::string& /*title*/) {
    refreshFromOwner();
  });
  proxy.uponSignal("PropertiesChanged")
      .onInterface("org.freedesktop.DBus.Properties")
      .call([refreshFromOwner](
                const std::string& iface, const std::map<std::string, sdbus::Variant>& /*changed*/,
                const std::vector<std::string>& /*invalidated*/
            ) {
        if (iface == kItemInterface) {
          refreshFromOwner();
        }
      });
}

void TrayService::resolveItemOwner(const std::string& itemId, const std::string& busName) {
  m_itemOwners.erase(itemId);
  if (busName.starts_with(':')) {
    m_itemOwners[itemId] = busName;
    return;
  }
  if (m_dbusProxy == nullptr) {
    return;
  }

  try {
    m_dbusProxy->callMethodAsync("GetNameOwner")
        .onInterface(kDbusInterface)
        .withTimeout(kItemPropertyTimeout)
        .withArguments(busName)
        .uponReplyInvoke([this, itemId, busName](std::optional<sdbus::Error> error, const std::string& owner) {
          if (error.has_value()) {
            kLog.debug("tray item owner lookup failed id={} err={}", itemId, error->what());
            return;
          }
          const auto itemIt = m_items.find(itemId);
          if (itemIt == m_items.end() || itemIt->second.busName != busName) {
            return;
          }
          m_itemOwners[itemId] = owner;
        });
  } catch (const sdbus::Error& e) {
    kLog.debug("tray item owner lookup dispatch failed id={} err={}", itemId, e.what());
  }
}

bool TrayService::isSignalFromItemOwner(const std::string& itemId, sdbus::IProxy& proxy) const {
  const auto ownerIt = m_itemOwners.find(itemId);
  if (ownerIt == m_itemOwners.end()) {
    // Owner unknown (lookup pending or failed): accept the signal; an extra refresh is harmless.
    return true;
  }
  const char* sender = proxy.getCurrentlyProcessedMessage().getSender();
  return sender != nullptr && ownerIt->second == sender;
}

void TrayService::resolvePathOnlyItemProxy(const std::string& itemId) {
  auto itemIt = m_items.find(itemId);
  if (itemIt == m_items.end()) {
    m_pathOnlyResolutionsInFlight.erase(itemId);
    return;
  }
  if (itemIt->second.busName != "__path_only__") {
    m_pathOnlyResolutionsInFlight.erase(itemId);
    return;
  }

  const auto objectPath = itemIt->second.objectPath;
  const auto hints = path_name_hints(objectPath);

  try {
    m_dbusProxy->callMethodAsync("ListNames")
        .onInterface(kDbusInterface)
        .withTimeout(std::chrono::milliseconds(200))
        .uponReplyInvoke([this, itemId, objectPath,
                          hints](std::optional<sdbus::Error> error, const std::vector<std::string>& names) {
          if (error.has_value()) {
            kLog.debug("lazy path-only resolve failed to list dbus names path={} err={}", objectPath, error->what());
            m_pathOnlyResolutionsInFlight.erase(itemId);
            return;
          }

          constexpr std::size_t kMaxProbeAttempts = 16;
          constexpr auto kProbeTimeout = std::chrono::milliseconds(80);

          auto candidates = std::make_shared<std::vector<std::string>>();
          candidates->reserve(std::min<std::size_t>(names.size(), kMaxProbeAttempts));

          auto appendCandidate = [candidates](const std::string& candidate) {
            if (!std::ranges::contains(*candidates, candidate)) {
              candidates->push_back(candidate);
            }
          };

          for (const auto& hint : hints) {
            if (candidates->size() >= kMaxProbeAttempts) {
              break;
            }
            for (const auto& candidate : names) {
              if (candidates->size() >= kMaxProbeAttempts) {
                break;
              }
              if (StringUtils::toLower(candidate).contains(hint)) {
                appendCandidate(candidate);
              }
            }
          }

          for (const auto& candidate : names) {
            if (candidates->size() >= kMaxProbeAttempts) {
              break;
            }
            if (!candidate.empty() && candidate[0] == ':') {
              appendCandidate(candidate);
            }
          }

          auto index = std::make_shared<std::size_t>(0);
          auto probeNext = std::make_shared<std::function<void()>>();
          *probeNext = [this, itemId, objectPath, candidates, index, probeNext, kProbeTimeout] {
            if (*index >= candidates->size()) {
              kLog.debug(
                  "could not resolve bus name for path-only tray item path={} probes={}", objectPath, candidates->size()
              );
              m_pathOnlyResolutionsInFlight.erase(itemId);
              *probeNext = nullptr; // break self-cycle
              return;
            }

            const auto candidate = (*candidates)[(*index)++];
            if (!looks_like_dbus_name(candidate)) {
              invokeSharedCallback(probeNext);
              return;
            }

            // Note: This lambda captures 'this' without a lifetime guard. TrayService is application-lifetime,
            // so this is safe in practice, but if that ever changes, a guard is needed to avoid use-after-free.
            try {
              auto probe = std::shared_ptr<sdbus::IProxy>(
                  sdbus::createProxy(m_bus.connection(), sdbus::ServiceName{candidate}, sdbus::ObjectPath{objectPath})
              );
              probe->callMethodAsync("GetAll")
                  .onInterface("org.freedesktop.DBus.Properties")
                  .withTimeout(kProbeTimeout)
                  .withArguments(kItemInterface)
                  .uponReplyInvoke(
                      [this, itemId, candidate, objectPath, probeNext, probe](
                          std::optional<sdbus::Error> probeError, // NOLINT(performance-unnecessary-value-param)

                          const std::map<std::string, sdbus::Variant>&
                      ) {
                        if (probeError.has_value()) {
                          invokeSharedCallback(probeNext);
                          return;
                        }

                        auto resolvedItemIt = m_items.find(itemId);
                        if (resolvedItemIt == m_items.end()) {
                          m_pathOnlyResolutionsInFlight.erase(itemId);
                          *probeNext = nullptr;
                          return;
                        }

                        resolvedItemIt->second.busName = candidate;
                        auto [proxyIt, inserted] = m_itemProxies.emplace(
                            itemId,
                            sdbus::createProxy(
                                m_bus.connection(), sdbus::ServiceName{candidate}, sdbus::ObjectPath{objectPath}
                            )
                        );
                        if (!inserted) {
                          proxyIt->second = sdbus::createProxy(
                              m_bus.connection(), sdbus::ServiceName{candidate}, sdbus::ObjectPath{objectPath}
                          );
                        }

                        attachItemProxySignals(itemId, *proxyIt->second);
                        m_pathOnlyResolutionsInFlight.erase(itemId);
                        refreshItemMetadata(itemId);
                        emitChanged();
                        *probeNext = nullptr; // break self-cycle on success
                      }
                  );
            } catch (const sdbus::Error&) {
              invokeSharedCallback(probeNext);
            }
          };

          if (candidates->empty()) {
            m_pathOnlyResolutionsInFlight.erase(itemId);
            *probeNext = nullptr; // break self-cycle
            return;
          }
          invokeSharedCallback(probeNext);
        });
  } catch (const sdbus::Error& e) {
    kLog.debug("lazy path-only resolve dispatch failed path={} err={}", objectPath, e.what());
    m_pathOnlyResolutionsInFlight.erase(itemId);
  }
}

bool TrayService::ensureItemProxy(const std::string& itemId) {
  const auto itemIt = m_items.find(itemId);
  if (itemIt == m_items.end()) {
    return false;
  }

  if (itemIt->second.busName != "__path_only__") {
    return m_itemProxies.contains(itemId);
  }

  if (!m_pathOnlyResolutionsInFlight.contains(itemId)) {
    m_pathOnlyResolutionsInFlight.insert(itemId);
    resolvePathOnlyItemProxy(itemId);
  }
  return false;
}

void TrayService::refreshItemMetadata(const std::string& itemId) {
  const auto itemIt = m_items.find(itemId);
  const auto proxyIt = m_itemProxies.find(itemId);
  if (itemIt == m_items.end() || proxyIt == m_itemProxies.end()) {
    return;
  }

  try {
    proxyIt->second->callMethodAsync("GetAll")
        .onInterface("org.freedesktop.DBus.Properties")
        .withTimeout(kItemPropertyTimeout)
        .withArguments(kItemInterface)
        .uponReplyInvoke(
            [this, itemId](std::optional<sdbus::Error> error, const std::map<std::string, sdbus::Variant>& properties) {
              auto currentItemIt = m_items.find(itemId);
              if (currentItemIt == m_items.end()) {
                return;
              }

              if (error.has_value()) {
                kLog.debug("metadata GetAll failed id={} err={}", itemId, error->what());
                ensureMenuCache(itemId, currentItemIt->second.busName, currentItemIt->second.menuObjectPath);
                emitChanged();
                return;
              }

              const auto& cur = currentItemIt->second;
              auto next = cur;
              // Use current values as fallback so transient DBus failures don't wipe data.
              next.iconName = get_item_property_string_from(properties, "IconName", cur.iconName);
              next.iconThemePath = get_item_property_string_from(properties, "IconThemePath", cur.iconThemePath);
              next.overlayIconName = get_item_property_string_from(properties, "OverlayIconName", cur.overlayIconName);
              next.attentionIconName =
                  get_item_property_string_from(properties, "AttentionIconName", cur.attentionIconName);
              next.menuObjectPath = get_item_property_string_from(properties, "Menu", cur.menuObjectPath);
              next.itemName = get_item_property_string_from(properties, "Id", cur.itemName);
              next.title = get_item_property_string_from(properties, "Title", cur.title);
              auto [statusNotifierTitle, statusNotifierDescription] =
                  get_status_notifier_text_from(properties, cur.statusNotifierTitle, cur.statusNotifierDescription);
              next.statusNotifierTitle = std::move(statusNotifierTitle);
              next.statusNotifierDescription = std::move(statusNotifierDescription);
              next.status = get_item_property_string_from(properties, "Status", cur.status);
              next.needsAttention = (StringUtils::toLower(next.status) == "needsattention");

              if (next.itemName == "chrome_status_icon_1" && !next.statusNotifierTitle.empty()) {
                next.itemName = next.itemName + "::" + next.statusNotifierTitle;
              }

              const auto iconPixmaps = get_icon_pixmaps_from(properties, "IconPixmap", {});
              pickBestPixmap(iconPixmaps, next.iconArgb32, next.iconWidth, next.iconHeight);

              const auto overlayPixmaps = get_icon_pixmaps_from(properties, "OverlayIconPixmap", {});
              pickBestPixmap(overlayPixmaps, next.overlayArgb32, next.overlayWidth, next.overlayHeight);

              const auto attentionPixmaps = get_icon_pixmaps_from(properties, "AttentionIconPixmap", {});
              pickBestPixmap(attentionPixmaps, next.attentionArgb32, next.attentionWidth, next.attentionHeight);

              if (next == currentItemIt->second) {
                // Menu path unchanged — make sure the cache/subscription exists (may not have
                // been set up yet if the Menu property was empty on first registration).
                ensureMenuCache(itemId, next.busName, next.menuObjectPath);
                return;
              }

              // If the menu path changed, drop the cache so it gets recreated against the new endpoint.
              if (next.menuObjectPath != currentItemIt->second.menuObjectPath) {
                dropMenuCache(itemId);
              }

              currentItemIt->second = std::move(next);
              ensureMenuCache(itemId, currentItemIt->second.busName, currentItemIt->second.menuObjectPath);
              emitChanged();
            }
        );
  } catch (const sdbus::Error& e) {
    kLog.debug("metadata GetAll dispatch failed id={} err={}", itemId, e.what());
  }
}

void TrayService::removeItemsForBusName(const std::string& busName) {
  std::vector<std::string> removedIds;
  for (const auto& [id, item] : m_items) {
    if (item.busName == busName || busNameFromItemId(id) == busName) {
      removedIds.push_back(id);
    }
  }

  if (removedIds.empty()) {
    return;
  }

  for (const auto& itemId : removedIds) {
    m_items.erase(itemId);
    m_itemProxies.erase(itemId);
    m_itemOwners.erase(itemId);
    m_menuCache.erase(itemId);
    kLog.debug("item unregistered: {}", itemId);
    notifyWatcherItemUnregistered(itemId);
  }
  emitChanged();
}

void TrayService::emitChanged() {
  if (m_changeCallback) {
    m_changeCallback();
  }
}
