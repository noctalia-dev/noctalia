#include "notification_manager.h"

#include "core/deferred_call.h"
#include "core/log.h"
#include "notification/notification_display_name.h"
#include "notification/notification_filter.h"
#include "notification/notification_history_store.h"
#include "notification/notification_image.h"
#include "pipewire/sound_player.h"
#include "util/file_utils.h"
#include "util/string_utils.h"

#include <algorithm>
#include <filesystem>
#include <ranges>
#include <string_view>

namespace {
  constexpr Logger kLog("notification");
  constexpr auto kImplicitDuplicateWindow = std::chrono::seconds(1);
  // Bounds memory and the per-Notify duplicate scan against senders that flood never-expiring notifications.
  constexpr std::size_t kMaxLiveNotifications = 100;
  // Toasts draw image-data at most 45 logical px and history rows at 36, so 256 covers combined scales up to ~5.
  constexpr int kMaxLiveImageSide = 256;
  constexpr std::string_view urgencyStr(Urgency u) noexcept {
    switch (u) {
    case Urgency::Low:
      return "low";
    case Urgency::Normal:
      return "normal";
    case Urgency::Critical:
      return "critical";
    }
    return "unknown";
  }

  constexpr std::string_view kInlineReplyAction = "inline-reply";

  bool notificationHasAction(const Notification& notification, std::string_view actionKey) {
    for (std::size_t i = 0; i + 1 < notification.actions.size(); i += 2) {
      if (notification.actions[i] == actionKey) {
        return true;
      }
    }
    return false;
  }

  constexpr std::string_view originStr(NotificationOrigin o) noexcept {
    switch (o) {
    case NotificationOrigin::External:
      return "external";
    case NotificationOrigin::Internal:
      return "internal";
    }
    return "unknown";
  }

  std::optional<TimePoint> scheduleExpiry(TimePoint now, int32_t timeoutMs) noexcept {
    if (timeoutMs > 0) {
      return now + std::chrono::milliseconds(timeoutMs);
    }
    return std::nullopt; // 0 = persistent (non-positive after normalizeNotifyExpireTimeout)
  }

  std::optional<WallTimePoint> scheduleExpiryWall(WallTimePoint wallNow, int32_t timeoutMs) noexcept {
    if (timeoutMs > 0) {
      return wallNow + std::chrono::milliseconds(timeoutMs);
    }
    return std::nullopt;
  }

  bool hasSameContent(
      const Notification& notification, NotificationOrigin origin, const std::string& appName,
      const std::string& summary, const std::string& body, const std::string& sender
  ) {
    return notification.origin == origin
        && notification.appName == appName
        && notification.summary == summary
        && notification.body == body
        && notification.sender == sender;
  }

  bool shouldTrackHistory(NotificationOrigin origin, Urgency urgency, bool transient, bool persistInHistory) noexcept {
    return (origin == NotificationOrigin::External || persistInHistory) && urgency != Urgency::Low && !transient;
  }

  bool shouldSaveNotificationToHistory(
      const std::vector<NotificationFilterConfig>& filters, const Notification& notification
  ) {
    if (!shouldTrackHistory(
            notification.origin, notification.urgency, notification.transient, notification.persistInHistory
        )) {
      return false;
    }
    const auto resolved = resolveNotificationFilter(
        filters,
        NotificationFilterFields{
            .appName = notification.appName,
            .category = notification.category.has_value() ? std::optional<std::string_view>{*notification.category}
                                                          : std::nullopt,
            .desktopEntry = notification.desktopEntry.has_value()
                ? std::optional<std::string_view>{*notification.desktopEntry}
                : std::nullopt,
            .summary = notification.summary,
            .body = notification.body,
        }
    );
    return resolved.saveHistory;
  }

  bool shouldRetainHistoryEntry(const NotificationHistoryEntry& entry) noexcept {
    return shouldTrackHistory(
        entry.notification.origin, entry.notification.urgency, entry.notification.transient,
        entry.notification.persistInHistory
    );
  }

  bool notificationHasInvokableActions(const Notification& notification) {
    for (std::size_t i = 0; i + 1 < notification.actions.size(); i += 2) {
      if (!notification.actions[i].empty()) {
        return true;
      }
    }
    return false;
  }

} // namespace

void NotificationManager::rebuildHistoryIndex() {
  m_historyIndex.clear();
  for (size_t i = 0; i < m_history.size(); ++i) {
    m_historyIndex[m_history[i].notification.id] = i;
  }
}

