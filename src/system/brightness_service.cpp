#include "system/brightness_service.h"

#include "compositors/compositor_detect.h"
#include "compositors/compositor_platform.h"
#include "compositors/umbriel/umbriel_color_backend.h"
#include "config/config_types.h"
#include "core/inotify/inotify.h"
#include "core/log.h"
#include "core/timer_manager.h"
#include "dbus/system_bus.h"
#include "ipc/ipc_arg_parse.h"
#include "ipc/ipc_service.h"
#include "system/day_night_schedule.h"
#include "system/process.h"
#include "util/string_utils.h"
#include "wayland/wayland_connection.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <sdbus-c++/IProxy.h>
#include <sdbus-c++/Types.h>
#include <set>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

  constexpr Logger kLog("brightness");
  constexpr float kDefaultBrightnessStep = 0.05F;

  namespace fs = std::filesystem;

  constexpr std::chrono::milliseconds kDdcDetectTimeout{15000};
  constexpr std::chrono::milliseconds kDdcQueryTimeout{10000};
  constexpr std::chrono::milliseconds kDdcSetTimeout{8000};
  constexpr std::chrono::seconds kDdcFailureCooldown{30};
  constexpr int kDdcFailureThreshold = 3;
  // The compositor colour request blocks this thread and runs several times a second while scrolling.
  constexpr std::chrono::milliseconds kColorStateCacheTtl{250};
  enum class RuntimeBackend : std::uint8_t {
    Backlight,
    Ddcutil,
    // The compositor SDR white of an output with no panel control of its own.
    SdrWhite,
  };

  struct DisplayInternal {
    BrightnessDisplay pub;
    RuntimeBackend backend = RuntimeBackend::Backlight;
    int maxRaw = 0;
    std::string backlightName;
    std::string sysfsPath;
    std::string connectorName;
    // The output can render HDR, so a brightness change also sets the compositor SDR white.
    bool sdrWhite = false;
    // The output renders HDR right now, so its SDR white and not its panel is the level it shows.
    bool hdrActive = false;
    int inotifyWd = -1;

    int ddcBus = -1;
    // Incremented on each user brightness write; completions with an older epoch are ignored.
    std::uint64_t ddcWriteEpoch = 0;
    int failureCount = 0;
    bool quarantined = false;
    std::chrono::steady_clock::time_point cooldownUntil;
  };

  struct DdcCandidate {
    std::string connectorName;
    std::string label;
    int bus = -1;
    int currentRaw = -1;
    int maxRaw = 100;
    std::uint64_t writeEpoch = 0;
  };

  struct DdcDetectResult {
    std::vector<DdcCandidate> candidates;
    std::set<std::pair<std::string, int>> reportedDisplays;
  };

  struct DdcDetectJob {
    std::uint64_t generation = 0;
    std::uint64_t discoveryEpoch = 0;
    std::chrono::steady_clock::time_point dueAt;
    std::vector<std::string> ignoreMmids;
    std::set<std::string> connectors;
    std::map<int, std::string> pinnedConnectors;
    std::set<std::pair<std::string, int>> controlledDisplays;
    std::map<std::pair<std::string, int>, std::uint64_t> writeEpochs;
    std::shared_ptr<std::atomic<bool>> cancel;
  };

  struct CommandResult {
    bool launched = false;
    bool timedOut = false;
    bool cancelled = false;
    int exitCode = -1;
    std::string output;
  };

  struct DdcJob {
    std::uint64_t generation = 0;
    std::uint64_t writeEpoch = 0;
    std::string displayId;
    int bus = -1;
    int targetRaw = -1;
    int maxRaw = 100;
  };

  struct WorkerCompletion {
    enum class Type : std::uint8_t {
      Detect,
      Refresh,
      Set,
    };

    Type type = Type::Detect;
    std::uint64_t generation = 0;
    std::uint64_t discoveryEpoch = 0;
    std::uint64_t writeEpoch = 0;
    std::string displayId;
    int bus = -1;
    bool success = false;
    bool timedOut = false;
    int currentRaw = -1;
    int maxRaw = 100;
    std::string detail;
    std::vector<DdcCandidate> candidates;
    std::set<std::pair<std::string, int>> reportedDisplays;
  };

  const sdbus::ServiceName kLogindBusName{"org.freedesktop.login1"};
  constexpr auto kLogindManagerInterface = "org.freedesktop.login1.Manager";
  constexpr auto kLogindSessionInterface = "org.freedesktop.login1.Session";

  std::string joinBrightnessDisplayIds(const BrightnessService& service) {
    std::string out;
    for (const auto& display : service.displays()) {
      if (!display.controllable) {
        continue;
      }
      if (!out.empty()) {
        out += ", ";
      }
      out += display.id;
    }
    return out;
  }

  int readSysfsInt(const std::string& path) {
    std::ifstream file(path);
    int value = -1;
    if (file.is_open()) {
      file >> value;
    }
    return value;
  }

  float normalizedBrightness(int currentRaw, int maxRaw) {
    if (currentRaw < 0 || maxRaw <= 0) {
      return 0.0F;
    }
    return std::clamp(static_cast<float>(currentRaw) / static_cast<float>(maxRaw), 0.0F, 1.0F);
  }

  float readBacklightBrightness(const std::string& sysfsPath, int maxRaw) {
    const int requested = readSysfsInt(sysfsPath + "/brightness");
    return normalizedBrightness(requested, maxRaw);
  }

  const WaylandOutput* findOutputByConnector(const WaylandConnection& wayland, std::string_view connectorName) {
    if (connectorName.empty()) {
      return nullptr;
    }
    for (const auto& output : wayland.outputs()) {
      if (output.connectorName == connectorName) {
        return &output;
      }
    }
    return nullptr;
  }

  BrightnessBackendPreference backendPreferenceForOutput(const BrightnessConfig& config, const WaylandOutput* output) {
    if (output == nullptr) {
      return BrightnessBackendPreference::Auto;
    }

    for (const auto& override : config.monitorOverrides) {
      const std::string match = !override.match.empty() ? override.match : std::string{};
      if (match.empty() || !outputMatchesSelector(match, *output)) {
        continue;
      }
      if (override.backend.has_value()) {
        return *override.backend;
      }
      break;
    }

    return BrightnessBackendPreference::Auto;
  }

  // Returns the explicit backlight device name/path configured for this output, if any.
  std::optional<std::string> backlightDeviceForOutput(const BrightnessConfig& config, const WaylandOutput* output) {
    if (output == nullptr) {
      return std::nullopt;
    }

    for (const auto& override : config.monitorOverrides) {
      if (override.match.empty() || !outputMatchesSelector(override.match, *output)) {
        continue;
      }
      if (override.backlightDevice.has_value()) {
        return override.backlightDevice;
      }
      break;
    }

    return std::nullopt;
  }

  // Returns the sysfs device name from either a bare name ("intel_backlight") or a path.
  std::string_view extractBacklightDeviceName(std::string_view deviceSpec) {
    const auto lastSlash = deviceSpec.rfind('/');
    if (lastSlash != std::string_view::npos) {
      return deviceSpec.substr(lastSlash + 1);
    }
    return deviceSpec;
  }

  void applyOutputMetadata(BrightnessDisplay& display, const WaylandOutput& output) {
    display.label = output.description.empty() ? output.connectorName : output.description;
    display.physicalWidth = output.width;
    display.physicalHeight = output.height;
    display.logicalWidth = output.logicalWidth;
    display.logicalHeight = output.logicalHeight;
    display.scaleNumerator = output.configuredScaleNumerator;
  }

  BrightnessDisplay disabledDisplayForOutput(const WaylandOutput& output) {
    BrightnessDisplay display;
    display.id = output.connectorName;
    display.controllable = false;
    applyOutputMetadata(display, output);
    if (display.label.empty()) {
      display.label = output.connectorName;
    }
    return display;
  }

  struct BacklightConnectorResolution {
    std::string connectorName;
    bool exactDrmMatch = false;
  };

  std::string readBacklightType(const std::string& sysfsPath) {
    std::ifstream file(sysfsPath + "/type");
    std::string type;
    if (!file.is_open()) {
      return {};
    }
    std::getline(file, type);
    return StringUtils::toLower(StringUtils::trim(type));
  }

  BacklightConnectorResolution
  resolveBacklightConnector(const std::string& sysfsPath, const WaylandConnection& wayland) {
    std::error_code ec;

    const auto devicePath = fs::canonical(sysfsPath + "/device", ec);
    if (ec) {
      return {};
    }

    const std::string devicePathStr = devicePath.string();
    const std::string drmClassPath = "/sys/class/drm";
    DIR* dir = ::opendir(drmClassPath.c_str());
    if (dir == nullptr) {
      return {};
    }

    std::string match;
    while (auto* entry = ::readdir(dir)) {
      const std::string name = entry->d_name;
      if (!name.contains('-')) {
        continue;
      }

      const auto dashPos = name.find('-');
      if (dashPos == std::string::npos) {
        continue;
      }

      const std::string connector = name.substr(dashPos + 1);
      if (findOutputByConnector(wayland, connector) == nullptr) {
        continue;
      }

      const auto drmConnectorPath = fs::canonical(fs::path(drmClassPath) / name, ec);
      if (ec) {
        continue;
      }

      const std::string drmConnectorStr = drmConnectorPath.string();
      if (devicePathStr == drmConnectorStr || devicePathStr.starts_with(drmConnectorStr + "/")) {
        match = connector;
        break;
      }
    }
    ::closedir(dir);

    if (!match.empty()) {
      return {.connectorName = match, .exactDrmMatch = true};
    }

    if (match.empty()) {
      for (const auto& output : wayland.outputs()) {
        if (output.connectorName.starts_with("eDP")) {
          return {.connectorName = output.connectorName, .exactDrmMatch = false};
        }
      }
    }

    return {};
  }

  int backlightTypeRank(std::string_view type) {
    if (type == "raw") {
      return 0;
    }
    if (type == "platform") {
      return 1;
    }
    if (type == "firmware") {
      return 2;
    }
    return 3;
  }

  int backlightNamePenalty(std::string_view name) {
    if (name.starts_with("nvidia")) {
      return 2;
    }
    if (name.starts_with("acpi_video")) {
      return 1;
    }
    return 0;
  }

  struct BacklightCandidate {
    DisplayInternal display;
    bool exactDrmMatch = false;
    std::string type;
  };

  bool isBetterBacklightCandidate(const BacklightCandidate& current, const BacklightCandidate& next) {
    if (current.exactDrmMatch != next.exactDrmMatch) {
      return next.exactDrmMatch;
    }

    const int currentTypeRank = backlightTypeRank(current.type);
    const int nextTypeRank = backlightTypeRank(next.type);
    if (currentTypeRank != nextTypeRank) {
      return nextTypeRank < currentTypeRank;
    }

    const int currentPenalty = backlightNamePenalty(current.display.backlightName);
    const int nextPenalty = backlightNamePenalty(next.display.backlightName);
    if (currentPenalty != nextPenalty) {
      return nextPenalty < currentPenalty;
    }

    if (current.display.maxRaw != next.display.maxRaw) {
      return next.display.maxRaw > current.display.maxRaw;
    }

    return next.display.backlightName < current.display.backlightName;
  }

  sdbus::ObjectPath resolveSessionPath(sdbus::IConnection& connection) {
    try {
      auto managerProxy = sdbus::createProxy(connection, kLogindBusName, sdbus::ObjectPath{"/org/freedesktop/login1"});

      if (const char* sessionId = std::getenv("XDG_SESSION_ID"); sessionId != nullptr && sessionId[0] != '\0') {
        try {
          sdbus::ObjectPath sessionPath;
          managerProxy->callMethod("GetSession")
              .onInterface(kLogindManagerInterface)
              .withArguments(std::string(sessionId))
              .storeResultsTo(sessionPath);
          return sessionPath;
        } catch (const sdbus::Error& e) {
          kLog.debug("failed to resolve logind session via XDG_SESSION_ID={}: {}", sessionId, e.what());
        }
      }

      sdbus::ObjectPath sessionPath;
      managerProxy->callMethod("GetSessionByPID")
          .onInterface(kLogindManagerInterface)
          .withArguments(static_cast<std::uint32_t>(::getpid()))
          .storeResultsTo(sessionPath);
      return sessionPath;
    } catch (const sdbus::Error& e) {
      kLog.warn("failed to resolve logind session: {}", e.what());
      return sdbus::ObjectPath{"/org/freedesktop/login1/session/auto"};
    }
  }

  std::optional<int> parseTrailingInteger(std::string_view input) {
    std::size_t end = input.size();
    while (end > 0 && !std::isdigit(static_cast<unsigned char>(input[end - 1]))) {
      --end;
    }
    if (end == 0) {
      return std::nullopt;
    }

    std::size_t start = end;
    while (start > 0 && std::isdigit(static_cast<unsigned char>(input[start - 1])) != 0) {
      --start;
    }
    if (start == end) {
      return std::nullopt;
    }

    int value = 0;
    const auto result = std::from_chars(input.data() + start, input.data() + end, value);
    if (result.ec != std::errc{} || result.ptr != input.data() + end) {
      return std::nullopt;
    }
    return value;
  }

  std::optional<int> parseI2cBus(std::string_view line) {
    const std::size_t pathPos = line.find("/dev/i2c-");
    if (pathPos != std::string::npos) {
      return parseTrailingInteger(line.substr(pathPos));
    }
    return parseTrailingInteger(line);
  }

  std::string normalizeConnectorName(std::string_view raw) {
    std::string connector = StringUtils::trim(raw);
    if (connector.starts_with("card")) {
      const auto dash = connector.find('-');
      if (dash != std::string::npos) {
        connector = connector.substr(dash + 1);
      }
    }
    return connector;
  }

  std::optional<std::pair<int, int>> parseDdcVcpBrightness(const std::string& output) {
    std::size_t start = 0;
    while (start <= output.size()) {
      const std::size_t end = output.find('\n', start);
      const std::string line = output.substr(start, end == std::string::npos ? output.size() - start : end - start);
      const std::string lower = StringUtils::toLower(line);
      const std::size_t currentPos = lower.find("current value");
      const std::size_t maxPos = lower.find("max value");
      if (currentPos == std::string::npos || maxPos == std::string::npos || maxPos <= currentPos) {
        if (end == std::string::npos) {
          break;
        }
        start = end + 1;
        continue;
      }

      const auto current = parseTrailingInteger(line.substr(currentPos, maxPos - currentPos));
      const auto max = parseTrailingInteger(line.substr(maxPos));
      if (current.has_value() && max.has_value() && *max > 0) {
        return std::pair<int, int>{*current, *max};
      }

      if (end == std::string::npos) {
        break;
      }
      start = end + 1;
    }
    return std::nullopt;
  }

  CommandResult runCommandCapture(
      const std::vector<std::string>& args, std::chrono::milliseconds timeout,
      const std::shared_ptr<std::atomic<bool>>& cancel
  ) {
    if (cancel->load(std::memory_order_relaxed)) {
      return {.cancelled = true};
    }

    process::RunOptions options;
    options.timeout = timeout;
    options.cancel = cancel;
    process::RunResult runResult = process::runSync(args, options);

    std::string output = std::move(runResult.out);
    if (!runResult.err.empty()) {
      if (!output.empty()) {
        output += '\n';
      }
      output += runResult.err;
    }

    const bool cancelled = cancel->load(std::memory_order_relaxed);
    return {
        .launched = runResult.exitCode >= 0,
        .timedOut = runResult.timedOut && !cancelled,
        .cancelled = cancelled,
        .exitCode = runResult.exitCode,
        .output = std::move(output),
    };
  }

  std::vector<std::string> ddcDetectArgs(const std::vector<std::string>& ignoreMmids) {
    std::vector<std::string> args{"ddcutil", "--noconfig"};
    for (const auto& mmid : ignoreMmids) {
      args.emplace_back("--ignore-mmid");
      args.push_back(mmid);
    }
    args.emplace_back("detect");
    return args;
  }

  std::vector<std::string> ddcBaseArgs(int bus) {
    return {"ddcutil", "--noconfig", "--enable-dynamic-sleep", "--sleep-multiplier",
            "0.1",     "--bus",      std::to_string(bus)};
  }

  std::optional<std::pair<int, int>> queryDdcBrightness(
      int bus, std::chrono::milliseconds timeout, std::string* detailOut,
      const std::shared_ptr<std::atomic<bool>>& cancel
  ) {
    auto args = ddcBaseArgs(bus);
    args.emplace_back("getvcp");
    args.emplace_back("10");

    const CommandResult result = runCommandCapture(args, timeout, cancel);
    if (detailOut != nullptr) {
      *detailOut = result.output;
    }
    if (!result.launched || result.timedOut || result.cancelled || result.exitCode != 0) {
      return std::nullopt;
    }
    return parseDdcVcpBrightness(result.output);
  }

  DdcDetectResult
  detectDdcDisplays(std::chrono::milliseconds timeout, const DdcDetectJob& job, std::string* detailOut) {
    const auto& cancel = job.cancel;
    auto args = ddcDetectArgs(job.ignoreMmids);
    const CommandResult detectResult = runCommandCapture(args, timeout, cancel);
    if (detailOut != nullptr) {
      *detailOut = detectResult.output;
    }
    if (detectResult.cancelled) {
      return {};
    }
    if (!detectResult.launched) {
      kLog.warn("ddcutil detect could not be launched");
      return {};
    }
    if (detectResult.timedOut) {
      kLog.warn("ddcutil detect timed out after {}ms", timeout.count());
      return {};
    }
    if (detectResult.exitCode != 0) {
      kLog.warn(
          "ddcutil detect failed with exit code {}: {}", detectResult.exitCode, StringUtils::trim(detectResult.output)
      );
      return {};
    }

    DdcDetectResult result;
    DdcCandidate current;
    bool inDisplay = false;

    auto flushCurrent = [&] {
      if (cancel->load(std::memory_order_relaxed)) {
        current = DdcCandidate{};
        return;
      }
      if (inDisplay && current.bus >= 0 && !current.connectorName.empty()) {
        std::string connector = current.connectorName;
        if (const auto pin = job.pinnedConnectors.find(current.bus); pin != job.pinnedConnectors.end()) {
          connector = pin->second;
        } else if (std::ranges::any_of(job.pinnedConnectors, [&connector](const auto& entry) {
                     return entry.second == connector;
                   })) {
          current = DdcCandidate{};
          return;
        }
        if (!job.connectors.contains(connector)) {
          current = DdcCandidate{};
          return;
        }
        result.reportedDisplays.emplace(connector, current.bus);
        if (job.controlledDisplays.contains({connector, current.bus})) {
          current = DdcCandidate{};
          return;
        }
        if (const auto epoch = job.writeEpochs.find({connector, current.bus}); epoch != job.writeEpochs.end()) {
          current.writeEpoch = epoch->second;
        }
        if (std::string getvcpDetail; true) {
          const auto brightness = queryDdcBrightness(current.bus, kDdcQueryTimeout, &getvcpDetail, cancel);
          if (brightness.has_value()) {
            current.currentRaw = brightness->first;
            current.maxRaw = brightness->second;
          } else if (!cancel->load(std::memory_order_relaxed)) {
            kLog.warn(
                "ddcutil: skipping bus {} because brightness query failed: {}", current.bus,
                StringUtils::trim(getvcpDetail)
            );
          }
        }
        if (current.currentRaw >= 0 && current.maxRaw > 0) {
          result.candidates.push_back(current);
        }
      }
      current = DdcCandidate{};
    };

    std::size_t start = 0;
    while (start <= detectResult.output.size()) {
      const std::size_t end = detectResult.output.find('\n', start);
      const std::string line = StringUtils::trim(
          detectResult.output.substr(start, end == std::string::npos ? detectResult.output.size() - start : end - start)
      );
      if (line.starts_with("Display ")) {
        flushCurrent();
        inDisplay = !line.starts_with("Display not found");
      } else if (line.starts_with("Invalid display") || line.starts_with("DDC_disabled")) {
        flushCurrent();
        inDisplay = false;
      } else if (line.starts_with("I2C bus:")) {
        if (const auto bus = parseI2cBus(line); bus.has_value()) {
          current.bus = *bus;
        }
      } else if (line.starts_with("DRM connector:")) {
        current.connectorName = normalizeConnectorName(line.substr(std::strlen("DRM connector:")));
      } else if (line.starts_with("DRM_connector:")) {
        current.connectorName = normalizeConnectorName(line.substr(std::strlen("DRM_connector:")));
      } else if (line.starts_with("Monitor:")) {
        current.label = StringUtils::trim(line.substr(std::strlen("Monitor:")));
      } else if (line.starts_with("Model:") && current.label.empty()) {
        current.label = StringUtils::trim(line.substr(std::strlen("Model:")));
      }

      if (end == std::string::npos) {
        break;
      }
      start = end + 1;
    }

    flushCurrent();
    if (cancel->load(std::memory_order_relaxed)) {
      return {};
    }
    kLog.info("ddcutil detect parsed {} candidate display(s)", result.candidates.size());
    return result;
  }

  std::map<int, std::string> pinnedConnectorByBus(const BrightnessConfig& config, const WaylandConnection& wayland) {
    std::map<int, std::string> pins;
    std::set<int> contestedBuses;

    for (const auto& output : wayland.outputs()) {
      if (output.connectorName.empty()) {
        continue;
      }

      const auto override = std::ranges::find_if(config.monitorOverrides, [&output](const auto& entry) {
        return !entry.match.empty() && outputMatchesSelector(entry.match, output);
      });
      if (override == config.monitorOverrides.end() || !override->ddcBus.has_value()) {
        continue;
      }

      const BrightnessBackendPreference preference = backendPreferenceForOutput(config, &output);
      if (preference == BrightnessBackendPreference::None || preference == BrightnessBackendPreference::Backlight) {
        kLog.debug(
            "ignoring ddc_bus {} for connector '{}' because backend is not set to 'ddcutil'", *override->ddcBus,
            output.connectorName
        );
        continue;
      }

      if (const auto [it, inserted] = pins.try_emplace(*override->ddcBus, output.connectorName); !inserted) {
        kLog.warn(
            "ignoring ddc_bus {} because both '{}' and '{}' pin it; only one connector can own a bus",
            *override->ddcBus, it->second, output.connectorName
        );
        contestedBuses.insert(*override->ddcBus);
      }
    }

    for (const int contestedBus : contestedBuses) {
      pins.erase(contestedBus);
    }

    return pins;
  }

} // namespace

