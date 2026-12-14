#include "secret_prompt/ssh_key.h"
#include "tests/test_check.h"

#include <filesystem>
#include <string>
#include <string_view>

namespace {

  using secret_prompt::keyFromPrompt;
  using secret_prompt::parseKeyPrompt;

  void expectKey(std::string_view prompt, std::string_view path, bool retry) {
    const auto key = parseKeyPrompt(prompt);
    TEST_CHECK(key.has_value());
    TEST_CHECK(key->path == path);
    TEST_CHECK(key->retry == retry);
  }

  void testKeyPrompts() {
    expectKey("Enter passphrase for key '/k/id': ", "/k/id", false);
    expectKey("Enter passphrase for key '/k/it's': ", "/k/it's", false);
    expectKey(R"(Enter passphrase for "/k/a "b"": )", R"(/k/a "b")", false);
    expectKey("Enter passphrase for /k/a:b: ", "/k/a:b", false);
    expectKey("Enter passphrase for /k/id (will confirm each use): ", "/k/id", false);
    expectKey("Bad passphrase, try again for /k/id: ", "/k/id", true);
    expectKey("Bad passphrase, try again for /k/id (will confirm each use): ", "/k/id", true);
  }

  void testOtherPrompts() {
    for (const char* prompt : {
             "",
             ":",
             "Enter PIN for ED25519-SK key /k/id: ",
             "Enter PIN for 'token': ",
             "Enter passphrase for PKCS#11: ",
             "Enter passphrase: ",
             "Enter new passphrase (empty for no passphrase): ",
             "Enter passphrase for \"/k/id\" (empty for no passphrase): ",
             "Enter same passphrase again: ",
             "u@host's password: ",
             "(u@host) Enter passphrase for key '/k/id': ",
             "Password for 'https://u@host': ",
             " Enter passphrase for /k/id: ",
             "Enter passphrase for key '/k/id'",
             "Enter passphrase for key '/k/id: ",
         }) {
      TEST_CHECK(!parseKeyPrompt(prompt));
    }
    // ssh may have cut it.
    TEST_CHECK(parseKeyPrompt("Enter passphrase for key '" + std::string(99, 'x') + "': "));
    TEST_CHECK(!parseKeyPrompt("Enter passphrase for key '" + std::string(100, 'x') + "': "));
  }

  void testKeyFile() {
    const std::string self = std::filesystem::read_symlink("/proc/self/exe").string();
    const auto key = keyFromPrompt("Enter passphrase for " + self + ": ");
    TEST_CHECK(key && key->path == self);

    // Relative, with "." and repeated slashes.
    const auto file = std::filesystem::path(self);
    std::filesystem::current_path(file.parent_path());
    const auto relative = keyFromPrompt("Enter passphrase for .//./" + file.filename().string() + ": ");
    TEST_CHECK(relative && relative->path == self);

    TEST_CHECK(!keyFromPrompt("Enter passphrase for " + self + ".missing: "));
    TEST_CHECK(!keyFromPrompt("Enter passphrase for " + file.parent_path().string() + ": "));
    TEST_CHECK(!keyFromPrompt("Enter passphrase for : "));
  }

} // namespace

int main() {
  testKeyPrompts();
  testOtherPrompts();
  testKeyFile();
  return 0;
}
