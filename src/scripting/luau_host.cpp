#include "scripting/luau_host.h"

#include "compositors/compositor_detect.h"
#include "compositors/compositor_event_subscriptions.h"
#include "compositors/umbriel/umbriel_runtime.h"
#include "core/deferred_call.h"
#include "core/log.h"
#include "launcher/fuzzy_match.h"
#include "lua.h"
#include "luacode.h"
#include "lualib.h"
#include "net/http_client.h"
#include "net/url_open.h"
#include "notification/notifications.h"
#include "render/core/color.h"
#include "render/text/font_registry.h"
#include "scripting/plugin_bindings.h"
#include "scripting/plugin_id.h"
#include "scripting/plugin_source_paths.h"
#include "scripting/plugin_state_store.h"
#include "scripting/script_api_context.h"
#include "scripting/script_io_pool.h"
#include "scripting/ui_handler_table.h"
#include "shell/dialogs/color_picker_dialog.h"
#include "system/app_identity.h"
#include "system/desktop_entry.h"
#include "system/disk_mounts.h"
#include "system/icon_resolver.h"
#include "system/process.h"
#include "system/system_monitor_service.h"
#include "system/terminal_launch.h"
#include "time/time_format.h"
#include "ui/palette.h"
#include "util/file_utils.h"
#include "util/string_utils.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <limits>
#include <nlohmann/json.hpp>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <unordered_map>
#include <variant>
#include <vector>

namespace {
  Logger kLog{"luau"};
  constexpr const char* kHostKey = "__noctalia_host";
  // Field on a module environment's metatable holding the module's own directory.
  // Not reachable through the environment table itself, and the metatable is frozen.
  constexpr const char* kModuleDirKey = "__noctalia_moduledir";
  constexpr auto kDefaultCommandTimeout = std::chrono::milliseconds(5000);
  constexpr auto kMinCommandTimeout = std::chrono::milliseconds(50);
  constexpr auto kMaxCommandTimeout = std::chrono::milliseconds(60000);
  constexpr std::size_t kMaxAsyncCommandOutputBytes = 1024 * 1024;
  constexpr std::size_t kMaxAsyncCommandsPerHost = 8;
  constexpr int kMaxGlobalAsyncCommands = 32;
  constexpr std::size_t kMaxAsyncFileReadsPerHost = 4;
  constexpr std::size_t kMaxAsyncFileBytes = 4 * 1024 * 1024;
  constexpr std::size_t kMaxAsyncProcessMatchesPerHost = 16;
  constexpr int kMaxGlobalAsyncProcessMatches = 64;
  // Identical call failures inside this window collapse into one logged line.
  constexpr auto kCallFailureLogWindow = std::chrono::seconds(60);
  constexpr int kMaxGlobalDetachedCommands = 32;
  constexpr std::size_t kMaxAsyncHttpPerHost = 8;
  constexpr std::size_t kMaxPendingSoundLoadsPerHost = 8;
  constexpr std::size_t kMaxIdleWatchesPerHost = 8;
  constexpr std::size_t kMaxNightLightWatchesPerHost = 8;
  constexpr std::size_t kMaxPendingUmbrielActionsPerHost = 16;
  // noctalia.notify options; the same limits as panel.openContextMenu items.
  constexpr std::size_t kNotifyMaxActionIdBytes = 128;
  constexpr std::size_t kNotifyMaxActionLabelBytes = 512;
  constexpr std::size_t kNotifyMaxCallbackBytes = 128;
  constexpr std::size_t kMaxCompositorSubscriptionsPerHost = 4;
  // Matches the reply timeout of `umbriel msg`.
  constexpr auto kUmbrielActionTimeout = std::chrono::seconds(2);
  constexpr double kMaxIdleWatchSeconds = static_cast<double>(std::numeric_limits<std::uint32_t>::max()) / 1000.0;
  constexpr std::size_t kMaxStreamsPerHost = 4;
  constexpr std::size_t kMaxHttpStreamsPerHost = 4;
  // A single stream line can't exceed this; protects against a process spewing one
  // unbounded line with no newline.
  constexpr std::size_t kMaxStreamLineBytes = 64 * 1024;
  // Per-plugin VM heap ceiling. Far above any legitimate plugin's working set, so
  // it only ever trips on a runaway allocation (an unbounded table/string loop).
  constexpr std::size_t kMemoryCeilingBytes = 128 * 1024 * 1024;

  // Luau builds with LUA_USE_LONGJMP=0, so a script error unwinds as a C++ exception
  // and destructors run; a guard is enough to keep host bookkeeping consistent when
  // a Lua C API call throws (the per-VM memory ceiling is the realistic trigger).
  template <typename Fn> class ScopeExit {
  public:
    explicit ScopeExit(Fn fn) : m_fn(std::move(fn)) {}
    ~ScopeExit() { m_fn(); }

    ScopeExit(const ScopeExit&) = delete;
    ScopeExit& operator=(const ScopeExit&) = delete;

  private:
    Fn m_fn;
  };

  std::atomic<std::uint64_t>& nextHostId() {
    static std::atomic<std::uint64_t> id{1};
    return id;
  }

  std::atomic<int>& inFlightAsyncCommands() {
    static std::atomic<int> count{0};
    return count;
  }

  std::atomic<int>& inFlightAsyncProcessMatches() {
    static std::atomic<int> count{0};
    return count;
  }

  std::atomic<int>& inFlightDetachedCommands() {
    static std::atomic<int> count{0};
    return count;
  }

  bool acquireDetachedCommandSlot() {
    auto& globalInFlight = inFlightDetachedCommands();
    int current = globalInFlight.load(std::memory_order_relaxed);
    while (current < kMaxGlobalDetachedCommands) {
      if (globalInFlight.compare_exchange_weak(current, current + 1, std::memory_order_relaxed)) {
        return true;
      }
    }
    return false;
  }

  void releaseDetachedCommandSlot() { inFlightDetachedCommands().fetch_sub(1, std::memory_order_relaxed); }

  bool startDetachedProcessAsync(std::vector<std::string> args) {
    if (args.empty() || args.front().empty()) {
      return false;
    }
    if (!acquireDetachedCommandSlot()) {
      return false;
    }

    try {
      std::thread([args = std::move(args)] mutable {
        try {
          (void)process::runAsync(args);
        } catch (...) {
        }
        releaseDetachedCommandSlot();
      }).detach();
    } catch (...) {
      releaseDetachedCommandSlot();
      return false;
    }

    return true;
  }

  bool startDetachedCommandInTerminalAsync(const std::string& command) {
    auto prepared = terminal_launch::prepareCommand(command);
    return prepared.has_value() && startDetachedProcessAsync(std::move(*prepared));
  }
  std::vector<std::string> processArgsFromLua(lua_State* L, int index) {
    luaL_checktype(L, index, LUA_TTABLE);
    const int count = lua_objlen(L, index);
    if (count == 0) {
      luaL_argerror(L, index, "argv must contain an executable");
    }

    std::vector<std::string> args;
    args.reserve(static_cast<std::size_t>(count));
    for (int i = 1; i <= count; ++i) {
      lua_rawgeti(L, index, i);
      if (lua_type(L, -1) != LUA_TSTRING) {
        luaL_error(L, "argv[%d] must be a string", i);
      }
      size_t len = 0;
      const char* value = lua_tolstring(L, -1, &len);
      std::string arg(value, len);
      lua_pop(L, 1);
      if (arg.contains('\0')) {
        luaL_error(L, "argv[%d] must not contain NUL bytes", i);
      }
      args.push_back(std::move(arg));
    }
    if (args.front().empty()) {
      luaL_argerror(L, index, "argv executable must not be empty");
    }
    return args;
  }

