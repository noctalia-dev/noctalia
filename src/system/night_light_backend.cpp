#include "system/night_light_backend.h"

#include "core/log.h"
#include "hyprland-ctm-control-v1-client-protocol.h"
#include "shell/wayland/shell_globals.h"
#include "wayland/wayland_connection.h"
#include "wlr-gamma-control-unstable-v1-client-protocol.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <list>
#include <sys/mman.h>
#include <unistd.h>

namespace {
  constexpr Logger kLog("gamma");

  std::optional<night_light::CtmDiagonal> ctmMatrix(int kelvin, const night_light::RgbMultipliers& rgb) {
    if (kelvin == 6500) {
      return std::nullopt;
    }
    return night_light::CtmDiagonal{
        wl_fixed_from_double(rgb.r), wl_fixed_from_double(rgb.g), wl_fixed_from_double(rgb.b)
    };
  }

  class HyprlandCtmBackend final : public NightLightBackend {
  public:
    explicit HyprlandCtmBackend(WaylandConnection& wayland)
        : m_wayland(wayland), m_shellGlobals(wayland.extension<ShellGlobals>()) {}

    ~HyprlandCtmBackend() override { reset(); }

    void apply(int kelvin, const night_light::RgbMultipliers& rgb, bool outputsChanged) override {
      if (m_ctm != nullptr && m_lastKelvin == kelvin && !outputsChanged) {
        return;
      }
      const auto matrix = ctmMatrix(kelvin, rgb);
      if (!matrix || m_wayland.outputs().empty()) {
        reset();
        return;
      }
      if (m_blocked) {
        return;
      }
      if (m_ctm == nullptr) {
        m_ctm = m_shellGlobals.bindCtm();
        if (m_ctm == nullptr) {
          kLog.warn("could not bind Hyprland CTM");
          return;
        }
        static const hyprland_ctm_control_manager_v1_listener listener = {
            .blocked = [](void* data, hyprland_ctm_control_manager_v1*) {
              auto& backend = *static_cast<HyprlandCtmBackend*>(data);
              backend.reset();
              backend.m_blocked = true;
              kLog.warn("another client owns Hyprland CTM; toggle night light off and on to retry");
            },
        };
        hyprland_ctm_control_manager_v1_add_listener(m_ctm, &listener, this);
        kLog.info("using Hyprland CTM for night light");
      }

      // A commit resets any omitted output to identity, including unchanged outputs.
      for (const auto& output : m_wayland.outputs()) {
        if (output.output != nullptr) {
          hyprland_ctm_control_manager_v1_set_ctm_for_output(
              m_ctm, output.output, matrix->red, 0, 0, 0, matrix->green, 0, 0, 0, matrix->blue
          );
        }
      }
      hyprland_ctm_control_manager_v1_commit(m_ctm);
      m_lastKelvin = kelvin;
    }

    void reset() override {
      if (m_ctm != nullptr) {
        hyprland_ctm_control_manager_v1_destroy(m_ctm);
        m_ctm = nullptr;
      }
      m_blocked = false;
      m_lastKelvin = -1;
    }

    void beginAdjustment() override { m_blocked = false; }

  private:
    WaylandConnection& m_wayland;
    ShellGlobals& m_shellGlobals;
    hyprland_ctm_control_manager_v1* m_ctm = nullptr;
    bool m_blocked = false;
    int m_lastKelvin = -1;
  };

  class WlrGammaBackend final : public NightLightBackend {
  public:
    explicit WlrGammaBackend(WaylandConnection& wayland)
        : m_wayland(wayland), m_shellGlobals(wayland.extension<ShellGlobals>()) {}

    ~WlrGammaBackend() override { reset(); }

    void apply(int kelvin, const night_light::RgbMultipliers& rgb, bool outputsChanged) override {
      if (m_currentKelvin == kelvin && !outputsChanged) {
        return;
      }
      if (m_currentKelvin < 0) {
        kLog.info("using wlr-gamma-control for night light");
      }
      m_currentKelvin = kelvin;
      m_currentRgb = rgb;
      syncOutputs();
      applyGammaToAll(kelvin);
    }

    void reset() override {
      for (auto& output : m_outputs) {
        destroyOutputGamma(output);
      }
      m_outputs.clear();
      m_currentKelvin = -1;
      m_lastProfiledKelvin = -1;
    }

  private:
    struct OutputGamma {
      wl_output* wlOutput = nullptr;
      zwlr_gamma_control_v1* control = nullptr;
      std::uint32_t gammaSize = 0;
      WlrGammaBackend* owner;
    };

    static void onGammaSize(void* data, zwlr_gamma_control_v1*, std::uint32_t size) {
      auto& output = *static_cast<OutputGamma*>(data);
      output.gammaSize = size;
      // The requested temperature may have changed while waiting for the compositor.
      output.owner->applyGammaToOutput(output);
    }

    static void onGammaFailed(void* data, zwlr_gamma_control_v1*) {
      kLog.warn("gamma control failed for an output");
      destroyOutputGamma(*static_cast<OutputGamma*>(data));
    }

