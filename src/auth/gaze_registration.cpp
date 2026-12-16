#include "auth/gaze_registration.h"

#include "core/log.h"
#include "dbus/system_bus.h"

#include <exception>
#include <optional>
#include <sdbus-c++/Error.h>
#include <sdbus-c++/IConnection.h>
#include <sdbus-c++/IProxy.h>
#include <sdbus-c++/Types.h>

namespace {
  constexpr Logger kLog("gaze");

  constexpr auto kGazeName = "com.gundulabs.Gaze";
  const sdbus::ServiceName kGazeBusName{kGazeName};
  const sdbus::ObjectPath kGazePath{"/com/gundulabs/Gaze"};
  constexpr auto kGazeInterface = "com.gundulabs.Gaze";
  constexpr auto kCallTimeoutUs = 2'000'000U;
} // namespace

GazeRegistration::GazeRegistration(SystemBus& bus) : m_bus(bus) {
  try {
    m_gaze = sdbus::createProxy(m_bus.connection(), kGazeBusName, kGazePath);
    m_busDaemon = sdbus::createProxy(
        m_bus.connection(), sdbus::ServiceName{"org.freedesktop.DBus"}, sdbus::ObjectPath{"/org/freedesktop/DBus"}
    );
    m_busDaemon->uponSignal("NameOwnerChanged")
        .onInterface("org.freedesktop.DBus")
        .call([this](const std::string& name, const std::string& /*oldOwner*/, const std::string& newOwner) {
          if (name == kGazeName && !newOwner.empty()) {
            registerAll();
          }
        });
  } catch (const std::exception& e) {
    kLog.warn("gaze registration disabled: {}", e.what());
    m_gaze.reset();
    m_busDaemon.reset();
  }
}

GazeRegistration::~GazeRegistration() = default;

bool GazeRegistration::gazePresent() const {
  try {
    return m_bus.nameHasOwner(kGazeName);
  } catch (const std::exception&) {
    return false;
  }
}

void GazeRegistration::setServiceWanted(const std::string& service, bool wanted) {
  if (m_gaze == nullptr || service.empty()) {
    return;
  }
  if (wanted) {
    if (m_wanted.insert(service).second && gazePresent()) {
      sendAdd(service);
    }
  } else if (m_wanted.erase(service) > 0 && gazePresent()) {
    sendRemove(service);
  }
}

void GazeRegistration::registerAll() {
  for (const std::string& service : m_wanted) {
    sendAdd(service);
  }
}

void GazeRegistration::sendAdd(const std::string& service) {
  try {
    m_gaze->callMethodAsync("AddPamInternal")
        .onInterface(kGazeInterface)
        .withArguments(service)
        .withTimeout(kCallTimeoutUs)
        .uponReplyInvoke([service](std::optional<sdbus::Error> error) {
          if (error.has_value()) {
            kLog.warn("AddPamInternal({}) failed: {}", service, error->what());
          } else {
            kLog.info("registered PAM service {} as internal", service);
          }
        });
  } catch (const std::exception& e) {
    kLog.warn("AddPamInternal({}) failed: {}", service, e.what());
  }
}

void GazeRegistration::sendRemove(const std::string& service) {
  try {
    m_gaze->callMethodAsync("RemovePamInternal")
        .onInterface(kGazeInterface)
        .withArguments(service)
        .withTimeout(kCallTimeoutUs)
        .uponReplyInvoke([service](std::optional<sdbus::Error> error) {
          if (error.has_value()) {
            kLog.warn("RemovePamInternal({}) failed: {}", service, error->what());
          }
        });
  } catch (const std::exception& e) {
    kLog.warn("RemovePamInternal({}) failed: {}", service, e.what());
  }
}