  std::chrono::milliseconds commandTimeoutFromLua(lua_State* L) {
    const double rawTimeout = luaL_optnumber(
        L, 3, static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(kDefaultCommandTimeout).count())
    );
    const double timeoutMs =
        std::isfinite(rawTimeout) ? rawTimeout : static_cast<double>(kDefaultCommandTimeout.count());
    const double bounded = std::clamp(
        timeoutMs, static_cast<double>(kMinCommandTimeout.count()), static_cast<double>(kMaxCommandTimeout.count())
    );
    return std::chrono::milliseconds(static_cast<int>(bounded));
  }

  // CPU time consumed by the calling thread. Callback budgets meter against this, so
  // a worker thread descheduled by a system-wide stall stays within budget. The
  // interrupt hook runs only between VM instructions, so a callback blocked in a
  // syscall is not interruptible at all.
  std::chrono::nanoseconds threadCpuTime() {
    timespec ts{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) {
      return std::chrono::nanoseconds::zero();
    }
    return std::chrono::seconds(ts.tv_sec) + std::chrono::nanoseconds(ts.tv_nsec);
  }

  void budgetInterrupt(lua_State* L, int /*gc*/) {
    auto* host = static_cast<LuauHost*>(lua_callbacks(L)->userdata);
    if (host != nullptr) {
      host->interruptIfBudgetExceeded(L);
    }
  }

  void setTableInteger(lua_State* L, const char* key, int value) {
    lua_pushinteger(L, value);
    lua_setfield(L, -2, key);
  }

  void setTableNumber(lua_State* L, const char* key, double value) {
    lua_pushnumber(L, value);
    lua_setfield(L, -2, key);
  }

  // Pushes an optional as a number, or leaves the key absent (nil) when it has no value, which is
  // the Luau-idiomatic way to say "this machine has no such sensor".
  template <typename T> void setTableOptionalNumber(lua_State* L, const char* key, const std::optional<T>& value) {
    if (!value.has_value()) {
      return;
    }
    setTableNumber(L, key, static_cast<double>(*value));
  }

  void setTableString(lua_State* L, const char* key, const std::string& value) {
    lua_pushlstring(L, value.data(), value.size());
    lua_setfield(L, -2, key);
  }

  void setTableBool(lua_State* L, const char* key, bool value) {
    lua_pushboolean(L, value ? 1 : 0);
    lua_setfield(L, -2, key);
  }

  void pushNightLightState(lua_State* L, const scripting::ScriptNightLightState& state) {
    lua_createtable(L, 0, 10);
    setTableBool(L, "enabled", state.enabled);
    setTableBool(L, "force", state.force);
    setTableBool(L, "active", state.active);
    setTableBool(L, "transitioning", state.transitioning);
    setTableString(L, "phase", state.phase);
    setTableInteger(L, "currentTemperature", state.currentTemperature);
    setTableInteger(L, "targetTemperature", state.targetTemperature);
    setTableInteger(L, "dayTemperature", state.dayTemperature);
    setTableInteger(L, "nightTemperature", state.nightTemperature);
    setTableInteger(L, "temperatureOverride", state.temperatureOverride);
  }

  LuauHost* hostForState(lua_State* L) {
    lua_getglobal(L, kHostKey);
    auto* host = static_cast<LuauHost*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return host;
  }

  int luau_log(lua_State* L) {
    const char* msg = luaL_checkstring(L, 1);
    if (auto* host = hostForState(L)) {
      host->scriptLog(msg);
    } else {
      kLog.info("{}", msg);
    }
    return 0;
  }

  int luau_runAsync(lua_State* L) {
    std::vector<std::string> args;
    if (lua_type(L, 1) == LUA_TSTRING) {
      size_t len = 0;
      const char* cmd = lua_tolstring(L, 1, &len);
      if (len != 0) {
        args = {"/bin/sh", "-c", std::string(cmd, len)};
      }
    } else if (lua_type(L, 1) == LUA_TTABLE) {
      args = processArgsFromLua(L, 1);
    } else {
      luaL_argerror(L, 1, "expected a shell command string or argv table");
    }

    if (lua_isnoneornil(L, 2)) {
      const bool ok = startDetachedProcessAsync(std::move(args));
      lua_pushboolean(L, ok ? 1 : 0);
      return 1;
    }

    luaL_checktype(L, 2, LUA_TFUNCTION);

    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushboolean(L, 0);
      return 1;
    }

    const auto timeout = commandTimeoutFromLua(L);
    const int callbackRef = lua_ref(L, 2);
    const bool ok = host->startAsyncProcess(std::move(args), callbackRef, timeout);
    if (!ok) {
      lua_unref(L, callbackRef);
    }
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
  }

  int luau_runStream(lua_State* L) {
    size_t len = 0;
    const char* cmd = luaL_checklstring(L, 1, &len);
    luaL_checktype(L, 2, LUA_TFUNCTION);

    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushboolean(L, 0);
      return 1;
    }

    const int callbackRef = lua_ref(L, 2);
    bool ok = host->startStream(std::string(cmd, len), callbackRef);
    if (!ok) {
      lua_unref(L, callbackRef);
    }
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
  }

  int luau_runInTerminal(lua_State* L) {
    size_t len = 0;
    const char* cmd = luaL_checklstring(L, 1, &len);
    bool ok = startDetachedCommandInTerminalAsync(std::string(cmd, len));
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
  }

  int luau_commandExists(lua_State* L) {
    const char* name = luaL_checkstring(L, 1);
    lua_pushboolean(L, process::commandExists(name) ? 1 : 0);
    return 1;
  }

  int luau_flatpakAppInstalled(lua_State* L) {
    size_t len = 0;
    const char* appId = luaL_checklstring(L, 1, &len);
    lua_pushboolean(L, process::flatpakAppInstalled(std::string_view(appId, len)) ? 1 : 0);
    return 1;
  }

  int luau_portalAvailable(lua_State* L) {
    lua_pushboolean(L, process::desktopPortalAvailable() ? 1 : 0);
    return 1;
  }

  int luau_focusedOutputName(lua_State* L) {
    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushnil(L);
      return 1;
    }

    if (auto name = host->scriptFocusedOutputName(); name.has_value() && !name->empty()) {
      lua_pushlstring(L, name->data(), name->size());
      return 1;
    }

    // Runs on a script worker: read the main thread's published copy, never live Wayland state.
    const std::string name = host->api().focusedOutputName();
    if (name.empty()) {
      lua_pushnil(L);
      return 1;
    }

    lua_pushlstring(L, name.data(), name.size());
    return 1;
  }

  int luau_outputs(lua_State* L) {
    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_newtable(L);
      return 1;
    }
    const auto outputs = host->api().outputs();
    lua_createtable(L, static_cast<int>(outputs.size()), 0);
    int index = 1;
    for (const auto& out : outputs) {
      lua_createtable(L, 0, 11);
      setTableString(L, "name", out.name);
      setTableString(L, "description", out.description);
      setTableInteger(L, "width", out.width);
      setTableInteger(L, "height", out.height);
      setTableInteger(L, "x", out.x);
      setTableInteger(L, "y", out.y);
      setTableInteger(L, "scale", out.scale);
      setTableInteger(L, "pixelWidth", out.pixelWidth);
      setTableInteger(L, "pixelHeight", out.pixelHeight);
      setTableNumber(L, "scaleFactor", out.scaleFactor);
      setTableBool(L, "focused", out.focused);
      lua_rawseti(L, -2, index++);
    }
    return 1;
  }

  // The host's system monitor, or nullptr when it is unavailable: either it failed to construct or
  // [system.monitor] is disabled, in which case latest() would serve zeros that a plugin could not
  // tell apart from a real idle reading.
  SystemMonitorService* runningMonitorForState(lua_State* L) {
    auto* host = hostForState(L);
    if (host == nullptr) {
      return nullptr;
    }
    auto* monitor = host->api().systemMonitor();
    if (monitor == nullptr || !monitor->isRunning()) {
      return nullptr;
    }
    return monitor;
  }

  // systemStats() -> a snapshot of the host's system monitor, or nil when it is unavailable.
  //
  //   { sampledAtMs?, cpu = { usagePercent = 23.4, tempC = 47.0?, freqMhz = 2400.0?, maxFreqMhz = 4800.0? },
  //     ram = { usagePercent, usedMb, totalMb }, swap = { usedMb, totalMb },
  //     gpu = { tempC?, usagePercent?, vramUsedBytes?, vramTotalBytes? },
  //     net = { rxBytesPerSec, txBytesPerSec,
  //             interfaces = { [name] = { rxBytesPerSec, txBytesPerSec } } },
  //     loadAvg = { 1.2, 0.9, 0.7 } }
  //
  // Percentages are 0-100. Absent sensors are nil rather than 0. The first call opts the host
  // into CPU temperature sampling only. GPU sampling requires setGpuMonitoring(true): reading
  // CPU, RAM or network stats must not keep a discrete GPU's monitoring session alive.
  int luau_systemStats(lua_State* L) {
    auto* monitor = runningMonitorForState(L);
    if (monitor == nullptr) {
      lua_pushnil(L);
      return 1;
    }

    hostForState(L)->ensureSystemStatsRetained();
    const SystemStats stats = monitor->latest();

    lua_createtable(L, 0, 7);
    if (stats.sampledAtWall != std::chrono::system_clock::time_point{}) {
      const double sampledAtMs =
          std::chrono::duration<double, std::milli>(stats.sampledAtWall.time_since_epoch()).count();
      setTableNumber(L, "sampledAtMs", sampledAtMs);
    }

    lua_createtable(L, 0, 4);
    setTableNumber(L, "usagePercent", stats.cpuUsagePercent);
    // cpuTempAvailable false means the service is serving its 40C placeholder, not a reading.
    if (stats.cpuTempAvailable) {
      setTableOptionalNumber(L, "tempC", stats.cpuTempC);
    }
    if (stats.cpuFreqAvailable) {
      setTableNumber(L, "freqMhz", stats.cpuFreqMhz);
      setTableOptionalNumber(L, "maxFreqMhz", stats.cpuMaxFreqMhz);
    }
    lua_setfield(L, -2, "cpu");

    lua_createtable(L, 0, 3);
    setTableNumber(L, "usagePercent", stats.ramUsagePercent);
    setTableNumber(L, "usedMb", static_cast<double>(stats.ramUsedMb));
    setTableNumber(L, "totalMb", static_cast<double>(stats.ramTotalMb));
    lua_setfield(L, -2, "ram");

    lua_createtable(L, 0, 2);
    setTableNumber(L, "usedMb", static_cast<double>(stats.swapUsedMb));
    setTableNumber(L, "totalMb", static_cast<double>(stats.swapTotalMb));
    lua_setfield(L, -2, "swap");

    lua_createtable(L, 0, 4);
    setTableOptionalNumber(L, "tempC", stats.gpuTempC);
    setTableOptionalNumber(L, "usagePercent", stats.gpuUsagePercent);
    setTableOptionalNumber(L, "vramUsedBytes", stats.gpuVramUsedBytes);
    setTableOptionalNumber(L, "vramTotalBytes", stats.gpuVramTotalBytes);
    lua_setfield(L, -2, "gpu");

    lua_createtable(L, 0, 3);
    setTableNumber(L, "rxBytesPerSec", stats.netRxBytesPerSec);
    setTableNumber(L, "txBytesPerSec", stats.netTxBytesPerSec);
    lua_createtable(L, 0, static_cast<int>(stats.netThroughputByInterface.size()));
    for (const auto& [interfaceName, throughput] : stats.netThroughputByInterface) {
      lua_createtable(L, 0, 2);
      setTableNumber(L, "rxBytesPerSec", throughput.rxBytesPerSec);
      setTableNumber(L, "txBytesPerSec", throughput.txBytesPerSec);
      lua_setfield(L, -2, interfaceName.c_str());
    }
    lua_setfield(L, -2, "interfaces");
    lua_setfield(L, -2, "net");

    lua_createtable(L, 3, 0);
    lua_pushnumber(L, stats.loadAvg1);
    lua_rawseti(L, -2, 1);
    lua_pushnumber(L, stats.loadAvg5);
    lua_rawseti(L, -2, 2);
    lua_pushnumber(L, stats.loadAvg15);
    lua_rawseti(L, -2, 3);
    lua_setfield(L, -2, "loadAvg");

    return 1;
  }

  int luau_setGpuMonitoring(lua_State* L) {
    luaL_checktype(L, 1, LUA_TBOOLEAN);
    auto* host = hostForState(L);
    lua_pushboolean(L, host != nullptr && host->setGpuMonitoring(lua_toboolean(L, 1) != 0));
    return 1;
  }

  // cpuCores() -> array of per-core CPU usage percentages, or nil when the monitor is unavailable
  // or has not produced a sample yet.
  //
  // The first call opts this host into per-core sampling, which costs one extra /proc/stat read per
  // second for as long as the plugin is loaded; systemStats() on its own does not. The first sample
  // needs two reads to diff, so expect nil for up to a second after the first call.
  //
  // Cores are in /proc/stat order. Offline cores are absent from that file, so the length can
  // change across calls and an entry's position is not its core id.
  int luau_cpuCores(lua_State* L) {
    auto* host = hostForState(L);
    auto* monitor = runningMonitorForState(L);
    if (host == nullptr || monitor == nullptr) {
      lua_pushnil(L);
      return 1;
    }

    host->ensureCpuCoresRetained();
    const std::vector<double> cores = monitor->latest().cpuCoreUsagePercent;
    if (cores.empty()) {
      lua_pushnil(L);
      return 1;
    }

    lua_createtable(L, static_cast<int>(cores.size()), 0);
    int coreIndex = 1;
    for (const double core : cores) {
      lua_pushnumber(L, core);
      lua_rawseti(L, -2, coreIndex++);
    }
    return 1;
  }

  // diskMounts() -> physical block-device-backed filesystems, deduped by source and sorted by
  // mount path. Pseudo filesystems, loop/squashfs mounts, and boot mounts are excluded.
  int luau_diskMounts(lua_State* L) {
    const auto mounts = physicalDiskMounts();
    lua_createtable(L, static_cast<int>(mounts.size()), 0);
    int mountIndex = 1;
    for (const auto& mount : mounts) {
      lua_createtable(L, 0, 3);
      setTableString(L, "path", mount.path);
      setTableString(L, "source", mount.source);
      setTableString(L, "filesystem", mount.filesystem);
      lua_rawseti(L, -2, mountIndex++);
    }
    return 1;
  }

  // diskStats(path) -> the latest statvfs snapshot for an absolute path, or nil when the monitor
  // is unavailable or the path cannot be sampled. Each distinct valid path is retained until the
  // plugin is unloaded; ~ is expanded before the path is normalized.
  int luau_diskStats(lua_State* L) {
    size_t pathLen = 0;
    const char* rawPath = luaL_checklstring(L, 1, &pathLen);
    std::filesystem::path path = FileUtils::expandUserPath(std::string(rawPath, pathLen));
    if (path.empty() || !path.is_absolute()) {
      luaL_argerror(L, 1, "expected an absolute path or ~/...");
    }
    const std::string normalizedPath = path.lexically_normal().string();

    auto* host = hostForState(L);
    auto* monitor = runningMonitorForState(L);
    if (host == nullptr || monitor == nullptr || !host->ensureDiskPathRetained(normalizedPath)) {
      lua_pushnil(L);
      return 1;
    }

    const auto stats = monitor->diskStats(normalizedPath);
    if (!stats.has_value()) {
      lua_pushnil(L);
      return 1;
    }

    lua_createtable(L, 0, 4);
    setTableNumber(L, "usagePercent", stats->usagePercent);
    setTableNumber(L, "totalBytes", static_cast<double>(stats->totalBytes));
    setTableNumber(L, "freeBytes", static_cast<double>(stats->freeBytes));
    setTableNumber(L, "availableBytes", static_cast<double>(stats->availableBytes));
    return 1;
  }

  // nowMs() -> wall-clock milliseconds since the Unix epoch. os.time() and noctalia.formatTime()
  // are both whole-second, so this is the only way a plugin can see sub-second time, e.g. to phase
  // its own updates onto a second boundary.
  int luau_nowMs(lua_State* L) {
    const auto since = std::chrono::system_clock::now().time_since_epoch();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(since).count();
    lua_pushnumber(L, static_cast<double>(ms));
    return 1;
  }

  // appIconPath(appIdOrIconName, sizePx?) -> absolute icon file path or nil.
  // Resolution order:
  //   1. an absolute path is returned as-is if it exists;
  //   2. an exact desktop-entry match (id / StartupWMClass / name) gives the icon name;
  //   3. the input as a raw icon name (XDG icon theme, then pixmaps);
  //   4. the taskbar's heuristic desktop-entry match (id tail / shared tokens).
  // Raw names go before the heuristics so that e.g. "vscode-insiders" is not
  // token-matched to the "com.microsoft.VSCode" entry.
  int luau_appIconPath(lua_State* L) {
    size_t len = 0;
    const char* appId = luaL_checklstring(L, 1, &len);
    const int targetSize = luaL_optinteger(L, 2, 0);
    const std::string key(appId, len);

    // One resolver (and icon-path cache) per script worker thread; the theme
    // plan it reads is shared across threads and mutex-guarded in IconResolver.
    static thread_local IconResolver resolver;
    const auto pushPath = [L](const std::string& path) {
      if (path.empty()) {
        lua_pushnil(L);
      } else {
        lua_pushlstring(L, path.data(), path.size());
      }
      return 1;
    };

    if (key.starts_with('/')) {
      return pushPath(resolver.resolve(key, targetSize));
    }

    const auto entries = desktopEntriesSnapshot();
    if (const auto entry = app_identity::findDesktopEntryExact(key, *entries);
        entry.has_value() && !entry->icon.empty()) {
      if (const std::string& path = resolver.resolve(entry->icon, targetSize); !path.empty()) {
        return pushPath(path);
      }
    }
    if (const std::string& path = resolver.resolve(key, targetSize); !path.empty()) {
      return pushPath(path);
    }
    if (const auto entry = app_identity::findDesktopEntry(key, *entries); entry.has_value() && !entry->icon.empty()) {
      return pushPath(resolver.resolve(entry->icon, targetSize));
    }
    lua_pushnil(L);
    return 1;
  }

  int luau_setWallpaperEnabled(lua_State* L) {
    size_t len = 0;
    const char* connector = luaL_checklstring(L, 1, &len);
    luaL_checktype(L, 2, LUA_TBOOLEAN);
    const bool enabled = lua_toboolean(L, 2) != 0;
    if (auto* host = hostForState(L)) {
      host->scriptSetWallpaperEnabled(std::string(connector, len), enabled);
    }
    return 0;
  }

  // setWallpaper(path) or setWallpaper(connector, path): apply and persist a
  // wallpaper image. With one argument it targets all outputs.
  int luau_setWallpaper(lua_State* L) {
    std::string connector;
    std::string path;
    if (lua_gettop(L) >= 2 && !lua_isnil(L, 2)) {
      size_t connectorLen = 0;
      const char* connectorStr = luaL_checklstring(L, 1, &connectorLen);
      size_t pathLen = 0;
      const char* pathStr = luaL_checklstring(L, 2, &pathLen);
      connector.assign(connectorStr, connectorLen);
      path.assign(pathStr, pathLen);
    } else {
      size_t pathLen = 0;
      const char* pathStr = luaL_checklstring(L, 1, &pathLen);
      path.assign(pathStr, pathLen);
    }
    if (auto* host = hostForState(L)) {
      host->scriptSetWallpaper(std::move(connector), std::move(path));
    }
    return 0;
  }

  int luau_wallpaperPath(lua_State* L) {
    size_t len = 0;
    const char* outputName = luaL_checklstring(L, 1, &len);
    auto* host = hostForState(L);
    const auto path = host != nullptr ? host->api().wallpaperPath(std::string(outputName, len)) : std::nullopt;
    if (!path.has_value() || path->empty()) {
      lua_pushnil(L);
      return 1;
    }
    lua_pushlstring(L, path->data(), path->size());
    return 1;
  }

  int luau_setWallpaperMask(lua_State* L) {
    size_t outputLen = 0;
    const char* outputName = luaL_checklstring(L, 1, &outputLen);
    auto* host = hostForState(L);
    if (host == nullptr) {
      return 0;
    }
    if (lua_isnoneornil(L, 2)) {
      host->scriptSetWallpaperMask(std::string(outputName, outputLen), {}, {});
      return 0;
    }

    luaL_checktype(L, 2, LUA_TTABLE);
    lua_getfield(L, 2, "path");
    size_t pathLen = 0;
    const char* path = luaL_checklstring(L, -1, &pathLen);
    lua_pop(L, 1);
    lua_getfield(L, 2, "wallpaperPath");
    size_t wallpaperLen = 0;
    const char* wallpaperPath = luaL_checklstring(L, -1, &wallpaperLen);
    lua_pop(L, 1);
    host->scriptSetWallpaperMask(
        std::string(outputName, outputLen), std::string(path, pathLen), std::string(wallpaperPath, wallpaperLen)
    );
    return 0;
  }

  // Any effective shell config value by dotted path. Array indices in the path are zero-based.
  int luau_getSetting(lua_State* L) {
    size_t len = 0;
    const char* path = luaL_checklstring(L, 1, &len);
    auto* host = hostForState(L);
    if (host != nullptr) {
      host->recordSettingRead(std::string_view(path, len));
    }
    const auto snapshot = host != nullptr ? host->api().configSnapshot() : nullptr;
    if (snapshot == nullptr) {
      lua_pushnil(L);
      return 1;
    }
    scripting::pushConfigSetting(L, *snapshot, std::string_view(path, len));
    if (lua_isnil(L, -1)) {
      kLog.warn("plugin {}: getSetting('{}') matched no config key", host->runtimeName(), std::string_view(path, len));
    }
    return 1;
  }

  // togglePanel("author/plugin:panel"): toggle a host panel by id.
  int luau_togglePanel(lua_State* L) {
    size_t len = 0;
    const char* panelId = luaL_checklstring(L, 1, &len);
    if (auto* host = hostForState(L)) {
      host->scriptTogglePanel(std::string(panelId, len));
    }
    return 0;
  }

  // openSettings(): open the settings window at this plugin's own settings. The plugin id comes
  // from the host, so a plugin can only ever open its own page.
  int luau_openSettings(lua_State* L) {
    if (auto* host = hostForState(L)) {
      host->scriptOpenSettings();
    }
    return 0;
  }

  int luau_isDarkMode(lua_State* L) {
    auto* host = hostForState(L);
    lua_pushboolean(L, host != nullptr && host->api().isDarkMode() ? 1 : 0);
    return 1;
  }

  // getColor(role) -> "#RRGGBB" or nil.
  // Resolves a color role (e.g. "primary", "surface", "on_surface") against the
  // active theme palette. Returns nil for unknown role names.
  int luau_getColor(lua_State* L) {
    size_t len = 0;
    const char* role = luaL_checklstring(L, 1, &len);
    const auto colorRole = colorRoleFromPluginToken(std::string_view(role, len));
    if (!colorRole.has_value()) {
      lua_pushnil(L);
      return 1;
    }
    const std::string hex = formatRgbHex(colorForRoleSnapshot(*colorRole));
    lua_pushlstring(L, hex.data(), hex.size());
    return 1;
  }

  int luau_wallpaperDirectory(lua_State* L) {
    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushnil(L);
      return 1;
    }
    const std::string directory = host->api().wallpaperDirectory();
    if (directory.empty()) {
      lua_pushnil(L);
      return 1;
    }
    lua_pushlstring(L, directory.data(), directory.size());
    return 1;
  }

  int luau_processMatches(lua_State* L) {
    const int count = lua_gettop(L);
    luaL_checktype(L, 1, LUA_TFUNCTION);

    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushboolean(L, 0);
      return 1;
    }

    std::vector<std::string> needles;
    needles.reserve(static_cast<std::size_t>(std::max(0, count - 1)));
    for (int i = 2; i <= count; ++i) {
      size_t len = 0;
      const char* needle = luaL_checklstring(L, i, &len);
      needles.emplace_back(needle, len);
    }

    const int callbackRef = lua_ref(L, 1);
    bool ok = host->startAsyncProcessMatch(std::move(needles), callbackRef);
    if (!ok) {
      lua_unref(L, callbackRef);
    }
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
  }

  // Reads a string field of the table at `tableIndex` that must hold 1..maxBytes bytes.
  std::string requiredNotifyStringField(
      lua_State* L, int tableIndex, const char* field, std::size_t maxBytes, const char* api, const std::string& what
  ) {
    lua_getfield(L, tableIndex, field);
    std::size_t len = 0;
    const char* value = lua_type(L, -1) == LUA_TSTRING ? lua_tolstring(L, -1, &len) : nullptr;
    if (value == nullptr || len == 0 || len > maxBytes) {
      luaL_error(L, "%s: %s must contain 1..%zu bytes", api, what.c_str(), maxBytes);
    }
    std::string out(value, len);
    lua_pop(L, 1);
    return out;
  }

  // Reads the optional options table of noctalia.notify/notifyError at `index`.
  scripting::ScriptNotifyActions readNotifyOptions(lua_State* L, int index, const char* api) {
    scripting::ScriptNotifyActions out;
    if (lua_isnoneornil(L, index)) {
      return out;
    }
    luaL_checktype(L, index, LUA_TTABLE);

    lua_getfield(L, index, "actions");
    const int actionTable = lua_gettop(L);
    const int actionCount = lua_istable(L, actionTable) ? lua_objlen(L, actionTable) : 0;
    if (actionCount < 1 || actionCount > static_cast<int>(kMaxNotificationActions)) {
      luaL_error(
          L, "%s: options.actions must be an array of 1..%d actions", api, static_cast<int>(kMaxNotificationActions)
      );
    }
    out.actions.reserve(static_cast<std::size_t>(actionCount) * 2);
    for (int i = 1; i <= actionCount; ++i) {
      lua_rawgeti(L, actionTable, i);
      if (!lua_istable(L, -1)) {
        luaL_error(L, "%s: actions[%d] must be a table", api, i);
      }
      const int actionIndex = lua_gettop(L);
      std::string id = requiredNotifyStringField(
          L, actionIndex, "id", kNotifyMaxActionIdBytes, api, std::format("actions[{}].id", i)
      );
      if (id == "inline-reply") {
        luaL_error(L, "%s: actions[%d].id \"inline-reply\" is reserved", api, i);
      }
      for (std::size_t existing = 0; existing < out.actions.size(); existing += 2) {
        if (out.actions[existing] == id) {
          luaL_error(L, "%s: duplicate action id \"%s\"", api, id.c_str());
        }
      }
      std::string label = requiredNotifyStringField(
          L, actionIndex, "label", kNotifyMaxActionLabelBytes, api, std::format("actions[{}].label", i)
      );
      out.actions.push_back(std::move(id));
      out.actions.push_back(std::move(label));
      lua_pop(L, 1);
    }
    lua_pop(L, 1);

    out.onAction = requiredNotifyStringField(L, index, "onAction", kNotifyMaxCallbackBytes, api, "options.onAction");

    lua_getfield(L, index, "context");
    switch (lua_type(L, -1)) {
    case LUA_TNIL:
      break;
    case LUA_TBOOLEAN:
      out.context = lua_toboolean(L, -1) != 0;
      break;
    case LUA_TNUMBER:
      out.context = lua_tonumber(L, -1);
      break;
    case LUA_TSTRING: {
      std::size_t len = 0;
      const char* value = lua_tolstring(L, -1, &len);
      out.context = std::string(value, len);
      break;
    }
    default:
      luaL_error(L, "%s: options.context must be a string, number, boolean, or nil", api);
    }
    lua_pop(L, 1);
    return out;
  }

  int luau_notify(lua_State* L) {
    const char* title = luaL_checkstring(L, 1);
    const char* body = luaL_optstring(L, 2, "");
    scripting::ScriptNotifyActions actions = readNotifyOptions(L, 3, "noctalia.notify");
    if (auto* host = hostForState(L)) {
      host->scriptNotifyInfo(title, body, std::move(actions));
    } else {
      notify::info("Noctalia", title, body);
    }
    return 0;
  }

  int luau_notifyError(lua_State* L) {
    const char* title = luaL_checkstring(L, 1);
    const char* body = luaL_optstring(L, 2, "");
    scripting::ScriptNotifyActions actions = readNotifyOptions(L, 3, "noctalia.notifyError");
    if (auto* host = hostForState(L)) {
      host->scriptNotifyError(title, body, std::move(actions));
    } else {
      notify::error("Noctalia", title, body);
    }
    return 0;
  }

  int luau_copyToClipboard(lua_State* L) {
    size_t textLen = 0;
    const char* text = luaL_checklstring(L, 1, &textLen);
    size_t mimeLen = 0;
    const char* mimeType = luaL_checklstring(L, 2, &mimeLen);

    bool ok = textLen > 0 && mimeLen > 0;
    if (ok) {
      if (auto* host = hostForState(L)) {
        ok = host->scriptCopyToClipboard(std::string(text, textLen), std::string(mimeType, mimeLen));
      } else {
        ok = false;
      }
    }

    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
  }

  // calendarEvents() -> the merged, read-only snapshot of synced calendar events, or nil when the
  // calendar has never completed a sync (no accounts, sync still pending, or every account failing).
  //
  //   { { id, title, calendarName, colorHex, location, url, startMs, endMs, allDay }, ... }
  //
  // Recurring events arrive already expanded by the provider, so every entry is one concrete
  // instance with its own resolved startMs/endMs (wall-clock milliseconds, same base as nowMs()).
  // `url` is the resolved http(s) meeting link and is empty when the event has none; it is already
  // scheme-filtered host-side, so a plugin can hand it to xdg-open. Read-only by design: plugins
  // observe the shell's calendar, they do not mutate it.
  int luau_calendarEvents(lua_State* L) {
    auto* host = hostForState(L);
    const auto events = host == nullptr ? nullptr : host->api().calendarEvents();
    if (events == nullptr) {
      lua_pushnil(L);
      return 1;
    }

    lua_createtable(L, static_cast<int>(events->size()), 0);
    int index = 1;
    for (const auto& event : *events) {
      lua_createtable(L, 0, 9);
      setTableString(L, "id", event.id);
      setTableString(L, "title", event.title);
      setTableString(L, "calendarName", event.calendarName);
      setTableString(L, "colorHex", event.colorHex);
      setTableString(L, "location", event.location);
      setTableString(L, "url", event.url);
      setTableNumber(L, "startMs", event.startMs);
      setTableNumber(L, "endMs", event.endMs);
      setTableBool(L, "allDay", event.allDay);
      lua_rawseti(L, -2, index);
      ++index;
    }
    return 1;
  }

  // mediaPlayer() -> the shell's active MPRIS player (same choice as the bar media widget), or nil
  // when there is none.
  //
  //   { busName, identity, desktopEntry, status, trackId, title, artists, album, url, artUrl,
  //     positionMs, lengthMs, rate }
  //
  // positionMs is projected from the mirrored sample to the moment of the call while playing
  // (rate-scaled, clamped to lengthMs when known), so polling it every frame yields a smooth clock.
  int luau_mediaPlayer(lua_State* L) {
    auto* host = hostForState(L);
    const auto player = host == nullptr ? nullptr : host->api().mediaPlayer();
    if (player == nullptr) {
      lua_pushnil(L);
      return 1;
    }

    double positionMs = player->positionMs;
    if (player->status == "Playing") {
      const double elapsedMs =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - player->sampledAt).count();
      if (elapsedMs > 0.0) {
        positionMs += elapsedMs * player->rate;
      }
    }
    positionMs = std::max(0.0, positionMs);
    if (player->lengthMs > 0.0) {
      positionMs = std::min(positionMs, player->lengthMs);
    }

    lua_createtable(L, 0, 13);
    setTableString(L, "busName", player->busName);
    setTableString(L, "identity", player->identity);
    setTableString(L, "desktopEntry", player->desktopEntry);
    setTableString(L, "status", player->status);
    setTableString(L, "trackId", player->trackId);
    setTableString(L, "title", player->title);
    lua_createtable(L, static_cast<int>(player->artists.size()), 0);
    int index = 1;
    for (const auto& artist : player->artists) {
      lua_pushlstring(L, artist.data(), artist.size());
      lua_rawseti(L, -2, index);
      ++index;
    }
    lua_setfield(L, -2, "artists");
    setTableString(L, "album", player->album);
    setTableString(L, "url", player->url);
    setTableString(L, "artUrl", player->artUrl);
    setTableNumber(L, "positionMs", positionMs);
    setTableNumber(L, "lengthMs", player->lengthMs);
    setTableNumber(L, "rate", player->rate);
    return 1;
  }

  // clipboardHistory() -> the clipboard history in panel order (pinned first, then
  // newest first), or nil while history retention is disabled.
  //
  //   { { id, mimeType, preview, byteSize, capturedAtMs, isImage, pinned }, ... }
  //
  // Metadata only: payloads are encrypted at rest and decrypted lazily, so `preview` is the short list
  // preview. Fetch the full text of one entry with clipboardEntryText(id, cb). Read-only by design.
  int luau_clipboardHistory(lua_State* L) {
    auto* host = hostForState(L);
    const auto entries = host == nullptr ? nullptr : host->api().clipboardHistory();
    if (entries == nullptr) {
      lua_pushnil(L);
      return 1;
    }

    lua_createtable(L, static_cast<int>(entries->size()), 0);
    int index = 1;
    for (const auto& entry : *entries) {
      lua_createtable(L, 0, 7);
      setTableString(L, "id", entry.id);
      setTableString(L, "mimeType", entry.mimeType);
      setTableString(L, "preview", entry.preview);
      setTableNumber(L, "byteSize", entry.byteSize);
      setTableNumber(L, "capturedAtMs", entry.capturedAtMs);
      setTableBool(L, "isImage", entry.isImage);
      setTableBool(L, "pinned", entry.pinned);
      lua_rawseti(L, -2, index);
      ++index;
    }
    return 1;
  }

  // clipboardEntryText(id, cb) -> bool. Calls cb(text, nil) or cb(nil, err) once the entry is read on
  // the main thread. Returns false when the bounded queue is full.
  int luau_clipboardEntryText(lua_State* L) {
    size_t idLen = 0;
    const char* id = luaL_checklstring(L, 1, &idLen);
    if (idLen == 0) {
      luaL_argerror(L, 1, "expected a non-empty clipboard entry id");
      return 0;
    }
    luaL_checktype(L, 2, LUA_TFUNCTION);

    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushboolean(L, 0);
      return 1;
    }

    const int callbackRef = lua_ref(L, 2);
    const bool accepted = host->scriptClipboardEntryText(std::string(id, idLen), callbackRef);
    if (!accepted) {
      lua_unref(L, callbackRef);
    }
    lua_pushboolean(L, accepted ? 1 : 0);
    return 1;
  }

  // clipboardCopyEntry(id) -> bool. Puts one history entry, text or image, back on the clipboard, as
  // choosing it in the clipboard panel does. Returns false for an empty id or without a host; an unknown
  // entry is logged when the copy runs on the main thread.
  int luau_clipboardCopyEntry(lua_State* L) {
    size_t idLen = 0;
    const char* id = luaL_checklstring(L, 1, &idLen);
    auto* host = hostForState(L);
    const bool ok = idLen > 0 && host != nullptr && host->scriptClipboardCopyEntry(std::string(id, idLen));
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
  }

  int luau_clipboardText(lua_State* L) {
    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushnil(L);
      return 1;
    }
    if (const auto text = host->api().clipboardText(); text.has_value()) {
      lua_pushlstring(L, text->data(), text->size());
    } else {
      lua_pushnil(L);
    }
    return 1;
  }

  int luau_getenv(lua_State* L) {
    const char* name = luaL_checkstring(L, 1);
    const char* val = std::getenv(name);
    if (val) {
      lua_pushstring(L, val);
    } else {
      lua_pushnil(L);
    }
    return 1;
  }

  int luau_expandPath(lua_State* L) {
    size_t len = 0;
    const char* path = luaL_checklstring(L, 1, &len);
    const std::string expanded = FileUtils::expandUserPath(std::string(path, len)).string();
    lua_pushlstring(L, expanded.data(), expanded.size());
    return 1;
  }

  int luau_formatTime(lua_State* L) {
    size_t patternLen = 0;
    const char* pattern = luaL_checklstring(L, 1, &patternLen);

    std::int64_t unixSeconds = 0;
    if (lua_isnoneornil(L, 2)) {
      unixSeconds = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    } else {
      const double raw = luaL_checknumber(L, 2);
      if (!std::isfinite(raw)) {
        luaL_argerror(L, 2, "expected finite unix timestamp");
      }
      unixSeconds = static_cast<std::int64_t>(raw);
    }

    std::string_view timezone;
    if (!lua_isnoneornil(L, 3)) {
      size_t timezoneLen = 0;
      const char* timezonePtr = luaL_checklstring(L, 3, &timezoneLen);
      timezone = std::string_view(timezonePtr, timezoneLen);
    }

    const std::string result = timezone.empty()
        ? formatLocalUnixTime(unixSeconds, std::string_view(pattern, patternLen))
        : formatTimezoneUnixTime(unixSeconds, std::string_view(pattern, patternLen), timezone);
    lua_pushlstring(L, result.data(), result.size());
    return 1;
  }

  int luau_timeFormat(lua_State* L) {
    auto* host = hostForState(L);
    std::string format = host != nullptr ? host->api().timeFormat() : std::string{};
    if (format.empty()) {
      format = "{:%H:%M}";
    }
    lua_pushlstring(L, format.data(), format.size());
    return 1;
  }

  int luau_dateFormat(lua_State* L) {
    auto* host = hostForState(L);
    std::string format = host != nullptr ? host->api().dateFormat() : std::string{};
    if (format.empty()) {
      format = "%A, %x";
    }
    lua_pushlstring(L, format.data(), format.size());
    return 1;
  }

  int luau_isValidTimezone(lua_State* L) {
    size_t len = 0;
    const char* name = luaL_checklstring(L, 1, &len);
    lua_pushboolean(L, isValidTimezone(std::string_view(name, len)) ? 1 : 0);
    return 1;
  }

  int luau_setUpdateInterval(lua_State* L) {
    const int ms = static_cast<int>(luaL_checknumber(L, 1));
    if (auto* host = hostForState(L)) {
      host->scriptSetUpdateInterval(ms);
    }
    return 0;
  }

  // Filesystem path resolution: ~ -> $HOME, absolute paths verbatim, otherwise relative
  // to the plugin's own directory. No sandbox: the trust model allows any path.
  std::filesystem::path resolveHostPath(LuauHost* host, std::string_view path) {
    if (path.empty()) {
      return {};
    }
    if (path[0] == '~') {
      return FileUtils::expandUserPath(std::string(path));
    }
    if (path[0] == '/') {
      return std::filesystem::path(path);
    }
    return host->pluginDir() / path;
  }

  int luau_openPath(lua_State* L) {
    std::size_t len = 0;
    const char* path = luaL_checklstring(L, 1, &len);
    if (len == 0) {
      luaL_error(L, "noctalia.openPath: path must not be empty");
    }
    if (auto* host = hostForState(L)) {
      host->scriptOpenPath(resolveHostPath(host, std::string_view(path, len)).string());
    }
    return 0;
  }

  int luau_revealPath(lua_State* L) {
    std::size_t len = 0;
    const char* path = luaL_checklstring(L, 1, &len);
    if (len == 0) {
      luaL_error(L, "noctalia.revealPath: path must not be empty");
    }
    if (auto* host = hostForState(L)) {
      host->scriptRevealPath(resolveHostPath(host, std::string_view(path, len)).string());
    }
    return 0;
  }

  // Names the binding the CPU deadline was crossed inside, for the overrun message only.
  // Arms only when the deadline is still ahead on entry, so a binding that merely runs
  // after an already-blown budget is not blamed. Wrap bindings that can block.
  class BudgetCrossingScope {
  public:
    BudgetCrossingScope(LuauHost* host, std::string_view binding, std::string_view detail)
        : m_host(host), m_binding(binding), m_detail(detail),
          m_armed(host != nullptr && !host->budgetDeadlineCrossed()) {}

    ~BudgetCrossingScope() {
      if (m_armed && m_host->budgetDeadlineCrossed()) {
        m_host->recordBudgetCrossing(m_binding, m_detail);
      }
    }

    BudgetCrossingScope(const BudgetCrossingScope&) = delete;
    BudgetCrossingScope& operator=(const BudgetCrossingScope&) = delete;
    BudgetCrossingScope(BudgetCrossingScope&&) = delete;
    BudgetCrossingScope& operator=(BudgetCrossingScope&&) = delete;

  private:
    LuauHost* m_host;
    std::string_view m_binding;
    std::string_view m_detail;
    bool m_armed;
  };

  int luau_sound_load(lua_State* L) {
    size_t nameLen = 0;
    const char* name = luaL_checklstring(L, 1, &nameLen);
    if (nameLen == 0) {
      luaL_argerror(L, 1, "expected a non-empty sound name");
      return 0;
    }

    size_t pathLen = 0;
    const char* path = luaL_checklstring(L, 2, &pathLen);
    if (pathLen == 0) {
      luaL_argerror(L, 2, "expected a non-empty path");
      return 0;
    }
    luaL_checktype(L, 3, LUA_TFUNCTION);

    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushboolean(L, 0);
      return 1;
    }

    const std::string resolvedPath = resolveHostPath(host, std::string_view(path, pathLen)).string();
    const int callbackRef = lua_ref(L, 3);
    const bool accepted = host->scriptLoadSound(std::string(name, nameLen), resolvedPath, callbackRef);
    if (!accepted) {
      lua_unref(L, callbackRef);
    }
    lua_pushboolean(L, accepted ? 1 : 0);
    return 1;
  }

  int luau_sound_play(lua_State* L) {
    size_t nameLen = 0;
    const char* name = luaL_checklstring(L, 1, &nameLen);
    if (nameLen == 0) {
      luaL_argerror(L, 1, "expected a non-empty sound name");
      return 0;
    }
    if (auto* host = hostForState(L)) {
      host->scriptPlaySound(std::string(name, nameLen));
    }
    return 0;
  }

  // noctalia.osd.show(icon: string, value: string?, opts: { progress: number?, inactive: boolean? }?)
  int luau_osd_show(lua_State* L) {
    size_t iconLen = 0;
    const char* icon = luaL_checklstring(L, 1, &iconLen);
    if (iconLen == 0) {
      luaL_argerror(L, 1, "expected a non-empty glyph name");
    }
    size_t valueLen = 0;
    const char* value = luaL_optlstring(L, 2, "", &valueLen);

    std::optional<double> progress;
    bool inactive = false;
    if (!lua_isnoneornil(L, 3)) {
      luaL_checktype(L, 3, LUA_TTABLE);

      lua_getfield(L, 3, "progress");
      if (!lua_isnil(L, -1)) {
        if (lua_type(L, -1) != LUA_TNUMBER) {
          luaL_error(L, "osd.show: progress must be a number");
        }
        progress = lua_tonumber(L, -1);
        // std::clamp passes NaN through, so reject it here where the plugin author sees the error.
        if (std::isnan(*progress)) {
          luaL_error(L, "osd.show: progress must not be NaN");
        }
      }
      lua_pop(L, 1);

      lua_getfield(L, 3, "inactive");
      if (!lua_isnil(L, -1)) {
        if (lua_type(L, -1) != LUA_TBOOLEAN) {
          luaL_error(L, "osd.show: inactive must be a boolean");
        }
        inactive = lua_toboolean(L, -1) != 0;
      }
      lua_pop(L, 1);
    }

    if (auto* host = hostForState(L)) {
      host->scriptShowOsd(std::string(icon, iconLen), std::string(value, valueLen), progress, inactive);
    }
    return 0;
  }

  int luau_readFile(lua_State* L) {
    size_t len = 0;
    const char* path = luaL_checklstring(L, 1, &len);
    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushnil(L);
      lua_pushstring(L, "no host");
      return 2;
    }
    const BudgetCrossingScope budgetScope(host, "readFile", std::string_view(path, len));
    std::ifstream file(resolveHostPath(host, std::string_view(path, len)), std::ios::binary);
    if (!file) {
      lua_pushnil(L);
      lua_pushstring(L, "cannot open file");
      return 2;
    }
    std::ostringstream ss;
    ss << file.rdbuf();
    const std::string contents = ss.str();
    lua_pushlstring(L, contents.data(), contents.size());
    return 1;
  }

  int luau_readFileAsync(lua_State* L) {
    size_t len = 0;
    const char* path = luaL_checklstring(L, 1, &len);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushboolean(L, 0);
      return 1;
    }

    const int callbackRef = lua_ref(L, 2);
    const bool accepted = host->startAsyncFileRead(resolveHostPath(host, std::string_view(path, len)), callbackRef);
    if (!accepted) {
      lua_unref(L, callbackRef);
    }
    lua_pushboolean(L, accepted ? 1 : 0);
    return 1;
  }

  int luau_loadFont(lua_State* L) {
    size_t len = 0;
    const char* path = luaL_checklstring(L, 1, &len);
    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushnil(L);
      lua_pushstring(L, "no host");
      return 2;
    }
    const BudgetCrossingScope budgetScope(host, "loadFont", std::string_view(path, len));
    const std::string family = text::registerFontFile(resolveHostPath(host, std::string_view(path, len)));
    if (family.empty()) {
      lua_pushnil(L);
      lua_pushstring(L, "failed to load font");
      return 2;
    }
    lua_pushlstring(L, family.data(), family.size());
    return 1;
  }

  int luau_writeFile(lua_State* L) {
    size_t pathLen = 0;
    const char* path = luaL_checklstring(L, 1, &pathLen);
    size_t dataLen = 0;
    const char* data = luaL_checklstring(L, 2, &dataLen);
    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushboolean(L, 0);
      lua_pushstring(L, "no host");
      return 2;
    }
    const BudgetCrossingScope budgetScope(host, "writeFile", std::string_view(path, pathLen));
    // New files are owner-only from creation; replacing a file keeps its existing mode.
    const std::filesystem::path target = resolveHostPath(host, std::string_view(path, pathLen));
    const int fd = ::open(target.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
      lua_pushboolean(L, 0);
      lua_pushstring(L, "cannot open file for writing");
      return 2;
    }
    bool ok = true;
    size_t written = 0;
    while (written < dataLen) {
      const ssize_t n = ::write(fd, data + written, dataLen - written);
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        ok = false;
        break;
      }
      written += static_cast<size_t>(n);
    }
    if (::close(fd) != 0) {
      ok = false;
    }
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
  }

  int luau_mkdirAll(lua_State* L) {
    size_t len = 0;
    const char* path = luaL_checklstring(L, 1, &len);
    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushboolean(L, 0);
      lua_pushstring(L, "no host");
      return 2;
    }
    const BudgetCrossingScope budgetScope(host, "mkdirAll", std::string_view(path, len));
    const std::filesystem::path dir = resolveHostPath(host, std::string_view(path, len));
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
      lua_pushboolean(L, 0);
      lua_pushstring(L, ec.message().c_str());
      return 2;
    }
    if (!std::filesystem::is_directory(dir, ec)) {
      lua_pushboolean(L, 0);
      lua_pushstring(L, "path exists and is not a directory");
      return 2;
    }
    lua_pushboolean(L, 1);
    return 1;
  }

  int luau_removeFile(lua_State* L) {
    size_t len = 0;
    const char* path = luaL_checklstring(L, 1, &len);
    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushboolean(L, 0);
      lua_pushstring(L, "no host");
      return 2;
    }
    const BudgetCrossingScope budgetScope(host, "removeFile", std::string_view(path, len));
    const std::filesystem::path file = resolveHostPath(host, std::string_view(path, len));
    std::error_code ec;
    if (std::filesystem::is_directory(file, ec)) {
      lua_pushboolean(L, 0);
      lua_pushstring(L, "is a directory");
      return 2;
    }
    if (!std::filesystem::remove(file, ec)) {
      lua_pushboolean(L, 0);
      lua_pushstring(L, ec ? ec.message().c_str() : "no such file");
      return 2;
    }
    lua_pushboolean(L, 1);
    return 1;
  }

  int luau_renameFile(lua_State* L) {
    size_t fromLen = 0;
    const char* from = luaL_checklstring(L, 1, &fromLen);
    size_t toLen = 0;
    const char* to = luaL_checklstring(L, 2, &toLen);
    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushboolean(L, 0);
      lua_pushstring(L, "no host");
      return 2;
    }
    const BudgetCrossingScope budgetScope(host, "renameFile", std::string_view(from, fromLen));
    std::error_code ec;
    std::filesystem::rename(
        resolveHostPath(host, std::string_view(from, fromLen)), resolveHostPath(host, std::string_view(to, toLen)), ec
    );
    if (ec) {
      lua_pushboolean(L, 0);
      lua_pushstring(L, ec.message().c_str());
      return 2;
    }
    lua_pushboolean(L, 1);
    return 1;
  }

  int luau_fileInfo(lua_State* L) {
    size_t len = 0;
    const char* path = luaL_checklstring(L, 1, &len);
    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushnil(L);
      lua_pushstring(L, "no host");
      return 2;
    }
    const BudgetCrossingScope budgetScope(host, "fileInfo", std::string_view(path, len));
    const std::filesystem::path target = resolveHostPath(host, std::string_view(path, len));
    std::error_code ec;
    const auto status = std::filesystem::status(target, ec);
    if (ec || !std::filesystem::exists(status)) {
      lua_pushnil(L);
      lua_pushstring(L, "no such path");
      return 2;
    }
    const bool isDir = std::filesystem::is_directory(status);
    double size = 0.0;
    if (!isDir) {
      if (const auto bytes = std::filesystem::file_size(target, ec); !ec) {
        size = static_cast<double>(bytes);
      }
    }
    double mtime = 0.0;
    if (const auto writeTime = std::filesystem::last_write_time(target, ec); !ec) {
      const auto sysTime = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
          writeTime - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now()
      );
      mtime = std::chrono::duration<double>(sysTime.time_since_epoch()).count();
    }
    lua_createtable(L, 0, 3);
    lua_pushnumber(L, size);
    lua_setfield(L, -2, "size");
    lua_pushnumber(L, mtime);
    lua_setfield(L, -2, "mtime");
    lua_pushboolean(L, isDir ? 1 : 0);
    lua_setfield(L, -2, "isDir");
    return 1;
  }

  int luau_fileExists(lua_State* L) {
    size_t len = 0;
    const char* path = luaL_checklstring(L, 1, &len);
    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushboolean(L, 0);
      return 1;
    }
    const BudgetCrossingScope budgetScope(host, "fileExists", std::string_view(path, len));
    std::error_code ec;
    lua_pushboolean(L, std::filesystem::exists(resolveHostPath(host, std::string_view(path, len)), ec) ? 1 : 0);
    return 1;
  }

  int luau_listDir(lua_State* L) {
    size_t len = 0;
    const char* path = luaL_checklstring(L, 1, &len);
    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushnil(L);
      lua_pushstring(L, "no host");
      return 2;
    }
    const BudgetCrossingScope budgetScope(host, "listDir", std::string_view(path, len));
    const std::filesystem::path dir = resolveHostPath(host, std::string_view(path, len));
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) {
      lua_pushnil(L);
      lua_pushstring(L, "not a directory");
      return 2;
    }
    lua_createtable(L, 0, 0);
    int index = 1;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
      if (ec) {
        break;
      }
      const std::string name = entry.path().filename().string();
      lua_pushlstring(L, name.data(), name.size());
      lua_rawseti(L, -2, index++);
    }
    return 1;
  }

  int luau_pluginDir(lua_State* L) {
    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushnil(L);
      return 1;
    }
    const std::string dir = host->pluginDir().string();
    lua_pushlstring(L, dir.data(), dir.size());
    return 1;
  }

  int luau_pluginDataDir(lua_State* L) {
    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushnil(L);
      lua_pushstring(L, "no host");
      return 2;
    }
    const std::string dir = scripting::plugin_paths::pluginDataDir(host->pluginId());
    if (dir.empty()) {
      lua_pushnil(L);
      lua_pushstring(L, "no state directory");
      return 2;
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (!ec) {
      // Plugin data often holds private state; keep it owner-only.
      std::filesystem::permissions(dir, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace, ec);
    }
    if (ec) {
      lua_pushnil(L);
      lua_pushstring(L, ec.message().c_str());
      return 2;
    }
    lua_pushlstring(L, dir.data(), dir.size());
    return 1;
  }

  std::string numberToString(double n) {
    if (std::isfinite(n) && n == std::floor(n)) {
      return std::to_string(static_cast<long long>(n));
    }
    return std::to_string(n);
  }

  // Read an optional `{ name = value }` substitutions table at stack index `idx`.
  std::unordered_map<std::string, std::string> readSubstTable(lua_State* L, int idx) {
    std::unordered_map<std::string, std::string> subst;
    if (lua_gettop(L) < idx || !lua_istable(L, idx)) {
      return subst;
    }
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
      if (lua_type(L, -2) == LUA_TSTRING) {
        std::string value;
        if (lua_type(L, -1) == LUA_TSTRING) {
          size_t vlen = 0;
          const char* vs = lua_tolstring(L, -1, &vlen);
          value.assign(vs, vlen);
        } else if (lua_type(L, -1) == LUA_TNUMBER) {
          value = numberToString(lua_tonumber(L, -1));
        } else if (lua_type(L, -1) == LUA_TBOOLEAN) {
          value = lua_toboolean(L, -1) != 0 ? "true" : "false";
        }
        subst.emplace(lua_tostring(L, -2), std::move(value));
      }
      lua_pop(L, 1);
    }
    return subst;
  }

  int luau_tr(lua_State* L) {
    size_t keyLen = 0;
    const char* key = luaL_checklstring(L, 1, &keyLen);
    auto* host = hostForState(L);
    const auto subst = readSubstTable(L, 2);
    const std::string result =
        host != nullptr ? host->translate(std::string_view(key, keyLen), subst) : std::string(key, keyLen);
    lua_pushlstring(L, result.data(), result.size());
    return 1;
  }

  int luau_trp(lua_State* L) {
    size_t keyLen = 0;
    const char* key = luaL_checklstring(L, 1, &keyLen);
    const double count = luaL_checknumber(L, 2);
    auto* host = hostForState(L);
    auto subst = readSubstTable(L, 3);
    subst.insert_or_assign("count", numberToString(count));

    const std::string base(key, keyLen);
    if (host == nullptr) {
      lua_pushlstring(L, base.data(), base.size());
      return 1;
    }
    // Plural selection: prefer `<key>.one` / `<key>.other`, else the bare key.
    const std::string variant = base + (count == 1.0 ? ".one" : ".other");
    const std::string useKey = host->hasTranslation(variant) ? variant : base;
    const std::string result = host->translate(useKey, subst);
    lua_pushlstring(L, result.data(), result.size());
    return 1;
  }

  std::string reqStringField(lua_State* L, int tableIdx, const char* key, std::string fallback = {}) {
    lua_getfield(L, tableIdx, key);
    std::string out = lua_isstring(L, -1) ? std::string(lua_tostring(L, -1)) : std::move(fallback);
    lua_pop(L, 1);
    return out;
  }

  bool reqBoolField(lua_State* L, int tableIdx, const char* key, bool fallback) {
    lua_getfield(L, tableIdx, key);
    const bool out = lua_isnil(L, -1) ? fallback : (lua_toboolean(L, -1) != 0);
    lua_pop(L, 1);
    return out;
  }

  HttpRequest httpRequestFromTable(lua_State* L, int tableIdx) {
    HttpRequest request;
    request.url = reqStringField(L, tableIdx, "url");
    request.method = reqStringField(L, tableIdx, "method", "GET");
    request.body = reqStringField(L, tableIdx, "body");
    request.basicUsername = reqStringField(L, tableIdx, "basic_username");
    request.basicPassword = reqStringField(L, tableIdx, "basic_password");
    request.followRedirects = reqBoolField(L, tableIdx, "follow_redirects", false);
    request.allowInsecureTls = reqBoolField(L, tableIdx, "allow_insecure_tls", false);
    lua_getfield(L, tableIdx, "headers");
    if (lua_istable(L, -1)) {
      const int headersIdx = lua_gettop(L);
      const int count = lua_objlen(L, headersIdx);
      for (int i = 1; i <= count; ++i) {
        lua_rawgeti(L, headersIdx, i);
        if (lua_isstring(L, -1)) {
          request.headers.emplace_back(lua_tostring(L, -1));
        }
        lua_pop(L, 1);
      }
    }
    lua_pop(L, 1);
    return request;
  }

  int luau_http(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushboolean(L, 0);
      return 1;
    }

    HttpRequest request = httpRequestFromTable(L, 1);
    if (request.url.empty()) {
      lua_pushboolean(L, 0);
      return 1;
    }

    const int callbackRef = lua_ref(L, 2);
    const bool ok = host->startAsyncHttp(std::move(request), callbackRef);
    if (!ok) {
      lua_unref(L, callbackRef);
    }
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
  }

  int luau_httpStreamStop(lua_State* L) {
    if (auto* host = hostForState(L)) {
      host->stopHttpStream(lua_tointeger(L, lua_upvalueindex(1)));
    }
    return 0;
  }

  int luau_httpStream(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    luaL_checktype(L, 3, LUA_TFUNCTION);
    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushnil(L);
      return 1;
    }

    HttpRequest request = httpRequestFromTable(L, 1);
    if (request.url.empty()) {
      lua_pushnil(L);
      return 1;
    }

    const int lineRef = lua_ref(L, 2);
    const int closeRef = lua_ref(L, 3);
    const int streamKey = host->startHttpStream(std::move(request), lineRef, closeRef);
    if (streamKey == 0) {
      lua_unref(L, lineRef);
      lua_unref(L, closeRef);
      lua_pushnil(L);
      return 1;
    }

    lua_createtable(L, 0, 1);
    lua_pushinteger(L, streamKey);
    lua_pushcclosure(L, luau_httpStreamStop, "httpStreamStop", 1);
    lua_setfield(L, -2, "stop");
    return 1;
  }

  int luau_download(lua_State* L) {
    size_t urlLen = 0;
    const char* url = luaL_checklstring(L, 1, &urlLen);
    size_t destLen = 0;
    const char* dest = luaL_checklstring(L, 2, &destLen);
    luaL_checktype(L, 3, LUA_TFUNCTION);
    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushboolean(L, 0);
      return 1;
    }

    const std::string destPath = resolveHostPath(host, std::string_view(dest, destLen)).string();
    const int callbackRef = lua_ref(L, 3);
    const bool ok = host->startAsyncDownload(std::string(url, urlLen), destPath, callbackRef);
    if (!ok) {
      lua_unref(L, callbackRef);
    }
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
  }

  int luau_openColorPicker(lua_State* L) {
    size_t colorLen = 0;
    const char* colorText = luaL_checklstring(L, 1, &colorLen);
    luaL_checktype(L, 2, LUA_TFUNCTION);

    const std::string_view colorValue(colorText, colorLen);
    if (colorValue.size() != 7 || colorValue.front() != '#') {
      luaL_argerror(L, 1, "expected a color in #RRGGBB format");
      return 0;
    }

    Color initialColor;
    try {
      initialColor = hex(colorValue);
    } catch (const std::invalid_argument&) {
      luaL_argerror(L, 1, "expected a color in #RRGGBB format");
      return 0;
    }

    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushboolean(L, 0);
      return 1;
    }

    const int callbackRef = lua_ref(L, 2);
    const bool ok = host->startColorPicker(initialColor, callbackRef);
    if (!ok) {
      lua_unref(L, callbackRef);
    }
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
  }

  // ── Lua <-> JSON (for the shared state store; values cross runtimes as JSON) ──

  nlohmann::json luaToJson(lua_State* L, int idx, int depth = 0) {
    if (depth > 32) {
      return nullptr;
    }
    const int abs = idx > 0 ? idx : lua_gettop(L) + idx + 1;
    switch (lua_type(L, abs)) {
    case LUA_TBOOLEAN:
      return lua_toboolean(L, abs) != 0;
    case LUA_TNUMBER: {
      const double n = lua_tonumber(L, abs);
      if (std::isfinite(n) && n == std::floor(n) && std::abs(n) < 9.007199254740992e15) {
        return static_cast<std::int64_t>(n);
      }
      return n;
    }
    case LUA_TSTRING: {
      size_t len = 0;
      const char* s = lua_tolstring(L, abs, &len);
      return std::string(s, len);
    }
    case LUA_TTABLE: {
      const int len = lua_objlen(L, abs);
      if (len > 0) {
        nlohmann::json array = nlohmann::json::array();
        for (int i = 1; i <= len; ++i) {
          lua_rawgeti(L, abs, i);
          array.push_back(luaToJson(L, -1, depth + 1));
          lua_pop(L, 1);
        }
        return array;
      }
      nlohmann::json object = nlohmann::json::object();
      lua_pushnil(L);
      while (lua_next(L, abs) != 0) {
        if (lua_type(L, -2) == LUA_TSTRING) {
          object[lua_tostring(L, -2)] = luaToJson(L, -1, depth + 1);
        }
        lua_pop(L, 1);
      }
      return object;
    }
    default:
      return nullptr;
    }
  }

  void jsonToLua(lua_State* L, const nlohmann::json& json) {
    switch (json.type()) {
    case nlohmann::json::value_t::boolean:
      lua_pushboolean(L, json.get<bool>() ? 1 : 0);
      break;
    case nlohmann::json::value_t::number_integer:
    case nlohmann::json::value_t::number_unsigned:
      lua_pushnumber(L, static_cast<double>(json.get<std::int64_t>()));
      break;
    case nlohmann::json::value_t::number_float:
      lua_pushnumber(L, json.get<double>());
      break;
    case nlohmann::json::value_t::string: {
      const std::string s = json.get<std::string>();
      lua_pushlstring(L, s.data(), s.size());
      break;
    }
    case nlohmann::json::value_t::array: {
      lua_createtable(L, static_cast<int>(json.size()), 0);
      int i = 1;
      for (const auto& item : json) {
        jsonToLua(L, item);
        lua_rawseti(L, -2, i++);
      }
      break;
    }
    case nlohmann::json::value_t::object: {
      lua_createtable(L, 0, static_cast<int>(json.size()));
      for (const auto& [key, value] : json.items()) {
        jsonToLua(L, value);
        lua_setfield(L, -2, key.c_str());
      }
      break;
    }
    default:
      lua_pushnil(L);
      break;
    }
  }

  int luau_state_set(lua_State* L) {
    size_t keyLen = 0;
    const char* key = luaL_checklstring(L, 1, &keyLen);
    auto* host = hostForState(L);
    if (host == nullptr) {
      return 0;
    }
    const nlohmann::json value = lua_gettop(L) >= 2 ? luaToJson(L, 2) : nlohmann::json(nullptr);
    host->stateSet(std::string(key, keyLen), value.dump());
    return 0;
  }

  int luau_state_get(lua_State* L) {
    size_t keyLen = 0;
    const char* key = luaL_checklstring(L, 1, &keyLen);
    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushnil(L);
      return 1;
    }
    const auto json = host->stateGet(std::string(key, keyLen));
    if (!json.has_value()) {
      lua_pushnil(L);
      return 1;
    }
    try {
      jsonToLua(L, nlohmann::json::parse(*json));
    } catch (const nlohmann::json::exception&) {
      lua_pushnil(L);
    }
    return 1;
  }

  int luau_state_watch(lua_State* L) {
    size_t keyLen = 0;
    const char* key = luaL_checklstring(L, 1, &keyLen);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    auto* host = hostForState(L);
    if (host == nullptr) {
      return 0;
    }
    const int callbackRef = lua_ref(L, 2);
    host->stateWatch(std::string(key, keyLen), callbackRef);
    return 0;
  }

  const luaL_Reg kNoctaliaStateLib[] = {
      {"set", luau_state_set},
      {"get", luau_state_get},
      {"watch", luau_state_watch},
      {nullptr, nullptr},
  };

  // noctalia.idle.watch(seconds, callback, { ignoreInhibitors = bool }?) -> id
  int luau_idle_watch(lua_State* L) {
    const double seconds = luaL_checknumber(L, 1);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    if (!std::isfinite(seconds) || seconds <= 0.0 || seconds > kMaxIdleWatchSeconds) {
      luaL_error(L, "noctalia.idle.watch: seconds must be a positive number");
    }
    bool ignoreInhibitors = false;
    if (!lua_isnoneornil(L, 3)) {
      luaL_checktype(L, 3, LUA_TTABLE);
      lua_getfield(L, 3, "ignoreInhibitors");
      if (!lua_isnil(L, -1)) {
        luaL_checktype(L, -1, LUA_TBOOLEAN);
        ignoreInhibitors = lua_toboolean(L, -1) != 0;
      }
      lua_pop(L, 1);
    }
    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushnil(L);
      return 1;
    }
    const int callbackRef = lua_ref(L, 2);
    const auto timeoutMs = static_cast<std::uint32_t>(std::ceil(seconds * 1000.0));
    if (!host->scriptIdleWatch(timeoutMs, ignoreInhibitors, callbackRef)) {
      lua_unref(L, callbackRef);
      luaL_error(L, "noctalia.idle.watch: at most %d watches per entry", static_cast<int>(kMaxIdleWatchesPerHost));
    }
    lua_pushinteger(L, callbackRef);
    return 1;
  }

  // noctalia.idle.unwatch(id) -> bool (false when the id is not an active watch)
  int luau_idle_unwatch(lua_State* L) {
    const int watchId = luaL_checkinteger(L, 1);
    auto* host = hostForState(L);
    lua_pushboolean(L, host != nullptr && host->scriptIdleUnwatch(watchId) ? 1 : 0);
    return 1;
  }

  const luaL_Reg kNoctaliaIdleLib[] = {
      {"watch", luau_idle_watch},
      {"unwatch", luau_idle_unwatch},
      {nullptr, nullptr},
  };

  // noctalia.nightlight.state() -> table
  int luau_nightlight_state(lua_State* L) {
    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_newtable(L);
      return 1;
    }
    pushNightLightState(L, host->api().nightLightState());
    return 1;
  }

  // noctalia.nightlight.setEnabled(enabled)
  int luau_nightlight_setEnabled(lua_State* L) {
    luaL_checktype(L, 1, LUA_TBOOLEAN);
    if (auto* host = hostForState(L)) {
      host->scriptNightLightCommand(scripting::ScriptNightLightCommand::SetEnabled, lua_toboolean(L, 1) != 0);
    }
    return 0;
  }

  int luau_nightlight_toggle(lua_State* L) {
    if (auto* host = hostForState(L)) {
      host->scriptNightLightCommand(scripting::ScriptNightLightCommand::Toggle, false);
    }
    return 0;
  }

  // noctalia.nightlight.setForce(force)
  int luau_nightlight_setForce(lua_State* L) {
    luaL_checktype(L, 1, LUA_TBOOLEAN);
    if (auto* host = hostForState(L)) {
      host->scriptNightLightCommand(scripting::ScriptNightLightCommand::SetForce, lua_toboolean(L, 1) != 0);
    }
    return 0;
  }

  int luau_nightlight_toggleForce(lua_State* L) {
    if (auto* host = hostForState(L)) {
      host->scriptNightLightCommand(scripting::ScriptNightLightCommand::ToggleForce, false);
    }
    return 0;
  }

  // noctalia.nightlight.setTemperature(kelvin | nil)
  int luau_nightlight_setTemperature(lua_State* L) {
    std::optional<int> kelvin;
    if (!lua_isnoneornil(L, 1)) {
      const double value =
          lua_type(L, 1) == LUA_TNUMBER ? lua_tonumber(L, 1) : std::numeric_limits<double>::quiet_NaN();
      if (!std::isfinite(value)
          || std::trunc(value) != value
          || value < static_cast<double>(NightLightConfig::kTemperatureMin)
          || value > static_cast<double>(NightLightConfig::kTemperatureMax)) {
        luaL_error(
            L, "noctalia.nightlight.setTemperature: kelvin must be an integer between %d and %d, or nil",
            static_cast<int>(NightLightConfig::kTemperatureMin), static_cast<int>(NightLightConfig::kTemperatureMax)
        );
      }
      kelvin = static_cast<int>(value);
    }
    if (auto* host = hostForState(L)) {
      host->scriptNightLightTemperature(kelvin);
    }
    return 0;
  }

  // noctalia.nightlight.watch(callback) -> id
  int luau_nightlight_watch(lua_State* L) {
    luaL_checktype(L, 1, LUA_TFUNCTION);
    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushnil(L);
      return 1;
    }
    const int callbackRef = lua_ref(L, 1);
    if (!host->scriptNightLightWatch(callbackRef)) {
      lua_unref(L, callbackRef);
      luaL_error(
          L, "noctalia.nightlight.watch: at most %d watches per entry", static_cast<int>(kMaxNightLightWatchesPerHost)
      );
    }
    lua_pushinteger(L, callbackRef);
    return 1;
  }

  // noctalia.nightlight.unwatch(id) -> bool (false when the id is not an active watch)
  int luau_nightlight_unwatch(lua_State* L) {
    const int watchId = luaL_checkinteger(L, 1);
    auto* host = hostForState(L);
    lua_pushboolean(L, host != nullptr && host->scriptNightLightUnwatch(watchId) ? 1 : 0);
    return 1;
  }

  const luaL_Reg kNoctaliaNightLightLib[] = {
      {"state", luau_nightlight_state},
      {"setEnabled", luau_nightlight_setEnabled},
      {"toggle", luau_nightlight_toggle},
      {"setForce", luau_nightlight_setForce},
      {"toggleForce", luau_nightlight_toggleForce},
      {"setTemperature", luau_nightlight_setTemperature},
      {"watch", luau_nightlight_watch},
      {"unwatch", luau_nightlight_unwatch},
      {nullptr, nullptr},
  };

  // noctalia.umbriel.action(request, callback?) -> bool. `request` is the typed action request from Umbriel's IPC
  // reference without `cmd`, for example { action = "workspace-set-layout", layout = "dwindle" }.
  int luau_umbriel_action(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    if (!lua_isnoneornil(L, 2)) {
      luaL_checktype(L, 2, LUA_TFUNCTION);
    }

    nlohmann::json request = luaToJson(L, 1);
    if (!request.is_object()) {
      luaL_argerror(L, 1, "expected an action request table");
    }
    const auto action = request.find("action");
    if (action == request.end() || !action->is_string() || action->get_ref<const std::string&>().empty()) {
      luaL_argerror(L, 1, "expected a non-empty `action` string");
    }
    if (request.contains("cmd")) {
      luaL_argerror(L, 1, "`cmd` is set by the host");
    }
    request["cmd"] = "action";

    auto* host = hostForState(L);
    std::string socketPath = compositors::umbriel::findSocketPath();
    if (host == nullptr || socketPath.empty()) {
      lua_pushboolean(L, 0);
      return 1;
    }

    std::string payload = request.dump();
    payload.push_back('\n');
    const int callbackRef = lua_isfunction(L, 2) ? lua_ref(L, 2) : LUA_NOREF;
    const bool ok = host->startUmbrielAction(std::move(socketPath), std::move(payload), callbackRef);
    if (!ok && callbackRef != LUA_NOREF) {
      lua_unref(L, callbackRef);
    }
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
  }

  const luaL_Reg kNoctaliaUmbrielLib[] = {
      {"action", luau_umbriel_action},
      {nullptr, nullptr},
  };

  // noctalia.compositor.name() -> string: the detected session compositor ("umbriel", "niri", "hyprland", ...).
  int luau_compositor_name(lua_State* L) {
    const std::string_view name = compositors::id(compositors::detect());
    lua_pushlstring(L, name.data(), name.size());
    return 1;
  }

  // Umbriel streams only the families it is asked for, so options.events must be a non-empty array of names.
  std::vector<std::string> compositorSubscribeEventsFromLua(lua_State* L) {
    if (lua_isnoneornil(L, 1)) {
      luaL_argerror(L, 1, "options.events is required on Umbriel");
    }
    lua_getfield(L, 1, "events");
    if (!lua_istable(L, -1) || lua_objlen(L, -1) == 0) {
      luaL_argerror(L, 1, "options.events must be a non-empty array of event names");
    }
    const int eventsIdx = lua_gettop(L);
    const int count = lua_objlen(L, eventsIdx);
    std::vector<std::string> events;
    events.reserve(static_cast<std::size_t>(count));
    for (int i = 1; i <= count; ++i) {
      lua_rawgeti(L, eventsIdx, i);
      if (lua_type(L, -1) != LUA_TSTRING) {
        luaL_error(L, "noctalia.compositor.subscribe: options.events[%d] must be a string", i);
      }
      size_t len = 0;
      const char* value = lua_tolstring(L, -1, &len);
      events.emplace_back(value, len);
      lua_pop(L, 1);
    }
    lua_pop(L, 1);
    return events;
  }

  // noctalia.compositor.subscribe(options?, callback) -> id or nil. `callback(event, data)` receives every message on
  // a compositor event-stream connection the shell opens for this subscription, ("error", message) when Umbriel
  // rejects it, and ("reset", nil) whenever the connection drops before it reconnects. nil on compositors without an
  // event stream.
  int luau_compositor_subscribe(lua_State* L) {
    if (!lua_isnoneornil(L, 1)) {
      luaL_checktype(L, 1, LUA_TTABLE);
    }
    luaL_checktype(L, 2, LUA_TFUNCTION);
    const compositors::CompositorKind kind = compositors::detect();
    if (!compositors::supportsEventSubscriptions(kind)) {
      lua_pushnil(L);
      return 1;
    }
    std::vector<std::string> events;
    if (kind == compositors::CompositorKind::Umbriel) {
      events = compositorSubscribeEventsFromLua(L);
    }
    auto* host = hostForState(L);
    if (host == nullptr) {
      lua_pushnil(L);
      return 1;
    }
    const int callbackRef = lua_ref(L, 2);
    if (!host->scriptCompositorSubscribe(std::move(events), callbackRef)) {
      lua_unref(L, callbackRef);
      luaL_error(
          L, "noctalia.compositor.subscribe: at most %d subscriptions per entry",
          static_cast<int>(kMaxCompositorSubscriptionsPerHost)
      );
    }
    lua_pushinteger(L, callbackRef);
    return 1;
  }

  // noctalia.compositor.unsubscribe(id) -> bool (false when the id is not an active subscription)
  int luau_compositor_unsubscribe(lua_State* L) {
    const int subscriptionId = luaL_checkinteger(L, 1);
    auto* host = hostForState(L);
    lua_pushboolean(L, host != nullptr && host->scriptCompositorUnsubscribe(subscriptionId) ? 1 : 0);
    return 1;
  }

  const luaL_Reg kNoctaliaCompositorLib[] = {
      {"name", luau_compositor_name},
      {"subscribe", luau_compositor_subscribe},
      {"unsubscribe", luau_compositor_unsubscribe},
      {nullptr, nullptr},
  };

  // noctalia.layer.*: show, hide, and configure this plugin's [[layer]] entries.

  constexpr std::int64_t kMaxLayerExtent = 1 << 16;

  std::string checkLayerEntryId(lua_State* L, const char* fn) {
    size_t len = 0;
    const char* id = luaL_checklstring(L, 1, &len);
    const std::string_view view(id, len);
    if (view.empty() || view.contains(':') || view.contains('/')) {
      luaL_error(L, "noctalia.layer.%s: expected the entry id of one of this plugin's [[layer]] entries", fn);
    }
    return std::string(view);
  }

  std::int32_t checkLayerInteger(lua_State* L, int index, std::int64_t min, const char* what) {
    if (lua_type(L, index) != LUA_TNUMBER) {
      luaL_error(L, "noctalia.layer.configure: %s must be an integer", what);
    }
    const double value = lua_tonumber(L, index);
    if (!std::isfinite(value)
        || std::trunc(value) != value
        || value < static_cast<double>(min)
        || value > static_cast<double>(kMaxLayerExtent)) {
      luaL_error(
          L, "noctalia.layer.configure: %s must be an integer between %d and %d", what, static_cast<int>(min),
          static_cast<int>(kMaxLayerExtent)
      );
    }
    return static_cast<std::int32_t>(value);
  }

  std::string_view checkLayerString(lua_State* L, int index, const char* what) {
    if (lua_type(L, index) != LUA_TSTRING) {
      luaL_error(L, "noctalia.layer.configure: %s must be a string", what);
    }
    size_t len = 0;
    const char* value = lua_tolstring(L, index, &len);
    return {value, len};
  }

  scripting::PluginLayerConfigPatch readLayerPatch(lua_State* L, int table) {
    scripting::PluginLayerConfigPatch patch;
    lua_pushnil(L);
    while (lua_next(L, table) != 0) {
      const int value = lua_gettop(L);
      if (lua_type(L, -2) != LUA_TSTRING) {
        luaL_error(L, "noctalia.layer.configure: property names must be strings");
      }
      const std::string_view key = lua_tostring(L, -2);
      if (key == "layer") {
        const auto level = scripting::parsePluginLayerLevel(checkLayerString(L, value, "layer"));
        if (!level.has_value()) {
          luaL_error(L, R"(noctalia.layer.configure: layer must be "background", "bottom", "top", or "overlay")");
        }
        patch.layer = level;
      } else if (key == "anchors") {
        luaL_checktype(L, value, LUA_TTABLE);
        std::uint32_t anchors = 0;
        const int count = lua_objlen(L, value);
        for (int i = 1; i <= count; ++i) {
          lua_rawgeti(L, value, i);
          const auto anchor =
              lua_type(L, -1) == LUA_TSTRING ? scripting::parsePluginLayerAnchor(lua_tostring(L, -1)) : std::nullopt;
          if (!anchor.has_value() || (anchors & *anchor) != 0) {
            luaL_error(
                L,
                R"(noctalia.layer.configure: anchors must list distinct values from "top", "bottom", "left", "right")"
            );
          }
          anchors |= *anchor;
          lua_pop(L, 1);
        }
        patch.anchors = anchors;
      } else if (key == "width") {
        patch.width = static_cast<std::uint32_t>(checkLayerInteger(L, value, 0, "width"));
      } else if (key == "height") {
        patch.height = static_cast<std::uint32_t>(checkLayerInteger(L, value, 0, "height"));
      } else if (key == "margins") {
        luaL_checktype(L, value, LUA_TTABLE);
        scripting::PluginLayerMargins margins;
        const std::pair<const char*, std::int32_t*> sides[] = {
            {"top", &margins.top}, {"right", &margins.right}, {"bottom", &margins.bottom}, {"left", &margins.left}
        };
        for (const auto& [side, target] : sides) {
          lua_getfield(L, value, side);
          if (!lua_isnil(L, -1)) {
            *target = checkLayerInteger(L, lua_gettop(L), -kMaxLayerExtent, "margins");
          }
          lua_pop(L, 1);
        }
        patch.margins = margins;
      } else if (key == "exclusiveZone") {
        if (lua_type(L, value) == LUA_TSTRING && std::string_view(lua_tostring(L, value)) == "auto") {
          patch.exclusiveZone = std::optional<std::int32_t>{};
        } else {
          patch.exclusiveZone = std::optional<std::int32_t>{checkLayerInteger(L, value, -1, "exclusiveZone")};
        }
      } else if (key == "keyboard") {
        const auto keyboard = scripting::parsePluginLayerKeyboard(checkLayerString(L, value, "keyboard"));
        if (!keyboard.has_value()) {
          luaL_error(L, R"(noctalia.layer.configure: keyboard must be "none", "on_demand", or "exclusive")");
        }
        patch.keyboard = keyboard;
      } else if (key == "clickThrough") {
        luaL_checktype(L, value, LUA_TBOOLEAN);
        patch.clickThrough = lua_toboolean(L, value) != 0;
      } else if (key == "output") {
        const std::string_view output = checkLayerString(L, value, "output");
        if (output.empty()) {
          luaL_error(L, "noctalia.layer.configure: output must not be empty");
        }
        patch.output = std::string(output);
      } else {
        luaL_error(L, "noctalia.layer.configure: unknown property '%s'", std::string(key).c_str());
      }
      lua_pop(L, 1);
    }
    return patch;
  }

  int luau_layer_show(lua_State* L) {
    std::string id = checkLayerEntryId(L, "show");
    if (auto* host = hostForState(L)) {
      host->scriptLayerCommand(scripting::PluginLayerCommand::Show, id, {});
    }
    return 0;
  }

  int luau_layer_hide(lua_State* L) {
    std::string id = checkLayerEntryId(L, "hide");
    if (auto* host = hostForState(L)) {
      host->scriptLayerCommand(scripting::PluginLayerCommand::Hide, id, {});
    }
    return 0;
  }

  int luau_layer_configure(lua_State* L) {
    std::string id = checkLayerEntryId(L, "configure");
    luaL_checktype(L, 2, LUA_TTABLE);
    auto patch = readLayerPatch(L, 2);
    if (auto* host = hostForState(L)) {
      host->scriptLayerCommand(scripting::PluginLayerCommand::Configure, id, std::move(patch));
    }
    return 0;
  }

  const luaL_Reg kNoctaliaLayerLib[] = {
      {"show", luau_layer_show},
      {"hide", luau_layer_hide},
      {"configure", luau_layer_configure},
      {nullptr, nullptr},
  };

  int luau_json_decode(lua_State* L) {
    size_t len = 0;
    const char* str = luaL_checklstring(L, 1, &len);
    const BudgetCrossingScope budgetScope(hostForState(L), "json.decode", {});
    try {
      jsonToLua(L, nlohmann::json::parse(str, str + len));
      return 1;
    } catch (const nlohmann::json::exception& e) {
      lua_pushnil(L);
      lua_pushstring(L, e.what());
      return 2;
    }
  }

  int luau_json_encode(lua_State* L) {
    const nlohmann::json value = lua_gettop(L) >= 1 ? luaToJson(L, 1) : nlohmann::json(nullptr);
    const bool pretty = lua_toboolean(L, 2) != 0;
    const BudgetCrossingScope budgetScope(hostForState(L), "json.encode", {});
    try {
      const std::string out = value.dump(pretty ? 2 : -1);
      lua_pushlstring(L, out.data(), out.size());
      return 1;
    } catch (const nlohmann::json::exception& e) {
      lua_pushnil(L);
      lua_pushstring(L, e.what());
      return 2;
    }
  }

  const luaL_Reg kNoctaliaSoundLib[] = {
      {"load", luau_sound_load},
      {"play", luau_sound_play},
      {nullptr, nullptr},
  };

  const luaL_Reg kNoctaliaOsdLib[] = {
      {"show", luau_osd_show},
      {nullptr, nullptr},
  };

  const luaL_Reg kNoctaliaJsonLib[] = {
      {"decode", luau_json_decode},
      {"encode", luau_json_encode},
      {nullptr, nullptr},
  };

  int luau_string_trim(lua_State* L) {
    size_t len = 0;
    const char* str = luaL_checklstring(L, 1, &len);
    const std::string out = StringUtils::trim(std::string_view(str, len));
    lua_pushlstring(L, out.data(), out.size());
    return 1;
  }

  int luau_string_urlEncode(lua_State* L) {
    size_t len = 0;
    const char* str = luaL_checklstring(L, 1, &len);
    const std::string out = StringUtils::urlEncode(std::string_view(str, len));
    lua_pushlstring(L, out.data(), out.size());
    return 1;
  }

  int luau_string_urlDecode(lua_State* L) {
    size_t len = 0;
    const char* str = luaL_checklstring(L, 1, &len);
    const std::string out = StringUtils::urlDecode(std::string_view(str, len));
    lua_pushlstring(L, out.data(), out.size());
    return 1;
  }

  const luaL_Reg kNoctaliaStringLib[] = {
      {"trim", luau_string_trim},
      {"urlEncode", luau_string_urlEncode},
      {"urlDecode", luau_string_urlDecode},
      {nullptr, nullptr},
  };

  int luau_fuzzyScore(lua_State* L) {
    size_t patternLen = 0;
    const char* pattern = luaL_checklstring(L, 1, &patternLen);
    size_t textLen = 0;
    const char* text = luaL_checklstring(L, 2, &textLen);

    const double score = FuzzyMatch::score(std::string_view(pattern, patternLen), std::string_view(text, textLen));
    if (!FuzzyMatch::isMatch(score)) {
      lua_pushnil(L);
      return 1;
    }
    lua_pushnumber(L, score);
    return 1;
  }

  const luaL_Reg kNoctaliaBaseLib[] = {
      {"log", luau_log},
      {"runAsync", luau_runAsync},
      {"runStream", luau_runStream},
      {"runInTerminal", luau_runInTerminal},
      {"commandExists", luau_commandExists},
      {"processMatches", luau_processMatches},
      {"flatpakAppInstalled", luau_flatpakAppInstalled},
      {"portalAvailable", luau_portalAvailable},
      {"focusedOutputName", luau_focusedOutputName},
      {"outputs", luau_outputs},
      {"systemStats", luau_systemStats},
      {"setGpuMonitoring", luau_setGpuMonitoring},
      {"cpuCores", luau_cpuCores},
      {"diskMounts", luau_diskMounts},
      {"diskStats", luau_diskStats},
      {"nowMs", luau_nowMs},
      {"appIconPath", luau_appIconPath},
      {"setWallpaperEnabled", luau_setWallpaperEnabled},
      {"setWallpaper", luau_setWallpaper},
      {"wallpaperPath", luau_wallpaperPath},
      {"setWallpaperMask", luau_setWallpaperMask},
      {"togglePanel", luau_togglePanel},
      {"openSettings", luau_openSettings},
      {"isDarkMode", luau_isDarkMode},
      {"getColor", luau_getColor},
      {"wallpaperDirectory", luau_wallpaperDirectory},
      {"notify", luau_notify},
      {"notifyError", luau_notifyError},
      {"openPath", luau_openPath},
      {"revealPath", luau_revealPath},
      {"copyToClipboard", luau_copyToClipboard},
      {"clipboardText", luau_clipboardText},
      {"clipboardHistory", luau_clipboardHistory},
      {"clipboardEntryText", luau_clipboardEntryText},
      {"clipboardCopyEntry", luau_clipboardCopyEntry},
      {"calendarEvents", luau_calendarEvents},
      {"mediaPlayer", luau_mediaPlayer},
      {"getenv", luau_getenv},
      {"expandPath", luau_expandPath},
      {"formatTime", luau_formatTime},
      {"timeFormat", luau_timeFormat},
      {"dateFormat", luau_dateFormat},
      {"isValidTimezone", luau_isValidTimezone},
      {"setUpdateInterval", luau_setUpdateInterval},
      {"readFile", luau_readFile},
      {"readFileAsync", luau_readFileAsync},
      {"loadFont", luau_loadFont},
      {"writeFile", luau_writeFile},
      {"mkdirAll", luau_mkdirAll},
      {"removeFile", luau_removeFile},
      {"renameFile", luau_renameFile},
      {"fileExists", luau_fileExists},
      {"fileInfo", luau_fileInfo},
      {"listDir", luau_listDir},
      {"pluginDir", luau_pluginDir},
      {"pluginDataDir", luau_pluginDataDir},
      {"tr", luau_tr},
      {"trp", luau_trp},
      {"http", luau_http},
      {"httpStream", luau_httpStream},
      {"download", luau_download},
      {"openColorPicker", luau_openColorPicker},
      {"fuzzyScore", luau_fuzzyScore},
      {"getConfig", scripting::luau_getConfig},
      {"getSetting", luau_getSetting},
      {nullptr, nullptr},
  };

  void registerNoctaliaLib(lua_State* L) {
    luaL_register(L, "noctalia", kNoctaliaBaseLib);
    // noctalia.state = { set, get, watch }
    lua_createtable(L, 0, 0);
    luaL_register(L, nullptr, kNoctaliaStateLib);
    lua_setfield(L, -2, "state");
    // noctalia.json = { decode, encode }
    lua_createtable(L, 0, 0);
    luaL_register(L, nullptr, kNoctaliaJsonLib);
    lua_setfield(L, -2, "json");
    // noctalia.sound = { load, play }
    lua_createtable(L, 0, 0);
    luaL_register(L, nullptr, kNoctaliaSoundLib);
    lua_setfield(L, -2, "sound");
    // noctalia.osd = { show }
    lua_createtable(L, 0, 0);
    luaL_register(L, nullptr, kNoctaliaOsdLib);
    lua_setfield(L, -2, "osd");
    // noctalia.string = { trim, urlEncode, urlDecode }
    lua_createtable(L, 0, 0);
    luaL_register(L, nullptr, kNoctaliaStringLib);
    lua_setfield(L, -2, "string");
    // noctalia.idle = { watch, unwatch }
    lua_createtable(L, 0, 0);
    luaL_register(L, nullptr, kNoctaliaIdleLib);
    lua_setfield(L, -2, "idle");
    // noctalia.nightlight = { state, setEnabled, toggle, setForce, toggleForce, setTemperature, watch, unwatch }
    lua_createtable(L, 0, 0);
    luaL_register(L, nullptr, kNoctaliaNightLightLib);
    lua_setfield(L, -2, "nightlight");
    // noctalia.layer = { show, hide, configure }
    lua_createtable(L, 0, 0);
    luaL_register(L, nullptr, kNoctaliaLayerLib);
    lua_setfield(L, -2, "layer");
    // noctalia.umbriel = { action }
    lua_createtable(L, 0, 0);
    luaL_register(L, nullptr, kNoctaliaUmbrielLib);
    lua_setfield(L, -2, "umbriel");
    // noctalia.compositor = { name, subscribe, unsubscribe }
    lua_createtable(L, 0, 0);
    luaL_register(L, nullptr, kNoctaliaCompositorLib);
    lua_setfield(L, -2, "compositor");
    lua_pop(L, 1);
  }
} // namespace

