#include "config/config_types.h"
#include "hyprland-ctm-control-v1-test-server-protocol.h"
#include "shell/wayland/shell_globals.h"
#include "system/gamma_service.h"
#include "tests/test_check.h"
#include "wayland/wayland_connection.h"
#include "wlr-gamma-control-unstable-v1-test-server-protocol.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>
#include <wayland-client-core.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>

namespace {

  struct ServerStats {
    int ctmBinds = 0;
    int ctmDestroys = 0;
    int ctmCommits = 0;
    int ctmSets = 0;
    int gammaControls = 0;
    int gammaDestroys = 0;
    int gammaUploads = 0;
    int gammaFailures = 0;
    std::vector<std::array<wl_fixed_t, 9>> matrices;
    std::vector<std::uint32_t> ctmOutputs;
    std::vector<std::array<std::uint16_t, 48>> ramps;
  };

  // A small in-process compositor fixture. Registry mutations and protocol requests are handled
  // on its server thread; all assertions use snapshots after a client roundtrip.
  class NightLightServer {
  public:
    NightLightServer(std::size_t outputCount, std::uint32_t ctmVersion = 0, bool gamma = false) {
      if (const char* previous = std::getenv("WAYLAND_SOCKET")) {
        m_previousSocket = previous;
      }
      int sockets[2]{};
      TEST_CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0);
      m_display = wl_display_create();
      TEST_CHECK(m_display != nullptr);
      TEST_CHECK(wl_client_create(m_display, sockets[0]) != nullptr);
      TEST_CHECK(setenv("WAYLAND_SOCKET", std::to_string(sockets[1]).c_str(), 1) == 0);
      for (std::size_t index = 0; index < outputCount; ++index) {
        createOutput();
      }
      if (ctmVersion != 0) {
        m_ctmGlobal = wl_global_create(
            m_display, &hyprland_ctm_control_manager_v1_interface, static_cast<int>(ctmVersion), this, &bindCtm
        );
        TEST_CHECK(m_ctmGlobal != nullptr);
      }
      if (gamma) {
        m_gammaGlobal = wl_global_create(m_display, &zwlr_gamma_control_manager_v1_interface, 1, this, &bindGamma);
        TEST_CHECK(m_gammaGlobal != nullptr);
      }
      m_thread = std::jthread([this](const std::stop_token& stop) {
        auto* loop = wl_display_get_event_loop(m_display);
        while (!stop.stop_requested()) {
          TEST_CHECK(wl_event_loop_dispatch(loop, 10) >= 0 || errno == EINTR);
          std::vector<std::function<void()>> tasks;
          {
            const std::scoped_lock lock(m_mutex);
            tasks.swap(m_tasks);
          }
          for (auto& task : tasks) {
            task();
          }
          wl_display_flush_clients(m_display);
        }
      });
    }

    ~NightLightServer() {
      m_thread.request_stop();
      m_thread.join();
      wl_display_destroy_clients(m_display);
      wl_display_destroy(m_display);
      if (m_previousSocket.has_value()) {
        TEST_CHECK(setenv("WAYLAND_SOCKET", m_previousSocket->c_str(), 1) == 0);
      } else {
        TEST_CHECK(unsetenv("WAYLAND_SOCKET") == 0);
      }
    }

    NightLightServer(const NightLightServer&) = delete;
    NightLightServer& operator=(const NightLightServer&) = delete;

    void addCtm(std::uint32_t version = 2, bool blocked = false) {
      enqueue([this, version, blocked] {
        m_blockNextCtm = blocked;
        m_ctmGlobal = wl_global_create(
            m_display, &hyprland_ctm_control_manager_v1_interface, static_cast<int>(version), this, &bindCtm
        );
        TEST_CHECK(m_ctmGlobal != nullptr);
      });
    }

    void removeCtm() {
      enqueue([this] {
        if (m_ctmGlobal != nullptr) {
          wl_global_destroy(m_ctmGlobal);
          m_ctmGlobal = nullptr;
        }
      });
    }