void NotificationManager::cleanupOldHistoryEntries() {
  if (m_historyRetentionHours <= 0 || m_history.empty()) {
    return;
  }

  const auto retention = std::chrono::hours(m_historyRetentionHours);
  const auto cutoff = WallClock::now() - retention;

  const auto isExpired = [&](const NotificationHistoryEntry& entry) {
    return !entry.active
        && entry.notification.receivedWallClock.has_value()
        && *entry.notification.receivedWallClock <= cutoff;
  };

  // Check first: moving into `kept` then bailing on same size leaves emptied husks in m_history.
  if (std::ranges::none_of(m_history, isExpired)) {
    return;
  }

  const bool hadUnreadBefore = computeHasUnreadNotificationHistory();
  std::deque<NotificationHistoryEntry> kept;
  for (auto& entry : m_history) {
    if (isExpired(entry)) {
      emitPendingDBusClose(entry.notification.id, CloseReason::Expired);
    } else {
      kept.push_back(std::move(entry));
    }
  }

  m_history = std::move(kept);
  ++m_changeSerial;
  rebuildHistoryIndex();
  schedulePersistHistory();
  notifyUnreadStateChangedIfNeeded(hadUnreadBefore);
}

void NotificationManager::upsertHistory(
    const Notification& notification, bool active, std::optional<CloseReason> closeReason
) {
  bool seen = false;
  if (const auto it = m_historyIndex.find(notification.id); it != m_historyIndex.end()) {
    seen = m_history[it->second].seen;
    m_history.erase(m_history.begin() + static_cast<std::ptrdiff_t>(it->second));
  }

  m_history.push_back(
      NotificationHistoryEntry{
          .notification = notification,
          .active = active,
          .seen = seen || closeReason == CloseReason::ClosedByCall,
          .closeReason = closeReason,
          .eventSerial = ++m_changeSerial,
      }
  );

  while (m_history.size() > kNotificationHistoryMaxEntries) {
    const NotificationHistoryEntry evicted = m_history.front();
    emitPendingDBusClose(evicted.notification.id, evicted.closeReason.value_or(CloseReason::Expired));
    m_history.pop_front();
  }

  rebuildHistoryIndex();
  schedulePersistHistory();
}

void NotificationManager::markHistoryClosed(uint32_t id, CloseReason reason) {
  // Closing keeps the entry where it was received; only add/replace moves an entry to the newest slot.
  const auto it = m_historyIndex.find(id);
  if (it == m_historyIndex.end()) {
    return;
  }

  NotificationHistoryEntry& entry = m_history[it->second];
  entry.active = false;
  // The sender withdrew it (e.g. the message was read in the app), so it no longer needs attention.
  if (reason == CloseReason::ClosedByCall) {
    entry.seen = true;
  }
  entry.closeReason = reason;
  entry.eventSerial = ++m_changeSerial;
  schedulePersistHistory();
}

bool NotificationManager::updateBody(uint32_t id, std::string body) {
  const auto it = m_idToIndex.find(id);
  if (it == m_idToIndex.end()) {
    return false;
  }
  Notification& n = m_notifications[it->second];
  if (n.body == body) {
    return true;
  }
  n.body = std::move(body);

  if (const auto entry = m_historyIndex.find(id); entry != m_historyIndex.end()) {
    // Patched in place rather than through upsertHistory, which reorders. The serial still moves so
    // the control center picks the new text up; `seen` deliberately does not, because a body that
    // rewrites itself is not a new notification the user has yet to read.
    m_history[entry->second].notification.body = n.body;
    m_history[entry->second].eventSerial = ++m_changeSerial;
    schedulePersistHistory();
  } else {
    ++m_changeSerial;
  }

  for (auto& [token, cb] : m_eventCallbacks) {
    cb(n, NotificationEvent::Updated);
  }
  return true;
}

int NotificationManager::addEventCallback(EventCallback callback) {
  int token = m_nextCallbackToken++;
  m_eventCallbacks.emplace_back(token, std::move(callback));
  return token;
}

void NotificationManager::removeEventCallback(int token) {
  std::erase_if(m_eventCallbacks, [token](const auto& pair) { return pair.first == token; });
}

bool NotificationManager::computeHasUnreadNotificationHistory() const noexcept {
  return std::ranges::any_of(m_history, [](const NotificationHistoryEntry& entry) { return !entry.seen; });
}

void NotificationManager::notifyUnreadStateChangedIfNeeded(bool previousUnreadState) {
  if (m_stateCallback == nullptr) {
    return;
  }
  if (computeHasUnreadNotificationHistory() != previousUnreadState) {
    m_stateCallback();
  }
}

