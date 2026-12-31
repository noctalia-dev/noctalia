#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct DesktopAction;
struct DesktopEntry;

namespace desktop_entry_launch {

  struct LaunchOptions {
    std::string activationToken;
    bool runAsSystemdService = false;
    std::string customCommand;
    // When true, try org.freedesktop.Application Activate/ActivateAction before Exec.
    bool dbusActivatable = false;
    // When true, skip D-Bus Activate in launchEntry and run the Exec command directly.
    bool suppressDbusActivation = false;
    // Desktop-file id (stem) used as the D-Bus well-known name; required when dbusActivatable.
    std::string dbusAppId;
    // Empty → Activate; otherwise ActivateAction(action_name, ...).
    std::string desktopActionId;
  };

  struct PrepareOptions {
    std::vector<std::string> terminalCandidates;
    bool useSystemTerminalDiscovery = true;
  };

  struct PreparedCommand {
    std::vector<std::string> args;
  };

  std::optional<PreparedCommand>
  prepareCommand(std::string_view exec, bool terminal, const PrepareOptions& options = {});

  // Wraps prepared argv in launch_apps_custom_command: a bare `$CMD` splices the argv, a quoted
  // `$CMD` (e.g. `sh -c "$CMD"`) becomes one shell-quoted string.
  std::optional<PreparedCommand> wrapCommand(std::string_view customCommand, const std::vector<std::string>& args);

  // Launches the configured MIME handler without passing a file or URI.
  [[nodiscard]] bool launchDefaultForMimeType(std::string_view mimeType);

  [[nodiscard]] bool launchEntry(const DesktopEntry& entry, const LaunchOptions& options = {});

  [[nodiscard]] bool launchAction(
      const DesktopAction& action, std::string_view appName, std::string_view workingDir, bool terminal,
      const LaunchOptions& options = {}
  );

} // namespace desktop_entry_launch
