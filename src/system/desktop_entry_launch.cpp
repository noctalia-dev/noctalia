#include "system/desktop_entry_launch.h"

#include "core/log.h"
#include "system/desktop_entry.h"
#include "system/process.h"
#include "system/terminal_launch.h"
#include "util/file_utils.h"
#include "util/string_utils.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <gio/gio.h>
#include <map>
#include <mutex>
#include <sdbus-c++/sdbus-c++.h>
#include <string>
#include <utility>
#include <vector>

namespace {

  constexpr Logger kLog("desktop_entry_launch");

  std::string decodeDesktopStringValue(std::string_view value) {
    std::string result;
    result.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i) {
      if (value[i] == '\\' && i + 1 < value.size()) {
        const char next = value[i + 1];
        if (next == '\\' || next == 's' || next == 'n' || next == 't' || next == 'r') {
          // https://specifications.freedesktop.org/desktop-entry/latest/value-types.html
          // https://specifications.freedesktop.org/desktop-entry-spec/latest/exec-variables.html
          result += (next == 's') ? ' ' : (next == 'n') ? '\n' : (next == 't') ? '\t' : (next == 'r') ? '\r' : '\\';
          ++i;
          continue;
        }
        // Any other \X: remove the backslash, keep X
        result += next;
        ++i;
        continue;
      }
      result += value[i];
    }
    return result;
  }

  std::string stripFieldCodes(std::string_view exec) {
    std::string result;
    result.reserve(exec.size());
    for (std::size_t i = 0; i < exec.size(); ++i) {
      if (exec[i] == '%' && i + 1 < exec.size()) {
        const char next = exec[i + 1];
        if (next == 'f'
            || next == 'F'
            || next == 'u'
            || next == 'U'
            || next == 'd'
            || next == 'D'
            || next == 'n'
            || next == 'N'
            || next == 'i'
            || next == 'c'
            || next == 'k') {
          ++i;
          if (i + 1 < exec.size() && exec[i + 1] == ' ') {
            ++i;
          }
          continue;
        }
        if (next == '%') {
          result += '%';
          ++i;
          continue;
        }
      }
      result += exec[i];
    }

    while (!result.empty() && result.back() == ' ') {
      result.pop_back();
    }

    // Strip orphaned Flatpak @@ file-forwarding markers.
    for (std::size_t pos = 0;;) {
      pos = result.find("@@u", pos);
      if (pos == std::string::npos) {
        break;
      }
      std::size_t end = result.find("@@", pos + 3);
      if (end == std::string::npos) {
        break;
      }
      bool onlyWhitespace = true;
      for (std::size_t j = pos + 3; j < end; ++j) {
        if (result[j] != ' ') {
          onlyWhitespace = false;
          break;
        }
      }
      if (onlyWhitespace) {
        result.erase(pos, end + 2 - pos);
      } else {
        pos = end + 2;
      }
    }

    return result;
  }

  bool isEnvAssignment(std::string_view arg) {
    const auto eq = arg.find('=');
    if (eq == std::string_view::npos || eq == 0 || std::isdigit(static_cast<unsigned char>(arg.front())) != 0) {
      return false;
    }
    return std::ranges::all_of(arg.substr(0, eq), [](unsigned char c) { return std::isalnum(c) != 0 || c == '_'; });
  }

  std::string appNameOrDefault(std::string_view appName) {
    return appName.empty() ? "desktop-entry" : std::string(appName);
  }

  // Expands `~` in the program path and prefixes `env` when the argv starts with VAR=value.
  std::optional<desktop_entry_launch::PreparedCommand> finalizeArgs(std::vector<std::string> args) {
    const auto program = std::ranges::find_if_not(args, isEnvAssignment);
    if (program == args.end()) {
      return std::nullopt;
    }
    if (program->contains('/')) {
      *program = FileUtils::expandUserPath(*program).string();
    }
    if (program != args.begin()) {
      args.insert(args.begin(), "env");
    }
    return desktop_entry_launch::PreparedCommand{std::move(args)};
  }

  // Resolves whether this launch really goes through systemd, warning once when the option is set
  // but the shell is not itself a systemd user unit: apps would then be moved out of the login
  // session the shell lives in.
  bool effectiveRunAsSystemdService(const desktop_entry_launch::LaunchOptions& options) {
    if (!options.runAsSystemdService) {
      return false;
    }
    if (process::runningUnderSystemdUserManager()) {
      return true;
    }
    static std::once_flag warnOnce;
    std::call_once(warnOnce, [] {
      kLog.warn(
          "launch_apps_as_systemd_services is enabled but Noctalia is not running under the systemd user "
          "manager (no uwsm or systemd user service); launching apps directly"
      );
    });
    return false;
  }

  std::string dbusObjectPathForAppId(std::string_view appId) {
    std::string path;
    path.reserve(appId.size() + 1);
    path.push_back('/');
    for (const char c : appId) {
      path.push_back(c == '.' ? '/' : c);
    }
    return path;
  }

  std::map<std::string, sdbus::Variant> dbusPlatformData(const std::string& activationToken) {
    std::map<std::string, sdbus::Variant> platformData;
    if (!activationToken.empty()) {
      platformData.emplace("desktop-startup-id", sdbus::Variant{activationToken});
      platformData.emplace("activation-token", sdbus::Variant{activationToken});
    }
    return platformData;
  }

  // Prefer D-Bus only when the app is already on the bus (focus / hand off).
  bool tryDbusActivation(const desktop_entry_launch::LaunchOptions& options) {
    if (!options.dbusActivatable || options.dbusAppId.empty() || !options.customCommand.empty()) {
      return false;
    }

    try {
      auto connection = sdbus::createSessionBusConnection();
      constexpr auto kProbeTimeout = std::chrono::milliseconds(200);
      constexpr auto kActivateTimeout = std::chrono::milliseconds(500);
      constexpr auto kIface = "org.freedesktop.Application";

      auto dbus = sdbus::createProxy(
          *connection, sdbus::ServiceName{"org.freedesktop.DBus"}, sdbus::ObjectPath{"/org/freedesktop/DBus"}
      );
      bool hasOwner = false;
      dbus->callMethod("NameHasOwner")
          .onInterface("org.freedesktop.DBus")
          .withTimeout(kProbeTimeout)
          .withArguments(options.dbusAppId)
          .storeResultsTo(hasOwner);
      if (!hasOwner) {
        return false;
      }

      auto proxy = sdbus::createProxy(
          *connection, sdbus::ServiceName{options.dbusAppId},
          sdbus::ObjectPath{dbusObjectPathForAppId(options.dbusAppId)}
      );
      auto platformData = dbusPlatformData(options.activationToken);

      if (options.desktopActionId.empty()) {
        proxy->callMethod("Activate").onInterface(kIface).withTimeout(kActivateTimeout).withArguments(platformData);
      } else {
        proxy->callMethod("ActivateAction")
            .onInterface(kIface)
            .withTimeout(kActivateTimeout)
            .withArguments(options.desktopActionId, std::vector<sdbus::Variant>{}, platformData);
      }
      return true;
    } catch (const sdbus::Error& error) {
      kLog.debug(
          "dbus activation failed for '{}' (action='{}'): {}; falling back to Exec", options.dbusAppId,
          options.desktopActionId, error.what()
      );
      return false;
    } catch (const std::exception& error) {
      kLog.debug("dbus activation failed for '{}': {}; falling back to Exec", options.dbusAppId, error.what());
      return false;
    }
  }

  bool launchPrepared(
      const std::vector<std::string>& args, std::string_view appName, std::string_view appDisplayName,
      std::string_view workingDir, const desktop_entry_launch::LaunchOptions& options, bool runAsSystemdService
  ) {
    if (runAsSystemdService) {
      return process::runAsyncAsSystemdService(
          args, appNameOrDefault(appName), appDisplayName, options.activationToken, std::string(workingDir)
      );
    }
    return process::runAsync(args, options.activationToken, std::string(workingDir));
  }

} // namespace