    void addGamma(bool delaySize = false) {
      enqueue([this, delaySize] {
        m_delayGammaSize = delaySize;
        m_gammaGlobal = wl_global_create(m_display, &zwlr_gamma_control_manager_v1_interface, 1, this, &bindGamma);
        TEST_CHECK(m_gammaGlobal != nullptr);
      });
    }

    void removeGamma() {
      enqueue([this] {
        if (m_gammaGlobal != nullptr) {
          wl_global_destroy(m_gammaGlobal);
          m_gammaGlobal = nullptr;
        }
      });
    }

    void advertiseGammaSizes() {
      enqueue([this] {
        for (auto* control : m_gammaResources) {
          if (control != nullptr) {
            zwlr_gamma_control_v1_send_gamma_size(control, 16);
          }
        }
        m_delayGammaSize = false;
      });
    }

    void failGamma(std::size_t index) {
      enqueue([this, index] {
        if (index < m_gammaResources.size() && m_gammaResources[index] != nullptr) {
          {
            const std::scoped_lock lock(m_mutex);
            ++m_stats.gammaFailures;
          }
          zwlr_gamma_control_v1_send_failed(m_gammaResources[index]);
        }
      });
    }

    void removeOutput(std::size_t index) {
      enqueue([this, index] {
        if (index < m_outputs.size() && m_outputs[index] != nullptr) {
          wl_global_destroy(m_outputs[index]);
          m_outputs[index] = nullptr;
        }
      });
    }

    void addOutput() {
      enqueue([this] { createOutput(); });
    }

    ServerStats stats() const {
      const std::scoped_lock lock(m_mutex);
      return m_stats;
    }

  private:
    void createOutput() {
      m_outputs.push_back(wl_global_create(m_display, &wl_output_interface, 4, nullptr, &bindOutput));
      TEST_CHECK(m_outputs.back() != nullptr);
    }

    void enqueue(std::function<void()> task) {
      const std::scoped_lock lock(m_mutex);
      m_tasks.push_back(std::move(task));
    }

    static void destroyResource(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }

    static void bindOutput(wl_client* client, void*, std::uint32_t version, std::uint32_t id) {
      auto* resource = wl_resource_create(client, &wl_output_interface, static_cast<int>(version), id);
      TEST_CHECK(resource != nullptr);
      static const struct wl_output_interface implementation = {.release = &destroyResource};
      wl_resource_set_implementation(resource, &implementation, nullptr, nullptr);
      const auto name = "NightLight-" + std::to_string(id);
      wl_output_send_geometry(resource, 0, 0, 500, 300, 0, "fixture", "fixture", WL_OUTPUT_TRANSFORM_NORMAL);
      wl_output_send_mode(resource, WL_OUTPUT_MODE_CURRENT, 1920, 1080, 60000);
      wl_output_send_scale(resource, 1);
      wl_output_send_name(resource, name.c_str());
      wl_output_send_description(resource, "Night-light lifecycle fixture output");
      wl_output_send_done(resource);
    }

    static void bindCtm(wl_client* client, void* data, std::uint32_t version, std::uint32_t id) {
      auto* self = static_cast<NightLightServer*>(data);
      auto* resource =
          wl_resource_create(client, &hyprland_ctm_control_manager_v1_interface, static_cast<int>(version), id);
      TEST_CHECK(resource != nullptr);
      {
        const std::scoped_lock lock(self->m_mutex);
        ++self->m_stats.ctmBinds;
      }
      static const struct hyprland_ctm_control_manager_v1_interface implementation = {
          .set_ctm_for_output =
              [](wl_client*, wl_resource* manager, wl_resource* output, wl_fixed_t red, wl_fixed_t m1, wl_fixed_t m2,
                 wl_fixed_t m3, wl_fixed_t green, wl_fixed_t m5, wl_fixed_t m6, wl_fixed_t m7, wl_fixed_t blue) {
                auto* owner = static_cast<NightLightServer*>(wl_resource_get_user_data(manager));
                const std::scoped_lock lock(owner->m_mutex);
                ++owner->m_stats.ctmSets;
                owner->m_stats.matrices.push_back({red, m1, m2, m3, green, m5, m6, m7, blue});
                owner->m_stats.ctmOutputs.push_back(wl_resource_get_id(output));
              },
          .commit =
              [](wl_client*, wl_resource* manager) {
                auto* owner = static_cast<NightLightServer*>(wl_resource_get_user_data(manager));
                const std::scoped_lock lock(owner->m_mutex);
                ++owner->m_stats.ctmCommits;
              },
          .destroy =
              [](wl_client*, wl_resource* manager) {
                auto* owner = static_cast<NightLightServer*>(wl_resource_get_user_data(manager));
                {
                  const std::scoped_lock lock(owner->m_mutex);
                  ++owner->m_stats.ctmDestroys;
                }
                wl_resource_destroy(manager);
              },
      };
      wl_resource_set_implementation(resource, &implementation, self, nullptr);
      if (std::exchange(self->m_blockNextCtm, false)) {
        hyprland_ctm_control_manager_v1_send_blocked(resource);
      }
    }