uint32_t NotificationManager::addOrReplace(NotificationRequest request) {
  const uint32_t replacesId = request.replacesId;
  auto& appName = request.appName;
  auto& summary = request.summary;
  auto& body = request.body;
  auto& sender = request.sender;
  const Urgency urgency = request.urgency;
  int32_t timeout = request.timeout;
  const NotificationOrigin origin = request.origin;
  NotificationDndPolicy dndPolicy = request.dndPolicy;
  const bool transient = request.transient;
  const bool suppressSound = request.suppressSound;
  const bool persistInHistory = request.persistInHistory;
  auto& actions = request.actions;
  auto& icon = request.icon;
  auto& imageData = request.imageData;
  if (request.origin != NotificationOrigin::Internal) {
    request.actionIcons = false;
    request.preview.reset();
  }
  auto& category = request.category;
  auto& desktopEntry = request.desktopEntry;
  const auto& forcedId = request.forcedId;

  if (actions.size() > kMaxNotificationActions * 2) {
    kLog.warn(
        "notification from \"{}\" supplied {} action pairs, truncating to {}", appName, actions.size() / 2,
        kMaxNotificationActions
    );
    actions.resize(kMaxNotificationActions * 2);
  }

  // Live notifications keep image-data only at display size; unusable metadata cannot be drawn at all.
  if (imageData.has_value() && !shrinkNotificationImage(*imageData, kMaxLiveImageSide)) {
    imageData.reset();
  }

  // Apps that send no icon may still name their desktop entry; use its Icon= as the app icon.
  if ((!icon.has_value() || icon->empty())
      && !imageData.has_value()
      && desktopEntry.has_value()
      && !desktopEntry->empty()) {
    if (const auto entry = findNotificationDesktopEntry(*desktopEntry); entry.has_value() && !entry->icon.empty()) {
      icon = entry->icon;
      request.iconIsAppIcon = true;
    }
  }

  const auto now = Clock::now();
  const auto wallNow = WallClock::now();

  // Never log summary/body: they may contain sensitive user content (e.g. message previews).
  auto logNotification = [](const Notification& n, std::string_view action) {
    kLog.debug(
        "notification {} #{} origin={} from=\"{}\" urgency={} timeout={}ms", action, n.id, originStr(n.origin),
        n.appName, urgencyStr(n.urgency), n.timeout
    );
  };

  const ExternalNotificationDispatch dispatch = evaluateExternalDispatch(
      origin, urgency, appName, category, desktopEntry, summary, body, transient, persistInHistory, suppressSound
  );
  if (dispatch.bypassDnd) {
    dndPolicy = NotificationDndPolicy::Bypass;
  }

  if (dispatch.overrideDuration.has_value()) {
    timeout = normalizeNotifyExpireTimeout(*dispatch.overrideDuration);
  }

  // A matching filter with allow_permanent = false expires otherwise-permanent (timeout 0) notifications.
  if (timeout == 0 && dispatch.disallowPermanent) {
    timeout = kDefaultNotificationTimeout;
  }

  if (replacesId != 0) {
    if (m_suppressedIds.contains(replacesId)) {
      if (dispatch.fullySuppress) {
        kLog.debug("notification suppressed #{} from=\"{}\" urgency={}", replacesId, appName, urgencyStr(urgency));
        return replacesId;
      }
      m_suppressedIds.erase(replacesId);
    }

    if (const auto it = m_idToIndex.find(replacesId); it != m_idToIndex.end()) {
      auto& n = m_notifications[it->second];

      // Check if anything changed to avoid duplicate events
      const bool changed =
          (n.appName != appName
           || n.summary != summary
           || n.body != body
           || n.sender != sender
           || n.timeout != timeout
           || n.urgency != urgency
           || n.origin != origin
           || n.transient != transient
           || n.dndPolicy != dndPolicy
           || n.actions != actions
           || n.icon != icon
           || n.iconIsAppIcon != request.iconIsAppIcon
           || n.imageData != imageData
           || n.actionIcons != request.actionIcons
           || n.preview != request.preview
           || n.category != category
           || n.desktopEntry != desktopEntry);

      n.origin = origin;
      n.transient = transient;
      n.persistInHistory = persistInHistory;
      n.appName = std::move(appName);
      n.dndPolicy = dndPolicy;
      n.summary = std::move(summary);
      n.body = std::move(body);
      if (!sender.empty()) {
        n.sender = std::move(sender);
      }
      n.timeout = timeout;
      n.urgency = urgency;
      n.actions = std::move(actions);
      n.icon = std::move(icon);
      n.iconIsAppIcon = request.iconIsAppIcon;
      n.imageData = std::move(imageData);
      n.actionIcons = request.actionIcons;
      n.preview = std::move(request.preview);
      n.category = std::move(category);
      n.desktopEntry = std::move(desktopEntry);
      n.receivedTime = now;
      n.expiryTime = scheduleExpiry(now, timeout);
      n.receivedWallClock = wallNow;
      n.expiryWallClock = scheduleExpiryWall(wallNow, timeout);
      if (origin == NotificationOrigin::Internal && request.actionHandler) {
        m_internalActionHandlers[n.id] = std::move(request.actionHandler);
      } else {
        m_internalActionHandlers.erase(n.id);
      }

      logNotification(n, "updated");
      if (dispatch.saveHistory) {
        const bool hadUnreadBefore = computeHasUnreadNotificationHistory();
        upsertHistory(n, true, std::nullopt);
        notifyUnreadStateChangedIfNeeded(hadUnreadBefore);
      } else {
        removeHistoryEntry(n.id);
      }

      if (changed && dispatch.showToast) {
        for (auto& [token, cb] : m_eventCallbacks) {
          cb(n, NotificationEvent::Updated);
        }
      }

      return n.id;
    }
  }

  if (dispatch.fullySuppress) {
    return suppressExternal(appName, urgency);
  }

  // Suppress immediate duplicate bursts. Later same-content notifications should still be visible.
  for (const auto& existing : std::views::reverse(m_notifications)) {
    if (hasSameContent(existing, origin, appName, summary, body, sender)
        && now - existing.receivedTime < kImplicitDuplicateWindow) {
      logNotification(existing, "duplicate ignored");
      return existing.id;
    }
  }

  if (m_notifications.size() >= kMaxLiveNotifications) {
    const auto victim = std::ranges::find_if(m_notifications, [](const Notification& existing) {
      return existing.urgency != Urgency::Critical;
    });
    const uint32_t victimId = (victim != m_notifications.end() ? *victim : m_notifications.front()).id;
    kLog.debug("live notification cap reached, evicting #{}", victimId);
    close(victimId, CloseReason::Expired);
  }

  const uint32_t id = forcedId.has_value() ? *forcedId : m_nextId++;
  if (forcedId.has_value() && *forcedId >= m_nextId) {
    m_nextId = *forcedId + 1;
  }
  m_notifications.push_back(
      Notification{
          .id = id,
          .origin = origin,
          .dndPolicy = dndPolicy,
          .transient = transient,
          .persistInHistory = persistInHistory,
          .appName = std::move(appName),
          .summary = std::move(summary),
          .body = std::move(body),
          .sender = std::move(sender),
          .timeout = timeout,
          .urgency = urgency,
          .actions = std::move(actions),
          .icon = std::move(icon),
          .iconIsAppIcon = request.iconIsAppIcon,
          .imageData = std::move(imageData),
          .actionIcons = request.actionIcons,
          .preview = std::move(request.preview),
          .category = std::move(category),
          .desktopEntry = std::move(desktopEntry),
          .receivedTime = now,
          .expiryTime = scheduleExpiry(now, timeout),
          .receivedWallClock = wallNow,
          .expiryWallClock = scheduleExpiryWall(wallNow, timeout),
      }
  );
  m_idToIndex.emplace(id, m_notifications.size() - 1);
  if (origin == NotificationOrigin::Internal && request.actionHandler) {
    m_internalActionHandlers.emplace(id, std::move(request.actionHandler));
  }

  const auto& n = m_notifications.back();
  logNotification(n, "added");
  if (dispatch.saveHistory) {
    const bool hadUnreadBefore = computeHasUnreadNotificationHistory();
    upsertHistory(n, true, std::nullopt);
    notifyUnreadStateChangedIfNeeded(hadUnreadBefore);
  }

  if (dispatch.showToast) {
    for (auto& [token, cb] : m_eventCallbacks) {
      cb(n, NotificationEvent::Added);
    }
  }
  const bool dndAllowsSound = !m_doNotDisturb || dndPolicy == NotificationDndPolicy::Bypass;
  if (dndAllowsSound && m_soundCallback && dispatch.playSound) {
    m_soundCallback(SoundPlayer::kEventNotification);
  }

  return n.id;
}