struct BrightnessService::Impl {
  SystemBus* bus = nullptr;
  WaylandConnection& wayland;
  CompositorPlatform& platform;
  BrightnessConfig activeConfig;
  LocationConfig locationConfig;
  ChangeCallback changeCallback;

  std::vector<BrightnessDisplay> publicDisplays;
  std::vector<DisplayInternal> internals;

  compositors::umbriel::ColorStates colorStates;
  std::chrono::steady_clock::time_point colorStatesAt;

  bool fadeSnapshotCaptured = false;
  bool fadePhaseAtEntry = false;
  struct FadeStart {
    float level = 1.0F;
    float progress = 0.0F; // window progress (0..1) at which level was captured
  };
  std::unordered_map<std::string, float> baselineBrightness;
  std::unordered_map<std::string, FadeStart> fadeStarts;
  // Last scheduled target per display. Outside a fade it suppresses rewrites, so a manual level
  // set after the boundary survives display re-detection.
  std::unordered_map<std::string, float> lastScheduledBrightness;
  // Time until the fastest fading display moves by one step; empty when no display is fading.
  std::optional<std::chrono::milliseconds> fadeStepDelay;
  bool scheduledWriteActive = false;
  std::optional<double> resolvedLatitude;
  std::optional<double> resolvedLongitude;

