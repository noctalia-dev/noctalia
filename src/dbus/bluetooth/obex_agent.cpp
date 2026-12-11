#include "dbus/bluetooth/obex_agent.h"

#include "core/log.h"
#include "dbus/session_bus.h"
#include "notification/notification_manager.h"
#include "util/file_utils.h"

#include <chrono>
#include <filesystem>
#include <map>
#include <optional>
#include <sdbus-c++/IConnection.h>
#include <sdbus-c++/IObject.h>
#include <sdbus-c++/IProxy.h>
#include <sdbus-c++/MethodResult.h>
#include <sdbus-c++/Types.h>
#include <sdbus-c++/VTableItems.h>
#include <utility>

namespace {

  constexpr Logger kLog("obex");

  const sdbus::ServiceName kObexBusName{"org.bluez.obex"};
  const sdbus::ObjectPath kObexRoot{"/org/bluez/obex"};
  const sdbus::ObjectPath kAgentObjectPath{"/org/noctalia/ObexAgent"};
  constexpr auto kAgentInterface = "org.bluez.obex.Agent1";
  constexpr auto kAgentManagerInterface = "org.bluez.obex.AgentManager1";
  constexpr auto kTransferInterface = "org.bluez.obex.Transfer1";
  constexpr auto kSessionInterface = "org.bluez.obex.Session1";
  constexpr auto kObjectManagerInterface = "org.freedesktop.DBus.ObjectManager";
  constexpr auto kPropertiesInterface = "org.freedesktop.DBus.Properties";

  const sdbus::Error::Name kErrRejected{"org.bluez.obex.Error.Rejected"};
  const sdbus::Error::Name kErrCanceled{"org.bluez.obex.Error.Canceled"};

} // namespace

struct ObexAgent::Impl {
  SessionBus& bus;
  NotificationManager& notificationManager;
  std::string rootPath;
  ObexAgent::Config config;

  std::unique_ptr<sdbus::IObject> object;
  std::unique_ptr<sdbus::IProxy> rootProxy;

  struct TransferInfo {
    std::string name;
    std::uint64_t size = 0;
    std::uint64_t transferred = 0;
    std::string status;
    std::string sourcePath;              // Filename property: full path in obexd's cache once active
    uint32_t notificationId = 0;         // authorization notification
    uint32_t progressNotificationId = 0; // receiving-progress notification after accept
    int lastShownPercent = -1;
    bool authorized = false;
    bool autoAccepted = false; // accepted via the follow-up window, no progress UI
    std::string deviceAddress; // Session1.Destination of the sending device
  };
  std::map<sdbus::ObjectPath, TransferInfo> transfers;
  std::map<sdbus::ObjectPath, std::unique_ptr<sdbus::IProxy>> transferProxies;

  // A follow-up transfer from the same device within this window after a
  // successful one is accepted without prompting.
  static constexpr std::chrono::seconds kAutoAcceptWindow{2};
  std::map<std::string, std::chrono::steady_clock::time_point> lastTransferByDevice;

  bool shouldAutoAccept(const std::string& deviceAddress) const {
    if (deviceAddress.empty()) {
      return false;
    }
    auto it = lastTransferByDevice.find(deviceAddress);
    if (it == lastTransferByDevice.end()) {
      return false;
    }
    return std::chrono::steady_clock::now() - it->second < kAutoAcceptWindow;
  }

  // Pending AuthorizePush reply held until user accepts/rejects via notification action.
  std::optional<sdbus::Result<std::string>> pendingAuthorize;
  std::optional<sdbus::ObjectPath> pendingTransfer;

  int notificationEventToken = -1;
  std::vector<std::pair<int, std::function<void()>>> changeCallbacks;
  int nextChangeToken = 0;

  void emitChange() {
    // Copy: a callback may add/remove registrations or start UI work.
    const auto callbacks = changeCallbacks;
    for (const auto& [token, callback] : callbacks) {
      (void)token;
      callback();
    }
  }

  explicit Impl(SessionBus& b, NotificationManager& nm, std::string rp, const ObexAgent::Config& cfg)
      : bus(b), notificationManager(nm), rootPath(FileUtils::expandUserPath(FileUtils::expandEnvVars(rp)).string()),
        config(cfg) {
    // Closing the authorization prompt without choosing counts as a rejection,
    // so the pending reply never waits for obexd's authorization timeout.
    notificationEventToken =
        notificationManager.addEventCallback([this](const Notification& notification, NotificationEvent event) {
          if (event == NotificationEvent::Closed) {
            onNotificationClosed(notification.id);
          }
        });
  }