uint32_t NotificationManager::adoptExternal(uint32_t id, NotificationRequest request) {
  request.origin = NotificationOrigin::External;

  if (id == 0) {
    request.replacesId = 0;
    request.forcedId = std::nullopt;
    return addOrReplace(std::move(request));
  }

  if (m_idToIndex.contains(id)) {
    request.replacesId = id;
    request.forcedId = std::nullopt;
    return addOrReplace(std::move(request));
  }

  if (id >= m_nextId) {
    m_nextId = id + 1;
  }

  request.replacesId = 0;
  request.forcedId = id;
  return addOrReplace(std::move(request));
}

uint32_t NotificationManager::addInternal(
    std::string appName, std::string summary, std::string body, Urgency urgency, int32_t timeout,
    std::optional<std::string> icon, std::optional<NotificationImageData> imageData,
    std::optional<std::string> category, std::optional<std::string> desktopEntry, NotificationDndPolicy dndPolicy
) {
  return addOrReplace(
      NotificationRequest{
          .appName = std::move(appName),
          .summary = std::move(summary),
          .body = std::move(body),
          .urgency = urgency,
          .timeout = timeout,
          .origin = NotificationOrigin::Internal,
          .dndPolicy = dndPolicy,
          .icon = std::move(icon),
          .imageData = std::move(imageData),
          .category = std::move(category),
          .desktopEntry = std::move(desktopEntry),
      }
  );
}

void NotificationManager::setActionInvokeCallback(ActionInvokeCallback callback) {
  m_actionInvokeCallback = std::move(callback);
}

void NotificationManager::setCloseCallback(CloseCallback callback) { m_closeCallback = std::move(callback); }

void NotificationManager::setReplyCallback(ReplyCallback callback) { m_replyCallback = std::move(callback); }

bool NotificationManager::hasPendingDBusClose(uint32_t id) const noexcept { return m_pendingDBusClose.contains(id); }

bool NotificationManager::invokeAction(uint32_t id, const std::string& actionKey, bool closeAfterInvoke) {
  return invokeAction(id, actionKey, {}, closeAfterInvoke);
}

