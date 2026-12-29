#include "compositors/umbriel/umbriel_runtime.h"
#include "tests/test_check.h"

#include <cstdlib>
#include <cstring>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
  using Json = nlohmann::json;
  using compositors::umbriel::UmbrielRuntime;

  struct Exchange {
    Json request;
    Json reply;
  };

  void checkSwitch(const std::vector<Exchange>& exchanges, bool expected) {
    char directory[] = "/tmp/noctalia-umbriel-switch-XXXXXX";
    TEST_CHECK(mkdtemp(directory) != nullptr);
    const std::string path = std::string(directory) + "/ipc.sock";
    TEST_CHECK(setenv("UMBRIEL_SOCKET", path.c_str(), 1) == 0);
    const int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    TEST_CHECK(listener >= 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    TEST_CHECK(path.size() < sizeof(address.sun_path));
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    TEST_CHECK(bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
    TEST_CHECK(listen(listener, 4) == 0);

    std::size_t received = 0;
    std::thread server([&] {
      while (true) {
        const int client = accept(listener, nullptr, nullptr);
        if (client < 0) {
          return;
        }
        TEST_CHECK(received < exchanges.size());
        std::string input;
        char buffer[4096];
        while (!input.contains('\n')) {
          const auto count = recv(client, buffer, sizeof(buffer), 0);
          TEST_CHECK(count > 0);
          input.append(buffer, static_cast<std::size_t>(count));
        }
        const auto& exchange = exchanges[received++];
        TEST_CHECK(Json::parse(input) == exchange.request);
        const std::string reply = exchange.reply.dump() + '\n';
        TEST_CHECK(send(client, reply.data(), reply.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(reply.size()));
        close(client);
      }
    });

    UmbrielRuntime runtime;
    TEST_CHECK(runtime.activateWorkspaceOnOutput("ws-2", "DP-1") == expected);
    shutdown(listener, SHUT_RDWR);
    server.join();
    TEST_CHECK(received == exchanges.size());
    close(listener);
    unlink(path.c_str());
    rmdir(directory);
  }

  Json snapshot(std::string_view output, int index, bool active, bool focused = false) {
    return Json{
        {"ok",
         Json::array({
             {{"id", "ws-2"}, {"output", output}, {"index", index}, {"active", active}, {"focused", focused}},
         })}
    };
  }

} // namespace

int main() {
  const Json query{{"cmd", "workspaces"}};
  const Json success{{"ok", true}};
  const Json move{
      {"cmd", "action"},       {"action", "workspace-move-to-output"}, {"workspace", 3}, {"output", "DP-2"},
      {"destination", "DP-1"},
  };
  const Json activate{{"cmd", "action"}, {"action", "workspace-switch"}, {"workspace", 2}, {"output", "DP-1"}};

  // Both active and inactive remote workspaces move, and the destination position is resolved again.
  for (const bool active : {false, true}) {
    checkSwitch(
        {{query, snapshot("DP-2", 3, active)},
         {move, success},
         {query, snapshot("DP-1", 2, false)},
         {activate, success}},
        true
    );
  }
  // No move when the selected workspace already belongs to the clicked bar's output.
  checkSwitch({{query, snapshot("DP-1", 2, false)}, {activate, success}}, true);
  // Avoid back-and-forth switching if the move already focused the selected workspace.
  checkSwitch({{query, snapshot("DP-2", 3, true)}, {move, success}, {query, snapshot("DP-1", 2, true, true)}}, true);
  // A failed move must not activate the workspace on its original output.
  checkSwitch({{query, snapshot("DP-2", 3, false)}, {move, Json{{"err", "move failed"}}}}, false);
  // Reject a vanished workspace or a move that did not actually reach the destination.
  checkSwitch({{query, Json{{"ok", Json::array()}}}}, false);
  checkSwitch({{query, snapshot("DP-2", 3, false)}, {move, success}, {query, snapshot("DP-2", 3, false)}}, false);
  return 0;
}