void* LuauHost::allocate(void* ud, void* ptr, std::size_t osize, std::size_t nsize) {
  auto* host = static_cast<LuauHost*>(ud);
  if (nsize == 0) {
    std::free(ptr);
    if (host != nullptr) {
      host->m_memUsed -= osize;
    }
    return nullptr;
  }
  if (host != nullptr && nsize > osize && host->m_memUsed + (nsize - osize) > kMemoryCeilingBytes) {
    return nullptr; // refuse growth past the ceiling -> catchable LUA_ERRMEM
  }
  void* result = std::realloc(ptr, nsize);
  if (result == nullptr) {
    return nullptr; // realloc failed; old block intact, accounting unchanged
  }
  if (host != nullptr) {
    host->m_memUsed += nsize;
    host->m_memUsed -= osize; // osize == 0 for a fresh allocation
  }
  return result;
}

LuauHost::LuauHost(scripting::ScriptApiContext& api, std::string runtimeName)
    : m_api(api), m_runtimeName(std::move(runtimeName)) {
  // Enforced in every build: a host with a non-canonical id would log anonymously and
  // scope its state store to a bogus plugin. Callers resolve ids from the registry, so
  // this only fires on an internal bug.
  if (!scripting::isValidPluginEntryId(m_runtimeName)) {
    throw std::invalid_argument("LuauHost: invalid entry id '" + m_runtimeName + "' (expected author/plugin:entry)");
  }
  m_pluginId = m_runtimeName.substr(0, m_runtimeName.find(':'));
  m_hostId = nextHostId().fetch_add(1, std::memory_order_relaxed);

  m_mainState = lua_newstate(&LuauHost::allocate, this);
  lua_callbacks(m_mainState)->userdata = this;
  lua_callbacks(m_mainState)->interrupt = budgetInterrupt;
  luaL_openlibs(m_mainState);
  registerNoctaliaLib(m_mainState);
  lua_pushcfunction(m_mainState, &LuauHost::luauRequire, "require");
  lua_setglobal(m_mainState, "require");
  // Freeze main state's stdlib + globals. The thread we create next inherits
  // reads from this frozen table but gets its own writable globals, so the
  // user script can define `function update()` without touching the parent.
  luaL_sandbox(m_mainState);

  m_thread = lua_newthread(m_mainState);
  luaL_sandboxthread(m_thread);
  lua_pushlightuserdata(m_thread, this);
  lua_setglobal(m_thread, kHostKey);
  // lua_newthread leaves the thread on the main stack; pin it in the registry
  // so the GC can't collect it, then drop the stack reference.
  m_threadRef = lua_ref(m_mainState, -1);
  lua_pop(m_mainState, 1);
}