    static void bindGamma(wl_client* client, void* data, std::uint32_t version, std::uint32_t id) {
      auto* self = static_cast<NightLightServer*>(data);
      auto* resource =
          wl_resource_create(client, &zwlr_gamma_control_manager_v1_interface, static_cast<int>(version), id);
      TEST_CHECK(resource != nullptr);
      static const struct zwlr_gamma_control_manager_v1_interface implementation = {
          .get_gamma_control =
              [](wl_client* client, wl_resource* manager, std::uint32_t id, wl_resource*) {
                auto* owner = static_cast<NightLightServer*>(wl_resource_get_user_data(manager));
                auto* control = wl_resource_create(client, &zwlr_gamma_control_v1_interface, 1, id);
                TEST_CHECK(control != nullptr);
                static const struct zwlr_gamma_control_v1_interface controlImplementation = {
                    .set_gamma =
                        [](wl_client*, wl_resource* control, int fd) {
                          auto* server = static_cast<NightLightServer*>(wl_resource_get_user_data(control));
                          std::array<std::uint16_t, 48> ramp{};
                          const auto bytes = pread(fd, ramp.data(), sizeof(ramp), 0);
                          close(fd);
                          TEST_CHECK(bytes == static_cast<ssize_t>(sizeof(ramp)));
                          const std::scoped_lock lock(server->m_mutex);
                          ++server->m_stats.gammaUploads;
                          server->m_stats.ramps.push_back(ramp);
                        },
                    .destroy =
                        [](wl_client*, wl_resource* control) {
                          auto* server = static_cast<NightLightServer*>(wl_resource_get_user_data(control));
                          {
                            const std::scoped_lock lock(server->m_mutex);
                            ++server->m_stats.gammaDestroys;
                          }
                          const auto resource = std::ranges::find(server->m_gammaResources, control);
                          if (resource != server->m_gammaResources.end()) {
                            *resource = nullptr;
                          }
                          wl_resource_destroy(control);
                        },
                };
                wl_resource_set_implementation(control, &controlImplementation, owner, nullptr);
                {
                  const std::scoped_lock lock(owner->m_mutex);
                  ++owner->m_stats.gammaControls;
                  owner->m_gammaResources.push_back(control);
                }
                if (!owner->m_delayGammaSize) {
                  zwlr_gamma_control_v1_send_gamma_size(control, 16);
                }
              },
          .destroy = &destroyResource,
      };
      wl_resource_set_implementation(resource, &implementation, self, nullptr);
    }

