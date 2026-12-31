#pragma once

#include <functional>
#include <memory>
#include <sdbus-c++/sdbus-c++.h>
#include <string_view>
#include <vector>

template <typename Reply> void sendReply(Reply&& reply) {
  try {
    reply();
  } catch (const sdbus::Error&) {
  }
}

class SystemBus {
public:
  SystemBus();

  sdbus::IConnection& connection() noexcept { return *m_connection; }
  bool connected() const noexcept { return m_connected; }
  void setDisconnectedCallback(std::function<void()> callback);
  void reconnect();
  void releaseClosedConnections() { m_closedConnections.clear(); }
  sdbus::IConnection::PollData getPollData();
  bool hasPendingEvents() const noexcept { return m_hasPendingEvents; }
  bool nameHasOwner(std::string_view name) const;
  // Whether systemd starts the unit at boot. False when systemd or the unit is missing.
  bool systemdUnitEnabled(std::string_view unit) const;
  bool isNameOwner(std::string_view name, std::string_view sender) const;
  void processPendingEvents();

private:
  void processPendingBatch();

  std::vector<std::unique_ptr<sdbus::IConnection>> m_closedConnections;
  std::unique_ptr<sdbus::IConnection> m_connection;
  std::function<void()> m_disconnectedCallback;
  bool m_connected = true;
  bool m_hasPendingEvents = false;
};
