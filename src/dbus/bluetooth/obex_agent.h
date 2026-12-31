#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

class NotificationManager;
class SessionBus;

// Implements org.bluez.obex.Agent1 on the session bus to handle incoming
// OBEX file transfer authorization requests. When a remote device pushes a
// file, obexd calls AuthorizePush; we show an accept/reject notification and
// hold the D-Bus reply until the user responds.
//
// On transfer completion, files are moved from obexd's cache
// (~/.cache/obexd) to the configured root folder (e.g. ~/Downloads).
class ObexAgent {
public:
  using TransferCompleteCallback =
      std::function<void(std::string transferPath, std::string sourcePath, std::string targetPath)>;

  struct Config {
    std::string downloadPath = "~/Downloads";
    bool showProgress = true;
    bool autoAccept = false;
  };

  explicit ObexAgent(
      SessionBus& bus, NotificationManager& notificationManager, const std::string& rootPath, const Config& config
  );
  ~ObexAgent();

  ObexAgent(const ObexAgent&) = delete;
  ObexAgent& operator=(const ObexAgent&) = delete;

  void setTransferCompleteCallback(const TransferCompleteCallback& callback);
  // Applies new settings live (config hot reload) without dropping any
  // in-flight transfer or re-registering the agent with obexd.
  void setConfig(const Config& config);

  // Snapshot of transfers currently being received, for UI surfaces (control
  // center tab, bar widget) that must reflect live progress independently of
  // notification toasts.
  struct ActiveTransfer {
    std::string path; // D-Bus object path; pass to cancelTransfer()
    std::string name;
    std::uint64_t size = 0;
    std::uint64_t transferred = 0;
    bool authorized = false; // false while awaiting the user's decision
  };
  [[nodiscard]] std::vector<ActiveTransfer> activeTransfers() const;
  [[nodiscard]] std::string downloadPath() const;
  bool cancelTransfer(const std::string& path);
  // Fires whenever the active-transfer set or a progress percent changes.
  // Returns a token for removeChangeCallback().
  [[nodiscard]] int addChangeCallback(std::function<void()> callback);
  void removeChangeCallback(int token);

private:
  struct Impl;
  std::unique_ptr<Impl> m_impl;
};