  Timer m_scheduleTimer;

  std::unique_ptr<sdbus::IProxy> sessionProxy;
  sdbus::ObjectPath sessionPath;

  Inotify m_inotify;

  int eventFd = -1;
  int epollFd = -1;
  std::uint64_t generation = 0;
  std::uint64_t discoveryEpoch = 0;
  BrightnessDdcRetryDelays retryDelays;
  BrightnessScheduleTiming timing;
  BrightnessClockFn clock;
  std::size_t discoveryRetryCount = 0;
  bool discoveryExhausted = false;
  bool warnedMissingDdcutil = false;

  std::mutex workerMutex;
  std::condition_variable workerCv;
  std::thread workerThread;
  std::shared_ptr<std::atomic<bool>> workerCancel = std::make_shared<std::atomic<bool>>(false);
  bool workerStop = false;
  std::optional<DdcDetectJob> pendingDetect;
  std::shared_ptr<std::atomic<bool>> discoveryCancel;
  std::unordered_map<std::string, DdcJob> pendingWrites;
  std::unordered_map<std::string, DdcJob> pendingRefreshes;
  std::queue<WorkerCompletion> completions;

  Impl(
      SystemBus* systemBus, CompositorPlatform& compositorPlatform, BrightnessConfig config, LocationConfig location,
      BrightnessDdcRetryDelays ddcRetryDelays, BrightnessScheduleTiming scheduleTiming, BrightnessClockFn clockFn
  )
      : bus(systemBus), wayland(compositorPlatform.wayland()), platform(compositorPlatform),
        activeConfig(std::move(config)), locationConfig(std::move(location)), retryDelays(ddcRetryDelays),
        timing(scheduleTiming), clock(clockFn ? std::move(clockFn) : [] { return std::chrono::system_clock::now(); }) {
    setupPollFds();
    workerThread = std::thread([this] { workerLoop(); });
  }

  ~Impl() {
    requestStop();
    if (workerThread.joinable()) {
      workerThread.join();
    }
    clearBacklightWatches();
    if (epollFd >= 0) {
      ::close(epollFd);
    }
    if (eventFd >= 0) {
      ::close(eventFd);
    }
  }

  void requestStop() {
    workerCancel->store(true, std::memory_order_relaxed);
    {
      std::scoped_lock lock(workerMutex);
      workerStop = true;
      if (discoveryCancel != nullptr) {
        discoveryCancel->store(true, std::memory_order_relaxed);
      }
      pendingDetect.reset();
      pendingWrites.clear();
      pendingRefreshes.clear();
      workerCv.notify_all();
    }
  }

  void setupPollFds() {
    if (eventFd < 0) {
      eventFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
      if (eventFd < 0) {
        kLog.warn("eventfd failed, asynchronous DDC brightness updates will be disabled");
      }
    }

    if (epollFd < 0 && (m_inotify.fd() >= 0 || eventFd >= 0)) {
      epollFd = epoll_create1(EPOLL_CLOEXEC);
      if (epollFd < 0) {
        kLog.warn("epoll_create1 failed, brightness watcher integration degraded");
        return;
      }

      auto addFd = [this](int fd) {
        if (fd < 0) {
          return;
        }
        epoll_event event{};
        event.events = EPOLLIN;
        event.data.fd = fd;
        if (epoll_ctl(epollFd, EPOLL_CTL_ADD, fd, &event) != 0) {
          kLog.warn("epoll_ctl add failed for fd {}", fd);
        }
      };

      addFd(m_inotify.fd());
      addFd(eventFd);
    }
  }

  void scheduleScheduleTimer() {
    if (!activeConfig.enableScheduledBrightness) {
      m_scheduleTimer.stop();
      return;
    }

    const bool manualMode = day_night_schedule::isManualMode(locationConfig);
    const auto eval = day_night_schedule::evaluate(locationConfig, resolvedLatitude, resolvedLongitude, clock());

    if (!manualMode) {
      const auto coords = day_night_schedule::resolveCoordinates(locationConfig, resolvedLatitude, resolvedLongitude);
      if (!coords.latitude.has_value() || !coords.longitude.has_value()) {
        m_scheduleTimer.stop();
        return;
      }
    }

    std::chrono::milliseconds delay = eval.untilBoundary - timing.halfFade;
    if (eval.untilBoundary < timing.halfFade) {
      delay =
          std::clamp(fadeStepDelay.value_or(timing.maxTickInterval), timing.minTickInterval, timing.maxTickInterval);
    }
    delay = std::min(delay, eval.untilBoundary);
    const bool firesAtBoundary = delay == eval.untilBoundary;
    m_scheduleTimer.start(delay, [this, firesAtBoundary] {
      if (firesAtBoundary) {
        kLog.info("brightness schedule: phase boundary reached");
      }
      runSchedule();
    });
  }

  void runSchedule() {
    applyScheduledBrightnessIfNeeded();
    scheduleScheduleTimer();
  }

  void reload(const BrightnessConfig& config, const LocationConfig& location) {
    // Schedule target values must NOT trigger a display rebuild: rebuilding tears down the DDC
    // displays and the re-detect is async, so the new targets would only land on the next tick.
    auto stripScheduleValues = [](const BrightnessConfig& c) {
      BrightnessConfig copy = c;
      copy.scheduledDayBrightness = 0.0F;
      copy.scheduledNightBrightness = 0.0F;
      for (auto& monitorOverride : copy.monitorOverrides) {
        monitorOverride.scheduledDayBrightness.reset();
        monitorOverride.scheduledNightBrightness.reset();
      }
      return copy;
    };
    const bool structureChanged = stripScheduleValues(activeConfig) != stripScheduleValues(config);
    activeConfig = config;
    locationConfig = location;
    lastScheduledBrightness.clear();
    if (structureChanged) {
      rebuildState(true);
    }
    runSchedule();
  }

  void setResolvedCoordinates(std::optional<double> latitude, std::optional<double> longitude) {
    if (latitude.has_value() && !std::isfinite(*latitude)) {
      latitude.reset();
    }
    if (longitude.has_value() && !std::isfinite(*longitude)) {
      longitude.reset();
    }
    if (resolvedLatitude == latitude && resolvedLongitude == longitude) {
      return;
    }
    resolvedLatitude = latitude;
    resolvedLongitude = longitude;
    runSchedule();
  }

  void onOutputsChanged() { rebuildState(true); }