const Notification* NotificationManager::findInvokable(uint32_t id) const {
  if (const auto it = m_idToIndex.find(id); it != m_idToIndex.end()) {
    return &m_notifications[it->second];
  }
  if (const auto histIt = m_historyIndex.find(id); histIt != m_historyIndex.end() && hasPendingDBusClose(id)) {
    return &m_history[histIt->second].notification;
  }
  return nullptr;
}

void NotificationManager::dismissAfterInvoke(uint32_t id) {
  if (m_idToIndex.contains(id)) {
    close(id, CloseReason::Dismissed);
  } else if (const auto histIt = m_historyIndex.find(id); histIt != m_historyIndex.end()) {
    emitPendingDBusClose(id, CloseReason::Dismissed);
    m_history[histIt->second].notification.actions.clear();
    m_history[histIt->second].active = false;
    ++m_changeSerial;
    schedulePersistHistory();
  }
}

bool NotificationManager::invokeAction(
    uint32_t id, const std::string& actionKey, const std::string& activationToken, bool closeAfterInvoke
) {
  if (actionKey.empty()) {
    return false;
  }

  const Notification* notification = findInvokable(id);
  if (notification == nullptr) {
    return false;
  }

  if (actionKey == kInlineReplyAction) {
    // Inline replies are delivered via invokeInlineReply() and the NotificationReplied signal.
    return false;
  }
  if (!notificationHasAction(*notification, actionKey)) {
    return false;
  }

  // Internal notifications have no D-Bus owner, so their actions are dispatched in-process instead.
  if (notification->origin == NotificationOrigin::Internal) {
    if (const auto it = m_internalActionHandlers.find(id); it != m_internalActionHandlers.end()) {
      // Copy: the handler may add notifications and rehash the map.
      const InternalNotificationActionHandler handler = it->second;
      handler(actionKey, activationToken);
    }
  } else if (m_actionInvokeCallback) {
    m_actionInvokeCallback(id, actionKey, activationToken, notification->sender);
  }

  if (closeAfterInvoke) {
    dismissAfterInvoke(id);
  }
  return true;
}

bool NotificationManager::invokeInlineReply(uint32_t id, const std::string& replyText, bool closeAfterInvoke) {
  return invokeInlineReply(id, replyText, {}, closeAfterInvoke);
}

bool NotificationManager::invokeInlineReply(
    uint32_t id, const std::string& replyText, const std::string& activationToken, bool closeAfterInvoke
) {
  if (StringUtils::isBlank(replyText)) {
    return false;
  }

  const Notification* notification = findInvokable(id);
  if (notification == nullptr || !notificationHasAction(*notification, kInlineReplyAction)) {
    return false;
  }

  if (notification->origin == NotificationOrigin::External && m_replyCallback) {
    m_replyCallback(id, replyText, activationToken, notification->sender);
  }

  if (closeAfterInvoke) {
    dismissAfterInvoke(id);
  }
  return true;
}

void NotificationManager::emitPendingDBusClose(uint32_t id, CloseReason reason) {
  const auto it = m_pendingDBusClose.find(id);
  if (it == m_pendingDBusClose.end()) {
    return;
  }
  const std::string sender = std::move(it->second);
  m_pendingDBusClose.erase(it);
  m_internalActionHandlers.erase(id);
  if (m_closeCallback) {
    m_closeCallback(id, reason, sender);
  }
}

bool NotificationManager::close(uint32_t id, CloseReason reason) {
  if (m_suppressedIds.erase(id) > 0) {
    kLog.debug(
        "notification closed #{} reason={}", id,
        (reason == CloseReason::Expired)         ? "expired"
            : (reason == CloseReason::Dismissed) ? "dismissed"
                                                 : "closed"
    );
    return true;
  }

  const auto it = m_idToIndex.find(id);
  if (it == m_idToIndex.end()) {
    if (m_pendingDBusClose.contains(id)) {
      emitPendingDBusClose(id, reason);
      if (reason == CloseReason::Dismissed && !m_keepDismissedInHistory) {
        removeHistoryEntry(id);
      } else {
        const bool hadUnreadBefore = computeHasUnreadNotificationHistory();
        markHistoryClosed(id, reason);
        notifyUnreadStateChangedIfNeeded(hadUnreadBefore);
      }
      return true;
    }
    return false;
  }

  const size_t index = it->second;
  const Notification closed = m_notifications[index];
  const bool hadUnreadBefore = computeHasUnreadNotificationHistory();
  const bool saveHistory = shouldSaveNotificationToHistory(m_filters, closed);
  const bool removeDismissedHistory = reason == CloseReason::Dismissed && !m_keepDismissedInHistory;
  const bool historyHandledUnreadChange = saveHistory && removeDismissedHistory && m_historyIndex.contains(id);
  const char* reasonStr = (reason == CloseReason::Expired) ? "expired"
      : (reason == CloseReason::Dismissed)                 ? "dismissed"
                                                           : "closed";
  kLog.debug("notification {} #{}", reasonStr, id);
  if (saveHistory) {
    if (removeDismissedHistory) {
      removeHistoryEntry(id, reason);
    } else if (m_historyIndex.contains(id)) {
      markHistoryClosed(id, reason);
    } else {
      upsertHistory(closed, false, reason);
    }
  }

  m_notifications.erase(m_notifications.begin() + static_cast<std::ptrdiff_t>(index));
  m_idToIndex.erase(it);

  for (size_t i = index; i < m_notifications.size(); ++i) {
    m_idToIndex[m_notifications[i].id] = i;
  }

  for (auto& [token, cb] : m_eventCallbacks) {
    cb(closed, NotificationEvent::Closed);
  }

  const bool deferDBusClose = saveHistory && reason == CloseReason::Expired && notificationHasInvokableActions(closed);
  // A deferred close stays invokable from history, so its handler must outlive the live notification.
  if (!deferDBusClose || !m_historyIndex.contains(id)) {
    m_internalActionHandlers.erase(id);
  }
  if (deferDBusClose) {
    m_pendingDBusClose.emplace(id, closed.sender);
  } else if (m_closeCallback) {
    m_closeCallback(id, reason, closed.sender);
  }

  if (!historyHandledUnreadChange) {
    notifyUnreadStateChangedIfNeeded(hadUnreadBefore);
  }

  return true;
}