  ~Impl() {
    if (notificationEventToken >= 0) {
      notificationManager.removeEventCallback(notificationEventToken);
    }
  }

  void onNotificationClosed(uint32_t id) {
    // Authorization prompt dismissed without a choice: reject the push now.
    if (pendingAuthorize && pendingTransfer) {
      if (auto it = transfers.find(*pendingTransfer); it != transfers.end() && it->second.notificationId == id) {
        kLog.info("obex authorization notification {} dismissed; rejecting {}", id, std::string(*pendingTransfer));
        pendingAuthorize->returnError(sdbus::Error{kErrRejected, "user dismissed incoming file transfer prompt"});
        pendingAuthorize.reset();
        pendingTransfer.reset();
        return;
      }
    }
    // Progress toast dismissed: stop updating a dead notification, but keep
    // tracking the transfer so completion/failure still surface.
    for (auto& [path, info] : transfers) {
      if (info.progressNotificationId == id) {
        kLog.info("obex progress notification {} dismissed for {}; tracking continues", id, std::string(path));
        info.progressNotificationId = 0;
        info.lastShownPercent = -1;
        break;
      }
    }
  }

  bool hasPending() const noexcept { return pendingAuthorize.has_value(); }

  void clearPending() { pendingAuthorize.reset(); }

  void cancelPending() {
    if (pendingAuthorize) {
      pendingAuthorize->returnError(sdbus::Error{kErrCanceled, "transfer canceled"});
    }
    clearPending();
    pendingTransfer.reset();
  }

  void rejectIfBusy(auto& result, const char* what) {
    kLog.debug("{} while another authorization pending -> rejected", what);
    result.returnError(sdbus::Error{kErrRejected, "another obex transfer authorization is already pending"});
  }

  static std::string formatSize(std::uint64_t size) {
    if (size >= 1024ULL * 1024ULL * 1024ULL) {
      return std::to_string(size / (1024ULL * 1024ULL * 1024ULL)) + " GiB";
    }
    if (size >= 1024ULL * 1024ULL) {
      return std::to_string(size / (1024ULL * 1024ULL)) + " MiB";
    }
    if (size >= 1024ULL) {
      return std::to_string(size / 1024ULL) + " KiB";
    }
    return std::to_string(size) + " B";
  }

  uint32_t
  showAuthorizationNotification(const sdbus::ObjectPath& transferPath, const std::string& name, std::uint64_t size) {
    std::string body = name.empty() ? "Incoming file" : (name + " (" + formatSize(size) + ")");

    // Auto-accept if configured
    if (config.autoAccept) {
      kLog.info("auto-accepting obex transfer {} (autoAccept=true)", std::string(transferPath));
      return 0;
    }

    // Internal notification: rendered by Noctalia itself, independent of who owns
    // org.freedesktop.Notifications (same path as screenshot/calendar notifications).
    uint32_t notificationId = notificationManager.addOrReplace(
        NotificationRequest{
            .appName = "Noctalia",
            .summary = "Incoming Bluetooth file transfer",
            .body = body,
            .urgency = Urgency::Critical,
            .timeout = 0,
            .origin = NotificationOrigin::Internal,
            .dndPolicy = NotificationDndPolicy::Bypass,
            .actions = {"accept", "Accept", "reject", "Reject"},
            .actionHandler = [this, transferPath](const std::string& actionKey, const std::string&) {
              handleTransferAction(transferPath, actionKey);
            },
        }
    );
    kLog.info("shown obex authorization notification id={} for {}", notificationId, std::string(transferPath));
    return notificationId;
  }