  void rebuildState(bool notify) {
    const auto oldPublic = publicDisplays;
    ++generation;

    clearBacklightWatches();
    removeDdcDisplays();
    updateSessionProxy();
    enumerateBacklights();
    syncSdrWhiteDisplays();
    refreshColorStates();
    rebuildPublic();
    scheduleDdcDetect();

    if (notify && oldPublic != publicDisplays && changeCallback) {
      changeCallback();
    }
  }

  void updateSessionProxy() {
    sessionProxy.reset();
    if (bus == nullptr) {
      return;
    }

    sessionPath = resolveSessionPath(bus->connection());
    sessionProxy = sdbus::createProxy(bus->connection(), kLogindBusName, sessionPath);
  }

  void clearBacklightWatches() {
    if (m_inotify.fd() >= 0) {
      for (auto& display : internals) {
        if (display.inotifyWd >= 0) {
          m_inotify.unwatch(display.inotifyWd);
          display.inotifyWd = -1;
        }
      }
    }
    std::erase_if(internals, [](const DisplayInternal& display) {
      return display.backend == RuntimeBackend::Backlight;
    });
  }

  void removeDdcDisplays() {
    std::erase_if(internals, [](const DisplayInternal& display) { return display.backend == RuntimeBackend::Ddcutil; });
    {
      std::scoped_lock lock(workerMutex);
      pendingWrites.clear();
      pendingRefreshes.clear();
      if (discoveryCancel != nullptr) {
        discoveryCancel->store(true, std::memory_order_relaxed);
      }
      pendingDetect.reset();
      workerCv.notify_all();
    }
  }

  void enumerateBacklights() {
    const std::string backlightDir = "/sys/class/backlight";
    DIR* dir = ::opendir(backlightDir.c_str());
    if (dir == nullptr) {
      kLog.debug("no /sys/class/backlight directory");
      return;
    }

    std::unordered_map<std::string, BacklightCandidate> bestByConnector;
    while (auto* entry = ::readdir(dir)) {
      const std::string name = entry->d_name;
      if (name == "." || name == "..") {
        continue;
      }

      const std::string path = std::format("{}/{}", backlightDir, name);
      const int maxBrightness = readSysfsInt(path + "/max_brightness");
      if (maxBrightness <= 0) {
        continue;
      }

      BacklightConnectorResolution resolution = resolveBacklightConnector(path, wayland);
      std::string connectorName = resolution.connectorName;
      const WaylandOutput* output = findOutputByConnector(wayland, connectorName);

      // Honor an explicit output-to-backlight mapping when automatic DRM/sysfs connector discovery fails.
      if (!resolution.exactDrmMatch || connectorName.empty() || output == nullptr) {
        for (const auto& candidateOutput : wayland.outputs()) {
          if (!candidateOutput.done || candidateOutput.connectorName.empty()) {
            continue;
          }

          const auto explicitDevice = backlightDeviceForOutput(activeConfig, &candidateOutput);
          if (!explicitDevice.has_value() || extractBacklightDeviceName(*explicitDevice) != name) {
            continue;
          }

          const BrightnessBackendPreference explicitPreference =
              backendPreferenceForOutput(activeConfig, &candidateOutput);
          if (explicitPreference == BrightnessBackendPreference::None
              || explicitPreference == BrightnessBackendPreference::Ddcutil) {
            continue;
          }

          connectorName = candidateOutput.connectorName;
          output = &candidateOutput;
          resolution.exactDrmMatch = false;
          kLog.info("using explicitly configured backlight '{}' for connector {}", name, connectorName);
          break;
        }
      }

      if (connectorName.empty() || output == nullptr) {
        kLog.debug("skipping backlight '{}' because it could not be matched to an active output", name);
        continue;
      }

      const BrightnessBackendPreference preference = backendPreferenceForOutput(activeConfig, output);
      if (preference == BrightnessBackendPreference::None || preference == BrightnessBackendPreference::Ddcutil) {
        continue;
      }

      if (const auto explicitDevice = backlightDeviceForOutput(activeConfig, output); explicitDevice.has_value()) {
        if (extractBacklightDeviceName(*explicitDevice) != name) {
          kLog.debug(
              "skipping backlight '{}' for connector {} (explicit device '{}' configured)", name, connectorName,
              *explicitDevice
          );
          continue;
        }
      }

      DisplayInternal display;
      display.backend = RuntimeBackend::Backlight;
      display.maxRaw = maxBrightness;
      display.backlightName = name;
      display.sysfsPath = path;
      display.connectorName = connectorName;
      display.pub.id = !connectorName.empty() ? connectorName : name;
      display.pub.brightness = readBacklightBrightness(path, maxBrightness);

      if (output != nullptr) {
        applyOutputMetadata(display.pub, *output);
      }
      if (display.pub.label.empty()) {
        display.pub.label = !connectorName.empty() ? connectorName : name;
      }

      const std::string backlightType = readBacklightType(path);

      kLog.info(
          "found backlight candidate '{}' type='{}' current={:.0F}% connector={} match={}", name, backlightType,
          display.pub.brightness * 100.0F, display.connectorName.empty() ? "(none)" : display.connectorName,
          resolution.exactDrmMatch ? "exact" : "fallback"
      );
      BacklightCandidate candidate{
          .display = std::move(display),
          .exactDrmMatch = resolution.exactDrmMatch,
          .type = backlightType,
      };

      auto it = bestByConnector.find(connectorName);
      if (it == bestByConnector.end()) {
        bestByConnector.emplace(connectorName, std::move(candidate));
        continue;
      }

      if (isBetterBacklightCandidate(it->second, candidate)) {
        kLog.info(
            "preferring backlight '{}' over '{}' for connector {} (type='{}' exact={})",
            candidate.display.backlightName, it->second.display.backlightName, connectorName, candidate.type,
            candidate.exactDrmMatch
        );
        it->second = std::move(candidate);
      }
    }

    ::closedir(dir);

    for (auto& [connector, candidate] : bestByConnector) {
      if (m_inotify.fd() >= 0) {
        const std::string watchPath = candidate.display.sysfsPath + "/brightness";
        const auto wd = m_inotify.watch(watchPath.c_str(), IN_MODIFY);
        if (!wd.has_value()) {
          kLog.debug("inotify_add_watch failed for {}", watchPath);
        } else {
          candidate.display.inotifyWd = wd.value();
        }
      }
      kLog.info(
          "selected backlight '{}' type='{}' connector={} match={}", candidate.display.backlightName, candidate.type,
          connector, candidate.exactDrmMatch ? "exact" : "fallback"
      );
      internals.push_back(std::move(candidate.display));
    }
  }

  std::set<std::string> ddcConnectors() const {
    std::set<std::string> connectors;
    for (const auto& output : wayland.outputs()) {
      if (!output.done || output.connectorName.empty()) {
        continue;
      }
      const auto preference = backendPreferenceForOutput(activeConfig, &output);
      if (preference == BrightnessBackendPreference::None || preference == BrightnessBackendPreference::Backlight) {
        continue;
      }
      const bool hasBacklight = std::ranges::any_of(internals, [&output](const DisplayInternal& display) {
        return display.backend == RuntimeBackend::Backlight && display.connectorName == output.connectorName;
      });
      if (!hasBacklight || preference == BrightnessBackendPreference::Ddcutil) {
        connectors.insert(output.connectorName);
      }
    }
    return connectors;
  }

  void scheduleDdcDetect(std::chrono::milliseconds delay = {}, bool restartDiscovery = true) {
    if (restartDiscovery) {
      ++discoveryEpoch;
      discoveryRetryCount = 0;
      discoveryExhausted = false;
      std::scoped_lock lock(workerMutex);
      if (discoveryCancel != nullptr) {
        discoveryCancel->store(true, std::memory_order_relaxed);
      }
      discoveryCancel = std::make_shared<std::atomic<bool>>(false);
      pendingDetect.reset();
      workerCv.notify_all();
    }
    if (!activeConfig.enableDdcutil) {
      return;
    }
    const auto connectors = ddcConnectors();
    if (connectors.empty()) {
      return;
    }
    if (!process::commandExists("ddcutil")) {
      if (!warnedMissingDdcutil) {
        kLog.warn("brightness.enable_ddcutil is set but ddcutil is not installed");
        warnedMissingDdcutil = true;
      }
      return;
    }

    warnedMissingDdcutil = false;
    DdcDetectJob job{
        .generation = generation,
        .discoveryEpoch = discoveryEpoch,
        .dueAt = std::chrono::steady_clock::now() + delay,
        .ignoreMmids = activeConfig.ddcutilIgnoreMmids,
        .connectors = connectors,
        .pinnedConnectors = pinnedConnectorByBus(activeConfig, wayland),
        .cancel = discoveryCancel,
    };
    for (const auto& display : internals) {
      if (display.backend == RuntimeBackend::Ddcutil) {
        if (!display.quarantined) {
          job.controlledDisplays.emplace(display.connectorName, display.ddcBus);
        }
        job.writeEpochs.emplace(std::pair{display.connectorName, display.ddcBus}, display.ddcWriteEpoch);
      }
    }
    std::scoped_lock lock(workerMutex);
    pendingDetect = std::move(job);
    workerCv.notify_all();
  }

  std::set<std::string> missingDdcConnectors() const {
    auto connectors = ddcConnectors();
    std::erase_if(connectors, [this](const std::string& connector) {
      return std::ranges::any_of(internals, [&connector](const DisplayInternal& display) {
        return display.backend == RuntimeBackend::Ddcutil && display.connectorName == connector;
      });
    });
    return connectors;
  }

  void retryDdcDiscovery() {
    if (missingDdcConnectors().empty()) {
      return;
    }
    if (discoveryRetryCount == retryDelays.delays.size()) {
      discoveryExhausted = true;
      kLog.warn(
          "ddcutil discovery retries exhausted; a brightness command for a missing display or a Monitor tab rescan "
          "starts another attempt"
      );
      return;
    }
    const auto delay = retryDelays.delays[discoveryRetryCount++];
    kLog.debug("ddcutil discovery retry {} in {}ms", discoveryRetryCount, delay.count());
    scheduleDdcDetect(delay, false);
  }

