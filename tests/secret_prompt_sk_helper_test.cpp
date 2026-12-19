#include "secret_prompt/sk_helper.h"
#include "tests/test_check.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

namespace {

  using secret_prompt::findChild;
  using secret_prompt::parseStat;

  void testParseStat() {
    const auto plain = parseStat("4242 (ssh-sk-helper) S 4100 4242 4100 0 -1 4194560 ...");
    TEST_CHECK(plain && plain->first == 4100 && plain->second == "ssh-sk-helper");

    // A name with spaces and parentheses ends at the last ')'.
    const auto odd = parseStat("7 (a) b (c)) R 1 7 7 0");
    TEST_CHECK(odd && odd->first == 1 && odd->second == "a) b (c)");

    TEST_CHECK(!parseStat(""));
    TEST_CHECK(!parseStat("1 (x"));
    TEST_CHECK(!parseStat("1 (x) S"));
    TEST_CHECK(!parseStat("1 (x) S notanumber"));
  }

  void writeStat(const std::filesystem::path& root, const std::string& pid, const std::string& stat) {
    std::filesystem::create_directories(root / pid);
    std::ofstream(root / pid / "stat") << stat;
  }

  void testFindChild() {
    char pattern[] = "/tmp/sk_helper_test.XXXXXX";
    const char* made = ::mkdtemp(pattern);
    TEST_CHECK(made != nullptr);
    const std::filesystem::path root(made);

    writeStat(root, "100", "100 (ssh-agent) S 1 100 100 0");
    writeStat(root, "200", "200 (noctalia-askpas) S 100 200 100 0"); // the agent's other child
    writeStat(root, "300", "300 (ssh-sk-helper) S 999 300 999 0");   // another agent's helper
    writeStat(root, "400", "400 (ssh-sk-helper) S 100 400 100 0");
    std::filesystem::create_directories(root / "self");           // not a pid
    std::filesystem::create_directories(root / "500");            // gone: no stat
    writeStat(root, "12ab", "12 (ssh-sk-helper) S 100 12 100 0"); // not a pid either

    const auto found = findChild(100, secret_prompt::kSkHelperName, root.string());
    TEST_CHECK(found && *found == 400);
    TEST_CHECK(!findChild(1, secret_prompt::kSkHelperName, root.string()));
    TEST_CHECK(!findChild(100, "ssh-pkcs11-helper", root.string()));
    TEST_CHECK(!findChild(100, secret_prompt::kSkHelperName, (root / "missing").string()));

    std::filesystem::remove_all(root);
  }

} // namespace

int main() {
  testParseStat();
  testFindChild();
  return 0;
}
