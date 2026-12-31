#include "compositors/zoolander/zoolander_keyboard_backend.h"

#include "compositors/unix_socket.h"
#include "core/log.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <poll.h>
#include <ranges>
#include <string_view>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>

namespace {

  constexpr Logger kLog("keyboard_zoolander");

  constexpr std::string_view kGreeting = "ZLCTL 1";
  constexpr std::string_view kSubscribeRequest = "watch-keyboard-layout\n";
  constexpr std::string_view kOkLayoutPrefix = "OK keyboard-layout ";
  constexpr std::string_view kEventLayoutPrefix = "EVENT keyboard-layout ";
  constexpr std::string_view kErrUnknownCommand = "ERR unknown command";
  constexpr std::size_t kMaxReadBufferBytes = 65536;
  constexpr auto kReconnectMax = std::chrono::seconds(30);

  std::string controlSocketPath() {
    const char* runtimeDir = std::getenv("XDG_RUNTIME_DIR");
    const char* waylandDisplay = std::getenv("WAYLAND_DISPLAY");
    if (runtimeDir == nullptr || runtimeDir[0] == '\0' || waylandDisplay == nullptr || waylandDisplay[0] == '\0') {
      return {};
    }

    const auto displayName = std::filesystem::path(waylandDisplay).filename().string();
    if (displayName.empty()) {
      return {};
    }
    return (std::filesystem::path(runtimeDir) / ("zoolander-" + displayName + ".sock")).string();
  }

  [[nodiscard]] bool parseLayoutPayload(std::string_view payload, std::uint32_t& group, std::string& name) {
    const std::size_t tab = payload.find('\t');
    if (tab == std::string_view::npos || tab == 0) {
      return false;
    }
    const std::string_view groupText = payload.substr(0, tab);
    if (!std::ranges::all_of(groupText, [](unsigned char ch) { return ch >= '0' && ch <= '9'; })) {
      return false;
    }
    const auto [end, error] = std::from_chars(groupText.data(), groupText.data() + groupText.size(), group);
    if (error != std::errc{} || end != groupText.data() + groupText.size()) {
      return false;
    }
    name.assign(payload.substr(tab + 1));
    return true;
  }

} // namespace

ZoolanderKeyboardBackend::ZoolanderKeyboardBackend() : ZoolanderKeyboardBackend(controlSocketPath()) {}

ZoolanderKeyboardBackend::ZoolanderKeyboardBackend(std::string socketPath) : m_socketPath(std::move(socketPath)) {}

ZoolanderKeyboardBackend::~ZoolanderKeyboardBackend() { cleanup(); }

bool ZoolanderKeyboardBackend::isAvailable() const noexcept { return m_layoutName.has_value(); }

std::optional<KeyboardLayoutState> ZoolanderKeyboardBackend::layoutState() const {
  if (!m_layoutName.has_value()) {
    return std::nullopt;
  }
  return KeyboardLayoutState{{*m_layoutName}, 0};
}

std::optional<std::string> ZoolanderKeyboardBackend::currentLayoutName() const { return m_layoutName; }

std::optional<std::uint32_t> ZoolanderKeyboardBackend::currentGroup() const noexcept { return m_group; }

bool ZoolanderKeyboardBackend::connectSocket() {
  if (m_fd >= 0) {
    return true;
  }
  if (m_unsupported) {
    return false;
  }
  if (m_nextConnectAt != Clock::time_point{} && Clock::now() < m_nextConnectAt) {
    return false;
  }
  if (m_socketPath.empty() || m_socketPath.size() >= sizeof(sockaddr_un{}.sun_path)) {
    return false;
  }

  const int fd = compositors::connectUnixSocket(m_socketPath, SOCK_NONBLOCK);
  if (fd < 0) {
    scheduleReconnect();
    return false;
  }
  m_fd = fd;
  m_greeted = false;
  m_subscribed = false;
  m_writeBuffer.assign(kSubscribeRequest);
  m_writeOffset = 0;
  m_readBuffer.clear();
  m_nextConnectAt = {};
  if (!flushWrite()) {
    disconnect(false);
    return false;
  }
  return true;
}

void ZoolanderKeyboardBackend::setChangeCallback(ChangeCallback callback) { m_changeCallback = std::move(callback); }

short ZoolanderKeyboardBackend::pollEvents() const noexcept {
  short events = POLLIN | POLLHUP | POLLERR;
  if (m_writeOffset < m_writeBuffer.size()) {
    events = static_cast<short>(events | POLLOUT);
  }
  return events;
}

int ZoolanderKeyboardBackend::pollTimeoutMs() const noexcept {
  if (m_fd >= 0 || m_unsupported || m_nextConnectAt == Clock::time_point{}) {
    return -1;
  }
  const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(m_nextConnectAt - Clock::now()).count();
  return static_cast<int>(std::clamp<std::int64_t>(remaining, 0, std::numeric_limits<int>::max()));
}

void ZoolanderKeyboardBackend::dispatchPoll(short revents) {
  if (m_fd >= 0 && revents != 0) {
    if (m_writeOffset < m_writeBuffer.size() && (revents & POLLOUT) != 0 && !flushWrite()) {
      disconnect(true);
    }
    if (m_fd >= 0 && (revents & (POLLIN | POLLHUP)) != 0) {
      readSocket();
    } else if (m_fd >= 0 && (revents & (POLLERR | POLLNVAL)) != 0) {
      disconnect(true);
    }
  }
  if (m_fd < 0 && !m_unsupported && m_nextConnectAt != Clock::time_point{} && Clock::now() >= m_nextConnectAt) {
    (void)connectSocket();
  }
}

