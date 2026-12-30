#include "net/http_client.h"
#include "tests/test_check.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
  void runToCompletion(HttpClient& http) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (http.timeoutMs() >= 0) {
      TEST_CHECK(std::chrono::steady_clock::now() < deadline);
      std::vector<pollfd> fds;
      http.addPollFds(fds);
      (void)::poll(fds.data(), fds.size(), 10);
      http.dispatch(fds, 0);
    }
  }

  void expectPost(HttpClient& http, int listener, std::string_view body) {
    std::jthread server([=] {
      pollfd incoming{.fd = listener, .events = POLLIN};
      TEST_CHECK(::poll(&incoming, 1, 5000) == 1);
      const int peer = ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
      TEST_CHECK(peer >= 0);
      std::string request;
      std::size_t end = std::string::npos;
      while (end == std::string::npos || request.size() < end + 4 + body.size()) {
        std::array<char, 1024> buffer{};
        const auto count = ::recv(peer, buffer.data(), buffer.size(), 0);
        TEST_CHECK(count > 0);
        request.append(buffer.data(), static_cast<std::size_t>(count));
        end = request.find("\r\n\r\n");
      }
      TEST_CHECK(request.starts_with("POST / "));
      TEST_CHECK(request.contains("\r\nContent-Length: " + std::to_string(body.size()) + "\r\n"));
      TEST_CHECK(request.substr(end + 4) == body);
      constexpr std::string_view reply = "HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n";
      TEST_CHECK(::send(peer, reply.data(), reply.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(reply.size()));
      ::close(peer);
    });
    runToCompletion(http);
  }

#if defined(CURLMNWC_CLEAR_ALL) || defined(CURLMNWC_CLEAR_CONNS)
  // Answers one keep-alive request and reports whether it arrived on a new connection.
  bool answerKeepAlive(int listener, int& peer) {
    bool opened = false;
    std::string request;
    while (!request.contains("\r\n\r\n")) {
      std::array<pollfd, 2> fds{{{.fd = listener, .events = POLLIN}, {.fd = peer, .events = POLLIN}}};
      TEST_CHECK(::poll(fds.data(), fds.size(), 5000) > 0);
      if (fds[0].revents != 0) {
        if (peer >= 0) {
          ::close(peer);
        }
        peer = ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
        TEST_CHECK(peer >= 0);
        opened = true;
        continue;
      }
      if (fds[1].revents != 0) {
        std::array<char, 1024> buffer{};
        const auto count = ::recv(peer, buffer.data(), buffer.size(), 0);
        if (count == 0) {
          ::close(peer);
          peer = -1;
          continue;
        }
        TEST_CHECK(count > 0);
        request.append(buffer.data(), static_cast<std::size_t>(count));
      }
    }
    constexpr std::string_view reply = "HTTP/1.1 204 No Content\r\n\r\n";
    TEST_CHECK(::send(peer, reply.data(), reply.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(reply.size()));
    return opened;
  }

  void expectResetRetiresPooledConnection(int listener, const std::string& url) {
    HttpClient http;
    int peer = -1;
    const auto requestOpensConnection = [&] {
      bool opened = false;
      bool responded = false;
      std::jthread server([&] { opened = answerKeepAlive(listener, peer); });
      http.request({.url = url}, [&](const HttpResponse& response) {
        TEST_CHECK(response.transportOk && response.status == 204);
        responded = true;
      });
      runToCompletion(http);
      server.join();
      TEST_CHECK(responded);
      return opened;
    };
    TEST_CHECK(requestOpensConnection());
    TEST_CHECK(!requestOpensConnection());
    http.resetConnections();
    TEST_CHECK(requestOpensConnection());
    TEST_CHECK(!requestOpensConnection());
    if (peer >= 0) {
      ::close(peer);
    }
  }
#endif
} // namespace

int main() {
  TEST_CHECK(::setenv("no_proxy", "*", 1) == 0);
  // Give an accidental stdin upload a finite, non-empty source even under a test runner.
  TEST_CHECK(std::freopen("/dev/null", "r", stdin) != nullptr);
  TEST_CHECK(std::ungetc('!', stdin) != EOF);
  const int listener = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  TEST_CHECK(listener >= 0);
  sockaddr_in address{.sin_family = AF_INET, .sin_addr = {.s_addr = htonl(INADDR_LOOPBACK)}};
  TEST_CHECK(::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
  TEST_CHECK(::listen(listener, 1) == 0);
  socklen_t size = sizeof(address);
  TEST_CHECK(::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size) == 0);
  const std::string url = "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port));

  HttpClient http;
  int completed = 0;
  http.request({.method = "POST", .url = url}, [&](const HttpResponse& response) {
    TEST_CHECK(response.transportOk && response.status == 204);
    ++completed;
  });
  expectPost(http, listener, "");
  TEST_CHECK(completed == 1);

  http.startStream({.method = "POST", .url = url, .body = ""}, {}, [&](HttpStreamResult result) {
    TEST_CHECK(result.transportOk && result.status == 204);
    ++completed;
  });
  expectPost(http, listener, "");
  TEST_CHECK(completed == 2);
  TEST_CHECK(std::getchar() == '!');

  const std::string body("ab\0cd", 5);
  http.post(url, body, "application/octet-stream", [&](bool success) {
    TEST_CHECK(success);
    ++completed;
  });
  expectPost(http, listener, body);
  TEST_CHECK(completed == 3);
#if defined(CURLMNWC_CLEAR_ALL) || defined(CURLMNWC_CLEAR_CONNS)
  expectResetRetiresPooledConnection(listener, url);
#endif
  ::close(listener);
}