void LuauHost::ensureSystemStatsRetained() {
  if (m_systemStatsRetained) {
    return;
  }
  auto* monitor = m_api.systemMonitor();
  if (monitor == nullptr) {
    return;
  }
  monitor->retainCpuTemp();
  m_systemStatsRetained = true;
}

bool LuauHost::setGpuMonitoring(bool enabled) {
  if (enabled == m_gpuStatsRetained) {
    return true;
  }
  auto* monitor = m_api.systemMonitor();
  if (monitor == nullptr) {
    return false;
  }
  if (enabled) {
    monitor->retainGpuTemp();
    monitor->retainGpuUsage();
    monitor->retainGpuVram();
  } else {
    monitor->releaseGpuTemp();
    monitor->releaseGpuUsage();
    monitor->releaseGpuVram();
  }
  m_gpuStatsRetained = enabled;
  return true;
}

void LuauHost::ensureCpuCoresRetained() {
  if (m_cpuCoresRetained) {
    return;
  }
  auto* monitor = m_api.systemMonitor();
  if (monitor == nullptr) {
    return;
  }
  monitor->retainCpuCores();
  m_cpuCoresRetained = true;
}

bool LuauHost::ensureDiskPathRetained(const std::string& path) {
  if (m_diskPathsRetained.contains(path)) {
    return true;
  }
  auto* monitor = m_api.systemMonitor();
  if (monitor == nullptr) {
    return false;
  }
  monitor->retainDiskPath(path);
  if (!monitor->diskStats(path).has_value()) {
    monitor->releaseDiskPath(path);
    return false;
  }
  m_diskPathsRetained.insert(path);
  return true;
}

