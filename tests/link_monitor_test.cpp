#include "net/link_monitor.h"
#include "test_check.h"

#include <arpa/inet.h>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <string>
#include <string_view>
#include <vector>

namespace {

  namespace fs = std::filesystem;

  using Link = LinkMonitor::Link;

  constexpr unsigned int kUp = IFF_UP | IFF_RUNNING;

  // Writes the sysfs nodes the kernel exposes for one interface: the ARP
  // hardware type every net device has, the driver-model link only hardware
  // gets, and the 802.11 phy only a wireless adapter gets.
  void writeInterface(const fs::path& sysClassNet, std::string_view name, int type, bool hasDevice, bool wireless) {
    const fs::path base = sysClassNet / name;
    fs::create_directories(base);
    std::ofstream typeFile{base / "type"};
    typeFile << type << "\n";
    if (hasDevice) {
      fs::create_directories(base / "device");
    }
    if (wireless) {
      fs::create_directories(base / "phy80211");
    }
  }

  Link makeLink(std::string name, unsigned int flags, bool wireless) {
    Link link;
    link.name = std::move(name);
    link.flags = flags;
    link.wireless = wireless;
    return link;
  }

  void checkClassification(const fs::path& sysClassNet) {
    // A renamed wired NIC and a renamed wireless one: neither name carries a
    // hint of what it is, which is exactly the case a prefix test gets wrong.
    writeInterface(sysClassNet, "net0", 1, true, false);
    writeInterface(sysClassNet, "net1", 1, true, true);
    writeInterface(sysClassNet, "lo", 772, false, false);
    writeInterface(sysClassNet, "vpn0", 65534, false, false);
    // A container bridge and one end of a veth pair. Both claim to be Ethernet.
    writeInterface(sysClassNet, "docker0", 1, false, false);
    writeInterface(sysClassNet, "veth9f21c3a", 1, false, false);

    const auto wired = link_monitor::classify("net0", sysClassNet);
    TEST_CHECK(wired.physical);
    TEST_CHECK(!wired.wireless);

    const auto wireless = link_monitor::classify("net1", sysClassNet);
    TEST_CHECK(wireless.physical);
    TEST_CHECK(wireless.wireless);

    // Loopback and a VPN tunnel fail on hardware type.
    TEST_CHECK(!link_monitor::classify("lo", sysClassNet).physical);
    TEST_CHECK(!link_monitor::classify("vpn0", sysClassNet).physical);

    // A bridge and a veth pass hardware type and fail on having no hardware,
    // which is what keeps a container runtime's interfaces out of the bar
    // without naming any of them.
    TEST_CHECK(!link_monitor::classify("docker0", sysClassNet).physical);
    TEST_CHECK(!link_monitor::classify("veth9f21c3a", sysClassNet).physical);

    // An interface that was removed before this read.
    TEST_CHECK(!link_monitor::classify("absent", sysClassNet).physical);
  }

  void checkConnectedFlags() {
    TEST_CHECK(link_monitor::isConnected(kUp));
    TEST_CHECK(link_monitor::isConnected(kUp | IFF_BROADCAST | IFF_MULTICAST));
    // Up but with no carrier: a cable is not in.
    TEST_CHECK(!link_monitor::isConnected(IFF_UP));
    // Administratively down.
    TEST_CHECK(!link_monitor::isConnected(IFF_RUNNING));
    TEST_CHECK(!link_monitor::isConnected(0));
  }

  // One node of a `getifaddrs` list. The list holds one entry for each link
  // (family `AF_PACKET`) and one entry for each address.
  struct FakeEntry {
    std::string name;
    unsigned int flags = 0;
    std::string ipv4; // empty for a link entry
    sockaddr_in address{};
    ifaddrs node{};
  };

  void checkCollectLinks(const fs::path& sysClassNet) {
    std::vector<FakeEntry> entries(6);
    entries[0] = {.name = "lo", .flags = kUp | IFF_LOOPBACK};
    entries[1] = {.name = "net0", .flags = kUp};
    entries[2] = {.name = "net1", .flags = IFF_UP};
    entries[3] = {.name = "lo", .flags = kUp | IFF_LOOPBACK, .ipv4 = "127.0.0.1"};
    entries[4] = {.name = "net0", .flags = kUp, .ipv4 = "192.168.1.20"};
    // A second address on the same link. The first address stays.
    entries[5] = {.name = "net0", .flags = kUp, .ipv4 = "10.0.0.5"};
    for (std::size_t i = 0; i < entries.size(); ++i) {
      FakeEntry& entry = entries[i];
      entry.node.ifa_name = entry.name.data();
      entry.node.ifa_flags = entry.flags;
      if (!entry.ipv4.empty()) {
        entry.address.sin_family = AF_INET;
        TEST_CHECK(inet_pton(AF_INET, entry.ipv4.c_str(), &entry.address.sin_addr) == 1);
        entry.node.ifa_addr = reinterpret_cast<sockaddr*>(&entry.address);
      }
      entry.node.ifa_next = i + 1 < entries.size() ? &entries[i + 1].node : nullptr;
    }

    const auto links = link_monitor::collectLinks(&entries[0].node, sysClassNet);
    // lo is not physical. The other two stay in the order of the kernel.
    TEST_CHECK(links.size() == 2);
    if (links.size() != 2) {
      return;
    }
    TEST_CHECK(links[0].name == "net0");
    TEST_CHECK(!links[0].wireless);
    TEST_CHECK(links[0].connected());
    TEST_CHECK(links[0].ipv4 == "192.168.1.20");
    TEST_CHECK(links[1].name == "net1");
    TEST_CHECK(links[1].wireless);
    TEST_CHECK(!links[1].connected());
    TEST_CHECK(links[1].ipv4.empty());

    TEST_CHECK(link_monitor::collectLinks(nullptr, sysClassNet).empty());
  }

  void checkPrimarySelection() {
    TEST_CHECK(link_monitor::selectPrimary({}, false) == nullptr);

    // Wi-Fi links are never candidates for the wired slot, however many there are.
    const std::vector<Link> wifiOnly{makeLink("net1", kUp, true)};
    TEST_CHECK(link_monitor::selectPrimary(wifiOnly, false) == nullptr);
    TEST_CHECK(link_monitor::selectPrimary(wifiOnly, true) != nullptr);

    // A connected link wins over a link that is earlier in the list. The order
    // does not tell which link carries traffic.
    const std::vector<Link> twoWired{
        makeLink("net0", IFF_UP, false),
        makeLink("builtin", kUp, false),
    };
    const Link* chosen = link_monitor::selectPrimary(twoWired, false);
    TEST_CHECK(chosen != nullptr);
    TEST_CHECK(chosen->name == "builtin");

    // When no wired link is connected, the first wired link is the primary.
    const std::vector<Link> allDown{
        makeLink("net0", IFF_UP, false),
        makeLink("builtin", 0, false),
    };
    const Link* fallback = link_monitor::selectPrimary(allDown, false);
    TEST_CHECK(fallback != nullptr);
    TEST_CHECK(fallback->name == "net0");
  }

} // namespace

int main() {
  char dirTemplate[] = "/tmp/noctalia_link_monitor_test_XXXXXX";
  const char* root = mkdtemp(dirTemplate);
  TEST_CHECK(root != nullptr);
  const fs::path sysClassNet{root};

  checkClassification(sysClassNet);
  checkConnectedFlags();
  checkCollectLinks(sysClassNet);
  checkPrimarySelection();

  std::error_code ec;
  fs::remove_all(sysClassNet, ec);
  return EXIT_SUCCESS;
}