  void handleTransferAction(const sdbus::ObjectPath& transferPath, const std::string& actionKey) {
    kLog.info("obex authorization action '{}' for {}", actionKey, std::string(transferPath));
    if (!pendingAuthorize || !pendingTransfer || *pendingTransfer != transferPath) {
      kLog.warn(
          "obex authorization action '{}' ignored: no pending authorization for {}", actionKey,
          std::string(transferPath)
      );
      return;
    }

    auto tit = transfers.find(transferPath);
    if (tit == transfers.end()) {
      // Authorization seeded this entry in onAuthorizePush, so this should be
      // unreachable; if it ever happens, fetch rather than drop the user's click.
      kLog.warn(
          "obex authorization action '{}' for unseeded transfer {}; fetching properties", actionKey,
          std::string(transferPath)
      );
      tit = transfers.emplace(transferPath, fetchTransferInfo(transferPath)).first;
    }

    if (actionKey == "accept") {
      kLog.info("user accepted obex transfer {}", std::string(transferPath));
      // Reply with just the filename; obexd writes the object under
      // ~/.cache/obexd, and onTransferComplete() moves it to the configured
      // download path once the transfer completes.
      std::string filename = tit->second.name.empty() ? "received_file" : tit->second.name;
      tit->second.authorized = true;
      showProgressNotification(transferPath, tit->second);
      emitChange();
      pendingAuthorize->returnResults(filename);
      pendingAuthorize.reset();
      pendingTransfer.reset();
    } else if (actionKey == "reject") {
      kLog.info("user rejected obex transfer {}", std::string(transferPath));
      pendingAuthorize->returnError(sdbus::Error{kErrRejected, "user rejected incoming file transfer"});
      pendingAuthorize.reset();
      pendingTransfer.reset();
      transfers.erase(tit);
      emitChange();
    }
  }

  void onTransferComplete(const sdbus::ObjectPath& transferPath) {
    auto it = transfers.find(transferPath);
    if (it == transfers.end() || it->second.status != "complete") {
      return;
    }

    auto& info = it->second;
    closeProgressNotification(info);
    if (info.sourcePath.empty()) {
      // Filename is set by obexd once the transfer starts; refetch in case the
      // PropertiesChanged carrying it raced past us.
      TransferInfo fetched = fetchTransferInfo(transferPath);
      if (!fetched.sourcePath.empty()) {
        info.sourcePath = fetched.sourcePath;
      }
      if (fetched.name.empty() && !info.name.empty()) {
        fetched.name = info.name;
      }
      if (info.name.empty()) {
        info.name = fetched.name;
      }
    }
    if (info.sourcePath.empty() && !info.name.empty()) {
      // obexd clears Filename by completion time and may never re-emit it, but it
      // always writes OPP objects under its cache directory.
      std::filesystem::path cacheDir;
      if (const char* xdgCache = std::getenv("XDG_CACHE_HOME"); xdgCache != nullptr && xdgCache[0] != '\0') {
        cacheDir = std::filesystem::path(xdgCache) / "obexd";
      } else if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
        cacheDir = std::filesystem::path(home) / ".cache" / "obexd";
      }
      if (!cacheDir.empty()) {
        std::filesystem::path candidate = cacheDir / info.name;
        if (std::filesystem::exists(candidate)) {
          info.sourcePath = candidate.string();
          kLog.info("obex transfer {} derived cache path {}", std::string(transferPath), info.sourcePath);
        }
      }
    }
    if (info.sourcePath.empty()) {
      kLog.warn("obex transfer {} completed without a Filename; nothing to move", std::string(transferPath));
      notifyTransferFailed(info);
      return;
    }
    if (!std::filesystem::exists(info.sourcePath)) {
      kLog.warn("obex transfer {} completed but cache file {} is missing", std::string(transferPath), info.sourcePath);
      notifyTransferFailed(info);
      return;
    }

