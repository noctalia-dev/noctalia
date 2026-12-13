#pragma once

#include "core/poll_source.h"

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

struct ifaddrs;

// The kernel's view of the network links on this machine.
//
// A supplicant backend (iwd, wpa_supplicant) knows only 802.11. It knows
// nothing about wired links and nothing about the addresses on a link. The
// kernel knows both, whichever program configures the links: systemd-networkd,
// the DHCP client in iwd, dhcpcd, or a manual `ip` command. An rtnetlink socket
// tells when a link or an IPv4 address changes, and `getifaddrs` gives the
// new state.
//
// A backend contains this monitor. The monitor is not a backend: it has no
// connection to activate and no network to join.
class LinkMonitor final : public PollSource {
public:
  struct Link {
    std::string name;
    std::string ipv4;       // dotted-quad of the first IPv4 address; empty if none
    unsigned int flags = 0; // the `IFF_*` flags of the interface
    bool wireless = false;

    [[nodiscard]] bool connected() const noexcept;
    bool operator==(const Link&) const = default;
  };

  using ChangeCallback = std::function<void()>;

  // Throws `std::system_error` when the rtnetlink socket cannot be opened.
  LinkMonitor();
  ~LinkMonitor() override;

  LinkMonitor(const LinkMonitor&) = delete;
  LinkMonitor& operator=(const LinkMonitor&) = delete;

  // Called only when the list of links changes.
  void setChangeCallback(ChangeCallback callback);
  void refresh();

  [[nodiscard]] const std::vector<Link>& links() const noexcept { return m_links; }
  [[nodiscard]] const Link* primaryWired() const noexcept;
  [[nodiscard]] const Link* findLink(std::string_view name) const noexcept;

  void dispatch(const std::vector<pollfd>& fds, std::size_t startIdx) override;

protected:
  void doAddPollFds(std::vector<pollfd>& fds) override;

private:
  int m_fd = -1;
  std::vector<Link> m_links;
  ChangeCallback m_changeCallback;
};

namespace link_monitor {

  // True when the link is administratively up and its operational state lets
  // it carry traffic. For a wired link, this means that a cable is in.
  //
  // This does not tell if a link is one to show: loopback is always up.
  // Classify first and test the flags second. If not, lo becomes the primary
  // wired link on a host with no cable in.
  [[nodiscard]] bool isConnected(unsigned int flags) noexcept;

  struct Classification {
    bool physical = false; // a real adapter, not loopback, a tunnel, or a software device
    bool wireless = false; // the kernel gave it an 802.11 phy
  };

  // Classifies by what the kernel says the interface is, never by its name.
  // A name-prefix test gives the wrong result on a host that renames its NICs,
  // and renaming is the usual way to get stable names from systemd.link or udev.
  [[nodiscard]] Classification
  classify(std::string_view ifname, const std::filesystem::path& sysClassNet = "/sys/class/net");

  // Makes one `Link` for each physical interface in a `getifaddrs` list.
  [[nodiscard]] std::vector<LinkMonitor::Link>
  collectLinks(const ifaddrs* head, const std::filesystem::path& sysClassNet = "/sys/class/net");

  // Prefers a connected link of the given kind. If no link of that kind is
  // connected, returns the first link of that kind.
  [[nodiscard]] const LinkMonitor::Link*
  selectPrimary(const std::vector<LinkMonitor::Link>& links, bool wireless) noexcept;

} // namespace link_monitor