namespace desktop_entry_launch {

  std::optional<PreparedCommand> prepareCommand(std::string_view exec, bool terminal, const PrepareOptions& options) {
    const std::string decodedExec = decodeDesktopStringValue(exec);
    const std::string cleanExec = stripFieldCodes(decodedExec);
    std::vector<std::string> args;
    if (terminal) {
      auto prepared = terminal_launch::prepareCommand(
          cleanExec,
          terminal_launch::Options{
              .terminalCandidates = options.terminalCandidates,
              .useSystemTerminalDiscovery = options.useSystemTerminalDiscovery,
          }
      );
      if (!prepared.has_value()) {
        return std::nullopt;
      }
      args = std::move(*prepared);
    } else {
      args = StringUtils::splitExecWords(cleanExec);
    }
    return finalizeArgs(std::move(args));
  }

  std::optional<PreparedCommand> wrapCommand(std::string_view customCommand, const std::vector<std::string>& args) {
    constexpr std::string_view kPlaceholder = "$CMD";
    constexpr char kSplice = '\x01';
    if (!customCommand.contains(kPlaceholder)) {
      kLog.warn("Custom command does not contain '$CMD': '{}'", customCommand);
    }

    // Unquoted `$CMD` becomes a marker spliced as argv below; a quoted one becomes a shell-quoted
    // string, escaped for the quote it sits in so splitExecWords() hands it back unchanged.
    std::string joined;
    for (const auto& arg : args) {
      if (!joined.empty()) {
        joined += ' ';
      }
      joined += StringUtils::shellQuote(arg);
    }
    std::string command;
    bool inSingle = false;
    bool inDouble = false;
    for (std::size_t i = 0; i < customCommand.size(); ++i) {
      const char c = customCommand[i];
      if (customCommand.substr(i).starts_with(kPlaceholder)) {
        if (inSingle) {
          for (const char j : joined) {
            command += j == '\'' ? std::string_view(R"('"'"')") : std::string_view(&j, 1);
          }
        } else if (inDouble) {
          for (const char j : joined) {
            if (j == '"' || j == '`' || j == '$' || j == '\\') {
              command += '\\';
            }
            command += j;
          }
        } else {
          command += kSplice;
        }
        i += kPlaceholder.size() - 1;
        continue;
      }
      if (c == '\\' && inDouble && i + 1 < customCommand.size()) {
        command += c;
        command += customCommand[++i];
        continue;
      }
      if (c == '\'' && !inDouble) {
        inSingle = !inSingle;
      } else if (c == '"' && !inSingle) {
        inDouble = !inDouble;
      }
      command += c;
    }

    std::vector<std::string> wrapped;
    for (auto& token : StringUtils::splitExecWords(command)) {
      if (token == std::string_view(&kSplice, 1)) {
        wrapped.insert(wrapped.end(), args.begin(), args.end());
        continue;
      }
      for (std::size_t pos = 0; (pos = token.find(kSplice, pos)) != std::string::npos; pos += joined.size()) {
        token.replace(pos, 1, joined);
      }
      wrapped.push_back(std::move(token));
    }
    return finalizeArgs(std::move(wrapped));
  }