    std::error_code ec;
    std::filesystem::create_directories(rootPath, ec);
    if (ec) {
      kLog.warn("failed to create obex download folder {}: {}", rootPath, ec.message());
      return;
    }
    const std::string fileName =
        info.name.empty() ? std::filesystem::path(info.sourcePath).filename().string() : info.name;
    std::filesystem::path target = std::filesystem::path(rootPath) / fileName;
    std::filesystem::rename(info.sourcePath, target, ec);
    if (ec) {
      kLog.warn("failed to move obex file {} to {}: {}", info.sourcePath, target.string(), ec.message());
      if (!info.deviceAddress.empty()) {
        lastTransferByDevice.erase(info.deviceAddress);
      }
    } else {
      kLog.info("moved obex file {} -> {}", info.sourcePath, target.string());
      if (!info.deviceAddress.empty()) {
        lastTransferByDevice[info.deviceAddress] = std::chrono::steady_clock::now();
      }
      notificationManager.addOrReplace(
          NotificationRequest{
              .appName = "Noctalia",
              .summary = "Bluetooth file received",
              .body = fileName,
              .urgency = Urgency::Normal,
              .timeout = kDefaultNotificationTimeout,
              .origin = NotificationOrigin::Internal,
          }
      );
    }
  }

  void onInterfacesAdded(
      const sdbus::ObjectPath& path, const std::map<std::string, std::map<std::string, sdbus::Variant>>& interfaces
  ) {
    auto transferIt = interfaces.find(kTransferInterface);
    if (transferIt == interfaces.end()) {
      return;
    }

    TransferInfo info;
    const auto& props = transferIt->second;
    if (auto nameIt = props.find("Name"); nameIt != props.end()) {
      try {
        info.name = nameIt->second.get<std::string>();
      } catch (const sdbus::Error&) {
      }
    }
    if (auto sizeIt = props.find("Size"); sizeIt != props.end()) {
      try {
        info.size = sizeIt->second.get<std::uint64_t>();
      } catch (const sdbus::Error&) {
      }
    }
    if (auto statusIt = props.find("Status"); statusIt != props.end()) {
      try {
        info.status = statusIt->second.get<std::string>();
      } catch (const sdbus::Error&) {
      }
    }
    if (auto filenameIt = props.find("Filename"); filenameIt != props.end()) {
      try {
        info.sourcePath = filenameIt->second.get<std::string>();
      } catch (const sdbus::Error&) {
      }
    }
    if (auto transferredIt = props.find("Transferred"); transferredIt != props.end()) {
      try {
        info.transferred = transferredIt->second.get<std::uint64_t>();
      } catch (const sdbus::Error&) {
      }
    }

    transfers[path] = info;
    kLog.debug(
        "obex transfer added: {} name={} size={} status={}", std::string(path), info.name, info.size, info.status
    );
    ensureTransferSubscription(path);
  }

  // Subscribe to this transfer object's PropertiesChanged directly. obexd emits
  // InterfacesAdded from its object manager under /org/bluez/obex/server, so a
  // root-object subscription does not reliably report new transfers.
  void ensureTransferSubscription(const sdbus::ObjectPath& path) {
    if (transferProxies.contains(path)) {
      return;
    }
    try {
      auto transferProxy = sdbus::createProxy(bus.connection(), kObexBusName, path);
      transferProxy->uponSignal("PropertiesChanged")
          .onInterface(kPropertiesInterface)
          .call([this, path](
                    const std::string& interfaceName, const std::map<std::string, sdbus::Variant>& changed,
                    const std::vector<std::string>& invalidated
                ) {
            (void)invalidated;
            if (interfaceName == kTransferInterface) {
              onPropertiesChanged(path, interfaceName, changed);
            }
          });
      transferProxies[path] = std::move(transferProxy);
      kLog.debug("subscribed to PropertiesChanged for transfer {}", std::string(path));
    } catch (const sdbus::Error& e) {
      kLog.warn("failed to subscribe to PropertiesChanged for transfer {}: {}", std::string(path), e.what());
    }
  }

  std::string progressBody(const TransferInfo& info, int percent) {
    std::string body = info.name.empty() ? "Receiving file" : ("Receiving " + info.name);
    body += " (" + formatSize(info.transferred) + " / " + formatSize(info.size) + ")";
    if (percent >= 0) {
      body += " — " + std::to_string(percent) + "%";
    }
    return body;
  }

  // The authorization notification is dismissed by the click that accepts, so
  // progress needs its own persistent notification, updated in place.
  void showProgressNotification(const sdbus::ObjectPath& path, TransferInfo& info) {
    if (!config.showProgress) {
      return;
    }
    info.progressNotificationId = notificationManager.addOrReplace(
        NotificationRequest{
            .appName = "Noctalia",
            .summary = "Receiving Bluetooth file",
            .body = progressBody(info, 0),
            .urgency = Urgency::Normal,
            .timeout = 0,
            .origin = NotificationOrigin::Internal,
            .dndPolicy = NotificationDndPolicy::Bypass,
            .actions = {"cancel", "Cancel transfer"},
            .actionHandler = [this, path](const std::string& actionKey, const std::string&) {
              if (actionKey == "cancel") {
                cancelTransfer(path);
              }
            },
        }
    );
    info.lastShownPercent = 0;
    kLog.info("shown obex progress notification id={} for {}", info.progressNotificationId, std::string(path));
  }

  void cancelTransfer(const sdbus::ObjectPath& path) {
    kLog.info("canceling obex transfer {} at user request", std::string(path));
    try {
      auto proxy = sdbus::createProxy(bus.connection(), kObexBusName, path);
      proxy->callMethod("Cancel").onInterface(kTransferInterface);
    } catch (const sdbus::Error& e) {
      kLog.warn("failed to cancel obex transfer {}: {}", std::string(path), e.what());
    }
    // obexd confirms via Status=error and may reuse the transfer object,
    // re-firing AuthorizePush on it. Drop our record now so the reused object
    // is rejected instead of being tracked as a fresh push.
    if (auto it = transfers.find(path); it != transfers.end()) {
      closeProgressNotification(it->second);
      if (it->second.notificationId != 0) {
        notificationManager.close(it->second.notificationId, CloseReason::Dismissed);
      }
      transfers.erase(it);
    }
    transferProxies.erase(path);
    if (pendingTransfer && *pendingTransfer == path) {
      pendingAuthorize.reset();
      pendingTransfer.reset();
    }
  }

  void closeProgressNotification(TransferInfo& info) {
    if (info.progressNotificationId != 0) {
      notificationManager.close(info.progressNotificationId, CloseReason::ClosedByCall);
      info.progressNotificationId = 0;
    }
  }

  void updateProgressNotification(const sdbus::ObjectPath& path, TransferInfo& info) {
    int percent = -1;
    if (info.size > 0) {
      percent = static_cast<int>(info.transferred * 100 / info.size);
      if (percent > 100) {
        percent = 100;
      }
    }
    if (percent == info.lastShownPercent) {
      return;
    }
    info.lastShownPercent = percent;
    kLog.debug("obex transfer {} progress {}% ({}/{})", std::string(path), percent, info.transferred, info.size);
    // UI surfaces (control center tab, bar widget) track progress even when the
    // toast is disabled or dismissed; only the toast update is gated on those.
    emitChange();
    if (!config.showProgress || info.progressNotificationId == 0) {
      return;
    }
    // updateBody rewrites the text in place without touching expiry or history position.
    notificationManager.updateBody(info.progressNotificationId, progressBody(info, percent));
  }

  void notifyTransferFailed(const TransferInfo& info) {
    notificationManager.addOrReplace(
        NotificationRequest{
            .appName = "Noctalia",
            .summary = "Bluetooth file transfer failed",
            .body = info.name.empty() ? std::string("Incoming file") : info.name,
            .urgency = Urgency::Normal,
            .timeout = kDefaultNotificationTimeout,
            .origin = NotificationOrigin::Internal,
        }
    );
  }

  void onPropertiesChanged(
      const sdbus::ObjectPath& path, const std::string& /*interfaceName*/,
      const std::map<std::string, sdbus::Variant>& changed
  ) {
    auto it = transfers.find(path);
    if (it == transfers.end()) {
      return;
    }
    auto& info = it->second;

    for (const auto& [key, value] : changed) {
      if (key == "Status") {
        try {
          info.status = value.get<std::string>();
        } catch (const sdbus::Error&) {
        }
        kLog.debug("obex transfer {} status -> {}", std::string(path), info.status);
        if (info.status == "complete") {
          onTransferComplete(path);
          transfers.erase(it);
          transferProxies.erase(path);
          emitChange();
          return;
        }
        if (info.status == "error") {
          kLog.warn("obex transfer {} failed", std::string(path));
          closeProgressNotification(info);
          if (info.notificationId != 0) {
            notificationManager.close(info.notificationId, CloseReason::Dismissed);
          }
          // Remove any partial object obexd left in its cache.
          std::string partialPath = info.sourcePath;
          if (partialPath.empty() && !info.name.empty()) {
            if (const char* xdgCache = std::getenv("XDG_CACHE_HOME"); xdgCache != nullptr && xdgCache[0] != '\0') {
              partialPath = (std::filesystem::path(xdgCache) / "obexd" / info.name).string();
            } else if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
              partialPath = (std::filesystem::path(home) / ".cache" / "obexd" / info.name).string();
            }
          }
          if (!partialPath.empty()) {
            std::error_code removeEc;
            if (std::filesystem::remove(partialPath, removeEc)) {
              kLog.debug("removed partial obex file {}", partialPath);
            }
          }
          if (info.authorized) {
            notifyTransferFailed(info);
          }
          if (!info.deviceAddress.empty()) {
            lastTransferByDevice.erase(info.deviceAddress);
          }
          transfers.erase(it);
          transferProxies.erase(path);
          emitChange();
          return;
        }
      } else if (key == "Filename") {
        try {
          info.sourcePath = value.get<std::string>();
        } catch (const sdbus::Error&) {
        }
        kLog.debug("obex transfer {} filename -> {}", std::string(path), info.sourcePath);
      } else if (key == "Transferred") {
        try {
          info.transferred = value.get<std::uint64_t>();
        } catch (const sdbus::Error&) {
        }
        updateProgressNotification(path, info);
      } else if (key == "Name") {
        try {
          info.name = value.get<std::string>();
        } catch (const sdbus::Error&) {
        }
      } else if (key == "Size") {
        try {
          info.size = value.get<std::uint64_t>();
        } catch (const sdbus::Error&) {
        }
        updateProgressNotification(path, info);
      }
    }
  }

  // Read the transfer's current properties straight from obexd. Authorization
  // must not depend on signal-driven state being populated first.
  TransferInfo fetchTransferInfo(const sdbus::ObjectPath& transferPath) {
    TransferInfo info;
    try {
      auto proxy = sdbus::createProxy(bus.connection(), kObexBusName, transferPath);
      std::map<std::string, sdbus::Variant> props;
      proxy->callMethod("GetAll")
          .onInterface(kPropertiesInterface)
          .withArguments(kTransferInterface)
          .storeResultsTo(props);
      if (auto it = props.find("Name"); it != props.end()) {
        try {
          info.name = it->second.template get<std::string>();
        } catch (const sdbus::Error&) {
        }
      }
      if (auto it = props.find("Size"); it != props.end()) {
        try {
          info.size = it->second.template get<std::uint64_t>();
        } catch (const sdbus::Error&) {
        }
      }
      if (auto it = props.find("Status"); it != props.end()) {
        try {
          info.status = it->second.template get<std::string>();
        } catch (const sdbus::Error&) {
        }
      }
      if (auto it = props.find("Filename"); it != props.end()) {
        try {
          info.sourcePath = it->second.template get<std::string>();
        } catch (const sdbus::Error&) {
        }
      }
      if (auto it = props.find("Transferred"); it != props.end()) {
        try {
          info.transferred = it->second.template get<std::uint64_t>();
        } catch (const sdbus::Error&) {
        }
      }
      if (auto it = props.find("Session"); it != props.end()) {
        try {
          sdbus::ObjectPath sessionPath = it->second.template get<sdbus::ObjectPath>();
          auto sessionProxy = sdbus::createProxy(bus.connection(), kObexBusName, sessionPath);
          sdbus::Variant destination;
          sessionProxy->callMethod("Get")
              .onInterface(kPropertiesInterface)
              .withArguments(kSessionInterface, sdbus::PropertyName{"Destination"})
              .storeResultsTo(destination);
          info.deviceAddress = destination.template get<std::string>();
        } catch (const sdbus::Error&) {
        }
      }
    } catch (const sdbus::Error& e) {
      kLog.warn("failed to read obex transfer {} properties: {}", std::string(transferPath), e.what());
    }
    kLog.debug(
        "obex transfer {} fetched: name='{}' size={} status={} filename='{}'", std::string(transferPath), info.name,
        info.size, info.status, info.sourcePath
    );
    return info;
  }

  void onAuthorizePush(sdbus::Result<std::string>&& result, sdbus::ObjectPath transfer) {
    if (hasPending()) {
      rejectIfBusy(result, "AuthorizePush");
      return;
    }

    // Seed the transfer record from obexd itself; merge into any signal-driven
    // entry so progress/completion tracking keeps working.
    TransferInfo fetched = fetchTransferInfo(transfer);
    auto tit = transfers.find(transfer);
    if (tit == transfers.end()) {
      tit = transfers.emplace(transfer, std::move(fetched)).first;
    } else {
      if (tit->second.name.empty()) {
        tit->second.name = fetched.name;
      }
      if (tit->second.size == 0) {
        tit->second.size = fetched.size;
      }
      if (tit->second.sourcePath.empty()) {
        tit->second.sourcePath = fetched.sourcePath;
      }
      if (tit->second.status.empty()) {
        tit->second.status = fetched.status;
      }
      if (tit->second.deviceAddress.empty()) {
        tit->second.deviceAddress = fetched.deviceAddress;
      }
    }
    std::string name = tit->second.name;
    std::uint64_t size = tit->second.size;

    // obexd reuses transfer objects: after a canceled or failed transfer it can
    // call AuthorizePush again on the same path with properties reset to queued
    // and empty. A genuine push always carries a name, so a nameless queued
    // object is rejected at once instead of prompting.
    if (name.empty() && tit->second.status == "queued") {
      kLog.warn("rejecting obex authorization for {}: empty recycled transfer (status=queued)", std::string(transfer));
      result.returnError(sdbus::Error{kErrRejected, "no file name in transfer request"});
      transfers.erase(tit);
      return;
    }
    if (tit->second.status == "queued") {
      // Reused object: drop stale progress state from the previous transfer.
      tit->second.transferred = 0;
      tit->second.lastShownPercent = -1;
      tit->second.authorized = false;
      tit->second.autoAccepted = false;
      tit->second.progressNotificationId = 0;
    }

    // Same device right after a successful transfer: accept silently.
    // No prompt and no progress UI for follow-up transfers.
    if (shouldAutoAccept(tit->second.deviceAddress)) {
      kLog.info(
          "auto-accepting follow-up obex transfer {} from {} within {}s window", std::string(transfer),
          tit->second.deviceAddress, kAutoAcceptWindow.count()
      );
      ensureTransferSubscription(transfer);
      tit->second.authorized = true;
      tit->second.autoAccepted = true;
      emitChange();
      result.returnResults(name);
      return;
    }

    // Track this transfer's PropertiesChanged directly on its object path.
    ensureTransferSubscription(transfer);

    // Store pending FIRST so the actionHandler can find it if the user clicks immediately.
    pendingAuthorize = std::move(result);
    pendingTransfer = std::move(transfer);

    // Now show the notification (or auto-accept).
    uint32_t notificationId = showAuthorizationNotification(*pendingTransfer, name, size);
    if (notificationId == 0) {
      // Auto-accepted: reply with the filename immediately.
      std::string filename = name.empty() ? "received_file" : name;
      if (auto it = transfers.find(*pendingTransfer); it != transfers.end()) {
        it->second.authorized = true;
        showProgressNotification(*pendingTransfer, it->second);
      }
      emitChange();
      pendingAuthorize->returnResults(filename);
      pendingAuthorize.reset();
      pendingTransfer.reset();
      return;
    }

    // Store notification ID for progress tracking
    if (auto it = transfers.find(*pendingTransfer); it != transfers.end()) {
      it->second.notificationId = notificationId;
    }
    emitChange();
  }

  void onRelease() {}

  void closePendingNotification() {
    if (!pendingTransfer) {
      return;
    }
    auto it = transfers.find(*pendingTransfer);
    if (it != transfers.end() && it->second.notificationId != 0) {
      notificationManager.close(it->second.notificationId, CloseReason::Dismissed);
      it->second.notificationId = 0;
    }
  }

  void onCancel() {
    // obexd calls this when the sender gives up before we replied; it owns the
    // final reply error, so just drop the orphaned authorization notification.
    kLog.debug("obex agent canceled pending authorization");
    closePendingNotification();
    pendingAuthorize.reset();
    pendingTransfer.reset();
  }

  void registerAgent() {
    try {
      auto agentManager = sdbus::createProxy(bus.connection(), kObexBusName, kObexRoot);
      agentManager->callMethod("RegisterAgent").onInterface(kAgentManagerInterface).withArguments(kAgentObjectPath);
      kLog.info("registered obex agent at {}", std::string(kAgentObjectPath));
    } catch (const sdbus::Error& e) {
      kLog.warn("obex agent registration failed: {}", e.what());
    }
  }
};