  // A monitor that wakes without an output change sends no event, so once retries are exhausted a brightness request
  // that hits a missing DDC control restarts discovery. A null display means the request found no control at all.
  void rescanForMissingControl(const BrightnessDisplay* display) {
    if (!discoveryExhausted) {
      return;
    }
    const auto missing = missingDdcConnectors();
    if (display != nullptr ? !missing.contains(display->id) : missing.empty()) {
      return;
    }
    kLog.info("brightness requested with missing ddcutil controls; restarting discovery");
    scheduleDdcDetect();
  }

  void rebuildPublic() {
    publicDisplays.clear();
    publicDisplays.reserve(internals.size() + wayland.outputs().size());
    for (const auto& display : internals) {
      publicDisplays.push_back(display.pub);
    }

    for (const auto& output : wayland.outputs()) {
      if (!output.done || output.connectorName.empty()) {
        continue;
      }

      const bool hasDisplay = std::ranges::any_of(internals, [&output](const DisplayInternal& display) {
        return display.connectorName == output.connectorName;
      });
      if (hasDisplay) {
        continue;
      }

      publicDisplays.push_back(disabledDisplayForOutput(output));
    }
  }

  DisplayInternal* findInternal(const std::string& id) {
    for (auto& display : internals) {
      if (display.pub.id == id) {
        return &display;
      }
    }
    return nullptr;
  }

  const DisplayInternal* findInternal(const std::string& id) const {
    for (const auto& display : internals) {
      if (display.pub.id == id) {
        return &display;
      }
    }
    return nullptr;
  }

  const BrightnessMonitorOverride* monitorOverrideForConnector(const std::string& connector) const {
    if (connector.empty()) {
      return nullptr;
    }
    const WaylandOutput* output = findOutputByConnector(wayland, connector);
    for (const auto& override : activeConfig.monitorOverrides) {
      if (override.match.empty()) {
        continue;
      }
      const bool matches =
          output != nullptr ? outputMatchesSelector(override.match, *output) : override.match == connector;
      if (matches) {
        return &override;
      }
    }
    return nullptr;
  }

  std::pair<float, float> sdrWhiteBoundsFor(const std::string& connector) const {
    float lo = compositors::umbriel::kDefaultSdrWhiteMinNits;
    float hi = compositors::umbriel::kDefaultSdrWhiteMaxNits;
    if (const auto* override = monitorOverrideForConnector(connector); override != nullptr) {
      if (override->sdrMinBrightness.has_value()) {
        lo = *override->sdrMinBrightness;
      }
      if (override->sdrMaxBrightness.has_value()) {
        hi = *override->sdrMaxBrightness;
      }
    }
    if (!(lo < hi)) {
      lo = compositors::umbriel::kDefaultSdrWhiteMinNits;
      hi = compositors::umbriel::kDefaultSdrWhiteMaxNits;
    }
    return {lo, hi};
  }

  void syncPublicDisplay(const DisplayInternal& display) {
    for (auto& pub : publicDisplays) {
      if (pub.id == display.pub.id) {
        pub = display.pub;
        return;
      }
    }
  }

  // A written level is stored back into the cached answer, so a refresh cannot publish a pre-write value.
  const compositors::umbriel::ColorStates& compositorColorStates() {
    const auto now = std::chrono::steady_clock::now();
    if (now - colorStatesAt > kColorStateCacheTtl) {
      colorStatesAt = now;
      colorStates = compositors::isUmbriel() ? compositors::umbriel::requestColorStates(platform.umbrielRuntime())
                                             : compositors::umbriel::ColorStates{};
    }
    return colorStates;
  }

  // Updates the colour state of the existing displays and leaves the display set alone.
  void refreshColorStates() {
    const auto& states = compositorColorStates();
    for (auto& display : internals) {
      display.sdrWhite = controlsSdrWhite(states, display.connectorName);
      display.hdrActive = rendersHdrNow(states, display.connectorName);
      if (!display.hdrActive) {
        continue;
      }

      const float whiteBrightness = readBackSdrWhite(states, display.connectorName);
      if (std::abs(whiteBrightness - display.pub.brightness) > 0.001F) {
        display.pub.brightness = whiteBrightness;
        syncPublicDisplay(display);
      }
    }
  }

  // Adds the displays that carry HDR levels. Callers publish right after, since this changes the display set.
  void syncSdrWhiteDisplays() {
    const auto& states = compositorColorStates();
    std::erase_if(internals, [](const DisplayInternal& display) {
      return display.backend == RuntimeBackend::SdrWhite;
    });

    for (const auto& output : wayland.outputs()) {
      if (!output.done || output.connectorName.empty()) {
        continue;
      }
      if (!controlsSdrWhite(states, output.connectorName)) {
        continue;
      }
      // An explicitly chosen backend stays in charge.
      const auto preference = backendPreferenceForOutput(activeConfig, &output);
      if (preference == BrightnessBackendPreference::None || preference == BrightnessBackendPreference::Backlight) {
        continue;
      }
      const bool hasPanel = std::ranges::any_of(internals, [&output](const DisplayInternal& display) {
        return display.connectorName == output.connectorName;
      });
      if (hasPanel) {
        continue;
      }

      DisplayInternal display;
      display.backend = RuntimeBackend::SdrWhite;
      display.sdrWhite = true;
      display.connectorName = output.connectorName;
      display.pub.id = output.connectorName;
      display.pub.brightness = readBackSdrWhite(states, output.connectorName);
      applyOutputMetadata(display.pub, output);
      if (display.pub.label.empty()) {
        display.pub.label = output.connectorName;
      }
      kLog.debug("controlling '{}' brightness through the compositor SDR white level", display.pub.id);
      internals.push_back(std::move(display));
    }
  }

  bool controlsSdrWhite(const compositors::umbriel::ColorStates& states, const std::string& connector) {
    const auto state = states.find(connector);
    return state != states.end() && compositors::umbriel::controlsBrightness(state->second);
  }

  bool rendersHdrNow(const compositors::umbriel::ColorStates& states, const std::string& connector) {
    const auto state = states.find(connector);
    return state != states.end() && compositors::umbriel::rendersHdrNow(state->second);
  }

  float readBackSdrWhite(const compositors::umbriel::ColorStates& states, const std::string& connector) {
    const auto state = states.find(connector);
    if (state == states.end()) {
      return 0.0F;
    }
    const auto [lo, hi] = sdrWhiteBoundsFor(connector);
    return compositors::umbriel::brightnessFromSdrWhite(state->second.sdrWhite, lo, hi);
  }

  void publishSdrWhiteBrightness(DisplayInternal& display, float value) {
    display.pub.brightness = value;
    syncPublicDisplay(display);
    if (changeCallback) {
      changeCallback();
    }
  }

  void setBrightness(DisplayInternal* display, float value) {
    value = std::clamp(value, activeConfig.minimumBrightness, 1.0F);

    // An HDR-capable output carries the level twice: panel for SDR content, SDR white for HDR content.
    if (display->sdrWhite) {
      const auto [lo, hi] = sdrWhiteBoundsFor(display->connectorName);
      const bool written =
          compositors::umbriel::setOutputBrightness(platform.umbrielRuntime(), display->connectorName, value, lo, hi);
      if (!written) {
        kLog.warn("compositor rejected the SDR white level for '{}'", display->pub.id);
      } else if (const auto state = colorStates.find(display->connectorName); state != colorStates.end()) {
        state->second.sdrWhite = compositors::umbriel::sdrWhiteFromBrightness(value, lo, hi);
      }
    }

    switch (display->backend) {
    case RuntimeBackend::Backlight:
      setBacklightBrightness(*display, value);
      break;
    case RuntimeBackend::Ddcutil:
      setDdcBrightness(*display, value);
      break;
    case RuntimeBackend::SdrWhite:
      publishSdrWhiteBrightness(*display, value);
      break;
    }
  }

  void setBrightness(const std::string& displayId, float value) {
    if (activeConfig.syncBrightnessOfAllMonitors) {
      setAllBrightness(value);
      return;
    }

    refreshColorStates();

    DisplayInternal* display = findInternal(displayId);
    if (display == nullptr) {
      return;
    }

    setBrightness(display, value);
    reanchorFade(*display);
  }

  void setAllBrightness(float value) {
    refreshColorStates();
    for (auto& display : internals) {
      setBrightness(&display, value);
      reanchorFade(display);
    }
  }

  // A brightness change requested through the service (slider, keys, IPC) during a fade restarts
  // that display's ramp from the new level. Levels read back from hardware never re-anchor: a
  // monitor re-detected after a mode switch reports its own value and must rejoin the ramp.
  void reanchorFade(const DisplayInternal& display) {
    auto it = fadeStarts.find(display.pub.id);
    if (it == fadeStarts.end()) {
      return;
    }
    const auto eval = day_night_schedule::evaluate(locationConfig, resolvedLatitude, resolvedLongitude, clock());
    if (eval.untilBoundary >= timing.halfFade) {
      return;
    }
    const auto halfFade = static_cast<float>(timing.halfFade.count());
    const float progress = 1.0F - (static_cast<float>(eval.untilBoundary.count()) / halfFade);
    it->second = FadeStart{display.pub.brightness, progress};
  }

  static float scheduleStep(const DisplayInternal& display) {
    return display.maxRaw > 0 ? std::max(0.01F, 1.0F / static_cast<float>(display.maxRaw)) : 0.01F;
  }

  static bool sameRawLevel(const DisplayInternal& display, float a, float b) {
    if (display.maxRaw <= 0) {
      return std::abs(a - b) < 1e-4F;
    }
    const auto maxRaw = static_cast<float>(display.maxRaw);
    return std::llround(a * maxRaw) == std::llround(b * maxRaw);
  }

  void resetScheduleState() {
    fadeSnapshotCaptured = false;
    fadePhaseAtEntry = false;
    baselineBrightness.clear();
    fadeStarts.clear();
    lastScheduledBrightness.clear();
    fadeStepDelay.reset();
  }