void ZoolanderKeyboardBackend::cleanup() {
  if (m_fd >= 0) {
    ::close(m_fd);
    m_fd = -1;
  }
  m_greeted = false;
  m_subscribed = false;
  m_unsupported = false;
  m_writeBuffer.clear();
  m_writeOffset = 0;
  m_readBuffer.clear();
  m_group.reset();
  m_layoutName.reset();
  m_nextConnectAt = {};
  m_backoff = std::chrono::seconds(1);
  m_changeCallback = {};
}

bool ZoolanderKeyboardBackend::flushWrite() {
  while (m_writeOffset < m_writeBuffer.size()) {
    const ssize_t count =
        ::send(m_fd, m_writeBuffer.data() + m_writeOffset, m_writeBuffer.size() - m_writeOffset, MSG_NOSIGNAL);
    if (count > 0) {
      m_writeOffset += static_cast<std::size_t>(count);
      continue;
    }
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      return true;
    }
    return false;
  }
  m_writeBuffer.clear();
  m_writeOffset = 0;
  return true;
}

void ZoolanderKeyboardBackend::readSocket() {
  bool layoutChanged = false;
  std::array<char, 4096> buffer{};
  while (m_fd >= 0) {
    const ssize_t count = ::recv(m_fd, buffer.data(), buffer.size(), 0);
    if (count > 0) {
      m_readBuffer.insert(m_readBuffer.end(), buffer.begin(), buffer.begin() + count);
      if (m_readBuffer.size() > kMaxReadBufferBytes) {
        disconnect(true);
        return;
      }
      if (!handleLines(layoutChanged)) {
        return;
      }
      continue;
    }
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      break;
    }
    disconnect(true);
    return;
  }
  if (layoutChanged && m_fd >= 0) {
    notifyChanged();
  }
}

bool ZoolanderKeyboardBackend::handleLines(bool& layoutChanged) {
  std::size_t start = 0;
  for (std::size_t i = 0; i < m_readBuffer.size(); ++i) {
    if (m_readBuffer[i] != '\n') {
      continue;
    }
    std::string_view line(m_readBuffer.data() + start, i - start);
    start = i + 1;
    if (line.ends_with('\r')) {
      line.remove_suffix(1);
    }
    if (!line.empty() && !handleLine(line, layoutChanged)) {
      return false;
    }
  }
  m_readBuffer.erase(m_readBuffer.begin(), m_readBuffer.begin() + static_cast<std::ptrdiff_t>(start));
  return true;
}

bool ZoolanderKeyboardBackend::handleLine(std::string_view line, bool& layoutChanged) {
  if (!m_greeted) {
    if (line != kGreeting) {
      kLog.warn("unexpected zoolander control greeting");
      disconnect(true);
      return false;
    }
    m_greeted = true;
    return true;
  }

  if (!m_subscribed) {
    if (line == kErrUnknownCommand) {
      kLog.info("zoolander control socket does not support watch-keyboard-layout; falling back to Wayland seat");
      m_unsupported = true;
      disconnect(true);
      return false;
    }
    if (line.starts_with("ERR ")) {
      kLog.debug("zoolander keyboard-layout watch unavailable ({}); retrying", line);
      disconnect(true);
      return false;
    }
    if (!line.starts_with(kOkLayoutPrefix)) {
      kLog.warn("unexpected zoolander watch-keyboard-layout reply");
      disconnect(true);
      return false;
    }

    std::uint32_t group = 0;
    std::string name;
    if (!parseLayoutPayload(line.substr(kOkLayoutPrefix.size()), group, name)) {
      kLog.warn("malformed zoolander watch-keyboard-layout reply");
      disconnect(true);
      return false;
    }
    m_subscribed = true;
    m_backoff = std::chrono::seconds(1);
    if (applyLayout(group, std::move(name))) {
      layoutChanged = true;
    }
    return true;
  }

  if (line.starts_with("ERR ")) {
    disconnect(true);
    return false;
  }
  if (!line.starts_with(kEventLayoutPrefix)) {
    return true;
  }

  std::uint32_t group = 0;
  std::string name;
  if (!parseLayoutPayload(line.substr(kEventLayoutPrefix.size()), group, name)) {
    return true;
  }
  if (applyLayout(group, std::move(name))) {
    layoutChanged = true;
  }
  return true;
}

bool ZoolanderKeyboardBackend::applyLayout(std::uint32_t group, std::string name) {
  std::optional<std::string> nextName = name.empty() ? std::nullopt : std::optional<std::string>(std::move(name));
  const bool nameChanged = m_layoutName != nextName;
  m_group = group;
  m_layoutName = std::move(nextName);
  return nameChanged;
}

void ZoolanderKeyboardBackend::disconnect(bool notify) {
  const bool hadState = m_layoutName.has_value();
  if (m_fd >= 0) {
    ::close(m_fd);
    m_fd = -1;
  }
  m_greeted = false;
  m_subscribed = false;
  m_writeBuffer.clear();
  m_writeOffset = 0;
  m_readBuffer.clear();
  m_group.reset();
  m_layoutName.reset();
  if (m_unsupported) {
    m_nextConnectAt = {};
  } else {
    scheduleReconnect();
  }
  if (notify && hadState) {
    notifyChanged();
  }
}

void ZoolanderKeyboardBackend::scheduleReconnect() {
  m_nextConnectAt = Clock::now() + m_backoff;
  m_backoff = std::min(m_backoff * 2, kReconnectMax);
}

void ZoolanderKeyboardBackend::notifyChanged() {
  if (m_changeCallback) {
    m_changeCallback();
  }
}
