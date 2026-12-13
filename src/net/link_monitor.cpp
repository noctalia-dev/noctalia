#include "net/link_monitor.h"

#include "core/log.h"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <fstream>
#include <ifaddrs.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netinet/in.h>
#include <optional>
#include <string>
#include <sys/socket.h>
#include <system_error>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

  constexpr Logger kLog("link_monitor");

  constexpr int kArphrdEther = 1;

  std::optional<int> readIntFile(const std::filesystem::path& path) {
    std::ifstream in{path};
    if (!in) {
      return std::nullopt;
    }
    std::string text;
    if (!std::getline(in, text)) {
      return std::nullopt;
    }
    int value = 0;
    const char* first = text.data();
    const char* last = first + text.size();
    if (std::from_chars(first, last, value).ec != std::errc{}) {
      return std::nullopt;
    }
    return value;
  }

} // namespace

bool LinkMonitor::Link::connected() const noexcept { return link_monitor::isConnected(flags); }

LinkMonitor::LinkMonitor() {
  m_fd = ::socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_ROUTE);
  if (m_fd < 0) {
    throw std::system_error(errno, std::generic_category(), "rtnetlink socket");
  }
  sockaddr_nl address{};
  address.nl_family = AF_NETLINK;
  address.nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR;
  if (::bind(m_fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
    const int error = errno;
    ::close(m_fd);
    m_fd = -1;
    throw std::system_error(error, std::generic_category(), "rtnetlink bind");
  }

  refresh();
}

LinkMonitor::~LinkMonitor() {
  if (m_fd >= 0) {
    ::close(m_fd);
  }
}

void LinkMonitor::setChangeCallback(ChangeCallback callback) { m_changeCallback = std::move(callback); }

void LinkMonitor::doAddPollFds(std::vector<pollfd>& fds) {
  if (m_fd >= 0) {
    fds.push_back({.fd = m_fd, .events = POLLIN, .revents = 0});
  }
}

void LinkMonitor::dispatch(const std::vector<pollfd>& fds, std::size_t startIdx) {
  if (m_fd < 0 || startIdx >= fds.size() || (fds[startIdx].revents & POLLIN) == 0) {
    return;
  }

  // The messages only tell that something changed. Read all of them, then
  // read the full state one time: one DHCP lease can send many messages.
  std::array<char, 8192> buffer{};
  while (true) {
    const ssize_t received = ::recv(m_fd, buffer.data(), buffer.size(), MSG_DONTWAIT);
    if (received >= 0) {
      continue;
    }
    // ENOBUFS tells that the kernel dropped messages. The refresh below reads
    // the full state, so the lost messages are not necessary.
    if (errno == EINTR || errno == ENOBUFS) {
      continue;
    }
    if (errno != EAGAIN && errno != EWOULDBLOCK) {
      kLog.warn("rtnetlink recv failed: {}", std::strerror(errno));
    }
    break;
  }

  const std::vector<Link> previous = m_links;
  refresh();
  if (m_links != previous && m_changeCallback) {
    m_changeCallback();
  }
}

void LinkMonitor::refresh() {
  ifaddrs* head = nullptr;
  if (getifaddrs(&head) != 0) {
    kLog.warn("getifaddrs failed: {}", std::strerror(errno));
    return;
  }
  m_links = link_monitor::collectLinks(head);
  freeifaddrs(head);
}

const LinkMonitor::Link* LinkMonitor::primaryWired() const noexcept {
  return link_monitor::selectPrimary(m_links, false);
}

const LinkMonitor::Link* LinkMonitor::findLink(std::string_view name) const noexcept {
  const auto it = std::ranges::find(m_links, name, &Link::name);
  return it == m_links.end() ? nullptr : &*it;
}

namespace link_monitor {

  bool isConnected(unsigned int flags) noexcept { return (flags & IFF_UP) != 0 && (flags & IFF_RUNNING) != 0; }

  Classification classify(std::string_view ifname, const std::filesystem::path& sysClassNet) {
    const std::filesystem::path base = sysClassNet / ifname;
    std::error_code ec;

    Classification classification;
    // Two tests together, because one test alone is not sufficient. The
    // hardware type removes loopback (`ARPHRD_LOOPBACK`) and the tunnels that a
    // VPN adds (`ARPHRD_NONE`). But bridges, veth and tap devices all show
    // `ARPHRD_ETHER`, the same as a real NIC. They do not have the
    // driver-model link that all hardware has, so require that link too. Then
    // no list of virtual name prefixes is necessary.
    classification.physical =
        readIntFile(base / "type") == kArphrdEther && std::filesystem::exists(base / "device", ec);
    // cfg80211 drivers make `phy80211`. Some older drivers make only the
    // wireless-extensions node `wireless`.
    classification.wireless =
        std::filesystem::exists(base / "phy80211", ec) || std::filesystem::exists(base / "wireless", ec);
    return classification;
  }

  std::vector<LinkMonitor::Link> collectLinks(const ifaddrs* head, const std::filesystem::path& sysClassNet) {
    std::vector<LinkMonitor::Link> links;
    // Index into `links`, or -1 for an interface that is not physical.
    std::unordered_map<std::string, int> seen;

    for (const ifaddrs* ifa = head; ifa != nullptr; ifa = ifa->ifa_next) {
      if (ifa->ifa_name == nullptr) {
        continue;
      }
      auto [entry, inserted] = seen.try_emplace(ifa->ifa_name, -1);
      if (inserted) {
        const auto classification = classify(ifa->ifa_name, sysClassNet);
        if (classification.physical) {
          LinkMonitor::Link link;
          link.name = ifa->ifa_name;
          link.flags = ifa->ifa_flags;
          link.wireless = classification.wireless;
          entry->second = static_cast<int>(links.size());
          links.push_back(std::move(link));
        }
      }
      if (entry->second < 0) {
        continue;
      }

      LinkMonitor::Link& link = links[static_cast<std::size_t>(entry->second)];
      if (ifa->ifa_addr == nullptr || ifa->ifa_addr->sa_family != AF_INET || !link.ipv4.empty()) {
        continue;
      }
      std::array<char, INET_ADDRSTRLEN> text{};
      const auto* address = reinterpret_cast<const sockaddr_in*>(ifa->ifa_addr);
      if (inet_ntop(AF_INET, &address->sin_addr, text.data(), text.size()) != nullptr) {
        // The first address stays. The UI has space for one address only.
        link.ipv4 = text.data();
      }
    }
    return links;
  }

  const LinkMonitor::Link* selectPrimary(const std::vector<LinkMonitor::Link>& links, bool wireless) noexcept {
    const LinkMonitor::Link* fallback = nullptr;
    for (const auto& link : links) {
      if (link.wireless != wireless) {
        continue;
      }
      if (link.connected()) {
        return &link;
      }
      if (fallback == nullptr) {
        fallback = &link;
      }
    }
    return fallback;
  }

} // namespace link_monitor