  void applyScheduledBrightnessIfNeeded() {
    if (!activeConfig.enableScheduledBrightness) {
      resetScheduleState();
      return;
    }

    const auto eval = day_night_schedule::evaluate(locationConfig, resolvedLatitude, resolvedLongitude, clock());

    if (!day_night_schedule::isManualMode(locationConfig)) {
      const auto coords = day_night_schedule::resolveCoordinates(locationConfig, resolvedLatitude, resolvedLongitude);
      if (!coords.latitude.has_value() || !coords.longitude.has_value()) {
        resetScheduleState();
        return;
      }
    }

    const float dayBright = activeConfig.scheduledDayBrightness;
    const float nightBright = activeConfig.scheduledNightBrightness;

    // Per-monitor overrides ([brightness.monitor.<name>]) take precedence over the global targets.
    auto scheduledTargetFor = [&](const DisplayInternal& display, bool day) -> float {
      // sync_all_monitors promises one level for all displays: per-monitor schedule targets are ignored.
      if (activeConfig.syncBrightnessOfAllMonitors) {
        return day ? dayBright : nightBright;
      }
      const WaylandOutput* output = findOutputByConnector(wayland, display.connectorName);
      for (const auto& monitorOverride : activeConfig.monitorOverrides) {
        if (monitorOverride.match.empty()) {
          continue;
        }
        const bool matches = output != nullptr ? outputMatchesSelector(monitorOverride.match, *output)
                                               : monitorOverride.match == display.connectorName;
        if (!matches) {
          continue;
        }
        const std::optional<float>& value =
            day ? monitorOverride.scheduledDayBrightness : monitorOverride.scheduledNightBrightness;
        if (value.has_value()) {
          return *value;
        }
      }
      return day ? dayBright : nightBright;
    };

    auto halfFade = static_cast<float>(timing.halfFade.count());
    auto untilMs = static_cast<float>(eval.untilBoundary.count());

    const bool transitioning = untilMs < halfFade;
    const float progress = transitioning ? 1.0F - (untilMs / halfFade) : 0.0F;

    // Capture each display's level once per fade window so the ramp is linear from that point
    // Re-capture if the target phase flips mid-window, the new ramp then restarts from progress 0
    // Fades remember each display's level as the pre-schedule level to restore after sunrise
    if (transitioning) {
      const bool phaseFlipped = fadeSnapshotCaptured && fadePhaseAtEntry != eval.night;
      if (!fadeSnapshotCaptured || phaseFlipped) {
        fadeSnapshotCaptured = true;
        fadePhaseAtEntry = eval.night;
        for (auto& display : internals) {
          if (display.pub.controllable) {
            const float level = std::clamp(display.pub.brightness, activeConfig.minimumBrightness, 1.0F);
            fadeStarts[display.pub.id] = FadeStart{level, phaseFlipped ? progress : 0.0F};
            if (!eval.night) {
              baselineBrightness[display.pub.id] = level;
            }
          }
        }
      }
    } else {
      fadeSnapshotCaptured = false;
      fadePhaseAtEntry = false;
      fadeStarts.clear();
    }

    fadeStepDelay.reset();
    scheduledWriteActive = true;
    for (auto& display : internals) {
      if (!display.pub.controllable
          || (display.backend != RuntimeBackend::Ddcutil && display.backend != RuntimeBackend::Backlight)) {
        continue;
      }

      const bool destDay = transitioning ? eval.night : !eval.night;
      float target = scheduledTargetFor(display, destDay);
      if (destDay) {
        auto it = baselineBrightness.find(display.pub.id);
        if (it != baselineBrightness.end()) {
          target = std::max(target, it->second);
        }
      }
      target = std::clamp(target, activeConfig.minimumBrightness, 1.0F);

      if (!transitioning) {
        const auto applied = lastScheduledBrightness.find(display.pub.id);
        if (applied != lastScheduledBrightness.end() && applied->second == target) {
          continue;
        }
        lastScheduledBrightness[display.pub.id] = target;
        setBrightness(&display, target);
        continue;
      }

      // Displays joining mid-fade (hotplug) ramp from their current level over the remaining window.
      auto startIt = fadeStarts.find(display.pub.id);
      if (startIt == fadeStarts.end()) {
        const float level = std::clamp(display.pub.brightness, activeConfig.minimumBrightness, 1.0F);
        startIt = fadeStarts.emplace(display.pub.id, FadeStart{level, progress}).first;
      }
      const float anchor = startIt->second.progress;
      const float span = std::max(1.0F - anchor, 1e-6F);
      const float value = std::clamp(
          std::lerp(startIt->second.level, target, std::clamp((progress - anchor) / span, 0.0F, 1.0F)),
          activeConfig.minimumBrightness, 1.0F
      );

      // The ramp is linear, so the time per step is constant for the rest of the window.
      const float remaining = std::abs(target - value);
      const float step = scheduleStep(display);
      if (remaining >= step * 0.5F && untilMs > 0.0F) {
        const auto stepDelay = std::chrono::milliseconds(static_cast<std::int64_t>(untilMs * step / remaining));
        fadeStepDelay = fadeStepDelay.has_value() ? std::min(*fadeStepDelay, stepDelay) : stepDelay;
      }

      lastScheduledBrightness[display.pub.id] = value;
      // Compare against the live level, not the last write: a re-detected display rejoins the ramp.
      if (sameRawLevel(display, display.pub.brightness, value)) {
        continue;
      }
      setBrightness(&display, value);
    }
    scheduledWriteActive = false;
  }

  void setBacklightBrightness(DisplayInternal& display, float value) {
    const auto rawValue = static_cast<std::uint32_t>(std::round(value * static_cast<float>(display.maxRaw)));
    const std::string& backlightName = display.backlightName.empty() ? display.pub.id : display.backlightName;
    if (sessionProxy != nullptr) {
      try {
        sessionProxy->callMethod("SetBrightness")
            .onInterface(kLogindSessionInterface)
            .withArguments(std::string("backlight"), backlightName, rawValue);
        display.pub.brightness = static_cast<float>(rawValue) / static_cast<float>(display.maxRaw);
        syncPublicDisplay(display);
        if (changeCallback) {
          changeCallback();
        }
        return;
      } catch (const sdbus::Error& e) {
        kLog.warn("SetBrightness failed for '{}' via '{}': {}", display.pub.id, backlightName, e.what());
      }
    }
    writeSysfsBacklight(display, rawValue);
  }

  bool writeSysfsBacklight(DisplayInternal& display, std::uint32_t rawValue) {
    const std::string brightnessPath = display.sysfsPath + "/brightness";
    std::ofstream file(brightnessPath);
    if (!file.is_open()) {
      kLog.warn("cannot open sysfs brightness file '{}'", brightnessPath);
      return false;
    }
    file << rawValue;
    file.close();
    if (file.fail()) {
      kLog.warn("failed to write brightness to '{}'", brightnessPath);
      return false;
    }
    display.pub.brightness = static_cast<float>(rawValue) / static_cast<float>(display.maxRaw);
    syncPublicDisplay(display);
    if (changeCallback) {
      changeCallback();
    }
    return true;
  }

  void setDdcBrightness(DisplayInternal& display, float value) {
    const auto now = std::chrono::steady_clock::now();
    if (display.quarantined && now < display.cooldownUntil) {
      kLog.debug("ddcutil write skipped for '{}' during cooldown", display.pub.id);
      return;
    }

    ++display.ddcWriteEpoch;
    const int targetRaw = static_cast<int>(std::round(value * static_cast<float>(display.maxRaw)));
    display.pub.brightness = normalizedBrightness(targetRaw, display.maxRaw);
    display.quarantined = false;
    syncPublicDisplay(display);
    if (changeCallback) {
      changeCallback();
    }

    DdcJob job{
        .generation = generation,
        .writeEpoch = display.ddcWriteEpoch,
        .displayId = display.pub.id,
        .bus = display.ddcBus,
        .targetRaw = targetRaw,
        .maxRaw = display.maxRaw,
    };

    std::scoped_lock lock(workerMutex);
    pendingWrites[display.pub.id] = job;
    pendingRefreshes.erase(display.pub.id);
    workerCv.notify_all();
  }

  void queueDdcRefreshes() {
    const auto now = std::chrono::steady_clock::now();
    std::scoped_lock lock(workerMutex);

    for (const auto& display : internals) {
      if (display.backend != RuntimeBackend::Ddcutil) {
        continue;
      }
      if (display.quarantined && now < display.cooldownUntil) {
        continue;
      }
      if (pendingWrites.contains(display.pub.id)) {
        continue;
      }

      pendingRefreshes[display.pub.id] = DdcJob{
          .generation = generation,
          .writeEpoch = display.ddcWriteEpoch,
          .displayId = display.pub.id,
          .bus = display.ddcBus,
          .targetRaw = -1,
      };
    }

    workerCv.notify_all();
  }