const std::deque<Notification>& NotificationManager::all() const noexcept { return m_notifications; }

const std::deque<NotificationHistoryEntry>& NotificationManager::history() const noexcept { return m_history; }

const NotificationHistoryEntry* NotificationManager::findHistoryEntry(uint32_t id) const noexcept {
  const auto it = m_historyIndex.find(id);
  return it != m_historyIndex.end() && it->second < m_history.size() ? &m_history[it->second] : nullptr;
}

std::uint64_t NotificationManager::changeSerial() const noexcept { return m_changeSerial; }

void NotificationManager::removeHistoryEntry(uint32_t id, std::optional<CloseReason> dbusCloseReason) {
  const auto it = m_historyIndex.find(id);
  if (it == m_historyIndex.end()) {
    return;
  }

  const bool hadUnreadBefore = computeHasUnreadNotificationHistory();
  const CloseReason reason =
      dbusCloseReason.value_or(m_history[it->second].closeReason.value_or(CloseReason::Dismissed));
  emitPendingDBusClose(id, reason);
  m_history.erase(m_history.begin() + static_cast<std::ptrdiff_t>(it->second));
  ++m_changeSerial;
  rebuildHistoryIndex();
  schedulePersistHistory();
  notifyUnreadStateChangedIfNeeded(hadUnreadBefore);
}

void NotificationManager::clearHistory() {
  m_historyCleared = true;
  if (m_history.empty()) {
    return;
  }

  for (const auto& entry : m_history) {
    emitPendingDBusClose(entry.notification.id, entry.closeReason.value_or(CloseReason::Expired));
  }

  m_history.clear();
  m_historyIndex.clear();
  ++m_changeSerial;
  markNotificationHistorySeen();
  schedulePersistHistory();
}

std::vector<uint32_t> NotificationManager::expiredIds() const {
  const auto now = Clock::now();
  std::vector<uint32_t> ids;
  for (const auto& n : m_notifications) {
    if (n.expiryTime && now >= *n.expiryTime) {
      ids.push_back(n.id);
    }
  }
  return ids;
}

int NotificationManager::nextExpiryTimeoutMs() const {
  int expiryMs = -1;
  const auto now = Clock::now();
  for (const auto& n : m_notifications) {
    if (n.expiryTime) {
      const auto ms = std::chrono::ceil<std::chrono::milliseconds>(*n.expiryTime - now).count();
      const int clamped = static_cast<int>(std::max<long long>(0, ms));
      if (expiryMs < 0 || clamped < expiryMs) {
        expiryMs = clamped;
      }
    }
  }
  return expiryMs;
}

void NotificationManager::processExpired() {
  for (const uint32_t id : expiredIds()) {
    close(id, CloseReason::Expired);
  }
}

void NotificationManager::setKeepDismissedInHistory(bool keep) { m_keepDismissedInHistory = keep; }

void NotificationManager::pauseExpiry(uint32_t id) {
  const auto it = m_idToIndex.find(id);
  if (it == m_idToIndex.end()) {
    return;
  }
  m_notifications[it->second].expiryTime.reset();
  m_notifications[it->second].expiryWallClock.reset();
}

void NotificationManager::setHistoryRetentionHours(int hours) {
  m_historyRetentionHours = hours;
  if (hours > 0) {
    m_historyRetentionTimer.startRepeating(std::chrono::seconds(60), [this] { cleanupOldHistoryEntries(); });
  } else {
    m_historyRetentionTimer.stop();
  }
  cleanupOldHistoryEntries();
}

