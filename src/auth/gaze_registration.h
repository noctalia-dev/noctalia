#pragma once

#include <memory>
#include <set>
#include <string>

class SystemBus;

namespace sdbus {
  class IProxy;
}

// Registers PAM services with gazed as internal, so pam_gaze sends tokens (auth/gaze_protocol.h)
// instead of text. Registrations are re-sent whenever gazed appears on the bus.
class GazeRegistration {
public:
  explicit GazeRegistration(SystemBus& bus);
  ~GazeRegistration();

  GazeRegistration(const GazeRegistration&) = delete;
  GazeRegistration& operator=(const GazeRegistration&) = delete;

  void setServiceWanted(const std::string& service, bool wanted);

private:
  void registerAll();
  void sendAdd(const std::string& service);
  void sendRemove(const std::string& service);
  bool gazePresent() const;

  SystemBus& m_bus;
  std::unique_ptr<sdbus::IProxy> m_gaze;
  std::unique_ptr<sdbus::IProxy> m_busDaemon;
  std::set<std::string> m_wanted;
};