ObexAgent::ObexAgent(
    SessionBus& bus, NotificationManager& notificationManager, std::string rootPath, const Config& config
)
    : m_impl(std::make_unique<Impl>(bus, notificationManager, std::move(rootPath), config)) {
  auto& impl = *m_impl;

  impl.object = sdbus::createObject(bus.connection(), kAgentObjectPath);

  impl.object
      ->addVTable(
          sdbus::registerMethod("Release").implementedAs([&impl] { impl.onRelease(); }),
          sdbus::registerMethod("AuthorizePush")
              .withInputParamNames("transfer")
              .withOutputParamNames("path")
              .implementedAs([&impl](sdbus::Result<std::string>&& result, sdbus::ObjectPath transfer) {
                impl.onAuthorizePush(std::move(result), std::move(transfer));
              }),
          sdbus::registerMethod("Cancel").implementedAs([&impl] { impl.onCancel(); })
      )
      .forInterface(kAgentInterface);

  try {
    impl.rootProxy = sdbus::createProxy(bus.connection(), kObexBusName, kObexRoot);
    impl.rootProxy->uponSignal("InterfacesAdded")
        .onInterface(kObjectManagerInterface)
        .call([&impl](
                  const sdbus::ObjectPath& path,
                  const std::map<std::string, std::map<std::string, sdbus::Variant>>& interfaces
              ) { impl.onInterfacesAdded(path, interfaces); });
    kLog.debug("subscribed to obexd InterfacesAdded signal");
  } catch (const sdbus::Error& e) {
    kLog.warn("failed to subscribe to obexd signals: {}", e.what());
  }

  impl.registerAgent();
}