  void workerLoop() {
    while (true) {
      std::optional<DdcDetectJob> detectJob;
      std::optional<DdcJob> writeJob;
      std::optional<DdcJob> refreshJob;

      {
        std::unique_lock lock(workerMutex);
        while (true) {
          if (workerStop) {
            return;
          }
          if (!pendingWrites.empty()) {
            auto it = pendingWrites.begin();
            writeJob = it->second;
            pendingWrites.erase(it);
            pendingRefreshes.erase(writeJob->displayId);
            break;
          }
          if (pendingDetect.has_value() && pendingDetect->dueAt <= std::chrono::steady_clock::now()) {
            detectJob = std::move(pendingDetect);
            pendingDetect.reset();
            break;
          }
          if (!pendingRefreshes.empty()) {
            auto it = pendingRefreshes.begin();
            refreshJob = it->second;
            pendingRefreshes.erase(it);
            break;
          }
          if (pendingDetect.has_value()) {
            const auto dueAt = pendingDetect->dueAt;
            workerCv.wait_until(lock, dueAt);
          } else {
            workerCv.wait(lock);
          }
        }
      }

      if (detectJob.has_value()) {
        WorkerCompletion completion;
        completion.type = WorkerCompletion::Type::Detect;
        completion.generation = detectJob->generation;
        completion.discoveryEpoch = detectJob->discoveryEpoch;
        std::string detail;
        auto result = detectDdcDisplays(kDdcDetectTimeout, *detectJob, &detail);
        completion.candidates = std::move(result.candidates);
        completion.reportedDisplays = std::move(result.reportedDisplays);
        completion.detail = std::move(detail);
        enqueueCompletion(std::move(completion));
        continue;
      }

      if (writeJob.has_value()) {
        WorkerCompletion completion;
        completion.type = WorkerCompletion::Type::Set;
        completion.generation = writeJob->generation;
        completion.writeEpoch = writeJob->writeEpoch;
        completion.displayId = writeJob->displayId;
        completion.bus = writeJob->bus;

        auto args = ddcBaseArgs(writeJob->bus);
        args.emplace_back("--noverify");
        args.emplace_back("setvcp");
        args.emplace_back("10");
        args.push_back(std::to_string(std::clamp(writeJob->targetRaw, 0, std::max(1, writeJob->maxRaw))));

        const CommandResult result = runCommandCapture(args, kDdcSetTimeout, workerCancel);
        completion.timedOut = result.timedOut;
        completion.detail = result.output;
        completion.success = result.launched && !result.timedOut && !result.cancelled && result.exitCode == 0;
        completion.currentRaw = writeJob->targetRaw;
        completion.maxRaw = writeJob->maxRaw;

        enqueueCompletion(std::move(completion));
        continue;
      }

      if (refreshJob.has_value()) {
        WorkerCompletion completion;
        completion.type = WorkerCompletion::Type::Refresh;
        completion.generation = refreshJob->generation;
        completion.writeEpoch = refreshJob->writeEpoch;
        completion.displayId = refreshJob->displayId;
        completion.bus = refreshJob->bus;

        std::string detail;
        const auto brightness = queryDdcBrightness(refreshJob->bus, kDdcQueryTimeout, &detail, workerCancel);
        completion.detail = std::move(detail);
        completion.success = brightness.has_value();
        if (brightness.has_value()) {
          completion.currentRaw = brightness->first;
          completion.maxRaw = brightness->second;
        }

        enqueueCompletion(std::move(completion));
      }
    }
  }

  void enqueueCompletion(WorkerCompletion completion) {
    {
      std::scoped_lock lock(workerMutex);
      completions.push(std::move(completion));
    }

    if (eventFd >= 0) {
      const std::uint64_t one = 1;
      const ssize_t ignored = ::write(eventFd, &one, sizeof(one));
      (void)ignored;
    }
  }

  void handlePollEvents() {
    if (epollFd >= 0) {
      epoll_event events[8];
      const int count = epoll_wait(epollFd, events, 8, 0);
      for (int i = 0; i < count; ++i) {
        if (events[i].data.fd == m_inotify.fd()) {
          handleInotify();
        } else if (events[i].data.fd == eventFd) {
          drainWorkerEvent();
          processCompletions();
        }
      }
      return;
    }

    if (m_inotify.fd() >= 0) {
      handleInotify();
    }
  }

  void drainWorkerEvent() {
    if (eventFd < 0) {
      return;
    }

    std::uint64_t value = 0;
    while (::read(eventFd, &value, sizeof(value)) > 0) {
    }
  }

  void processCompletions() {
    std::queue<WorkerCompletion> ready;
    {
      std::scoped_lock lock(workerMutex);
      std::swap(ready, completions);
    }

    refreshColorStates();

    bool changed = false;
    while (!ready.empty()) {
      changed = applyCompletion(ready.front()) || changed;
      ready.pop();
    }

    if (changed) {
      rebuildPublic();
      if (changeCallback) {
        changeCallback();
      }
    }
  }

  bool applyCompletion(const WorkerCompletion& completion) {
    if (completion.generation != generation) {
      return false;
    }

    switch (completion.type) {
    case WorkerCompletion::Type::Detect:
      if (completion.discoveryEpoch != discoveryEpoch) {
        return false;
      }
      return applyDetectCompletion(completion);
    case WorkerCompletion::Type::Refresh:
    case WorkerCompletion::Type::Set:
      return applyDdcUpdateCompletion(completion);
    }
    return false;
  }

  bool applyDetectCompletion(const WorkerCompletion& completion) {
    const auto oldPublic = publicDisplays;

    const std::map<int, std::string> pins = pinnedConnectorByBus(activeConfig, wayland);
    const auto connectors = ddcConnectors();

    if (!completion.reportedDisplays.empty()) {
      for (const auto& [b, connectorName] : pins) {
        if (connectors.contains(connectorName) && !completion.reportedDisplays.contains({connectorName, b})) {
          kLog.warn("ddc_bus {} is pinned to connector '{}' but ddcutil did not report that bus", b, connectorName);
        }
      }
    }

    for (auto candidate : completion.candidates) {
      if (const auto pin = pins.find(candidate.bus); pin != pins.end()) {
        kLog.info(
            "ddcutil: bus {} reports connector '{}', pinned to '{}' as per config", candidate.bus,
            candidate.connectorName, pin->second
        );
        candidate.connectorName = pin->second;
      } else if (std::ranges::any_of(pins, [&candidate](const auto& entry) {
                   return entry.second == candidate.connectorName;
                 })) {
        kLog.warn(
            "ddcutil: ignoring bus {} because connector '{}' is pinned to another bus; pin this bus to its own "
            "connector with [brightness.monitor.<connector>] ddc_bus = {}",
            candidate.bus, candidate.connectorName, candidate.bus
        );
        continue;
      }

      const WaylandOutput* output = findOutputByConnector(wayland, candidate.connectorName);
      if (output == nullptr) {
        kLog.debug(
            "ddcutil: skipping bus {} because connector '{}' is not active", candidate.bus, candidate.connectorName
        );
        continue;
      }

      const BrightnessBackendPreference preference = backendPreferenceForOutput(activeConfig, output);
      if (preference == BrightnessBackendPreference::None || preference == BrightnessBackendPreference::Backlight) {
        continue;
      }

      const bool hasBacklight = std::ranges::any_of(internals, [&candidate](const DisplayInternal& display) {
        return display.backend == RuntimeBackend::Backlight && display.connectorName == candidate.connectorName;
      });
      if (hasBacklight && preference != BrightnessBackendPreference::Ddcutil) {
        continue;
      }

      const auto controlled = std::ranges::find_if(internals, [&candidate](const DisplayInternal& display) {
        return display.backend == RuntimeBackend::Ddcutil && display.connectorName == candidate.connectorName;
      });
      if (controlled != internals.end()) {
        if (controlled->ddcBus != candidate.bus
            && completion.reportedDisplays.contains({candidate.connectorName, controlled->ddcBus})) {
          kLog.warn(
              "ddcutil: ignoring bus {} because connector '{}' is already controlled; identical EDIDs hide which "
              "monitor this is, so pin it with [brightness.monitor.<connector>] ddc_bus = {}",
              candidate.bus, candidate.connectorName, candidate.bus
          );
          continue;
        }
        if (controlled->ddcBus != candidate.bus) {
          // A replacement bus invalidates jobs for the old device while retaining the connector identity.
          {
            std::scoped_lock lock(workerMutex);
            pendingWrites.erase(controlled->pub.id);
            pendingRefreshes.erase(controlled->pub.id);
          }
          controlled->ddcBus = candidate.bus;
          ++controlled->ddcWriteEpoch;
          controlled->maxRaw = candidate.maxRaw;
          controlled->pub.brightness = normalizedBrightness(candidate.currentRaw, candidate.maxRaw);
        } else if (controlled->ddcWriteEpoch == candidate.writeEpoch) {
          controlled->maxRaw = candidate.maxRaw;
          controlled->pub.brightness = normalizedBrightness(candidate.currentRaw, candidate.maxRaw);
        }
        controlled->failureCount = 0;
        controlled->quarantined = false;
        controlled->cooldownUntil = {};
        continue;
      }

      DisplayInternal display;
      display.backend = RuntimeBackend::Ddcutil;
      display.connectorName = candidate.connectorName;
      display.ddcBus = candidate.bus;
      display.maxRaw = candidate.maxRaw;
      display.pub.id = candidate.connectorName;
      display.pub.brightness = normalizedBrightness(candidate.currentRaw, candidate.maxRaw);
      applyOutputMetadata(display.pub, *output);
      internals.push_back(std::move(display));

      kLog.info(
          "found ddcutil display connector={} bus={} current={:.0F}%", candidate.connectorName, candidate.bus,
          normalizedBrightness(candidate.currentRaw, candidate.maxRaw) * 100.0F
      );
    }

    // Displays added above take their colour state from this refresh.
    syncSdrWhiteDisplays();
    refreshColorStates();
    rebuildPublic();
    retryDdcDiscovery();
    runSchedule();
    return oldPublic != publicDisplays;
  }

  bool applyDdcUpdateCompletion(const WorkerCompletion& completion) {
    DisplayInternal* display = findInternal(completion.displayId);
    if (display == nullptr || display->backend != RuntimeBackend::Ddcutil || display->ddcBus != completion.bus) {
      return false;
    }

    if (completion.writeEpoch != display->ddcWriteEpoch) {
      kLog.debug(
          "ddcutil {} completion for '{}' ignored (stale epoch {} vs {})",
          completion.type == WorkerCompletion::Type::Set ? "write" : "refresh", completion.displayId,
          completion.writeEpoch, display->ddcWriteEpoch
      );
      return false;
    }

    const float oldBrightness = display->pub.brightness;
    if (completion.success && completion.maxRaw > 0 && completion.currentRaw >= 0) {
      display->failureCount = 0;
      display->quarantined = false;
      display->cooldownUntil = {};
      display->maxRaw = completion.maxRaw;
      if (!display->hdrActive) {
        display->pub.brightness = normalizedBrightness(completion.currentRaw, completion.maxRaw);
      }
      syncPublicDisplay(*display);
      return std::abs(display->pub.brightness - oldBrightness) > 0.001F;
    }

    // Forget the scheduled-dedup record so the next scheduled apply retries the failed write.
    lastScheduledBrightness.erase(display->pub.id);
    ++display->failureCount;
    if (display->failureCount >= kDdcFailureThreshold) {
      display->quarantined = true;
      display->cooldownUntil = std::chrono::steady_clock::now() + kDdcFailureCooldown;
      kLog.warn(
          "ddcutil {} failed for '{}' {} times; cooling down for {}s",
          completion.type == WorkerCompletion::Type::Set ? "write" : "refresh", display->pub.id, display->failureCount,
          kDdcFailureCooldown.count()
      );
    } else {
      kLog.warn(
          "ddcutil {} failed for '{}': {}", completion.type == WorkerCompletion::Type::Set ? "write" : "refresh",
          display->pub.id, StringUtils::trim(completion.detail)
      );
    }

    return false;
  }

