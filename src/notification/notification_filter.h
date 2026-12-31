#pragma once

#include "config/config_types.h"
#include "notification.h"

#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

struct NotificationFilterFields {
  std::string_view appName;
  std::optional<std::string_view> category;
  std::optional<std::string_view> desktopEntry;
  std::string_view summary;
  std::string_view body;
  Urgency urgency = Urgency::Normal;
};

struct ResolvedNotificationFilter {
  bool showToast = true;
  bool saveHistory = true;
  bool playSound = true;
  bool bypassDnd = false;
  bool allowPermanent = true;
  std::optional<std::int32_t> overrideDuration;
  /// Empty = all urgencies allowed for this filter.
  std::unordered_set<Urgency> allowedUrgencies;
  bool matched = false;
};

std::string normalizeNotificationMatchToken(const std::string& token);

bool notificationMatchesToken(std::string_view token, const NotificationFilterFields& fields);

std::vector<std::string> normalizeNotificationMatchTokens(const std::vector<std::string>& tokens);

bool notificationMatchesTokens(const std::vector<std::string>& tokens, const NotificationFilterFields& fields);

std::vector<NotificationFilterConfig> normalizeNotificationFilters(std::vector<NotificationFilterConfig> filters);

ResolvedNotificationFilter
resolveNotificationFilter(const std::vector<NotificationFilterConfig>& filters, const NotificationFilterFields& fields);

void normalizeNotificationFilterNames(std::vector<NotificationFilterConfig>& filters);

/// Empty result means all urgencies are allowed.
std::unordered_set<Urgency> normalizeAllowedUrgencies(const std::vector<std::string>& values);

/// Canonical config form: empty vector when all three levels are allowed.
std::vector<std::string> normalizeFilterAllowedUrgencyStrings(const std::vector<std::string>& values);

bool urgencyIsAllowed(const std::unordered_set<Urgency>& allowed, Urgency urgency) noexcept;

// Deprecated aliases kept for existing call sites/tests.
inline std::vector<std::string> normalizeNotificationBlacklist(const std::vector<std::string>& blacklist) {
  return normalizeNotificationMatchTokens(blacklist);
}

inline bool
notificationMatchesBlacklist(const std::vector<std::string>& blacklist, const NotificationFilterFields& fields) {
  return notificationMatchesTokens(blacklist, fields);
}