ObexAgent::~ObexAgent() {
  if (m_impl == nullptr) {
    return;
  }
  auto& impl = *m_impl;
  impl.cancelPending();
  try {
    auto agentManager = sdbus::createProxy(impl.bus.connection(), kObexBusName, kObexRoot);
    agentManager->callMethod("UnregisterAgent").onInterface(kAgentManagerInterface).withArguments(kAgentObjectPath);
  } catch (const sdbus::Error& e) {
    kLog.debug("obex agent unregister failed: {}", e.what());
  }
}

void ObexAgent::setTransferCompleteCallback(TransferCompleteCallback /*callback*/) {}

void ObexAgent::setConfig(const Config& config) {
  if (m_impl == nullptr) {
    return;
  }
  m_impl->config = config;
  // The default value reaches us unexpanded ("~/Downloads"); normalize once here
  // so the move target and UI consumers always see an absolute path.
  m_impl->rootPath = FileUtils::expandUserPath(FileUtils::expandEnvVars(config.downloadPath)).string();
  m_impl->config.downloadPath = m_impl->rootPath;
  kLog.info(
      "obex config reloaded: download_path={} show_progress={} auto_accept={}", m_impl->rootPath, config.showProgress,
      config.autoAccept
  );
}

std::vector<ObexAgent::ActiveTransfer> ObexAgent::activeTransfers() const {
  std::vector<ActiveTransfer> result;
  if (m_impl == nullptr) {
    return result;
  }
  result.reserve(m_impl->transfers.size());
  for (const auto& [path, info] : m_impl->transfers) {
    result.push_back(
        ActiveTransfer{
            .path = std::string(path),
            .name = info.name,
            .size = info.size,
            .transferred = info.transferred,
            .authorized = info.authorized,
        }
    );
  }
  return result;
}

std::string ObexAgent::downloadPath() const { return m_impl == nullptr ? std::string{} : m_impl->rootPath; }

bool ObexAgent::cancelTransfer(const std::string& path) {
  if (m_impl == nullptr) {
    return false;
  }
  m_impl->cancelTransfer(sdbus::ObjectPath{path});
  return true;
}

int ObexAgent::addChangeCallback(std::function<void()> callback) {
  if (m_impl == nullptr) {
    return -1;
  }
  const int token = m_impl->nextChangeToken++;
  m_impl->changeCallbacks.emplace_back(token, std::move(callback));
  return token;
}

void ObexAgent::removeChangeCallback(int token) {
  if (m_impl == nullptr || token < 0) {
    return;
  }
  std::erase_if(m_impl->changeCallbacks, [token](const auto& entry) { return entry.first == token; });
}