  void handleInotify() {
    if (m_inotify.fd() < 0) {
      return;
    }

    bool changed = false;

    refreshColorStates();

    m_inotify.drain([this, &changed](const inotify_event* event) {
      for (auto& display : internals) {
        if (display.backend != RuntimeBackend::Backlight || display.inotifyWd != event->wd) {
          continue;
        }

        if (display.hdrActive) {
          break;
        }

        const float newBrightness = readBacklightBrightness(display.sysfsPath, display.maxRaw);
        if (std::abs(newBrightness - display.pub.brightness) > 0.001F) {
          display.pub.brightness = newBrightness;
          syncPublicDisplay(display);
          changed = true;
        }
        break;
      }
    });

    if (changed && changeCallback) {
      changeCallback();
    }
  }

  const BrightnessDisplay* findByOutput(wl_output* output) const {
    if (output == nullptr) {
      return nullptr;
    }

    const WaylandOutput* wlOutput = nullptr;
    for (const auto& candidate : wayland.outputs()) {
      if (candidate.output == output) {
        wlOutput = &candidate;
        break;
      }
    }
    if (wlOutput == nullptr) {
      return nullptr;
    }

    for (const auto& display : internals) {
      if (display.connectorName != wlOutput->connectorName) {
        continue;
      }
      for (const auto& pub : publicDisplays) {
        if (pub.id == display.pub.id) {
          return &pub;
        }
      }
    }

    return nullptr;
  }
};

BrightnessService::BrightnessService(
    SystemBus* bus, CompositorPlatform& platform, const BrightnessConfig& config, const LocationConfig& location,
    BrightnessDdcRetryDelays retryDelays, BrightnessScheduleTiming timing, BrightnessClockFn clockFn
)
    : m_impl(new Impl(bus, platform, config, location, retryDelays, timing, std::move(clockFn))) {
  m_impl->rebuildState(false);
  m_impl->runSchedule();
}

BrightnessService::~BrightnessService() { delete m_impl; }

const std::vector<BrightnessDisplay>& BrightnessService::displays() const noexcept { return m_impl->publicDisplays; }

const BrightnessDisplay* BrightnessService::findDisplay(const std::string& id) const {
  for (const auto& display : m_impl->publicDisplays) {
    if (display.id == id) {
      return &display;
    }
  }
  return nullptr;
}

const BrightnessDisplay* BrightnessService::findByOutput(wl_output* output) const {
  return m_impl->findByOutput(output);
}

bool BrightnessService::available() const noexcept {
  return std::ranges::any_of(m_impl->publicDisplays, [](const BrightnessDisplay& display) {
    return display.controllable;
  });
}

void BrightnessService::setBrightness(const std::string& displayId, float value) {
  m_impl->setBrightness(displayId, value);
}

void BrightnessService::setAllBrightness(float value) { m_impl->setAllBrightness(value); }

void BrightnessService::requestDdcRefresh() { m_impl->queueDdcRefreshes(); }

void BrightnessService::requestDdcRescan() { m_impl->scheduleDdcDetect(); }

void BrightnessService::reload(const BrightnessConfig& config, const LocationConfig& location) {
  m_impl->reload(config, location);
}

void BrightnessService::onOutputsChanged() { m_impl->onOutputsChanged(); }

void BrightnessService::setResolvedCoordinates(std::optional<double> latitude, std::optional<double> longitude) {
  m_impl->setResolvedCoordinates(latitude, longitude);
}

void BrightnessService::registerIpc(IpcService& ipc, const std::function<void(BatchChangePhase)>& onBatchChange) {
  auto resolveTargets = [this,
                         &ipc](std::string_view token, std::vector<std::string>& ids, std::string& error) -> bool {
    if (!available()) {
      m_impl->rescanForMissingControl(nullptr);
      error = "error: brightness control unavailable\n";
      return false;
    }

    auto appendUnique = [&ids](const std::string& id) {
      if (!std::ranges::contains(ids, id)) {
        ids.push_back(id);
      }
    };

    if (token.empty() || token == "current") {
      // A bar widget gesture means the monitor that widget is on, not wherever focus happens to be.
      wl_output* output = nullptr;
      if (const auto& context = ipc.invocationContext(); context.has_value()) {
        output = context->output;
      }
      if (output == nullptr) {
        output = m_impl->platform.activeToplevelOutput();
      }
      if (output == nullptr) {
        output = m_impl->platform.preferredInteractiveOutput();
      }
      if (output == nullptr) {
        error = "error: could not resolve the current output\n";
        return false;
      }
      const auto* display = findByOutput(output);
      if (display == nullptr) {
        error = "error: current output has no brightness control\n";
        return false;
      }
      if (!display->controllable) {
        m_impl->rescanForMissingControl(display);
      }
      appendUnique(display->id);
      return true;
    }

    if (token == "all" || token == "*") {
      for (const auto& display : displays()) {
        if (display.controllable) {
          appendUnique(display.id);
        }
      }
      return !ids.empty();
    }

    if (const auto* display = findDisplay(std::string(token)); display != nullptr) {
      if (!display->controllable) {
        m_impl->rescanForMissingControl(display);
        error = "error: brightness target '" + std::string(token) + "' has no brightness control\n";
        return false;
      }
      appendUnique(display->id);
      return true;
    }

    for (const auto& output : m_impl->wayland.outputs()) {
      if (!outputMatchesSelector(std::string(token), output)) {
        continue;
      }
      if (const auto* display = findByOutput(output.output); display != nullptr) {
        if (!display->controllable) {
          m_impl->rescanForMissingControl(display);
          continue;
        }
        appendUnique(display->id);
      }
    }

    if (!ids.empty()) {
      return true;
    }

    error = "error: unknown brightness target '" + std::string(token) + "'";
    if (available()) {
      error += " (available: " + joinBrightnessDisplayIds(*this) + ")";
    }
    error += '\n';
    return false;
  };

  auto applyToTargets = [this, resolveTargets, onBatchChange](const std::string& target, auto&& apply) -> std::string {
    std::vector<std::string> ids;
    std::string error;
    if (!resolveTargets(target, ids, error)) {
      return error;
    }

    const bool isBatch = ids.size() > 1 && onBatchChange;
    if (isBatch) {
      onBatchChange(BatchChangePhase::Begin);
    }

    for (const auto& id : ids) {
      const auto* display = findDisplay(id);
      if (display == nullptr || !display->controllable) {
        continue;
      }
      apply(*display);
    }

    if (isBatch) {
      onBatchChange(BatchChangePhase::End);
    }
    return "ok\n";
  };

  ipc.bind(noctalia::cli::msg::brightnessSet, [this, applyToTargets](const std::string& args) -> std::string {
    const auto parts = noctalia::ipc::splitWords(args);
    if (parts.empty() || parts.size() > 2) {
      return "error: brightness-set requires <value> or <target> <value>\n";
    }

    std::string target = "current";
    std::string valueToken = parts[0];
    if (parts.size() == 2) {
      target = parts[0];
      valueToken = parts[1];
    }

    const auto amount = noctalia::ipc::parseNormalizedOrPercent(valueToken);
    if (!amount.has_value()) {
      return "error: invalid brightness value (use percent like 65 or 65%, or normalized like 0.65)\n";
    }

    return applyToTargets(target, [this, amount](const BrightnessDisplay& display) {
      setBrightness(display.id, *amount);
    });
  });

  auto registerDeltaHandler = [this, &ipc, applyToTargets](const noctalia::cli::Command& command, float direction) {
    const std::string_view commandName = command.name;
    ipc.bind(command, [this, applyToTargets, commandName, direction](const std::string& args) -> std::string {
      const auto parts = noctalia::ipc::splitWords(args);
      if (parts.size() > 2) {
        return "error: " + std::string(commandName) + " accepts at most [target] [step]\n";
      }

      std::string target = "current";
      std::optional<float> step = kDefaultBrightnessStep;
      if (parts.size() == 1) {
        const auto maybeStep = noctalia::ipc::parseNormalizedOrPercent(parts[0]);
        if (maybeStep.has_value()) {
          step = maybeStep;
        } else {
          target = parts[0];
        }
      } else if (parts.size() == 2) {
        target = parts[0];
        step = noctalia::ipc::parseNormalizedOrPercent(parts[1]);
      }

      if (!step.has_value()) {
        return "error: invalid brightness step (use percent like 5 or 5%, or normalized like 0.05)\n";
      }

      return applyToTargets(target, [this, step, direction](const BrightnessDisplay& display) {
        setBrightness(display.id, display.brightness + direction * *step);
      });
    });
  };

  registerDeltaHandler(noctalia::cli::msg::brightnessUp, 1.0F);
  registerDeltaHandler(noctalia::cli::msg::brightnessDown, -1.0F);

  ipc.bind(
      noctalia::cli::msg::brightnessListBacklightDevices,
      [](const std::string& /*args*/) -> std::string {
        const std::string backlightDir = "/sys/class/backlight";
        DIR* dir = ::opendir(backlightDir.c_str());
        if (dir == nullptr) {
          return "error: no backlight devices available\n";
        }
        std::string result;
        while (auto* entry = ::readdir(dir)) {
          const std::string name = entry->d_name;
          if (name == "." || name == "..") {
            continue;
          }
          result += name + "\n";
        }
        ::closedir(dir);
        return result.empty() ? "error: no backlight devices available\n" : result;
      },
      IpcService::HandlerOptions{.actionEditorVisibility = IpcService::ActionEditorVisibility::Hidden}
  );
}

void BrightnessService::setChangeCallback(ChangeCallback callback) { m_impl->changeCallback = std::move(callback); }

bool BrightnessService::lastChangeWasScheduled() const noexcept { return m_impl->scheduledWriteActive; }

int BrightnessService::watchFd() const noexcept {
  return m_impl->epollFd >= 0 ? m_impl->epollFd : m_impl->m_inotify.fd();
}

void BrightnessService::dispatchWatch() { m_impl->handlePollEvents(); }