void NotificationManager::resumeExpiry(uint32_t id, int32_t remainingMs) {
  const auto it = m_idToIndex.find(id);
  if (it == m_idToIndex.end()) {
    return;
  }
  if (remainingMs <= 0) {
    m_notifications[it->second].expiryTime = Clock::now();
    m_notifications[it->second].expiryWallClock = WallClock::now();
    return;
  }
  const auto steadyResume = Clock::now();
  const auto wallResume = WallClock::now();
  m_notifications[it->second].expiryTime = steadyResume + std::chrono::milliseconds(remainingMs);
  m_notifications[it->second].expiryWallClock = wallResume + std::chrono::milliseconds(remainingMs);
}

void NotificationManager::setFilters(std::vector<NotificationFilterConfig> filters) {
  m_filters = normalizeNotificationFilters(std::move(filters));
}

const std::vector<NotificationFilterConfig>& NotificationManager::filters() const noexcept { return m_filters; }

NotificationManager::ExternalNotificationDispatch NotificationManager::evaluateExternalDispatch(
    NotificationOrigin origin, Urgency urgency, std::string_view appName, const std::optional<std::string>& category,
    const std::optional<std::string>& desktopEntry, std::string_view summary, std::string_view body, bool transient,
    bool persistInHistory, bool suppressSound
) const {
  ExternalNotificationDispatch dispatch;
  const auto resolved = resolveNotificationFilter(
      m_filters,
      NotificationFilterFields{
          .appName = appName,
          .category = category.has_value() ? std::optional<std::string_view>{*category} : std::nullopt,
          .desktopEntry = desktopEntry.has_value() ? std::optional<std::string_view>{*desktopEntry} : std::nullopt,
          .summary = summary,
          .body = body,
      }
  );
  dispatch.disallowPermanent = resolved.matched && !resolved.allowPermanent;
  if (resolved.matched && !urgencyIsAllowed(resolved.allowedUrgencies, urgency)) {
    dispatch.fullySuppress = true;
    dispatch.showToast = false;
    dispatch.saveHistory = false;
    dispatch.playSound = false;
    return dispatch;
  }
  dispatch.showToast = resolved.showToast;
  // Internal notifications are toast/sound only unless they explicitly opt into history. Filters
  // still apply either way, so a user can silence an opted-in source by app name.
  dispatch.saveHistory = (origin == NotificationOrigin::External || persistInHistory)
      && resolved.saveHistory
      && shouldTrackHistory(origin, urgency, transient, persistInHistory);
  dispatch.playSound = resolved.playSound && dispatch.showToast && !suppressSound;
  dispatch.bypassDnd = resolved.bypassDnd;
  dispatch.fullySuppress = !dispatch.showToast && !dispatch.saveHistory;
  dispatch.overrideDuration = resolved.overrideDuration;
  return dispatch;
}

uint32_t NotificationManager::suppressExternal(std::string_view appName, Urgency urgency) {
  const uint32_t id = m_nextId++;
  m_suppressedIds.insert(id);
  // shortcut: senders rarely close suppressed ids, so only the newest 512 stay closable; raise if that bites.
  m_suppressedOrder.push_back(id);
  if (m_suppressedOrder.size() > 512) {
    m_suppressedIds.erase(m_suppressedOrder.front());
    m_suppressedOrder.pop_front();
  }
  kLog.debug("notification suppressed #{} from=\"{}\" urgency={}", id, appName, urgencyStr(urgency));
  return id;
}

void NotificationManager::setDoNotDisturb(bool enabled) {
  if (m_doNotDisturb == enabled) {
    return;
  }
  m_doNotDisturb = enabled;
  if (m_stateCallback) {
    m_stateCallback();
  }
}

bool NotificationManager::doNotDisturb() const noexcept { return m_doNotDisturb; }

bool NotificationManager::toggleDoNotDisturb() {
  setDoNotDisturb(!m_doNotDisturb);
  return doNotDisturb();
}

void NotificationManager::setStateCallback(StateCallback callback) { m_stateCallback = std::move(callback); }

void NotificationManager::setSoundPlayer(SoundPlayer* soundPlayer) {
  if (soundPlayer == nullptr) {
    m_soundCallback = nullptr;
    return;
  }
  m_soundCallback = [soundPlayer](std::string_view event) { soundPlayer->play(event); };
}

void NotificationManager::setSoundCallback(SoundCallback callback) { m_soundCallback = std::move(callback); }

bool NotificationManager::hasUnreadNotificationHistory() const noexcept {
  return computeHasUnreadNotificationHistory();
}

void NotificationManager::markNotificationHistorySeen() {
  const bool hadUnreadBefore = computeHasUnreadNotificationHistory();
  if (!hadUnreadBefore) {
    return;
  }
  for (auto& entry : m_history) {
    entry.seen = true;
  }
  schedulePersistHistory();
  notifyUnreadStateChangedIfNeeded(hadUnreadBefore);
}

void NotificationManager::schedulePersistHistory() {
  if (m_persistScheduled) {
    return;
  }
  m_persistScheduled = true;
  DeferredCall::callLater([this] {
    m_persistScheduled = false;
    persistHistoryToDisk();
  });
}