LuauHost::~LuauHost() {
  auto unloadPluginSounds = m_api.unloadPluginSoundsHook();
  auto clearWallpaperMasks = m_api.clearWallpaperMasksHook();
  auto releaseIdleWatches = m_api.releaseIdleWatchesHook();
  auto releaseCompositorSubscriptions = m_api.releaseCompositorSubscriptionsHook();
  m_api.releaseNightLightWatches(m_hostId);
  auto releaseNightLightTemperature = m_api.releaseNightLightTemperatureHook();
  // Terminate any long-lived stream subprocesses and HTTP streams before tearing
  // down the state.
  stopAllStreams();
  stopAllHttpStreams();
  if (m_systemStatsRetained) {
    if (auto* monitor = m_api.systemMonitor(); monitor != nullptr) {
      monitor->releaseCpuTemp();
    }
    m_systemStatsRetained = false;
  }
  setGpuMonitoring(false);
  if (!m_diskPathsRetained.empty()) {
    if (auto* monitor = m_api.systemMonitor(); monitor != nullptr) {
      for (const auto& path : m_diskPathsRetained) {
        monitor->releaseDiskPath(path);
      }
    }
    m_diskPathsRetained.clear();
  }
  if (m_cpuCoresRetained) {
    // Null once Application has torn the service down, which it does before the plugin hosts that
    // outlive it are destroyed.
    if (auto* monitor = m_api.systemMonitor(); monitor != nullptr) {
      monitor->releaseCpuCores();
    }
    m_cpuCoresRetained = false;
  }
  if (m_mainState) {
    if (m_thread != nullptr) {
      for (int callbackRef : m_asyncCommandCallbackRefs) {
        lua_unref(m_thread, callbackRef);
      }
      m_asyncCommandCallbackRefs.clear();
      for (int callbackRef : m_asyncProcessMatchCallbackRefs) {
        lua_unref(m_thread, callbackRef);
      }
      m_asyncProcessMatchCallbackRefs.clear();
      for (int callbackRef : m_streamCallbackRefs) {
        lua_unref(m_thread, callbackRef);
      }
      m_streamCallbackRefs.clear();
      for (int callbackRef : m_colorPickerCallbackRefs) {
        lua_unref(m_thread, callbackRef);
      }
      m_colorPickerCallbackRefs.clear();
      for (const auto& [callbackRef, soundName] : m_soundLoadCallbacks) {
        (void)soundName;
        lua_unref(m_thread, callbackRef);
      }
      m_soundLoadCallbacks.clear();
      for (int callbackRef : m_idleWatchCallbackRefs) {
        lua_unref(m_thread, callbackRef);
      }
      m_idleWatchCallbackRefs.clear();
      for (int callbackRef : m_nightLightWatchCallbackRefs) {
        lua_unref(m_thread, callbackRef);
      }
      m_nightLightWatchCallbackRefs.clear();
      for (int callbackRef : m_umbrielActionCallbackRefs) {
        lua_unref(m_thread, callbackRef);
      }
      m_umbrielActionCallbackRefs.clear();
      for (int callbackRef : m_compositorSubscriptionCallbackRefs) {
        lua_unref(m_thread, callbackRef);
      }
      m_compositorSubscriptionCallbackRefs.clear();
    }
    if (m_threadRef != -1) {
      lua_unref(m_mainState, m_threadRef);
    }
    lua_close(m_mainState);
  }
  if (unloadPluginSounds) {
    DeferredCall::callLater([unloadPluginSounds = std::move(unloadPluginSounds), hostId = m_hostId] mutable {
      unloadPluginSounds(hostId);
    });
  }
  if (clearWallpaperMasks) {
    DeferredCall::callLater([clearWallpaperMasks = std::move(clearWallpaperMasks), hostId = m_hostId] mutable {
      clearWallpaperMasks(hostId);
    });
  }
  if (releaseIdleWatches) {
    DeferredCall::callLater([releaseIdleWatches = std::move(releaseIdleWatches), hostId = m_hostId] mutable {
      releaseIdleWatches(hostId);
    });
  }
  if (releaseCompositorSubscriptions) {
    DeferredCall::callLater([releaseCompositorSubscriptions = std::move(releaseCompositorSubscriptions),
                             hostId = m_hostId] mutable { releaseCompositorSubscriptions(hostId); });
  }
  if (releaseNightLightTemperature) {
    DeferredCall::callLater([releaseNightLightTemperature = std::move(releaseNightLightTemperature),
                             hostId = m_hostId] mutable { releaseNightLightTemperature(hostId); });
  }
}

