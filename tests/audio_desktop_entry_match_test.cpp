#include "shell/control_center/tabs/audio_tab.h"
#include "system/desktop_entry.h"
#include "tests/test_check.h"

#include <vector>

namespace {

  void testDesktopEntryMatchingPrefersExactNameAndAppSuffixOverVendorPrefix() {
    // Entries are sorted alphabetically by name, matching DesktopEntry cache order.
    DesktopEntry luciole;
    luciole.id = "dev.noctalia.luciole";
    luciole.name = "Luciole";
    luciole.icon = "dev.noctalia.luciole";

    DesktopEntry noctalia;
    noctalia.id = "dev.noctalia.Noctalia";
    noctalia.name = "Noctalia";
    noctalia.icon = "noctalia";

    DesktopEntry nautilus;
    nautilus.id = "org.gnome.Nautilus";
    nautilus.name = "Files";
    nautilus.icon = "org.gnome.Nautilus";

    DesktopEntry gnomeTerminal;
    gnomeTerminal.id = "org.gnome.Terminal";
    gnomeTerminal.name = "Terminal";
    gnomeTerminal.icon = "org.gnome.Terminal";

    DesktopEntry workProfile;
    workProfile.id = "work-profile";
    workProfile.name = "AAA Work Profile";
    workProfile.icon = "librewolf";

    DesktopEntry librewolf;
    librewolf.id = "librewolf";
    librewolf.name = "LibreWolf";
    librewolf.icon = "librewolf";

    const std::vector<DesktopEntry> entries{workProfile, nautilus, librewolf, luciole, noctalia, gnomeTerminal};

    // Exact name / reverse-DNS app suffix ("Noctalia") beats vendor-prefix match ("dev.noctalia.luciole").
    const DesktopEntry* matchedNoctalia = AudioTab::matchDesktopEntryByTerm("Noctalia", entries);
    TEST_CHECK(matchedNoctalia != nullptr && matchedNoctalia->id == "dev.noctalia.Noctalia");

    // Exact reverse-DNS app suffix ("nautilus") matches even when Name is "Files".
    const DesktopEntry* matchedNautilus = AudioTab::matchDesktopEntryByTerm("nautilus", entries);
    TEST_CHECK(matchedNautilus != nullptr && matchedNautilus->id == "org.gnome.Nautilus");

    // Exact id ("librewolf") still beats an earlier entry sharing Icon=librewolf.
    const DesktopEntry* matchedLibrewolf = AudioTab::matchDesktopEntryByTerm("librewolf", entries);
    TEST_CHECK(matchedLibrewolf != nullptr && matchedLibrewolf->id == "librewolf");
  }

} // namespace

int main() {
  testDesktopEntryMatchingPrefersExactNameAndAppSuffixOverVendorPrefix();
  return 0;
}