    wl_display* m_display = nullptr;
    std::vector<wl_global*> m_outputs;
    wl_global* m_ctmGlobal = nullptr;
    wl_global* m_gammaGlobal = nullptr;
    bool m_delayGammaSize = false;
    bool m_blockNextCtm = false;
    mutable std::mutex m_mutex;
    std::optional<std::string> m_previousSocket;
    ServerStats m_stats;
    std::vector<wl_resource*> m_gammaResources;
    std::vector<std::function<void()>> m_tasks;
    std::jthread m_thread;
  };

  struct ClientFixture {
    ClientFixture() : service(wayland) { TEST_CHECK(wayland.connect()); }

    WaylandConnection wayland;
    GammaService service;
  };

  void roundtrip(WaylandConnection& wayland) {
    // Drain a queued registry change, the bind request, the asynchronous size and the resulting upload.
    for (int i = 0; i < 4; ++i) {
      TEST_CHECK(wl_display_roundtrip(wayland.display()) >= 0);
    }
  }

  void enableAt(GammaService& service, int kelvin) {
    NightLightConfig config;
    config.enabled = true;
    service.reload(config, {});
    service.setTemperatureOverride(kelvin, std::nullopt);
  }

  void testCtmLifecycleAndHotplug() {
    NightLightServer server(2, 2);
    ClientFixture client;
    TEST_CHECK(server.stats().ctmBinds == 0); // CTM discovery does not claim ownership.
    enableAt(client.service, 4000);
    roundtrip(client.wayland);
    auto stats = server.stats();
    TEST_CHECK(stats.ctmBinds == 1);
    TEST_CHECK(stats.ctmSets == 2);
    TEST_CHECK(stats.ctmCommits == 1); // One transaction covers both outputs.
    // 4000 K on the wire, in Wayland 24.8 fixed point.
    constexpr std::array<wl_fixed_t, 9> expectedMatrix{256, 0, 0, 0, 207, 0, 0, 0, 167};
    TEST_CHECK(stats.matrices.size() == 2);
    TEST_CHECK(stats.matrices[0] == expectedMatrix);
    TEST_CHECK(stats.matrices[1] == expectedMatrix);
    TEST_CHECK(stats.ctmOutputs.size() == 2);
    TEST_CHECK(stats.ctmOutputs[0] != stats.ctmOutputs[1]);

    client.service.reevaluateSchedule();
    roundtrip(client.wayland);
    TEST_CHECK(server.stats().ctmCommits == 1); // Same-temperature uploads are suppressed.
    server.addOutput();
    roundtrip(client.wayland);
    client.service.onOutputsChanged();
    roundtrip(client.wayland);
    stats = server.stats();
    TEST_CHECK(stats.ctmCommits == 2); // Hotplug forces a refresh at the same temperature.
    TEST_CHECK(stats.ctmSets == 5);    // Reapplies the unchanged matrix to all three outputs.

    client.service.setTemperatureOverride(6500, std::nullopt);
    roundtrip(client.wayland);
    stats = server.stats();
    TEST_CHECK(stats.ctmDestroys == 1); // Neutral means release, preserving compositor calibration.
    TEST_CHECK(stats.ctmCommits == 2);
  }

  void testBlockedOwnershipAndRecovery() {
    NightLightServer server(1);
    ClientFixture client;
    enableAt(client.service, 4000);
    server.addCtm(2, true);
    roundtrip(client.wayland);
    client.service.setTemperatureOverride(3500, std::nullopt);
    client.service.reevaluateSchedule();
    roundtrip(client.wayland);
    auto stats = server.stats();
    TEST_CHECK(stats.ctmBinds == 1);
    TEST_CHECK(stats.ctmDestroys == 1);
    const int deniedCommitCount = stats.ctmCommits;

    client.service.setForceEnabled(true); // Explicit activation allows one new attempt.
    roundtrip(client.wayland);
    stats = server.stats();
    TEST_CHECK(stats.ctmBinds == 2);
    TEST_CHECK(stats.ctmCommits == deniedCommitCount + 1);
  }

  void testCapabilityReplacement() {
    NightLightServer server(1);
    ClientFixture client;
    enableAt(client.service, 4000);
    roundtrip(client.wayland);
    TEST_CHECK(server.stats().gammaControls == 0);

    server.addGamma();
    roundtrip(client.wayland);
    auto stats = server.stats();
    TEST_CHECK(stats.gammaControls == 1);
    TEST_CHECK(stats.gammaUploads == 1);

    server.addCtm();
    roundtrip(client.wayland);
    stats = server.stats();
    TEST_CHECK(stats.ctmCommits == 1);
    TEST_CHECK(stats.gammaDestroys == 1); // CTM replaces gamma and releases its control.

    server.removeCtm();
    roundtrip(client.wayland);
    stats = server.stats();
    TEST_CHECK(stats.gammaControls == 2);
    TEST_CHECK(stats.gammaUploads == 2);

    server.removeGamma();
    roundtrip(client.wayland);
    TEST_CHECK(!client.wayland.extension<ShellGlobals>().hasNightLight());
    TEST_CHECK(client.service.currentKelvin() == -1);
    TEST_CHECK(server.stats().gammaDestroys == 2);
    TEST_CHECK(server.stats().ctmDestroys == 1);
  }

  void testDelayedGammaSizeAndLatestTemperature() {
    NightLightServer server(1);
    server.addGamma(true);
    ClientFixture client;
    enableAt(client.service, 4000);
    roundtrip(client.wayland);
    TEST_CHECK(server.stats().gammaControls == 1);
    TEST_CHECK(server.stats().gammaUploads == 0);

    client.service.setTemperatureOverride(2500, std::nullopt);
    server.advertiseGammaSizes();
    roundtrip(client.wayland);
    const auto stats = server.stats();
    TEST_CHECK(stats.gammaUploads == 1);
    TEST_CHECK(stats.ramps.size() == 1);
    const auto latest = night_light::kelvinToRgb(2500);
    const auto initial = night_light::kelvinToRgb(4000);
    TEST_CHECK(stats.ramps.front()[15] == 65535);
    TEST_CHECK(stats.ramps.front()[47] == static_cast<std::uint16_t>(latest.b * 65535.0));
    TEST_CHECK(stats.ramps.front()[47] < static_cast<std::uint16_t>(initial.b * 65535.0));
    client.service.setTemperatureOverride(6500, std::nullopt);
    client.service.reevaluateSchedule();
    roundtrip(client.wayland);
    TEST_CHECK(server.stats().gammaUploads == 2);
    TEST_CHECK(server.stats().gammaDestroys == 0);
  }

  void testGammaFailureRemovalAndDestruction() {
    NightLightServer server(2, 0, true);
    ClientFixture client;
    enableAt(client.service, 4000);
    roundtrip(client.wayland);
    TEST_CHECK(server.stats().gammaControls == 2);
    TEST_CHECK(server.stats().gammaUploads == 2);

    server.failGamma(0);
    roundtrip(client.wayland);
    client.service.setTemperatureOverride(2500, std::nullopt);
    roundtrip(client.wayland);
    auto stats = server.stats();
    TEST_CHECK(stats.gammaFailures == 1);
    TEST_CHECK(stats.gammaDestroys == 1);
    TEST_CHECK(stats.gammaUploads == 3); // The surviving output still accepts updates.

    server.removeOutput(1);
    roundtrip(client.wayland);
    client.service.onOutputsChanged();
    roundtrip(client.wayland);
    stats = server.stats();
    TEST_CHECK(stats.gammaDestroys == 2);
    TEST_CHECK(stats.gammaControls == 2);
  }

  void testDestructionWithPendingGammaSize() {
    NightLightServer server(1, 1, true);
    WaylandConnection wayland;
    {
      GammaService service(wayland);
      TEST_CHECK(wayland.connect());
      enableAt(service, 6500); // CTM v1 falls back to gamma even at neutral.
      // Wait for the control to be created without dispatching its size event on the default queue.
      auto* queue = wl_display_create_queue(wayland.display());
      TEST_CHECK(queue != nullptr);
      TEST_CHECK(wl_display_roundtrip_queue(wayland.display(), queue) >= 0);
      wl_event_queue_destroy(queue);
      TEST_CHECK(server.stats().gammaControls == 1);
    }
    roundtrip(wayland);
    const auto stats = server.stats();
    TEST_CHECK(stats.gammaDestroys == 1);
    TEST_CHECK(stats.gammaUploads == 0);
  }

} // namespace

int main() {
  testCtmLifecycleAndHotplug();
  testBlockedOwnershipAndRecovery();
  testCapabilityReplacement();
  testDelayedGammaSizeAndLatestTemperature();
  testGammaFailureRemovalAndDestruction();
  testDestructionWithPendingGammaSize();
}