bool LuauHost::startAsyncProcess(std::vector<std::string> args, int callbackRef, std::chrono::milliseconds timeout) {
  if (args.empty()
      || args.front().empty()
      || callbackRef <= LUA_REFNIL
      || m_asyncCommandCallbackRefs.size() >= kMaxAsyncCommandsPerHost) {
    return false;
  }

  auto& globalInFlight = inFlightAsyncCommands();
  int current = globalInFlight.load(std::memory_order_relaxed);
  while (current < kMaxGlobalAsyncCommands) {
    if (globalInFlight.compare_exchange_weak(current, current + 1, std::memory_order_relaxed)) {
      break;
    }
  }
  if (current >= kMaxGlobalAsyncCommands) {
    return false;
  }

  m_asyncCommandCallbackRefs.insert(callbackRef);
  auto handler = m_asyncCommandResultHandler;
  if (!handler) {
    m_asyncCommandCallbackRefs.erase(callbackRef);
    globalInFlight.fetch_sub(1, std::memory_order_relaxed);
    return false;
  }
  try {
    std::thread([hostId = m_hostId, callbackRef, args = std::move(args), timeout,
                 handler = std::move(handler)] mutable {
      auto result = process::runSyncWithTimeoutAndOutputLimit(args, timeout, kMaxAsyncCommandOutputBytes);
      inFlightAsyncCommands().fetch_sub(1, std::memory_order_relaxed);
      handler(hostId, callbackRef, std::move(result));
    }).detach();
  } catch (...) {
    m_asyncCommandCallbackRefs.erase(callbackRef);
    globalInFlight.fetch_sub(1, std::memory_order_relaxed);
    return false;
  }

  return true;
}

bool LuauHost::startAsyncFileRead(std::filesystem::path path, int callbackRef) {
  if (callbackRef <= LUA_REFNIL || m_asyncFileCallbackRefs.size() >= kMaxAsyncFileReadsPerHost) {
    return false;
  }
  auto handler = m_asyncFileResultHandler;
  if (!handler) {
    return false;
  }

  m_asyncFileCallbackRefs.insert(callbackRef);
  const bool queued = scripting::ScriptIoPool::instance().post([hostId = m_hostId, callbackRef, path = std::move(path),
                                                                handler = std::move(handler)] mutable {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
      handler(hostId, callbackRef, false, {}, "cannot open file");
      return;
    }

    std::string contents(kMaxAsyncFileBytes + 1, '\0');
    file.read(contents.data(), static_cast<std::streamsize>(contents.size()));
    const auto read = file.gcount();
    if (file.bad()) {
      handler(hostId, callbackRef, false, {}, "cannot read file");
      return;
    }
    if (read > static_cast<std::streamsize>(kMaxAsyncFileBytes)) {
      handler(hostId, callbackRef, false, {}, "file too large");
      return;
    }
    contents.resize(static_cast<std::size_t>(read));
    handler(hostId, callbackRef, true, std::move(contents), {});
  });
  if (!queued) {
    m_asyncFileCallbackRefs.erase(callbackRef);
    return false;
  }
  return true;
}

bool LuauHost::startAsyncProcessMatch(std::vector<std::string> needles, int callbackRef) {
  if (needles.empty()
      || callbackRef <= LUA_REFNIL
      || m_asyncProcessMatchCallbackRefs.size() >= kMaxAsyncProcessMatchesPerHost) {
    return false;
  }

  if (std::ranges::any_of(needles, [](const auto& needle) { return needle.empty(); })) {
    return false;
  }

  auto& globalInFlight = inFlightAsyncProcessMatches();
  int current = globalInFlight.load(std::memory_order_relaxed);
  while (current < kMaxGlobalAsyncProcessMatches) {
    if (globalInFlight.compare_exchange_weak(current, current + 1, std::memory_order_relaxed)) {
      break;
    }
  }
  if (current >= kMaxGlobalAsyncProcessMatches) {
    return false;
  }

  m_asyncProcessMatchCallbackRefs.insert(callbackRef);
  auto handler = m_asyncProcessMatchResultHandler;
  if (!handler) {
    m_asyncProcessMatchCallbackRefs.erase(callbackRef);
    globalInFlight.fetch_sub(1, std::memory_order_relaxed);
    return false;
  }

  try {
    std::thread([hostId = m_hostId, callbackRef, needles = std::move(needles), handler = std::move(handler)] mutable {
      bool matched = false;
      try {
        matched = process::commandLineMatchesAll(needles);
      } catch (...) {
      }
      inFlightAsyncProcessMatches().fetch_sub(1, std::memory_order_relaxed);
      handler(hostId, callbackRef, matched);
    }).detach();
  } catch (...) {
    m_asyncProcessMatchCallbackRefs.erase(callbackRef);
    globalInFlight.fetch_sub(1, std::memory_order_relaxed);
    return false;
  }

  return true;
}

bool LuauHost::hasAsyncCommandCallback(int callbackRef) const {
  return m_asyncCommandCallbackRefs.contains(callbackRef);
}

bool LuauHost::hasAsyncFileCallback(int callbackRef) const { return m_asyncFileCallbackRefs.contains(callbackRef); }

bool LuauHost::hasAsyncProcessMatchCallback(int callbackRef) const {
  return m_asyncProcessMatchCallbackRefs.contains(callbackRef);
}

bool LuauHost::hasAsyncHttpCallback(int callbackRef) const { return m_asyncHttpCallbackRefs.contains(callbackRef); }

bool LuauHost::hasColorPickerCallback(int callbackRef) const { return m_colorPickerCallbackRefs.contains(callbackRef); }

bool LuauHost::hasUmbrielActionCallback(int callbackRef) const {
  return m_umbrielActionCallbackRefs.contains(callbackRef);
}

bool LuauHost::hasSoundLoadCallback(int callbackRef) const { return m_soundLoadCallbacks.contains(callbackRef); }

bool LuauHost::callSoundLoadCallback(
    int callbackRef, bool ok, const std::string& error, std::chrono::milliseconds budget
) {
  if (m_thread == nullptr) {
    return false;
  }
  const auto it = m_soundLoadCallbacks.find(callbackRef);
  if (it == m_soundLoadCallbacks.end()) {
    return false;
  }
  m_soundLoadCallbacks.erase(it);

  lua_getref(m_thread, callbackRef);
  lua_unref(m_thread, callbackRef);
  if (!lua_isfunction(m_thread, -1)) {
    lua_pop(m_thread, 1);
    return false;
  }

  lua_pushboolean(m_thread, ok ? 1 : 0);
  if (ok) {
    lua_pushnil(m_thread);
  } else {
    lua_pushlstring(m_thread, error.data(), error.size());
  }
  return callWithBudget("sound load callback", 2, 0, budget);
}

bool LuauHost::startColorPicker(const Color& initialColor, int callbackRef) {
  if (callbackRef <= LUA_REFNIL || !m_colorPickerCallbackRefs.empty()) {
    return false;
  }
  auto handler = m_colorPickerResultHandler;
  if (!handler) {
    return false;
  }

  m_colorPickerCallbackRefs.insert(callbackRef);
  DeferredCall::callLater([hostId = m_hostId, callbackRef, initialColor, handler = std::move(handler)] mutable {
    ColorPickerDialogOptions options;
    options.initialColor = initialColor;
    (void)ColorPickerDialog::open(
        std::move(options), [hostId, callbackRef, handler = std::move(handler)](std::optional<Color> result) mutable {
          std::optional<std::string> color;
          if (result.has_value()) {
            color = formatRgbHex(*result);
          }
          handler(hostId, callbackRef, std::move(color));
        }
    );
  });
  return true;
}

bool LuauHost::callColorPickerCallback(
    int callbackRef, const std::optional<std::string>& color, std::chrono::milliseconds budget
) {
  if (m_thread == nullptr) {
    return false;
  }
  const auto it = m_colorPickerCallbackRefs.find(callbackRef);
  if (it == m_colorPickerCallbackRefs.end()) {
    return false;
  }
  m_colorPickerCallbackRefs.erase(it);

  lua_getref(m_thread, callbackRef);
  lua_unref(m_thread, callbackRef);
  if (!lua_isfunction(m_thread, -1)) {
    lua_pop(m_thread, 1);
    return false;
  }

  if (color.has_value()) {
    lua_pushlstring(m_thread, color->data(), color->size());
  } else {
    lua_pushnil(m_thread);
  }
  return callWithBudget("color picker callback", 1, 0, budget);
}

bool LuauHost::startUmbrielAction(std::string socketPath, std::string payload, int callbackRef) {
  const bool wantsReply = callbackRef > LUA_REFNIL;
  if (wantsReply && m_umbrielActionCallbackRefs.size() >= kMaxPendingUmbrielActionsPerHost) {
    return false;
  }
  auto handler = m_umbrielActionResultHandler;
  if (wantsReply && !handler) {
    return false;
  }

  if (wantsReply) {
    m_umbrielActionCallbackRefs.insert(callbackRef);
  }
  const bool queued =
      scripting::ScriptIoPool::instance().post([hostId = m_hostId, callbackRef, wantsReply,
                                                socketPath = std::move(socketPath), payload = std::move(payload),
                                                handler = std::move(handler)] {
        std::optional<std::string> error;
        const auto reply = compositors::umbriel::exchange(socketPath, payload, kUmbrielActionTimeout);
        using Status = compositors::umbriel::IpcReply::Status;
        switch (reply.status) {
        case Status::Replied:
          if (!reply.json->is_object()) {
            error = "invalid reply from umbriel";
          } else if (const auto err = reply.json->find("err"); err != reply.json->end()) {
            error = err->is_string() ? err->get<std::string>() : err->dump();
          } else if (!reply.json->contains("ok")) {
            error = "invalid reply from umbriel";
          }
          break;
        case Status::Unavailable:
          error = "cannot connect to umbriel";
          break;
        case Status::WriteFailed:
        case Status::ReadFailed:
        case Status::NoResponse:
          error = "no reply from umbriel";
          break;
        case Status::InvalidJson:
          error = "invalid reply from umbriel";
          break;
        }
        if (error.has_value()) {
          kLog.debug("umbriel action failed: {}", *error);
        }
        if (wantsReply) {
          handler(hostId, callbackRef, std::move(error));
        }
      });
  if (!queued && wantsReply) {
    m_umbrielActionCallbackRefs.erase(callbackRef);
  }
  return queued;
}

bool LuauHost::callUmbrielActionCallback(
    int callbackRef, const std::optional<std::string>& error, std::chrono::milliseconds budget
) {
  if (m_thread == nullptr || m_umbrielActionCallbackRefs.erase(callbackRef) == 0) {
    return false;
  }

  lua_getref(m_thread, callbackRef);
  lua_unref(m_thread, callbackRef);
  if (!lua_isfunction(m_thread, -1)) {
    lua_pop(m_thread, 1);
    return false;
  }

  lua_pushboolean(m_thread, error.has_value() ? 0 : 1);
  if (error.has_value()) {
    lua_pushlstring(m_thread, error->data(), error->size());
  } else {
    lua_pushnil(m_thread);
  }
  return callWithBudget("umbriel action callback", 2, 0, budget);
}

bool LuauHost::startAsyncHttp(HttpRequest request, int callbackRef) {
  if (m_httpClient == nullptr || callbackRef <= LUA_REFNIL || m_asyncHttpCallbackRefs.size() >= kMaxAsyncHttpPerHost) {
    return false;
  }
  auto handler = m_asyncHttpResultHandler;
  if (!handler) {
    return false;
  }
  m_asyncHttpCallbackRefs.insert(callbackRef);

  // HttpClient must be driven from the main loop; marshal there, then deliver the
  // response back through the handler (which enqueues onto the runtime thread).
  DeferredCall::callLater([client = m_httpClient, request = std::move(request), handler = std::move(handler),
                           hostId = m_hostId, callbackRef] mutable {
    client->request(std::move(request), [handler, hostId, callbackRef](HttpResponse response) {
      handler(
          hostId, callbackRef, response.transportOk, static_cast<int>(response.status), std::move(response.body), false
      );
    });
  });
  return true;
}

bool LuauHost::startAsyncDownload(std::string url, std::string destPath, int callbackRef) {
  if (m_httpClient == nullptr
      || url.empty()
      || destPath.empty()
      || callbackRef <= LUA_REFNIL
      || m_asyncHttpCallbackRefs.size() >= kMaxAsyncHttpPerHost) {
    return false;
  }
  auto handler = m_asyncHttpResultHandler;
  if (!handler) {
    return false;
  }
  m_asyncHttpCallbackRefs.insert(callbackRef);

  DeferredCall::callLater([client = m_httpClient, url = std::move(url), destPath = std::move(destPath),
                           handler = std::move(handler), hostId = m_hostId, callbackRef] mutable {
    client->download(url, std::filesystem::path(destPath), [handler, hostId, callbackRef](bool success) {
      handler(hostId, callbackRef, success, 0, std::string(), true);
    });
  });
  return true;
}

bool LuauHost::callAsyncHttpCallback(
    int callbackRef, bool ok, int status, const std::string& body, std::chrono::milliseconds budget
) {
  if (m_thread == nullptr) {
    return false;
  }
  const auto it = m_asyncHttpCallbackRefs.find(callbackRef);
  if (it == m_asyncHttpCallbackRefs.end()) {
    return false;
  }
  m_asyncHttpCallbackRefs.erase(it);

  lua_getref(m_thread, callbackRef);
  lua_unref(m_thread, callbackRef);
  if (!lua_isfunction(m_thread, -1)) {
    lua_pop(m_thread, 1);
    return false;
  }

  lua_createtable(m_thread, 0, 3);
  setTableBool(m_thread, "ok", ok);
  setTableInteger(m_thread, "status", status);
  setTableString(m_thread, "body", body);

  return callWithBudget("async http callback", 1, 0, budget);
}

bool LuauHost::callAsyncDownloadCallback(int callbackRef, bool ok, std::chrono::milliseconds budget) {
  if (m_thread == nullptr) {
    return false;
  }
  const auto it = m_asyncHttpCallbackRefs.find(callbackRef);
  if (it == m_asyncHttpCallbackRefs.end()) {
    return false;
  }
  m_asyncHttpCallbackRefs.erase(it);

  lua_getref(m_thread, callbackRef);
  lua_unref(m_thread, callbackRef);
  if (!lua_isfunction(m_thread, -1)) {
    lua_pop(m_thread, 1);
    return false;
  }

  lua_pushboolean(m_thread, ok ? 1 : 0);
  return callWithBudget("async download callback", 1, 0, budget);
}

void LuauHost::stateSet(const std::string& key, const std::string& json) {
  scripting::PluginStateStore::instance().set(m_pluginId, key, json);
}

std::optional<std::string> LuauHost::stateGet(const std::string& key) const {
  return scripting::PluginStateStore::instance().get(m_pluginId, key);
}

void LuauHost::stateWatch(std::string key, int callbackRef) {
  if (callbackRef <= LUA_REFNIL) {
    return;
  }
  m_stateWatchCallbackRefs.insert(callbackRef);
  if (m_stateWatchHandler) {
    m_stateWatchHandler(std::move(key), callbackRef);
  }
}

bool LuauHost::hasStateWatchCallback(int callbackRef) const { return m_stateWatchCallbackRefs.contains(callbackRef); }

