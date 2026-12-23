#include "secret_prompt/prompt_queue.h"
#include "tests/test_check.h"

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

  namespace fs = std::filesystem;
  using secret_prompt::PromptKind;
  using secret_prompt::PromptOrigin;
  using secret_prompt::PromptQueue;
  using secret_prompt::QueuedPrompt;

  constexpr const char* kIdA = "0123456789abcdef0123456789abcdef";
  constexpr const char* kIdB = "fedcba9876543210fedcba9876543210";

  class TempDir {
  public:
    TempDir() {
      std::string pattern = (fs::temp_directory_path() / "noctalia-secret-prompt-XXXXXX").string();
      const char* made = ::mkdtemp(pattern.data());
      TEST_CHECK(made != nullptr);
      m_path = made;
    }
    ~TempDir() {
      std::error_code ec;
      fs::remove_all(m_path, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    [[nodiscard]] const fs::path& path() const { return m_path; }

  private:
    fs::path m_path;
  };

  // A client's private directory, as noctalia-pinentry makes it.
  fs::path makeClientDir(const TempDir& base, const char* id, mode_t mode = 0700) {
    const fs::path dir = base.path() / id;
    TEST_CHECK(::mkdir(dir.c_str(), mode) == 0);
    TEST_CHECK(::chmod(dir.c_str(), mode) == 0);
    return dir;
  }

  std::string request(const char* id, const char* extra = "") {
    return std::string(R"({"id":")") + id + R"(","origin":"gpg","kind":"pin","description":"Unlock")" + extra + "}";
  }

  std::optional<std::string> readFile(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
      return std::nullopt;
    }
    return std::string(std::istreambuf_iterator<char>(file), {});
  }

  void testParse() {
    QueuedPrompt prompt;
    TEST_CHECK(PromptQueue::parseRequest(request(kIdA), prompt));
    TEST_CHECK(prompt.id == kIdA);
    TEST_CHECK(prompt.request.kind == PromptKind::Pin);
    TEST_CHECK(prompt.request.origin == PromptOrigin::Gpg);
    TEST_CHECK(prompt.request.description == "Unlock");

    // Ids are the client's 16 random bytes: nothing that could name another path.
    for (const char* id : {"", "../../etc", "0123456789ABCDEF0123456789ABCDEF", "0123456789abcdef"}) {
      TEST_CHECK(!PromptQueue::parseRequest(request(id), prompt));
    }
    TEST_CHECK(!PromptQueue::parseRequest("not json", prompt));
    TEST_CHECK(!PromptQueue::parseRequest(R"({"id":"0123456789abcdef0123456789abcdef","kind":"other"})", prompt));

    // A GnuPG secret is always masked and answerable; ssh may ask for a visible answer.
    TEST_CHECK(PromptQueue::parseRequest(request(kIdA, R"(,"visible":true,"no_buttons":true)"), prompt));
    TEST_CHECK(!prompt.request.visibleInput && !prompt.request.noButtons);
    const std::string ssh =
        std::string(R"({"id":")") + kIdA + R"(","origin":"ssh","kind":"pin","visible":true,"repeat":"yes"})";
    TEST_CHECK(PromptQueue::parseRequest(ssh, prompt));
    TEST_CHECK(prompt.request.origin == PromptOrigin::Ssh && prompt.request.visibleInput);
    // Wrong types read as absent.
    TEST_CHECK(!prompt.request.wantsRepeat);
    // Only a secret is asked twice.
    const std::string confirm =
        std::string(R"({"id":")") + kIdA + R"(","kind":"confirm","repeat":true,"description":7})";
    TEST_CHECK(PromptQueue::parseRequest(confirm, prompt));
    TEST_CHECK(prompt.request.kind == PromptKind::Confirm && !prompt.request.wantsRepeat);
    TEST_CHECK(prompt.request.description.empty());

    // BiDi override and ASCII control characters are stripped to prevent prompt spoofing.
    const std::string spoof = std::string(R"({"id":")")
        + kIdA
        + R"(","origin":"ssh","kind":"pin","title":"Host \u202emoc.buhtig","description":"Line1\n\u202eEvil\u0007"})";
    TEST_CHECK(PromptQueue::parseRequest(spoof, prompt));
    TEST_CHECK(prompt.request.title == "Host moc.buhtig");
    TEST_CHECK(prompt.request.description == "Line1\nEvil");

    // Only a masked secret may be saved in the keyring.
    TEST_CHECK(PromptQueue::parseRequest(request(kIdA, R"(,"save":true,"save_label":"Keep")"), prompt));
    TEST_CHECK(prompt.request.offerSave && prompt.request.saveLabel == "Keep");
    const std::string visible =
        std::string(R"({"id":")") + kIdA + R"(","origin":"ssh","kind":"pin","visible":true,"save":true})";
    TEST_CHECK(PromptQueue::parseRequest(visible, prompt) && !prompt.request.offerSave);
    const std::string confirmSave = std::string(R"({"id":")") + kIdA + R"(","kind":"confirm","save":true})";
    TEST_CHECK(PromptQueue::parseRequest(confirmSave, prompt) && !prompt.request.offerSave);
  }

  void testSave() {
    const TempDir base;
    PromptQueue queue(base.path().string());
    // "Save" only goes back for a request that offered it.
    const fs::path offered = makeClientDir(base, kIdA);
    TEST_CHECK(queue.onRequest(request(kIdA, R"(,"save":true)")) == "ok\n");
    std::string value = "x";
    queue.answer(value, true);
    TEST_CHECK(readFile(offered / "reply") == "ok save\nx");
    const fs::path plain = makeClientDir(base, kIdB);
    TEST_CHECK(queue.onRequest(request(kIdB)) == "ok\n");
    value = "y";
    queue.answer(value, true);
    TEST_CHECK(readFile(plain / "reply") == "ok\ny");
  }

  void testAnswer() {
    const TempDir base;
    const fs::path dir = makeClientDir(base, kIdA);
    PromptQueue queue(base.path().string());
    int changes = 0;
    queue.setChangedCallback([&changes] { ++changes; });

    TEST_CHECK(queue.onRequest(request(kIdA)) == "ok\n");
    TEST_CHECK(changes == 1);
    TEST_CHECK(readFile(dir / "ack") == "1");
    TEST_CHECK(queue.current() != nullptr && queue.current()->id == kIdA);
    TEST_CHECK(queue.onRequest(request(kIdA)).starts_with("error:"));

    std::string value = "sé\ncret";
    queue.answer(value);
    TEST_CHECK(value.empty());
    TEST_CHECK(queue.empty());
    TEST_CHECK(changes == 2);
    TEST_CHECK(readFile(dir / "reply") == "ok\nsé\ncret");
    TEST_CHECK(!fs::exists(dir / "reply.tmp"));
    struct stat st{};
    TEST_CHECK(::stat((dir / "reply").c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
  }

  void testConfirmCancelAndOrder() {
    const TempDir base;
    const fs::path dirA = makeClientDir(base, kIdA);
    const fs::path dirB = makeClientDir(base, kIdB);
    PromptQueue queue(base.path().string());
    TEST_CHECK(queue.onRequest(request(kIdA)) == "ok\n");
    TEST_CHECK(queue.onRequest(request(kIdB)) == "ok\n");
    TEST_CHECK(queue.current()->id == kIdA);
    queue.confirm(false);
    TEST_CHECK(readFile(dirA / "reply") == "notok");
    TEST_CHECK(queue.current()->id == kIdB);
    queue.cancelCurrent();
    TEST_CHECK(readFile(dirB / "reply") == "cancel");
    TEST_CHECK(queue.empty());

    // An id is used once: a second request into the same directory is refused.
    TEST_CHECK(queue.onRequest(request(kIdA)).starts_with("error:"));

    // The client withdraws its request: nothing is written back.
    fs::remove_all(dirA);
    makeClientDir(base, kIdA);
    TEST_CHECK(queue.onRequest(request(kIdA)) == "ok\n");
    TEST_CHECK(queue.onCancel(std::string(kIdA) + "\n") == "ok\n");
    TEST_CHECK(queue.empty());
    TEST_CHECK(!fs::exists(dirA / "reply"));
  }

  void testUnsafeDirectories() {
    const TempDir base;
    PromptQueue queue(base.path().string());
    // No directory, one others can read, or a link elsewhere: refused, never written.
    TEST_CHECK(queue.onRequest(request(kIdA)).starts_with("error:"));
    const fs::path open = makeClientDir(base, kIdA, 0755);
    TEST_CHECK(queue.onRequest(request(kIdA)).starts_with("error:"));
    TEST_CHECK(!fs::exists(open / "ack"));
    const fs::path target = makeClientDir(base, "target");
    fs::create_directory_symlink(target, base.path() / kIdB);
    TEST_CHECK(queue.onRequest(request(kIdB)).starts_with("error:"));
    TEST_CHECK(!fs::exists(target / "ack"));
    TEST_CHECK(queue.empty());
  }

  void testFullQueueAndPrune() {
    const TempDir base;
    PromptQueue queue(base.path().string());
    std::string lastId;
    for (std::size_t i = 0; i <= PromptQueue::kMaxQueued; ++i) {
      lastId = std::format("{:032x}", i + 1);
      makeClientDir(base, lastId.c_str());
      TEST_CHECK(queue.onRequest(request(lastId.c_str())) == "ok\n");
    }
    // One too many is cancelled at once.
    TEST_CHECK(readFile(base.path() / lastId / "reply") == "cancel");

    // A client that went away without cancelling is dropped before it is shown.
    const std::string first = queue.current()->id;
    fs::remove_all(base.path() / first);
    queue.prune();
    TEST_CHECK(queue.current() != nullptr && queue.current()->id != first);
  }

  void testNoticesAsNotifications() {
    const TempDir base;
    const fs::path dirA = makeClientDir(base, kIdA);
    const fs::path dirB = makeClientDir(base, kIdB);
    PromptQueue queue(base.path().string());
    int changes = 0;
    queue.setChangedCallback([&changes] { ++changes; });
    std::vector<std::string> posted;
    std::vector<std::uint32_t> withdrawn;
    queue.setNoticeHandlers(
        [&posted](const secret_prompt::PromptRequest& request) -> std::optional<std::uint32_t> {
          // The touch stays in the panel.
          if (request.description.starts_with("Confirm user presence")) {
            return std::nullopt;
          }
          posted.push_back(request.description);
          return static_cast<std::uint32_t>(40 + posted.size());
        },
        [&queue, &withdrawn](std::uint32_t id) {
          withdrawn.push_back(id);
          // Closing it reports the close back, as the notification manager does.
          queue.onNoticeClosed(id);
        }
    );
    const char* notice = R"(,"no_buttons":true)";
    const auto noticeRequest = [notice](const char* id, const char* text) {
      return std::string(R"({"id":")")
          + id
          + R"(","origin":"ssh","kind":"message","description":")"
          + text
          + "\""
          + notice
          + "}";
    };

    // A notice: a notification, not the panel.
    TEST_CHECK(queue.onRequest(noticeRequest(kIdA, "Hello")) == "ok\n");
    TEST_CHECK(posted == std::vector<std::string>{"Hello"});
    TEST_CHECK(queue.empty() && changes == 0 && queue.noticeCount() == 1);
    TEST_CHECK(readFile(dirA / "ack") == "1");
    TEST_CHECK(queue.onRequest(noticeRequest(kIdA, "Hello")).starts_with("error:"));
    // Withdrawn by its client: closed, and no reply to a client that is gone.
    TEST_CHECK(queue.onCancel(kIdA) == "ok\n");
    TEST_CHECK(withdrawn == std::vector<std::uint32_t>{41});
    TEST_CHECK(queue.noticeCount() == 0);
    TEST_CHECK(!fs::exists(dirA / "reply"));

    // Dismissed by the user: the client is answered "cancel".
    TEST_CHECK(queue.onRequest(noticeRequest(kIdB, "World")) == "ok\n");
    queue.onNoticeClosed(42);
    TEST_CHECK(readFile(dirB / "reply") == "cancel");
    TEST_CHECK(queue.noticeCount() == 0);
    queue.onNoticeClosed(42); // twice is nothing

    // The poster declines (a security key's touch): the panel shows it.
    fs::remove_all(dirA);
    makeClientDir(base, kIdA);
    TEST_CHECK(queue.onRequest(noticeRequest(kIdA, "Confirm user presence for key K X")) == "ok\n");
    TEST_CHECK(queue.current() != nullptr && queue.current()->id == kIdA && changes == 1);
  }

  void testSanitizeDisplayText() {
    secret_prompt::QueuedPrompt parsed;
    const std::string json = std::string(R"({"id":")")
        + kIdA
        + R"(","origin":"ssh","kind":"pin","title":"Key\u0085\u009b\u202e \u001b[31mOl\u00e1\nNext","description":"Line1\nLine\t2\u0080\u061c\u2066"})";
    TEST_CHECK(secret_prompt::PromptQueue::parseRequest(json, parsed));
    TEST_CHECK(parsed.request.title == "Key [31mOl\xC3\xA1Next");
    TEST_CHECK(parsed.request.description == "Line1\nLine 2");
    const auto parseTitle = [&](const std::string& title) {
      return secret_prompt::PromptQueue::parseRequest(
          std::string(R"({"id":")") + kIdA + R"(","kind":"pin","title":")" + title + R"("})", parsed
      );
    };
    TEST_CHECK(parseTitle(R"(a\u2028b\u2029c)"));
    TEST_CHECK(parsed.request.title == "a b c");
    TEST_CHECK(parseTitle(std::string(253, 'x') + "🔑"));
    TEST_CHECK(parsed.request.title == std::string(253, 'x'));
    TEST_CHECK(parseTitle(std::string(252, 'x') + "🔑"));
    TEST_CHECK(parsed.request.title.size() == 256);
    TEST_CHECK(!parseTitle("\xC0\xAF"));
    TEST_CHECK(!parseTitle("\xED\xA0\x80"));
  }

} // namespace

int main() {
  testParse();
  testSanitizeDisplayText();
  testAnswer();
  testSave();
  testConfirmCancelAndOrder();
  testUnsafeDirectories();
  testFullQueueAndPrune();
  testNoticesAsNotifications();
  return 0;
}