  bool launchDefaultForMimeType(std::string_view mimeType) {
    const std::string mimeTypeText(mimeType);
    GAppInfo* appInfo = g_app_info_get_default_for_type(mimeTypeText.c_str(), FALSE);
    if (appInfo == nullptr) {
      kLog.warn("no default application set for MIME type '{}'", mimeType);
      return false;
    }

    GError* error = nullptr;
    const bool launched = g_app_info_launch(appInfo, nullptr, nullptr, &error) == TRUE;
    if (!launched) {
      if (error != nullptr) {
        kLog.warn("failed to launch default application for MIME type '{}': {}", mimeType, error->message);
      } else {
        kLog.warn("failed to launch default application for MIME type '{}'", mimeType);
      }
    }
    if (error != nullptr) {
      g_error_free(error);
    }
    g_object_unref(appInfo);
    return launched;
  }

  namespace {

    // The custom command wraps the terminal, not the app inside it, so wrappers that hand the
    // process off (e.g. `niri msg action spawn -- $CMD`) still give the app a TTY.
    std::optional<PreparedCommand> prepareLaunch(std::string_view exec, bool terminal, std::string_view customCommand) {
      auto inner = prepareCommand(exec, terminal);
      if (!inner.has_value() || customCommand.empty()) {
        return inner;
      }
      return wrapCommand(customCommand, inner->args);
    }

  } // namespace

  bool launchEntry(const DesktopEntry& entry, const LaunchOptions& options) {
    LaunchOptions resolved = options;
    if (resolved.dbusAppId.empty()) {
      resolved.dbusAppId = entry.id;
    }
    if (!resolved.dbusActivatable) {
      resolved.dbusActivatable = entry.dbusActivatable;
    }
    resolved.desktopActionId.clear();

    if (tryDbusActivation(resolved)) {
      return true;
    }

    const bool runAsSystemdService = effectiveRunAsSystemdService(resolved);
    if (runAsSystemdService && !resolved.customCommand.empty()) {
      kLog.warn(
          "launch_apps_as_systemd_services and launch_apps_custom_command are mutually exclusive; ignoring custom "
          "command"
      );
    }
    const std::string customCommand = runAsSystemdService ? "" : resolved.customCommand;
    auto prepared = prepareLaunch(entry.exec, entry.terminal, customCommand);

    if (!prepared.has_value()) {
      kLog.warn("Failed to prepare launch command for desktop entry '{}'", entry.id.empty() ? entry.name : entry.id);
      return false;
    }

    const std::string appDisplayName = appNameOrDefault(entry.name);
    const std::string appName = !entry.id.empty() ? entry.id : appDisplayName;
    return launchPrepared(prepared->args, appName, appDisplayName, entry.workingDir, resolved, runAsSystemdService);
  }

  bool launchAction(
      const DesktopAction& action, std::string_view appName, std::string_view workingDir, bool terminal,
      const LaunchOptions& options
  ) {
    LaunchOptions resolved = options;
    if (resolved.dbusAppId.empty()) {
      resolved.dbusAppId = std::string(appName);
    }
    resolved.desktopActionId = action.id;

    if (tryDbusActivation(resolved)) {
      return true;
    }

    const bool runAsSystemdService = effectiveRunAsSystemdService(resolved);
    if (runAsSystemdService && !resolved.customCommand.empty()) {
      kLog.warn(
          "launch_apps_as_systemd_services and launch_apps_custom_command are mutually exclusive; ignoring custom "
          "command"
      );
    }
    const std::string customCommand = runAsSystemdService ? "" : resolved.customCommand;
    auto prepared = prepareLaunch(action.exec, terminal, customCommand);
    if (!prepared.has_value()) {
      kLog.warn(
          "Failed to prepare launch command for desktop action '{}'", action.id.empty() ? action.name : action.id
      );
      return false;
    }

    return launchPrepared(prepared->args, appName, action.appName, workingDir, resolved, runAsSystemdService);
  }

} // namespace desktop_entry_launch