bool LuauHost::startStream(std::string command, int callbackRef) {
  // Drop finished streams so the per-host cap only counts live children.
  std::erase_if(m_streams, [](const StreamRecord& stream) {
    return stream.alive == nullptr || !stream.alive->load(std::memory_order_relaxed);
  });

  if (command.empty() || callbackRef <= LUA_REFNIL || m_streams.size() >= kMaxStreamsPerHost) {
    return false;
  }
  auto handler = m_streamLineHandler;
  if (!handler) {
    return false;
  }

  m_streamCallbackRefs.insert(callbackRef);
  auto cancel = std::make_shared<std::atomic<bool>>(false);
  auto alive = std::make_shared<std::atomic<bool>>(true);
  m_streams.push_back(StreamRecord{.cancel = cancel, .alive = alive});

  const std::uint64_t hostId = m_hostId;
  auto buffer = std::make_shared<std::string>();

  process::RunCallbacks callbacks;
  // Runs on the process worker thread: split chunks into lines and marshal each
  // back to the runtime thread (the handler enqueues into the runtime mailbox).
  callbacks.stdOut = [hostId, callbackRef, handler, buffer](std::string_view chunk) {
    buffer->append(chunk);
    std::size_t pos = 0;
    while ((pos = buffer->find('\n')) != std::string::npos) {
      std::string line = buffer->substr(0, pos);
      buffer->erase(0, pos + 1);
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      handler(hostId, callbackRef, std::move(line));
    }
    if (buffer->size() > kMaxStreamLineBytes) {
      buffer->clear(); // drop a pathological unbounded line
    }
  };
  callbacks.onExit = [alive](const process::RunResult&) { alive->store(false, std::memory_order_relaxed); };

  process::RunOptions options;
  options.cancel = std::move(cancel);
  options.maxOutputBytes = 0; // stream only; do not accumulate for onExit
  if (!process::runAsync({"/bin/sh", "-c", std::move(command)}, std::move(callbacks), std::move(options))) {
    m_streams.pop_back();
    return false;
  }
  return true;
}

bool LuauHost::callStreamCallback(int callbackRef, const std::string& line, std::chrono::milliseconds budget) {
  if (m_thread == nullptr || !m_streamCallbackRefs.contains(callbackRef)) {
    return false;
  }
  // Stream callbacks fire repeatedly; the ref lives with the lua_State and is
  // cleaned up wholesale on reload (new host).
  lua_getref(m_thread, callbackRef);
  if (!lua_isfunction(m_thread, -1)) {
    lua_pop(m_thread, 1);
    return false;
  }
  lua_pushlstring(m_thread, line.data(), line.size());
  return callWithBudget("stream callback", 1, 0, budget);
}

bool LuauHost::hasStreamCallback(int callbackRef) const { return m_streamCallbackRefs.contains(callbackRef); }

void LuauHost::stopAllStreams() noexcept {
  for (const auto& stream : m_streams) {
    if (stream.cancel) {
      stream.cancel->store(true, std::memory_order_relaxed);
    }
  }
  m_streams.clear();
}

int LuauHost::startHttpStream(HttpRequest request, int lineRef, int closeRef) {
  if (m_httpClient == nullptr
      || lineRef <= LUA_REFNIL
      || closeRef <= LUA_REFNIL
      || m_httpStreams.size() >= kMaxHttpStreamsPerHost) {
    return 0;
  }
  auto handler = m_httpStreamEventHandler;
  if (!handler) {
    return 0;
  }

  const int streamKey = lineRef;
  auto control = std::make_shared<HttpStreamControl>();
  m_httpStreams.emplace(streamKey, HttpStreamRecord{lineRef, closeRef, control});

  const std::uint64_t hostId = m_hostId;
  auto buffer = std::make_shared<std::string>();

  // HttpClient must be driven from the main loop; marshal there. The chunk/close
  // lambdas run on the main loop and forward through the handler, which enqueues
  // onto the runtime thread. Line splitting mirrors runStream.
  DeferredCall::callLater([client = m_httpClient, request = std::move(request), handler = std::move(handler), hostId,
                           streamKey, control, buffer] mutable {
    if (control->cancelled.load(std::memory_order_relaxed)) {
      return;
    }
    auto onData = [handler, hostId, streamKey, control, buffer](std::string_view chunk) {
      if (control->cancelled.load(std::memory_order_relaxed)) {
        return;
      }
      buffer->append(chunk);
      std::size_t pos = 0;
      while ((pos = buffer->find('\n')) != std::string::npos) {
        std::string line = buffer->substr(0, pos);
        buffer->erase(0, pos + 1);
        if (!line.empty() && line.back() == '\r') {
          line.pop_back();
        }
        handler(hostId, streamKey, false, std::move(line), false, 0);
      }
      if (buffer->size() > kMaxStreamLineBytes) {
        buffer->clear(); // drop a pathological unbounded line
      }
    };
    auto onClose = [handler, hostId, streamKey, control](HttpStreamResult result) {
      if (control->cancelled.load(std::memory_order_relaxed)) {
        return;
      }
      handler(hostId, streamKey, true, std::string(), result.transportOk, static_cast<int>(result.status));
    };
    const auto id = client->startStream(std::move(request), std::move(onData), std::move(onClose));
    control->clientStreamId.store(id, std::memory_order_relaxed);
    if (id != 0 && control->cancelled.load(std::memory_order_relaxed)) {
      client->cancelStream(id); // a stop raced stream startup
    }
  });
  return streamKey;
}

void LuauHost::stopHttpStream(int streamKey) {
  const auto it = m_httpStreams.find(streamKey);
  if (it == m_httpStreams.end()) {
    return;
  }
  const HttpStreamRecord record = it->second;
  m_httpStreams.erase(it);
  if (m_thread != nullptr) {
    lua_unref(m_thread, record.lineRef);
    lua_unref(m_thread, record.closeRef);
  }
  if (record.control) {
    record.control->cancelled.store(true, std::memory_order_relaxed);
    DeferredCall::callLater([client = m_httpClient, control = record.control] {
      const auto id = control->clientStreamId.load(std::memory_order_relaxed);
      if (id != 0 && client != nullptr) {
        client->cancelStream(id);
      }
    });
  }
}

bool LuauHost::callHttpStreamLineCallback(int streamKey, const std::string& line, std::chrono::milliseconds budget) {
  const auto it = m_httpStreams.find(streamKey);
  if (m_thread == nullptr || it == m_httpStreams.end()) {
    return false;
  }
  // Line callbacks fire repeatedly; the refs are released when the stream closes
  // or is stopped.
  lua_getref(m_thread, it->second.lineRef);
  if (!lua_isfunction(m_thread, -1)) {
    lua_pop(m_thread, 1);
    return false;
  }
  lua_pushlstring(m_thread, line.data(), line.size());
  return callWithBudget("http stream callback", 1, 0, budget);
}

bool LuauHost::callHttpStreamCloseCallback(int streamKey, bool ok, int status, std::chrono::milliseconds budget) {
  const auto it = m_httpStreams.find(streamKey);
  if (m_thread == nullptr || it == m_httpStreams.end()) {
    return false;
  }
  const HttpStreamRecord record = it->second;
  m_httpStreams.erase(it);

  lua_getref(m_thread, record.closeRef);
  lua_unref(m_thread, record.lineRef);
  lua_unref(m_thread, record.closeRef);
  if (!lua_isfunction(m_thread, -1)) {
    lua_pop(m_thread, 1);
    return false;
  }

  lua_createtable(m_thread, 0, 2);
  setTableBool(m_thread, "ok", ok);
  setTableInteger(m_thread, "status", status);
  return callWithBudget("http stream close callback", 1, 0, budget);
}

bool LuauHost::hasHttpStream(int streamKey) const { return m_httpStreams.contains(streamKey); }

void LuauHost::stopAllHttpStreams() noexcept {
  for (const auto& [streamKey, record] : m_httpStreams) {
    if (m_thread != nullptr) {
      lua_unref(m_thread, record.lineRef);
      lua_unref(m_thread, record.closeRef);
    }
    if (!record.control) {
      continue;
    }
    record.control->cancelled.store(true, std::memory_order_relaxed);
    DeferredCall::callLater([client = m_httpClient, control = record.control] {
      const auto id = control->clientStreamId.load(std::memory_order_relaxed);
      if (id != 0 && client != nullptr) {
        client->cancelStream(id);
      }
    });
  }
  m_httpStreams.clear();
}

bool LuauHost::callStateWatchCallback(int callbackRef, const std::string& json, std::chrono::milliseconds budget) {
  if (m_thread == nullptr || !m_stateWatchCallbackRefs.contains(callbackRef)) {
    return false;
  }
  // Watch callbacks fire repeatedly, so the ref is NOT released here; it lives
  // with the lua_State and is cleaned up wholesale on reload (new host).
  lua_getref(m_thread, callbackRef);
  if (!lua_isfunction(m_thread, -1)) {
    lua_pop(m_thread, 1);
    return false;
  }
  try {
    jsonToLua(m_thread, nlohmann::json::parse(json));
  } catch (const nlohmann::json::exception&) {
    lua_pop(m_thread, 1);
    return false;
  }
  return callWithBudget("state watch callback", 1, 0, budget);
}

bool LuauHost::callAsyncCommandCallback(
    int callbackRef, const process::RunResult& result, std::chrono::milliseconds budget
) {
  if (m_thread == nullptr) {
    return false;
  }
  const auto it = m_asyncCommandCallbackRefs.find(callbackRef);
  if (it == m_asyncCommandCallbackRefs.end()) {
    return false;
  }
  m_asyncCommandCallbackRefs.erase(it);

  lua_getref(m_thread, callbackRef);
  lua_unref(m_thread, callbackRef);
  if (!lua_isfunction(m_thread, -1)) {
    lua_pop(m_thread, 1);
    return false;
  }

  lua_createtable(m_thread, 0, 6);
  setTableInteger(m_thread, "exitCode", result.exitCode);
  setTableString(m_thread, "stdout", result.out);
  setTableString(m_thread, "stderr", result.err);
  setTableBool(m_thread, "timedOut", result.timedOut);
  setTableBool(m_thread, "stdoutTruncated", result.outTruncated);
  setTableBool(m_thread, "stderrTruncated", result.errTruncated);

  return callWithBudget("async command callback", 1, 0, budget);
}

bool LuauHost::callAsyncFileCallback(
    int callbackRef, bool ok, const std::string& data, const std::string& error, std::chrono::milliseconds budget
) {
  if (m_thread == nullptr) {
    return false;
  }
  const auto it = m_asyncFileCallbackRefs.find(callbackRef);
  if (it == m_asyncFileCallbackRefs.end()) {
    return false;
  }
  m_asyncFileCallbackRefs.erase(it);

  lua_getref(m_thread, callbackRef);
  lua_unref(m_thread, callbackRef);
  if (!lua_isfunction(m_thread, -1)) {
    lua_pop(m_thread, 1);
    return false;
  }

  if (ok) {
    lua_pushlstring(m_thread, data.data(), data.size());
    lua_pushnil(m_thread);
  } else {
    lua_pushnil(m_thread);
    lua_pushlstring(m_thread, error.data(), error.size());
  }
  return callWithBudget("async file callback", 2, 0, budget);
}

bool LuauHost::callAsyncProcessMatchCallback(int callbackRef, bool matched, std::chrono::milliseconds budget) {
  if (m_thread == nullptr) {
    return false;
  }
  const auto it = m_asyncProcessMatchCallbackRefs.find(callbackRef);
  if (it == m_asyncProcessMatchCallbackRefs.end()) {
    return false;
  }
  m_asyncProcessMatchCallbackRefs.erase(it);

  lua_getref(m_thread, callbackRef);
  lua_unref(m_thread, callbackRef);
  if (!lua_isfunction(m_thread, -1)) {
    lua_pop(m_thread, 1);
    return false;
  }

  lua_pushboolean(m_thread, matched ? 1 : 0);
  return callWithBudget("process match callback", 1, 0, budget);
}

bool LuauHost::budgetDeadlineCrossed() const noexcept { return m_budgetActive && threadCpuTime() > m_callCpuDeadline; }

void LuauHost::recordBudgetCrossing(std::string_view binding, std::string_view detail) {
  if (!m_budgetCrossedIn.empty()) {
    return; // first crossing wins; later bindings ran with the budget already blown
  }
  m_budgetCrossedIn = " (crossed during ";
  m_budgetCrossedIn += binding;
  if (!detail.empty()) {
    m_budgetCrossedIn += " \"";
    m_budgetCrossedIn += detail;
    m_budgetCrossedIn += '"';
  }
  m_budgetCrossedIn += ')';
}

void LuauHost::interruptIfBudgetExceeded(lua_State* L) {
  if (!m_budgetActive) {
    return;
  }
  if (threadCpuTime() <= m_callCpuDeadline) {
    return;
  }
  m_lastCallTimedOut = true;
  m_budgetActive = false;
  // No recorded crossing means no instrumented binding was running when the deadline
  // passed, i.e. the Luau code itself ran long. Say nothing rather than guess.
  // m_budgetCrossedIn already carries its own formatting: luaL_error unwinds this frame,
  // so nothing local may own memory here.
  luaL_error(
      L, "script callback '%s' exceeded its CPU budget%s",
      m_currentCallName.empty() ? "(unknown)" : m_currentCallName.c_str(), m_budgetCrossedIn.c_str()
  );
}

void LuauHost::loadTranslations() { m_translations.load(m_pluginDir); }

std::string LuauHost::translate(std::string_view key, const std::unordered_map<std::string, std::string>& subst) const {
  return m_translations.translate(key, subst);
}

void LuauHost::scriptSetUpdateInterval(int ms) {
  if (m_scriptContext != nullptr) {
    m_scriptContext->patch.updateIntervalMs = std::max(16, ms);
  }
}

void LuauHost::scriptLog(std::string message) {
  if (m_scriptContext != nullptr) {
    m_scriptContext->sideEffects.push_back(
        {.kind = scripting::ScriptSideEffectKind::Log, .title = std::move(message), .body = {}}
    );
    return;
  }
  kLog.info("{}", message);
}

void LuauHost::scriptNotifyInfo(std::string title, std::string body, scripting::ScriptNotifyActions actions) {
  if (m_scriptContext != nullptr) {
    m_scriptContext->sideEffects.push_back(
        {.kind = scripting::ScriptSideEffectKind::NotifyInfo,
         .title = std::move(title),
         .body = std::move(body),
         .extra = std::move(actions.onAction),
         .notificationActions = std::move(actions.actions),
         .notificationContext = std::move(actions.context)}
    );
    return;
  }
  notify::info("Noctalia", title, body);
}

void LuauHost::scriptNotifyError(std::string title, std::string body, scripting::ScriptNotifyActions actions) {
  if (m_scriptContext != nullptr) {
    m_scriptContext->sideEffects.push_back(
        {.kind = scripting::ScriptSideEffectKind::NotifyError,
         .title = std::move(title),
         .body = std::move(body),
         .extra = std::move(actions.onAction),
         .notificationActions = std::move(actions.actions),
         .notificationContext = std::move(actions.context)}
    );
    return;
  }
  notify::error("Noctalia", title, body);
}

void LuauHost::scriptOpenPath(std::string path) {
  if (m_scriptContext != nullptr) {
    m_scriptContext->sideEffects.push_back(
        {.kind = scripting::ScriptSideEffectKind::OpenPath,
         .title = std::move(path),
         .extra = m_scriptContext->snapshot.activationToken}
    );
    return;
  }
  (void)net::openFile(path);
}

void LuauHost::scriptRevealPath(std::string path) {
  if (m_scriptContext != nullptr) {
    m_scriptContext->sideEffects.push_back(
        {.kind = scripting::ScriptSideEffectKind::RevealPath,
         .title = std::move(path),
         .extra = m_scriptContext->snapshot.activationToken}
    );
    return;
  }
  (void)net::revealFile(path);
}

bool LuauHost::scriptLoadSound(std::string name, std::string path, int callbackRef) {
  if (m_scriptContext == nullptr
      || callbackRef <= LUA_REFNIL
      || m_soundLoadCallbacks.size() >= kMaxPendingSoundLoadsPerHost) {
    return false;
  }
  for (const auto& [pendingRef, pendingName] : m_soundLoadCallbacks) {
    (void)pendingRef;
    if (pendingName == name) {
      return false;
    }
  }

  m_soundLoadCallbacks.emplace(callbackRef, name);
  m_scriptContext->sideEffects.push_back(
      {.kind = scripting::ScriptSideEffectKind::LoadSound,
       .title = std::move(name),
       .body = std::move(path),
       .hostId = m_hostId,
       .callbackRef = callbackRef}
  );
  return true;
}

void LuauHost::scriptPlaySound(std::string name) {
  if (m_scriptContext != nullptr) {
    m_scriptContext->sideEffects.push_back(
        {.kind = scripting::ScriptSideEffectKind::PlaySound, .title = std::move(name), .hostId = m_hostId}
    );
  }
}

void LuauHost::scriptShowOsd(std::string icon, std::string value, std::optional<double> progress, bool inactive) {
  if (m_scriptContext != nullptr) {
    m_scriptContext->sideEffects.push_back(
        {.kind = scripting::ScriptSideEffectKind::ShowOsd,
         .title = std::move(icon),
         .body = std::move(value),
         .flag = inactive,
         .number = progress}
    );
  }
}

void LuauHost::scriptSetWallpaperEnabled(std::string connector, bool enabled) {
  if (m_scriptContext != nullptr) {
    m_scriptContext->sideEffects.push_back(
        {.kind = scripting::ScriptSideEffectKind::SetWallpaperEnabled,
         .title = std::move(connector),
         .body = {},
         .flag = enabled}
    );
  }
}

void LuauHost::scriptSetWallpaper(std::string connector, std::string path) {
  if (m_scriptContext != nullptr) {
    m_scriptContext->sideEffects.push_back(
        {.kind = scripting::ScriptSideEffectKind::SetWallpaper, .title = std::move(connector), .body = std::move(path)}
    );
  }
}

void LuauHost::scriptSetWallpaperMask(std::string outputName, std::string path, std::string wallpaperPath) {
  if (m_scriptContext == nullptr) {
    return;
  }
  if (!path.empty()) {
    path = resolveHostPath(this, path).string();
  }
  m_scriptContext->sideEffects.push_back({
      .kind = scripting::ScriptSideEffectKind::SetWallpaperMask,
      .title = std::move(outputName),
      .body = std::move(path),
      .extra = std::move(wallpaperPath),
      .hostId = m_hostId,
  });
}

void LuauHost::scriptTogglePanel(std::string panelId) {
  if (m_scriptContext != nullptr) {
    m_scriptContext->sideEffects.push_back(
        {.kind = scripting::ScriptSideEffectKind::TogglePanel, .title = std::move(panelId), .body = {}}
    );
  }
}

void LuauHost::scriptOpenSettings() {
  if (m_scriptContext != nullptr) {
    m_scriptContext->sideEffects.push_back(
        {.kind = scripting::ScriptSideEffectKind::OpenPluginSettings, .title = m_pluginId, .body = {}}
    );
  }
}

void LuauHost::scriptLayerCommand(
    scripting::PluginLayerCommand command, const std::string& localEntryId, scripting::PluginLayerConfigPatch patch
) {
  if (m_scriptContext == nullptr) {
    return;
  }
  m_scriptContext->sideEffects.push_back({
      .kind = scripting::ScriptSideEffectKind::LayerCommand,
      .title = m_pluginId + ":" + localEntryId,
      .layerCommand = command,
      .layerPatch = std::move(patch),
  });
}

bool LuauHost::scriptIdleWatch(std::uint32_t timeoutMs, bool ignoreInhibitors, int callbackRef) {
  if (m_scriptContext == nullptr
      || callbackRef <= LUA_REFNIL
      || m_idleWatchCallbackRefs.size() >= kMaxIdleWatchesPerHost) {
    return false;
  }
  m_idleWatchCallbackRefs.insert(callbackRef);
  m_scriptContext->sideEffects.push_back(
      {.kind = scripting::ScriptSideEffectKind::IdleWatch,
       .hostId = m_hostId,
       .callbackRef = callbackRef,
       .timeoutMs = timeoutMs,
       .flag = ignoreInhibitors}
  );
  return true;
}

bool LuauHost::scriptIdleUnwatch(int watchId) {
  if (m_scriptContext == nullptr || m_thread == nullptr || m_idleWatchCallbackRefs.erase(watchId) == 0) {
    return false;
  }
  lua_unref(m_thread, watchId);
  m_scriptContext->sideEffects.push_back(
      {.kind = scripting::ScriptSideEffectKind::IdleUnwatch, .hostId = m_hostId, .callbackRef = watchId}
  );
  return true;
}

bool LuauHost::hasIdleWatchCallback(int callbackRef) const { return m_idleWatchCallbackRefs.contains(callbackRef); }

bool LuauHost::callIdleWatchCallback(int callbackRef, bool idle, std::chrono::milliseconds budget) {
  if (m_thread == nullptr || !m_idleWatchCallbackRefs.contains(callbackRef)) {
    return false;
  }
  // Watch callbacks fire repeatedly; the ref lives until unwatch() or host teardown.
  lua_getref(m_thread, callbackRef);
  if (!lua_isfunction(m_thread, -1)) {
    lua_pop(m_thread, 1);
    return false;
  }
  lua_pushboolean(m_thread, idle ? 1 : 0);
  return callWithBudget("idle watch callback", 1, 0, budget);
}