namespace {
  std::filesystem::path historyPath() {
    const auto dir = FileUtils::stateDir();
    return dir.empty() ? std::filesystem::path{} : std::filesystem::path(dir) / "notification_history.enc";
  }
} // namespace

bool NotificationManager::hasEncryptedHistory() const {
  const auto path = historyPath();
  std::error_code ec;
  const bool exists = !path.empty() && std::filesystem::exists(path, ec);
  return exists || static_cast<bool>(ec);
}

void NotificationManager::persistHistoryToDisk() {
  const auto path = historyPath();
  if (path.empty() || !m_historyWritable || !m_historyKey) {
    return;
  }
  if (saveNotificationHistoryToFile(path, m_history, m_nextId, m_changeSerial, *m_historyKey)
      && m_historyKeyProvider != nullptr) {
    m_historyKeyProvider->noteEncryptedDataExists();
  }
}

void NotificationManager::syncHistoryPersistence(security::StorageKeyProvider& provider) {
  m_historyKeyProvider = &provider;
  m_historyKey.reset();
  m_historyWritable = false;
  m_historyNeedsRecovery = provider.state() == security::StorageKeyState::MissingKey;
  if (provider.state() != security::StorageKeyState::Ready) {
    loadPersistedHistory();
    return;
  }
  m_historyKey = provider.deriveKey(security::StorageKeyPurpose::NotificationHistory);
  if (!m_historyKey) {
    return;
  }
  loadPersistedHistory();
  if (hasEncryptedHistory()) {
    provider.noteEncryptedDataExists();
  }
  if (m_historyWritable) {
    persistHistoryToDisk();
  }
}

void NotificationManager::loadPersistedHistory() {
  const auto path = historyPath();
  if (path.empty()) {
    return;
  }
  if (!secureNotificationHistory(path)) {
    kLog.warn("could not secure existing notification history");
    return;
  }
  if (!m_historyKey) {
    return;
  }
  std::uint32_t nextId = 1;
  std::uint64_t serial = 0;
  std::deque<NotificationHistoryEntry> loaded;
  if (!loadNotificationHistoryFromFile(path, loaded, nextId, serial, *m_historyKey)) {
    m_historyNeedsRecovery = true;
    kLog.warn("notification persistence disabled; saved history was preserved");
    return;
  }
  m_historyWritable = true;
  m_historyNeedsRecovery = false;
  if (!m_historyLoaded) {
    std::erase_if(loaded, [](const NotificationHistoryEntry& entry) { return !shouldRetainHistoryEntry(entry); });
    if (m_historyCleared) {
      loaded.clear();
    }
    const bool hasSessionNotifications = !m_notifications.empty() || !m_history.empty();
    m_nextId = std::max(m_nextId, nextId);
    m_changeSerial = std::max(m_changeSerial, serial);
    if (hasSessionNotifications) {
      // Restored ids must not collide with notifications received while the keyring was locked.
      for (auto& entry : loaded) {
        entry.notification.id = m_nextId++;
      }
      for (auto& entry : m_history) {
        entry.eventSerial = ++m_changeSerial;
      }
    }
    for (auto& entry : m_history) {
      loaded.push_back(std::move(entry));
    }
    while (loaded.size() > kNotificationHistoryMaxEntries) {
      loaded.pop_front();
    }
    m_history = std::move(loaded);
    m_historyLoaded = true;
    rebuildHistoryIndex();
    cleanupOldHistoryEntries();
    if (m_stateCallback) {
      m_stateCallback();
    }
  }
}

void NotificationManager::retryHistoryPersistence() {
  if (m_historyKeyProvider != nullptr) {
    m_historyKeyProvider->retry();
  }
}

bool NotificationManager::clearEncryptedHistoryForRecovery() {
  m_historyKey.reset();
  m_historyWritable = false;
  const auto path = historyPath();
  if (path.empty()) {
    return false;
  }
  auto legacyPath = path;
  legacyPath.replace_extension(".json");
  std::error_code ec;
  for (const auto& file : {path, legacyPath, std::filesystem::path(legacyPath.string() + ".tmp")}) {
    std::filesystem::remove(file, ec);
    if (ec) {
      return false;
    }
  }
  std::filesystem::remove_all(path.parent_path() / "notification_history_assets", ec);
  if (ec) {
    return false;
  }
  clearHistory();
  m_historyLoaded = true;
  m_historyNeedsRecovery = false;
  if (m_stateCallback) {
    m_stateCallback();
  }
  return true;
}

void NotificationManager::flushPersistedHistory() {
  std::vector<uint32_t> pending;
  pending.reserve(m_pendingDBusClose.size());
  for (const auto& [id, sender] : m_pendingDBusClose) {
    pending.push_back(id);
  }
  for (const uint32_t id : pending) {
    emitPendingDBusClose(id, CloseReason::Expired);
  }
  persistHistoryToDisk();
}