    void syncOutputs() {
      if (m_shellGlobals.gammaControlManager() == nullptr) {
        return;
      }
      const auto& wlOutputs = m_wayland.outputs();
      std::erase_if(m_outputs, [&](OutputGamma& output) {
        const bool present = std::ranges::any_of(wlOutputs, [&](const auto& waylandOutput) {
          return waylandOutput.output == output.wlOutput;
        });
        if (!present) {
          destroyOutputGamma(output);
        }
        return !present;
      });

      for (const auto& waylandOutput : wlOutputs) {
        if (waylandOutput.output == nullptr) {
          continue;
        }
        const bool found = std::ranges::any_of(m_outputs, [&](const OutputGamma& output) {
          return output.wlOutput == waylandOutput.output;
        });
        if (found) {
          continue;
        }
        auto* control =
            zwlr_gamma_control_manager_v1_get_gamma_control(m_shellGlobals.gammaControlManager(), waylandOutput.output);
        auto& output = m_outputs.emplace_back(
            OutputGamma{
                .wlOutput = waylandOutput.output,
                .control = control,
                .owner = this,
            }
        );
        static const zwlr_gamma_control_v1_listener listener = {
            .gamma_size = &WlrGammaBackend::onGammaSize,
            .failed = &WlrGammaBackend::onGammaFailed,
        };
        zwlr_gamma_control_v1_add_listener(control, &listener, &output);
      }
    }

    static void destroyOutputGamma(OutputGamma& output) {
      if (output.control != nullptr) {
        zwlr_gamma_control_v1_destroy(output.control);
        output.control = nullptr;
      }
      output.gammaSize = 0;
    }

    void applyGammaToOutput(const OutputGamma& output) const {
      if (output.control == nullptr || output.gammaSize == 0) {
        return;
      }

      const std::size_t tableBytes = 3 * output.gammaSize * sizeof(std::uint16_t);
      const int fd = memfd_create("gamma", MFD_CLOEXEC);
      if (fd < 0) {
        kLog.warn("memfd_create failed");
        return;
      }
      if (ftruncate(fd, static_cast<off_t>(tableBytes)) < 0) {
        ::close(fd);
        kLog.warn("ftruncate failed for gamma ramp");
        return;
      }
      auto* data = static_cast<std::uint16_t*>(mmap(nullptr, tableBytes, PROT_WRITE, MAP_SHARED, fd, 0));
      if (data == MAP_FAILED) {
        ::close(fd);
        kLog.warn("mmap failed for gamma ramp");
        return;
      }
      fillGammaRamp(data, output.gammaSize, m_currentRgb);
      munmap(data, tableBytes);
      zwlr_gamma_control_v1_set_gamma(output.control, fd);
      ::close(fd);
    }

    static void fillGammaRamp(std::uint16_t* ramp, std::uint32_t size, const night_light::RgbMultipliers& rgb) {
      const double scale = 65535.0 / static_cast<double>(size - 1);
      for (std::uint32_t i = 0; i < size; ++i) {
        const double base = i * scale;
        ramp[i] = static_cast<std::uint16_t>(std::clamp(rgb.r * base, 0.0, 65535.0));
        ramp[size + i] = static_cast<std::uint16_t>(std::clamp(rgb.g * base, 0.0, 65535.0));
        ramp[2 * size + i] = static_cast<std::uint16_t>(std::clamp(rgb.b * base, 0.0, 65535.0));
      }
    }

    void applyGammaToAll(int kelvin) {
      const auto upload = [this] {
        for (const auto& output : m_outputs) {
          applyGammaToOutput(output);
        }
      };
      // Compare an empty roundtrip with one carrying the uploads. A private queue avoids
      // dispatching registry callbacks that could replace this backend during measurement.
      auto* queue = night_light::profilingEnabled() ? wl_display_create_queue(m_wayland.display()) : nullptr;
      if (queue == nullptr) {
        upload();
        return;
      }
      const auto baselineStart = std::chrono::steady_clock::now();
      wl_display_roundtrip_queue(m_wayland.display(), queue);
      const auto baselineEnd = std::chrono::steady_clock::now();
      upload();
      const auto submitEnd = std::chrono::steady_clock::now();
      wl_display_roundtrip_queue(m_wayland.display(), queue);
      const auto done = std::chrono::steady_clock::now();
      wl_event_queue_destroy(queue);
      const auto ms = [](auto from, auto to) { return std::chrono::duration<double, std::milli>(to - from).count(); };
      const int deltaKelvin = m_lastProfiledKelvin < 0 ? 0 : kelvin - m_lastProfiledKelvin;
      m_lastProfiledKelvin = kelvin;
      const double baselineMs = ms(baselineStart, baselineEnd);
      const double gammaMs = ms(submitEnd, done);
      kLog.info(
          "profile: {}K (step {:+}K) outputs={} submit={:.2F}ms baseline-roundtrip={:.2F}ms "
          "gamma-roundtrip={:.2F}ms marginal={:+.2F}ms",
          kelvin, deltaKelvin, m_outputs.size(), ms(baselineEnd, submitEnd), baselineMs, gammaMs, gammaMs - baselineMs
      );
    }

    WaylandConnection& m_wayland;
    ShellGlobals& m_shellGlobals;
    std::list<OutputGamma> m_outputs;
    int m_currentKelvin = -1;
    int m_lastProfiledKelvin = -1;
    night_light::RgbMultipliers m_currentRgb;
  };
} // namespace

std::optional<night_light::CtmDiagonal> night_light::ctmForKelvin(int kelvin) {
  return ctmMatrix(kelvin, kelvinToRgb(kelvin));
}

bool night_light::profilingEnabled() {
  static const bool enabled = std::getenv("NOCTALIA_GAMMA_PROFILE") != nullptr;
  return enabled;
}

std::unique_ptr<NightLightBackend> createNightLightBackend(WaylandConnection& wayland) {
  auto& shellGlobals = wayland.extension<ShellGlobals>();
  switch (shellGlobals.nightLightBackend()) {
  case night_light::Backend::Ctm:
    return std::make_unique<HyprlandCtmBackend>(wayland);
  case night_light::Backend::Gamma:
    return std::make_unique<WlrGammaBackend>(wayland);
  case night_light::Backend::None:
    return nullptr;
  }
  return nullptr;
}