bool LuauHost::scriptCompositorSubscribe(std::vector<std::string> events, int callbackRef) {
  if (m_scriptContext == nullptr
      || callbackRef <= LUA_REFNIL
      || m_compositorSubscriptionCallbackRefs.size() >= kMaxCompositorSubscriptionsPerHost) {
    return false;
  }
  m_compositorSubscriptionCallbackRefs.insert(callbackRef);
  m_scriptContext->sideEffects.push_back({
      .kind = scripting::ScriptSideEffectKind::CompositorSubscribe,
      .hostId = m_hostId,
      .callbackRef = callbackRef,
      .compositorEvents = std::move(events),
  });
  return true;
}

bool LuauHost::scriptCompositorUnsubscribe(int subscriptionId) {
  if (m_scriptContext == nullptr
      || m_thread == nullptr
      || m_compositorSubscriptionCallbackRefs.erase(subscriptionId) == 0) {
    return false;
  }
  lua_unref(m_thread, subscriptionId);
  m_scriptContext->sideEffects.push_back(
      {.kind = scripting::ScriptSideEffectKind::CompositorUnsubscribe,
       .hostId = m_hostId,
       .callbackRef = subscriptionId}
  );
  return true;
}

bool LuauHost::hasCompositorSubscriptionCallback(int callbackRef) const {
  return m_compositorSubscriptionCallbackRefs.contains(callbackRef);
}

bool LuauHost::callCompositorEventCallback(
    int callbackRef, const std::string& event, const compositors::CompositorEventPayload* data,
    std::chrono::milliseconds budget
) {
  if (m_thread == nullptr || !m_compositorSubscriptionCallbackRefs.contains(callbackRef)) {
    return false;
  }
  // Subscription callbacks fire repeatedly; the ref lives until unsubscribe() or host teardown.
  lua_getref(m_thread, callbackRef);
  if (!lua_isfunction(m_thread, -1)) {
    lua_pop(m_thread, 1);
    return false;
  }
  lua_pushlstring(m_thread, event.data(), event.size());
  if (data == nullptr) {
    lua_pushnil(m_thread);
  } else if (const auto* json = std::get_if<nlohmann::json>(&data->value); json != nullptr) {
    jsonToLua(m_thread, *json);
  } else if (const auto* text = std::get_if<std::string>(&data->value); text != nullptr) {
    lua_pushlstring(m_thread, text->data(), text->size());
  } else {
    lua_pushnil(m_thread);
  }
  return callWithBudget("compositor event callback", 2, 0, budget);
}

void LuauHost::scriptNightLightCommand(scripting::ScriptNightLightCommand command, bool value) {
  if (m_scriptContext == nullptr) {
    return;
  }
  m_scriptContext->sideEffects.push_back(
      {.kind = scripting::ScriptSideEffectKind::NightLightCommand, .flag = value, .nightLightCommand = command}
  );
}

void LuauHost::scriptNightLightTemperature(std::optional<int> kelvin) {
  if (m_scriptContext == nullptr) {
    return;
  }
  scripting::ScriptSideEffect effect{
      .kind = scripting::ScriptSideEffectKind::NightLightTemperature, .hostId = m_hostId
  };
  if (kelvin.has_value()) {
    effect.number = static_cast<double>(*kelvin);
  }
  m_scriptContext->sideEffects.push_back(std::move(effect));
}

bool LuauHost::scriptNightLightWatch(int callbackRef) {
  if (m_scriptContext == nullptr
      || callbackRef <= LUA_REFNIL
      || m_nightLightWatchCallbackRefs.size() >= kMaxNightLightWatchesPerHost) {
    return false;
  }
  m_nightLightWatchCallbackRefs.insert(callbackRef);
  m_scriptContext->sideEffects.push_back(
      {.kind = scripting::ScriptSideEffectKind::NightLightWatch, .hostId = m_hostId, .callbackRef = callbackRef}
  );
  return true;
}

bool LuauHost::scriptNightLightUnwatch(int watchId) {
  if (m_scriptContext == nullptr || m_thread == nullptr || m_nightLightWatchCallbackRefs.erase(watchId) == 0) {
    return false;
  }
  lua_unref(m_thread, watchId);
  m_scriptContext->sideEffects.push_back(
      {.kind = scripting::ScriptSideEffectKind::NightLightUnwatch, .hostId = m_hostId, .callbackRef = watchId}
  );
  return true;
}

bool LuauHost::hasNightLightWatchCallback(int callbackRef) const {
  return m_nightLightWatchCallbackRefs.contains(callbackRef);
}

bool LuauHost::callNightLightWatchCallback(
    int callbackRef, const scripting::ScriptNightLightState& state, std::chrono::milliseconds budget
) {
  if (m_thread == nullptr || !m_nightLightWatchCallbackRefs.contains(callbackRef)) {
    return false;
  }
  lua_getref(m_thread, callbackRef);
  if (!lua_isfunction(m_thread, -1)) {
    lua_pop(m_thread, 1);
    return false;
  }
  pushNightLightState(m_thread, state);
  return callWithBudget("night light watch callback", 1, 0, budget);
}

bool LuauHost::scriptCopyToClipboard(std::string text, std::string mimeType) {
  if (m_scriptContext == nullptr || text.empty() || mimeType.empty()) {
    return false;
  }
  m_scriptContext->sideEffects.push_back(
      {.kind = scripting::ScriptSideEffectKind::CopyToClipboard, .title = std::move(text), .body = std::move(mimeType)}
  );
  return true;
}

bool LuauHost::scriptClipboardCopyEntry(std::string storageId) {
  if (m_scriptContext == nullptr || storageId.empty()) {
    return false;
  }
  m_scriptContext->sideEffects.push_back(
      {.kind = scripting::ScriptSideEffectKind::ClipboardCopyEntry, .title = std::move(storageId), .hostId = m_hostId}
  );
  return true;
}

bool LuauHost::scriptClipboardEntryText(std::string storageId, int callbackRef) {
  if (m_scriptContext == nullptr
      || storageId.empty()
      || callbackRef <= LUA_REFNIL
      || m_asyncFileCallbackRefs.size() >= kMaxAsyncFileReadsPerHost) {
    return false;
  }
  m_asyncFileCallbackRefs.insert(callbackRef);
  m_scriptContext->sideEffects.push_back(
      {.kind = scripting::ScriptSideEffectKind::ClipboardEntryText,
       .title = std::move(storageId),
       .hostId = m_hostId,
       .callbackRef = callbackRef}
  );
  return true;
}

std::optional<std::string> LuauHost::scriptFocusedOutputName() const {
  if (m_scriptContext == nullptr || m_scriptContext->snapshot.focusedOutputName.empty()) {
    return std::nullopt;
  }
  return m_scriptContext->snapshot.focusedOutputName;
}

void LuauHost::beginBudget(std::string_view name, std::chrono::milliseconds budget) {
  m_currentCallName = std::string(name);
  m_callCpuDeadline = threadCpuTime() + std::max(budget, std::chrono::milliseconds(1));
  m_lastCallTimedOut = false;
  m_budgetCrossedIn.clear();
  m_budgetActive = true;
}

void LuauHost::endBudget() { m_budgetActive = false; }

void LuauHost::logCallFailure(std::string_view name, std::string_view error) {
  if (m_muteErrors) {
    return;
  }
  // A misbehaving script fails on every tick. Log the first occurrence of a failure,
  // then collapse repeats into a count. The key is (callback, message): the same text
  // raised from update() and from onClick() are different facts and both get logged.
  const auto now = std::chrono::steady_clock::now();
  if (name == m_lastLoggedCall && error == m_lastLoggedError && now - m_lastLoggedErrorAt < kCallFailureLogWindow) {
    ++m_suppressedCallFailures;
    return;
  }
  if (m_suppressedCallFailures > 0) {
    kLog.error(
        "plugin {}: {} more identical failures from '{}' suppressed", m_runtimeName, m_suppressedCallFailures,
        m_lastLoggedCall.empty() ? "(unknown)" : m_lastLoggedCall
    );
    m_suppressedCallFailures = 0;
  }
  m_lastLoggedCall = name;
  m_lastLoggedError = error;
  m_lastLoggedErrorAt = now;
  kLog.error(
      "plugin {}: call to '{}' failed: {}", m_runtimeName, name.empty() ? "(unknown)" : name,
      error.empty() ? "(no error)" : error
  );
}

bool LuauHost::callWithBudget(const char* name, int args, int results, std::chrono::milliseconds budget) {
  beginBudget(name != nullptr ? name : "(unknown)", budget);
  int rc = lua_pcall(m_thread, args, results, 0);
  endBudget();
  if (rc != 0) {
    const char* err = lua_tostring(m_thread, -1);
    m_lastError = err != nullptr ? err : "";
    logCallFailure(name != nullptr ? name : "", m_lastError);
    lua_pop(m_thread, 1);
    return false;
  }
  m_lastError.clear();
  return true;
}

bool LuauHost::callGlobalInternal(const char* name, int args, std::chrono::milliseconds budget) {
  return callWithBudget(name, args, 0, budget);
}

std::vector<std::filesystem::path> LuauHost::loadedModulePaths() const {
  std::vector<std::filesystem::path> paths;
  paths.reserve(m_modulePaths.size());
  for (const auto& path : m_modulePaths) {
    paths.emplace_back(path);
  }
  std::ranges::sort(paths);
  return paths;
}

std::filesystem::path LuauHost::requireBaseDir(lua_State* L) const {
  // Level 1 is the caller of this C function. Its environment is the module env we
  // installed in pushRequiredModule() (or the thread globals, for the entry chunk).
  lua_Debug ar;
  if (lua_getinfo(L, 1, "f", &ar) == 0) {
    return m_pluginDir;
  }
  std::filesystem::path base = m_pluginDir;
  lua_getfenv(L, -1);
  if (lua_getmetatable(L, -1) != 0) {
    // The metatable is a plain table we own, so this raw-equivalent read cannot
    // re-enter __index.
    lua_getfield(L, -1, kModuleDirKey);
    if (const char* dir = lua_tostring(L, -1); dir != nullptr) {
      base = dir;
    }
    lua_pop(L, 2);
  }
  lua_pop(L, 2);
  return base;
}

int LuauHost::luauRequire(lua_State* L) {
  size_t requestLen = 0;
  const char* request = luaL_checklstring(L, 1, &requestLen);
  auto* host = hostForState(L);
  if (host == nullptr) {
    lua_pushliteral(L, "require: no plugin host");
    lua_error(L);
    return 0;
  }

  // Scoped so no non-trivial local is alive across the lua_error() longjmp below.
  bool loaded = false;
  {
    std::string error;
    loaded = host->pushRequiredModule(L, std::string_view(request, requestLen), error);
    if (!loaded) {
      lua_pushlstring(L, error.data(), error.size());
    }
  }
  if (!loaded) {
    lua_error(L);
    return 0;
  }
  return 1;
}

bool LuauHost::pushRequiredModule(lua_State* L, std::string_view request, std::string& error) {
  if ((!request.starts_with("./") && !request.starts_with("../"))
      || std::filesystem::path(request).extension() != ".luau") {
    error = "require path must be relative and end in .luau";
    return false;
  }

  std::error_code pathError;
  const std::filesystem::path resolved =
      std::filesystem::absolute(requireBaseDir(L) / request, pathError).lexically_normal();
  if (pathError) {
    error = "require: cannot resolve '" + std::string(request) + "': " + pathError.message();
    return false;
  }
  // Canonical so two spellings of one file (or a symlink and its target) share a
  // cache slot and a single file watch. A path that does not exist has no canonical
  // form, which is the missing-module error below.
  const std::filesystem::path modulePath = std::filesystem::canonical(resolved, pathError);
  if (pathError) {
    error = "require: cannot open '" + resolved.string() + "'";
    return false;
  }
  const std::string moduleKey = modulePath.string();

  if (const auto cached = m_moduleCache.find(moduleKey); cached != m_moduleCache.end()) {
    lua_getref(L, cached->second);
    return true;
  }
  if (const auto cycle = std::ranges::find(m_moduleStack, moduleKey); cycle != m_moduleStack.end()) {
    std::ostringstream chain;
    chain << "circular require: ";
    for (auto it = cycle; it != m_moduleStack.end(); ++it) {
      chain << *it << " -> ";
    }
    chain << moduleKey;
    error = std::move(chain).str();
    return false;
  }

  std::ifstream file(modulePath, std::ios::binary);
  if (!file) {
    error = "require: cannot open '" + moduleKey + "'";
    return false;
  }
  std::ostringstream sourceStream;
  sourceStream << file.rdbuf();
  const std::string source = std::move(sourceStream).str();

  const int initialTop = lua_gettop(L);
  m_moduleStack.emplace_back(moduleKey);
  // Unwinds the cycle-detection stack on every exit path, including the C++ exception
  // a memory-ceiling failure throws out of the Lua C API calls below.
  const ScopeExit popModule([this] { m_moduleStack.pop_back(); });

  size_t bytecodeSize = 0;
  // Owned: the Lua C API calls below can throw the memory-ceiling exception this function
  // documents, and the buffer must not outlive the load in a require chain.
  std::unique_ptr<char, decltype(&std::free)> bytecode(
      luau_compile(source.data(), source.size(), nullptr, &bytecodeSize), &std::free
  );
  if (!bytecode) {
    error = "require: failed to compile '" + moduleKey + "'";
    return false;
  }

  // The restore guard below pushes without growing the stack, and it runs while that
  // exception may be in flight, so reserve what it needs before anything else is on the
  // stack.
  if (!lua_checkstack(L, 8)) {
    error = "require: not enough VM stack to load '" + moduleKey + "'";
    return false;
  }

  // Private globals for the module: writes land here, reads fall through to the
  // shared sandboxed globals, and _G is the module env (see docs/user/plugins/
  // development/entries.mdx). The directory rides on the metatable so require() in any
  // function closed over this env resolves lexically, whenever it runs.
  //
  // Luau only trusts its load-time global/builtin resolution cache when the closure's env
  // is marked safe, and resolves it against the loading thread's globals; installing the
  // module env there and marking it safe gives modules the same fast paths (LOP_GETIMPORT,
  // LOP_FASTCALL*) the entry chunk gets from luaL_sandboxthread, instead of a metatable
  // lookup per global access. A module that names the global _G keeps that table (the env
  // itself) writable and readable under a name the cache can't account for, so it must stay
  // unsafe. Token match, not substring, so e.g. MERGE_GAP doesn't cost a module its fast path.
  const auto namesTheModuleEnv = [](std::string_view src) {
    const auto isIdentifierChar = [](unsigned char c) {
      return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
    };
    for (std::size_t at = src.find("_G"); at != std::string_view::npos; at = src.find("_G", at + 1)) {
      const bool startsToken = at == 0 || !isIdentifierChar(static_cast<unsigned char>(src[at - 1]));
      const bool endsToken = at + 2 >= src.size() || !isIdentifierChar(static_cast<unsigned char>(src[at + 2]));
      if (startsToken && endsToken) {
        return true;
      }
    }
    return false;
  };
  const bool envCacheable = !namesTheModuleEnv(source);

  const std::string moduleDir = modulePath.parent_path().string();
  lua_newtable(L);
  lua_pushvalue(L, -1);
  lua_setfield(L, -2, "_G");
  lua_newtable(L);
  lua_pushvalue(L, LUA_GLOBALSINDEX);
  lua_setfield(L, -2, "__index");
  lua_pushlstring(L, moduleDir.data(), moduleDir.size());
  lua_setfield(L, -2, kModuleDirKey);
  lua_setreadonly(L, -1, true);
  lua_setmetatable(L, -2);
  if (envCacheable) {
    lua_setsafeenv(L, -1, true);
  }

  const int envIndex = lua_gettop(L);
  lua_pushthread(L);
  lua_pushvalue(L, envIndex);
  lua_setfenv(L, -2); // thread globals = env, for the load
  lua_pop(L, 1);

  int loadResult = 0;
  {
    // Puts the thread globals back on every exit, including the C++ exception a
    // memory-ceiling failure throws out of the loader.
    const ScopeExit restoreThreadGlobals([&] {
      lua_pushthread(L);
      lua_getmetatable(L, envIndex);
      lua_getfield(L, -1, "__index");
      lua_setfenv(L, -3);
      lua_pop(L, 2);
    });
    loadResult = luau_load(L, moduleKey.c_str(), bytecode.get(), bytecodeSize, 0);
    bytecode.reset(); // released as soon as the loader is done; the guards cover a throw
  }
  if (loadResult != 0) {
    const char* message = lua_tostring(L, -1);
    error = message != nullptr ? message : "module compilation failed";
    lua_settop(L, initialTop);
    return false;
  }

  // The loader closes the chunk and its nested functions over the thread globals, which
  // were the module env for the load, so the closure env is already right.
  lua_remove(L, envIndex);

  if (lua_pcall(L, 0, LUA_MULTRET, 0) != 0) {
    const char* message = lua_tostring(L, -1);
    error = message != nullptr ? message : "module execution failed";
    lua_settop(L, initialTop);
    return false;
  }

  const int resultCount = lua_gettop(L) - initialTop;
  if (resultCount != 1 || lua_isnil(L, -1)) {
    lua_settop(L, initialTop);
    error = "require: module '" + moduleKey + "' must return exactly one non-nil value";
    return false;
  }

  // Recorded only once the module is fully loaded, so a failed require never enters
  // the cache or the watch set.
  m_moduleCache.emplace(moduleKey, lua_ref(L, -1));
  m_modulePaths.insert(moduleKey);
  return true;
}

bool LuauHost::loadString(std::string_view chunkName, std::string_view source) {
  size_t bytecodeSize = 0;
  char* bytecode = luau_compile(source.data(), source.size(), nullptr, &bytecodeSize);
  std::string name(chunkName);
  if (!bytecode) {
    m_lastError = "failed to compile chunk '" + name + "'";
    kLog.error("plugin {}: luau_compile returned null for chunk '{}'", m_runtimeName, name);
    return false;
  }
  int loadResult = luau_load(m_thread, name.c_str(), bytecode, bytecodeSize, 0);
  std::free(bytecode);
  if (loadResult != 0) {
    const char* err = lua_tostring(m_thread, -1);
    m_lastError = err != nullptr ? err : "";
    kLog.error("plugin {}: luau_load failed for '{}': {}", m_runtimeName, name, err ? err : "(no error)");
    lua_pop(m_thread, 1);
    return false;
  }
  return true;
}

bool LuauHost::run() { return callWithBudget("chunk", 0, 0, std::chrono::milliseconds(100)); }

bool LuauHost::pushCallback(const char* name) {
  if (!std::string_view(name).starts_with(scripting::kUiHandlerPrefix)) {
    lua_getglobal(m_thread, name);
    return lua_isfunction(m_thread, -1);
  }
  // A handler of a superseded render is simply absent from the live table, so
  // the click lands on nil and the caller drops it.
  lua_getglobal(m_thread, scripting::kUiHandlerTable);
  if (!lua_istable(m_thread, -1)) {
    return false;
  }
  lua_getfield(m_thread, -1, name);
  lua_remove(m_thread, -2);
  return lua_isfunction(m_thread, -1);
}

bool LuauHost::hasGlobal(const char* name) {
  bool exists = pushCallback(name);
  lua_pop(m_thread, 1);
  return exists;
}

bool LuauHost::callGlobalWithBudget(const char* name, std::chrono::milliseconds budget) {
  if (!pushCallback(name)) {
    lua_pop(m_thread, 1);
    return false;
  }
  return callGlobalInternal(name, 0, budget);
}

bool LuauHost::callGlobalWithArgsAndBudget(
    const char* name, std::span<const scripting::ScriptArg> args, std::chrono::milliseconds budget
) {
  if (!pushCallback(name)) {
    lua_pop(m_thread, 1);
    return false;
  }
  for (const auto& arg : args) {
    std::visit(
        [this](const auto& value) {
          using T = std::decay_t<decltype(value)>;
          if constexpr (std::is_same_v<T, bool>) {
            lua_pushboolean(m_thread, value ? 1 : 0);
          } else if constexpr (std::is_same_v<T, double>) {
            lua_pushnumber(m_thread, value);
          } else {
            lua_pushlstring(m_thread, value.data(), value.size());
          }
        },
        arg
    );
  }
  return callGlobalInternal(name, static_cast<int>(args.size()), budget);
}
