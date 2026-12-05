#include "compositors/zoolander/zoolander_keyboard_backend.h"
#include "tests/test_check.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <optional>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

  class KeyboardLayoutServer {
  public:
    KeyboardLayoutServer() {
      static std::atomic<int> nextServerSeq{0};
      const auto dir = std::filesystem::temp_directory_path()
          / ("noctalia-zoolander-kb-" + std::to_string(::getpid()) + "-" + std::to_string(++nextServerSeq));
      std::filesystem::create_directories(dir);
      m_path = (dir / "zoolander.sock").string();
      m_listener = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
      TEST_CHECK(m_listener >= 0);
      sockaddr_un address{};
      address.sun_family = AF_UNIX;
      TEST_CHECK(m_path.size() < sizeof(address.sun_path));
      std::memcpy(address.sun_path, m_path.c_str(), m_path.size() + 1);
      TEST_CHECK(::bind(m_listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
      TEST_CHECK(::listen(m_listener, 2) == 0);
    }

    ~KeyboardLayoutServer() {
      if (m_peer >= 0) {
        ::close(m_peer);
      }
      if (m_listener >= 0) {
        ::close(m_listener);
      }
      std::filesystem::remove_all(std::filesystem::path(m_path).parent_path());
    }

    KeyboardLayoutServer(const KeyboardLayoutServer&) = delete;
    KeyboardLayoutServer& operator=(const KeyboardLayoutServer&) = delete;
    KeyboardLayoutServer(KeyboardLayoutServer&&) = delete;
    KeyboardLayoutServer& operator=(KeyboardLayoutServer&&) = delete;

    const std::string& path() const { return m_path; }

    void acceptClient() {
      if (m_peer >= 0) {
        ::close(m_peer);
        m_peer = -1;
      }
      pollfd listenerPoll{.fd = m_listener, .events = POLLIN, .revents = 0};
      TEST_CHECK(::poll(&listenerPoll, 1, 1000) > 0);
      m_peer = ::accept4(m_listener, nullptr, nullptr, SOCK_CLOEXEC);
      TEST_CHECK(m_peer >= 0);

      constexpr std::string_view kExpectedRequest = "watch-keyboard-layout\n";
      std::string received;
      std::array<char, 64> request{};
      while (received.size() < kExpectedRequest.size()) {
        pollfd peerPoll{.fd = m_peer, .events = POLLIN, .revents = 0};
        TEST_CHECK(::poll(&peerPoll, 1, 1000) > 0);
        const ssize_t n = ::recv(m_peer, request.data(), request.size(), 0);
        TEST_CHECK(n > 0);
        received.append(request.data(), static_cast<std::size_t>(n));
      }
      TEST_CHECK(received == kExpectedRequest);
    }

    void send(std::string_view payload) const {
      TEST_CHECK(::send(m_peer, payload.data(), payload.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(payload.size()));
    }

    void pump(ZoolanderKeyboardBackend& backend, int timeoutMs = 1000) const {
      if (backend.pollFd() < 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(timeoutMs));
        backend.dispatchPoll(0);
        return;
      }
      pollfd descriptor{.fd = backend.pollFd(), .events = backend.pollEvents(), .revents = 0};
      const int ready = ::poll(&descriptor, 1, timeoutMs);
      TEST_CHECK(ready >= 0);
      if (ready > 0) {
        backend.dispatchPoll(descriptor.revents);
      }
    }

    void closePeer() {
      if (m_peer >= 0) {
        ::close(m_peer);
        m_peer = -1;
      }
    }

  private:
    std::string m_path;
    int m_listener = -1;
    int m_peer = -1;
  };

  void testSubscriptionAndPartialFrames() {
    KeyboardLayoutServer server;
    ZoolanderKeyboardBackend backend(server.path());
    int callbacks = 0;
    backend.setChangeCallback([&callbacks] { ++callbacks; });
    TEST_CHECK(backend.connectSocket());
    server.acceptClient();

    // Greeting alone leaves the backend waiting for the watch-keyboard-layout reply.
    server.send("ZLCTL 1\n");
    server.pump(backend);
    TEST_CHECK(!backend.isAvailable());
    TEST_CHECK(callbacks == 0);

    // Initial OK reply is both the subscription confirmation and the initial snapshot.
    server.send("OK keyboard-layout 0\tEnglish (US)\n");
    server.pump(backend);
    TEST_CHECK(backend.isAvailable());
    TEST_CHECK(!backend.supportsCycle());
    TEST_CHECK(!backend.cycleLayout());
    TEST_CHECK(backend.currentGroup() == 0U);
    TEST_CHECK(backend.currentLayoutName() == std::optional<std::string>("English (US)"));
    const auto state = backend.layoutState();
    TEST_CHECK(state.has_value());
    TEST_CHECK(state->names == std::vector<std::string>{"English (US)"});
    TEST_CHECK(state->currentIndex == 0);
    TEST_CHECK(callbacks == 1);

    // Duplicate layout events do not fire extra callbacks.
    server.send("EVENT keyboard-layout 0\tEnglish (US)\n");
    server.pump(backend);
    TEST_CHECK(callbacks == 1);

    // An incomplete UTF-8 event frame waits until its trailing newline arrives.
    server.send("EVENT keyboard-layout 1\tРусский");
    server.pump(backend);
    TEST_CHECK(callbacks == 1);
    TEST_CHECK(backend.currentLayoutName() == std::optional<std::string>("English (US)"));
    server.send("\n");
    server.pump(backend);
    TEST_CHECK(backend.currentGroup() == 1U);
    TEST_CHECK(backend.currentLayoutName() == std::optional<std::string>("Русский"));
    TEST_CHECK(callbacks == 2);

    // Stray OK replies after subscription cannot overwrite EVENT updates.
    server.send("OK keyboard-layout 2\tFrançais\n");
    server.pump(backend);
    TEST_CHECK(backend.currentLayoutName() == std::optional<std::string>("Русский"));
    TEST_CHECK(callbacks == 2);

    // Batched EVENT lines in one read coalesce into a single notification with the final layout.
    server.send("EVENT keyboard-layout 2\tFrançais\nEVENT keyboard-layout 0\tEnglish (US)\n");
    server.pump(backend);
    TEST_CHECK(backend.currentGroup() == 0U);
    TEST_CHECK(backend.currentLayoutName() == std::optional<std::string>("English (US)"));
    TEST_CHECK(callbacks == 3);
  }

  void testNoKeyboardRetriesWithBackoff() {
    KeyboardLayoutServer server;
    ZoolanderKeyboardBackend backend(server.path());
    int callbacks = 0;
    backend.setChangeCallback([&callbacks] { ++callbacks; });
    TEST_CHECK(backend.connectSocket());
    server.acceptClient();

    server.send("ZLCTL 1\nERR no keyboard\n");
    server.pump(backend);
    TEST_CHECK(!backend.isAvailable());
    TEST_CHECK(backend.pollFd() < 0);
    TEST_CHECK(callbacks == 0);
    const int timeout = backend.pollTimeoutMs();
    TEST_CHECK(timeout > 0 && timeout <= 1000);
    TEST_CHECK(!backend.connectSocket());

    server.closePeer();
    server.pump(backend, timeout + 5);
    TEST_CHECK(backend.pollFd() >= 0);
    server.acceptClient();
    server.send("ZLCTL 1\nOK keyboard-layout 0\tEnglish (US)\n");
    server.pump(backend);
    TEST_CHECK(backend.isAvailable());
    TEST_CHECK(backend.currentLayoutName() == std::optional<std::string>("English (US)"));
    TEST_CHECK(callbacks == 1);

    // Subscribing resets the doubled reconnect backoff (from 2s back to 1s).
    server.closePeer();
    server.pump(backend);
    const int resetTimeout = backend.pollTimeoutMs();
    TEST_CHECK(resetTimeout > 0 && resetTimeout <= 1000);
  }

  void testUnsupportedStopsRetrying() {
    KeyboardLayoutServer server;
    ZoolanderKeyboardBackend backend(server.path());
    int callbacks = 0;
    backend.setChangeCallback([&callbacks] { ++callbacks; });
    TEST_CHECK(backend.connectSocket());
    server.acceptClient();

    server.send("ZLCTL 1\nERR unknown command\n");
    server.pump(backend);
    TEST_CHECK(!backend.isAvailable());
    TEST_CHECK(!backend.currentLayoutName().has_value());
    TEST_CHECK(callbacks == 0);
    TEST_CHECK(backend.pollFd() < 0);
    TEST_CHECK(backend.pollTimeoutMs() == -1);
    TEST_CHECK(!backend.connectSocket());
    backend.dispatchPoll(0);
    TEST_CHECK(backend.pollFd() < 0);
    TEST_CHECK(backend.pollTimeoutMs() == -1);
  }

  void testMissingAndEmptySocketPaths() {
    KeyboardLayoutServer server;
    ZoolanderKeyboardBackend missingSocket(server.path() + ".missing");
    TEST_CHECK(!missingSocket.connectSocket());
    TEST_CHECK(missingSocket.pollFd() < 0);
    TEST_CHECK(missingSocket.pollTimeoutMs() > 0);

    ZoolanderKeyboardBackend emptySocket(std::string{});
    TEST_CHECK(!emptySocket.connectSocket());
    TEST_CHECK(emptySocket.pollFd() < 0);
    TEST_CHECK(emptySocket.pollTimeoutMs() == -1);
    emptySocket.dispatchPoll(0);
    TEST_CHECK(emptySocket.pollFd() < 0);
    TEST_CHECK(emptySocket.pollTimeoutMs() == -1);
  }

  void testBadGreetingDisconnectsAndSchedulesReconnect() {
    KeyboardLayoutServer server;
    ZoolanderKeyboardBackend backend(server.path());
    int callbacks = 0;
    backend.setChangeCallback([&callbacks] { ++callbacks; });
    TEST_CHECK(backend.connectSocket());
    server.acceptClient();

    server.send("WRONG 1\n");
    server.pump(backend);
    TEST_CHECK(!backend.isAvailable());
    TEST_CHECK(backend.pollFd() < 0);
    const int timeout = backend.pollTimeoutMs();
    TEST_CHECK(timeout > 0 && timeout <= 1000);
    TEST_CHECK(callbacks == 0);
  }

  void testReconnectReseedsLayout() {
    KeyboardLayoutServer server;
    ZoolanderKeyboardBackend backend(server.path());
    int callbacks = 0;
    backend.setChangeCallback([&callbacks] { ++callbacks; });
    TEST_CHECK(backend.connectSocket());
    server.acceptClient();
    server.send("ZLCTL 1\nOK keyboard-layout 0\tEnglish (US)\n");
    server.pump(backend);
    TEST_CHECK(backend.isAvailable());
    TEST_CHECK(callbacks == 1);

    server.closePeer();
    server.pump(backend);
    TEST_CHECK(!backend.currentLayoutName().has_value());
    TEST_CHECK(!backend.currentGroup().has_value());
    TEST_CHECK(callbacks == 2);
    const int timeout = backend.pollTimeoutMs();
    TEST_CHECK(timeout > 0 && timeout <= 1000);

    server.pump(backend, timeout + 5);
    TEST_CHECK(backend.pollFd() >= 0);
    server.acceptClient();
    server.send("ZLCTL 1\nOK keyboard-layout 1\tGerman\n");
    server.pump(backend);
    TEST_CHECK(backend.currentGroup() == 1U);
    TEST_CHECK(backend.currentLayoutName() == std::optional<std::string>("German"));
    TEST_CHECK(callbacks == 3);

    // A successful subscription resets reconnect backoff to the 1s initial interval.
    server.closePeer();
    server.pump(backend);
    const int resetTimeout = backend.pollTimeoutMs();
    TEST_CHECK(resetTimeout > 0 && resetTimeout <= 1000);
  }

  void testUnnamedLayoutGroup() {
    KeyboardLayoutServer server;
    ZoolanderKeyboardBackend backend(server.path());
    int callbacks = 0;
    backend.setChangeCallback([&callbacks] { ++callbacks; });
    TEST_CHECK(backend.connectSocket());
    server.acceptClient();

    server.send("ZLCTL 1\nOK keyboard-layout 0\t\n");
    server.pump(backend);
    TEST_CHECK(backend.pollFd() >= 0);
    TEST_CHECK(backend.currentGroup() == 0U);
    TEST_CHECK(!backend.currentLayoutName().has_value());
    TEST_CHECK(!backend.layoutState().has_value());
    TEST_CHECK(!backend.isAvailable());
    TEST_CHECK(callbacks == 0);

    // Switching between unnamed layout groups updates group without firing a no-op UI callback.
    server.send("EVENT keyboard-layout 1\t\n");
    server.pump(backend);
    TEST_CHECK(backend.currentGroup() == 1U);
    TEST_CHECK(!backend.currentLayoutName().has_value());
    TEST_CHECK(callbacks == 0);

    server.send("EVENT keyboard-layout 1\tGerman\n");
    server.pump(backend);
    TEST_CHECK(backend.isAvailable());
    TEST_CHECK(backend.currentGroup() == 1U);
    TEST_CHECK(backend.currentLayoutName() == std::optional<std::string>("German"));
    TEST_CHECK(callbacks == 1);

    // Switching from a named layout to an unnamed one notifies so UI falls back to Wayland seat.
    server.send("EVENT keyboard-layout 2\t\n");
    server.pump(backend);
    TEST_CHECK(backend.currentGroup() == 2U);
    TEST_CHECK(!backend.currentLayoutName().has_value());
    TEST_CHECK(callbacks == 2);
  }

  void testMalformedPayloadsAndCrlf() {
    KeyboardLayoutServer server;
    ZoolanderKeyboardBackend backend(server.path());
    int callbacks = 0;
    backend.setChangeCallback([&callbacks] { ++callbacks; });
    TEST_CHECK(backend.connectSocket());
    server.acceptClient();

    server.send("ZLCTL 1\r\nOK keyboard-layout 0\tEnglish (US)\r\n");
    server.pump(backend);
    TEST_CHECK(backend.isAvailable());
    TEST_CHECK(backend.currentGroup() == 0U);
    TEST_CHECK(backend.currentLayoutName() == std::optional<std::string>("English (US)"));
    TEST_CHECK(callbacks == 1);

    // Malformed EVENT lines are ignored without clearing the last valid layout.
    server.send(
        "EVENT keyboard-layout missing-tab\r\n"
        "EVENT keyboard-layout \tNoGroup\r\n"
        "EVENT keyboard-layout abc\tNonNumeric\r\n"
        "EVENT keyboard-layout 999999999999999\tOverflow\r\n"
    );
    server.pump(backend);
    TEST_CHECK(backend.pollFd() >= 0);
    TEST_CHECK(backend.currentGroup() == 0U);
    TEST_CHECK(backend.currentLayoutName() == std::optional<std::string>("English (US)"));
    TEST_CHECK(callbacks == 1);

    // Malformed initial OK reply disconnects and schedules reconnect.
    KeyboardLayoutServer badOkServer;
    ZoolanderKeyboardBackend badOkBackend(badOkServer.path());
    TEST_CHECK(badOkBackend.connectSocket());
    badOkServer.acceptClient();
    badOkServer.send("ZLCTL 1\nOK keyboard-layout bad\n");
    badOkServer.pump(badOkBackend);
    TEST_CHECK(badOkBackend.pollFd() < 0);
    TEST_CHECK(!badOkBackend.isAvailable());
    TEST_CHECK(badOkBackend.pollTimeoutMs() > 0);
  }

  void testOversizedReadBufferDisconnects() {
    KeyboardLayoutServer server;
    ZoolanderKeyboardBackend backend(server.path());
    int callbacks = 0;
    backend.setChangeCallback([&callbacks] { ++callbacks; });
    TEST_CHECK(backend.connectSocket());
    server.acceptClient();

    server.send("ZLCTL 1\nOK keyboard-layout 0\tEnglish (US)\n");
    server.pump(backend);
    TEST_CHECK(backend.isAvailable());
    TEST_CHECK(callbacks == 1);

    // Exceed kMaxReadBufferBytes (64 KiB) with an unterminated line across chunks.
    const std::string chunk(4096, 'x');
    for (int i = 0; i < 17 && backend.pollFd() >= 0; ++i) {
      server.send(chunk);
      server.pump(backend);
    }
    TEST_CHECK(backend.pollFd() < 0);
    TEST_CHECK(!backend.currentLayoutName().has_value());
    TEST_CHECK(!backend.currentGroup().has_value());
    TEST_CHECK(callbacks == 2);
    TEST_CHECK(backend.pollTimeoutMs() > 0);
  }

} // namespace

int main() {
  testSubscriptionAndPartialFrames();
  testNoKeyboardRetriesWithBackoff();
  testUnsupportedStopsRetrying();
  testMissingAndEmptySocketPaths();
  testBadGreetingDisconnectsAndSchedulesReconnect();
  testReconnectReseedsLayout();
  testUnnamedLayoutGroup();
  testMalformedPayloadsAndCrlf();
  testOversizedReadBufferDisconnects();
  return 0;
}
