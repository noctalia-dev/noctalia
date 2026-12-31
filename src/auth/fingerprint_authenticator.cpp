#include "auth/fingerprint_authenticator.h"

#include "core/log.h"
#include "dbus/system_bus.h"
#include "i18n/i18n.h"

#include <chrono>
#include <map>
#include <optional>
#include <sdbus-c++/Error.h>
#include <sdbus-c++/IConnection.h>
#include <sdbus-c++/IProxy.h>
#include <sdbus-c++/Types.h>
#include <string>
#include <utility>

namespace {
  constexpr Logger kLog("fingerprint");

  const sdbus::ServiceName kFprintBusName{"net.reactivated.Fprint"};
  const sdbus::ObjectPath kManagerPath{"/net/reactivated/Fprint/Manager"};
  constexpr auto kManagerInterface = "net.reactivated.Fprint.Manager";
  constexpr auto kDeviceInterface = "net.reactivated.Fprint.Device";
  constexpr auto kPropertiesInterface = "org.freedesktop.DBus.Properties";

  const sdbus::ServiceName kLoginBusName{"org.freedesktop.login1"};
  const sdbus::ObjectPath kLoginPath{"/org/freedesktop/login1"};
  constexpr auto kLoginManagerInterface = "org.freedesktop.login1.Manager";

  constexpr auto kActivityRetryInterval = std::chrono::seconds(30);
  // Non-matching fingerprints per lock, as pam_fprintd's default max-tries.
  constexpr int kMaxMismatches = 3;
  // Reader errors tolerated per lock before giving up on it.
  constexpr int kMaxDeviceErrors = 2;
  // Synchronous calls into fprintd run on the UI thread: never let one hang.
  constexpr auto kSyncCallTimeout = std::chrono::seconds(1);
  constexpr auto kRetryDelay = std::chrono::milliseconds(250);
  // After a resume, how long a PermissionDenied is blamed on the session not being active yet.
  constexpr auto kResumeWindow = std::chrono::seconds(5);
  constexpr auto kResumeRetryDelay = std::chrono::seconds(1);
  constexpr int kMaxResumeRetries = 3;
  // A greeter or another session may still be letting the reader go when this session gets the
  // seat back: a refused Claim is asked again a few times before giving up.
  constexpr auto kBusyRetryDelay = std::chrono::seconds(1);
  constexpr int kMaxBusyRetries = 5;

  enum class MatchResult {
    Invalid,
    NoMatch,
    Matched,
    Retry,
    SwipeTooShort,
    FingerNotCentered,
    RemoveAndRetry,
    Disconnected,
    UnknownError,
  };

  MatchResult decodeVerifyResult(const std::string& result) {
    static const std::map<std::string, MatchResult> kResults = {
        {"verify-no-match", MatchResult::NoMatch},
        {"verify-match", MatchResult::Matched},
        {"verify-retry-scan", MatchResult::Retry},
        {"verify-swipe-too-short", MatchResult::SwipeTooShort},
        {"verify-finger-not-centered", MatchResult::FingerNotCentered},
        {"verify-remove-and-retry", MatchResult::RemoveAndRetry},
        {"verify-disconnected", MatchResult::Disconnected},
        {"verify-unknown-error", MatchResult::UnknownError},
    };
    const auto it = kResults.find(result);
    return it == kResults.end() ? MatchResult::Invalid : it->second;
  }

  bool isRecoverableVerifyStartError(const sdbus::Error& error) {
    // Suspend/resume can drop the claim while the proxy survives, and a reader unplugged and
    // plugged back (or a restarted fprintd) comes back under a new object path: worth recreating
    // the proxy and claiming again. Other VerifyStart failures are permanent for this lock attempt.
    const auto& name = error.getName();
    return name == sdbus::Error::Name{"net.reactivated.Fprint.Error.ClaimDevice"}
    || name == sdbus::Error::Name{"net.reactivated.Fprint.Error.NoSuchDevice"}
    || name == sdbus::Error::Name{"org.freedesktop.DBus.Error.UnknownObject"}
    || name == sdbus::Error::Name{"org.freedesktop.DBus.Error.UnknownMethod"}
    || name == sdbus::Error::Name{"org.freedesktop.DBus.Error.ServiceUnknown"};
  }

  bool isAlreadyInUse(const sdbus::Error& error) {
    return error.getName() == sdbus::Error::Name{"net.reactivated.Fprint.Error.AlreadyInUse"};
  }

  // The reader has nothing to verify against, or this user may not use it: no retry will help.
  bool isPermanentVerifyStartError(const sdbus::Error& error) {
    const auto& name = error.getName();
    return name == sdbus::Error::Name{"net.reactivated.Fprint.Error.NoEnrolledPrints"}
    || name == sdbus::Error::Name{"net.reactivated.Fprint.Error.PermissionDenied"};
  }

  bool isPermissionDenied(const sdbus::Error& error) {
    return error.getName() == sdbus::Error::Name{"net.reactivated.Fprint.Error.PermissionDenied"};
  }
} // namespace

FingerprintAuthenticator::FingerprintAuthenticator(SystemBus& bus) : m_bus(bus) {
  try {
    m_loginManager = sdbus::createProxy(m_bus.connection(), kLoginBusName, kLoginPath);
    // on sleep, leave the device to fprintd; on resume, re-arm if still active
    m_loginManager->uponSignal("PrepareForSleep").onInterface(kLoginManagerInterface).call([this](bool sleeping) {
      if (!m_bus.isNameOwner(kLoginBusName, m_loginManager->getCurrentlyProcessedMessage().getSender())) {
        kLog.warn("ignoring PrepareForSleep signal not sent by logind");
        return;
      }
      m_sleeping = sleeping;
      if (sleeping) {
        // Do not call into fprintd here. It handles PrepareForSleep itself and has
        // already powered the sensor down; a call arriving after that never gets a
        // reply and blocks until logind freezes the session mid-transfer, leaving
        // the sensor with a stalled endpoint on resume. startVerify() already
        // refuses to run while m_sleeping, so only the re-arm state needs clearing.
        m_retryTimer.stop();
        m_verifying = false;
      } else {
        m_resumedAt = std::chrono::steady_clock::now();
        m_resumeRetries = 0;
        if (m_active && !m_abort) {
          startVerify(false);
        } else if (!m_active) {
          // stop() ran while asleep and left the claim alone: give it back now.
          releaseDevice();
        }
      }
    });
  } catch (const sdbus::Error& e) {
    kLog.debug("could not monitor PrepareForSleep: {}", e.what());
    m_loginManager.reset();
  }
}

FingerprintAuthenticator::~FingerprintAuthenticator() { stop(); }

auto FingerprintAuthenticator::parseVerifyResult(const std::string& result) {
  const auto match = decodeVerifyResult(result);
  m_disconnected = match == MatchResult::Disconnected;
  return match;
}

void FingerprintAuthenticator::retryOnActivity() {
  if (!m_active || m_sleeping || !m_abort || !m_disconnected) {
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  if (now < m_nextActivityRetry) {
    return;
  }
  // fprintd also reports its thermal cutoff as a disconnect. Repeated input must let the reader cool.
  m_nextActivityRetry = now + kActivityRetryInterval;
  armVerification();
}

void FingerprintAuthenticator::setAuthenticatedCallback(AuthenticatedCallback callback) {
  m_onAuthenticated = std::move(callback);
}

void FingerprintAuthenticator::setStatusCallback(StatusCallback callback) { m_onStatus = std::move(callback); }

void FingerprintAuthenticator::setStateCallback(StateCallback callback) { m_onState = std::move(callback); }

void FingerprintAuthenticator::beginLock() {
  stop();
  m_mismatches = 0;
  m_deviceErrors = 0;
  m_nextActivityRetry = {};
  m_sawDevice = false;
}

void FingerprintAuthenticator::start() {
  if (m_active) {
    return;
  }

  m_active = true;
  ++m_generation;
  if (m_mismatches >= kMaxMismatches) {
    // Restarted within the same lock: the budget is spent, so the reader stays with fprintd.
    m_abort = true;
    m_disconnected = false;
    emitState(FingerprintState::Exhausted);
    emitStatus(i18n::tr("auth.fingerprint.too-many-attempts"), true);
    return;
  }
  if (m_deviceErrors > kMaxDeviceErrors) {
    // Likewise for a reader that kept failing earlier in this lock.
    m_abort = true;
    m_disconnected = false;
    emitState(FingerprintState::Disconnected);
    emitStatus(i18n::tr("auth.fingerprint.error"), true);
    return;
  }
  if (m_orphanDevice != nullptr) {
    // The previous run's Claim is still unanswered: claiming again now would be refused while it
    // holds the reader. Arm once it is settled.
    m_armAfterOrphan = true;
    return;
  }
  armVerification();
}

void FingerprintAuthenticator::armVerification() {
  m_disconnected = false;
  m_abort = false;
  m_reclaimAttempted = false;
  // A fresh run of busy-reader retries each time: at start, and when local input tries again
  // (retryOnActivity, at most every kActivityRetryInterval) after the reader stayed someone else's.
  m_busyRetries = 0;
  if (m_sleeping) {
    return;
  }
  startVerify(false);
}

void FingerprintAuthenticator::stop() {
  m_retryTimer.stop();
  m_releaseTimer.stop();
  ++m_generation;
  m_active = false;
  m_verifying = false;
  m_armAfterOrphan = false;
  if (std::exchange(m_claiming, false) && m_device != nullptr && m_orphanDevice == nullptr) {
    // fprintd may already have handed us the reader without our having heard: keep the proxy until
    // the Claim is answered, and Release then if it was granted (settleOrphanClaim).
    m_orphanDevice = std::move(m_device);
    m_claimed = false;
    return;
  }
  // Release even after verify-disconnected: fprintd also reports libfprint's recoverable TOO_HOT
  // cutoff that way and keeps our claim until Release or until this long-lived connection closes.
  // Not while asleep, though: fprintd has powered the sensor down and would never answer. The
  // resume handler releases it.
  if (!m_sleeping) {
    releaseDevice();
  }
}

void FingerprintAuthenticator::settleOrphanClaim(bool claimed) {
  if (m_orphanDevice == nullptr) {
    return;
  }
  if (claimed) {
    // Sent now, ahead of any new Claim on this connection, so fprintd sees them in that order. No
    // reply is awaited: the proxy goes away right after.
    try {
      m_orphanDevice->callMethod("Release").onInterface(kDeviceInterface).dontExpectReply();
      kLog.info("released fingerprint device claimed after stop");
    } catch (const sdbus::Error& e) {
      kLog.debug("could not release fingerprint device: {}", e.what());
    }
  }
  // Still inside the proxy's own reply handler: destroy it afterwards.
  m_orphanTimer.start(std::chrono::milliseconds(1), [this] {
    m_orphanDevice.reset();
    if (std::exchange(m_armAfterOrphan, false) && m_active) {
      armVerification();
    }
  });
}

bool FingerprintAuthenticator::createDeviceProxy() {
  sdbus::ObjectPath path;
  try {
    auto manager = sdbus::createProxy(m_bus.connection(), kFprintBusName, kManagerPath);
    manager->callMethod("GetDefaultDevice")
        .onInterface(kManagerInterface)
        .withTimeout(kSyncCallTimeout)
        .storeResultsTo(path);
  } catch (const sdbus::Error& e) {
    kLog.info("no fprintd device available: {}", e.what());
    return false;
  }

  kLog.info("using fingerprint device {}", path.c_str());
  m_sawDevice = true;
  try {
    m_device = sdbus::createProxy(m_bus.connection(), kFprintBusName, path);
  } catch (const sdbus::Error& e) {
    kLog.warn("could not create device proxy: {}", e.what());
    m_device.reset();
    return false;
  }

  m_device->uponSignal("VerifyStatus").onInterface(kDeviceInterface).call([this](const std::string& result, bool done) {
    if (!m_bus.isNameOwner(kFprintBusName, m_device->getCurrentlyProcessedMessage().getSender())) {
      kLog.warn("ignoring VerifyStatus signal not sent by fprintd");
      return;
    }
    handleVerifyStatus(result, done);
  });

  m_device->uponSignal("PropertiesChanged")
      .onInterface(kPropertiesInterface)
      .call([this](
                const std::string& interfaceName, const std::map<std::string, sdbus::Variant>& changed,
                const std::vector<std::string>& /*invalidated*/
            ) {
        if (interfaceName != kDeviceInterface
            || !m_active
            || !m_verifying
            || m_sleeping
            || !m_bus.isNameOwner(kFprintBusName, m_device->getCurrentlyProcessedMessage().getSender())) {
          return;
        }
        const auto it = changed.find("finger-present");
        if (it == changed.end()) {
          return;
        }
        try {
          if (it->second.get<bool>()) {
            emitState(FingerprintState::FingerPresent);
            emitStatus(i18n::tr("auth.fingerprint.present"), false);
          }
        } catch (const sdbus::Error&) {
        }
      });

  return true;
}

void FingerprintAuthenticator::claimDevice() {
  if (m_device == nullptr || m_claiming) {
    return;
  }
  m_claiming = true;

  m_device->callMethodAsync("Claim")
      .onInterface(kDeviceInterface)
      .withArguments(std::string{})
      .uponReplyInvoke([this, generation = m_generation, device = m_device.get()](std::optional<sdbus::Error> e) {
        if (generation != m_generation) {
          // stop() came in between and kept this proxy (m_orphanDevice) for exactly this answer.
          if (device == m_orphanDevice.get()) {
            settleOrphanClaim(!e.has_value());
          }
          return;
        }
        m_claiming = false;
        if (e.has_value()) {
          kLog.info("could not claim fingerprint device: {}", e->what());
          m_verifying = false;
          if (retryAfterResume(*e, [this] { claimDevice(); })) {
            return;
          }
          emitState(FingerprintState::Unavailable);
          if (isAlreadyInUse(*e) && m_busyRetries < kMaxBusyRetries && m_active && !m_sleeping && !m_abort) {
            ++m_busyRetries;
            m_retryTimer.start(kBusyRetryDelay, [this] {
              if (m_active && !m_sleeping && !m_abort) {
                claimDevice();
              }
            });
            return;
          }
          if (isAlreadyInUse(*e)) {
            // Someone else kept the reader: let local input try again later (retryOnActivity), as
            // after a disconnect, rather than leave it unusable for the rest of this lock.
            m_abort = true;
            m_disconnected = true;
          }
          return;
        }
        kLog.info("claimed fingerprint device");
        m_claimed = true;
        if (m_active && !m_sleeping) {
          startVerify(false);
        }
      });
}

void FingerprintAuthenticator::startVerify(bool /*isRetry*/) {
  if (!m_active || m_sleeping || m_abort) {
    return;
  }
  if (m_orphanDevice != nullptr) {
    // A stopped run's Claim is still unanswered (a resume can get here before it is): a second
    // Claim now would race it. Arm once it is settled (settleOrphanClaim).
    m_armAfterOrphan = true;
    return;
  }
  m_verifying = true;

  if (m_device == nullptr) {
    if (!createDeviceProxy()) {
      m_verifying = false;
      emitState(FingerprintState::Unavailable);
      if (m_sawDevice) {
        // Unplugged since: local input looks again now and then (retryOnActivity).
        m_abort = true;
        m_disconnected = true;
      }
      return;
    }

    // "Ready" only once VerifyStart succeeds: the claim can still fail.
    claimDevice();
    return;
  }
  if (m_claiming) {
    return;
  }
  if (!m_claimed) {
    // The proxy outlived the claim: a Claim refused while someone else held the reader, or a
    // release. fprintd refuses VerifyStart from a client that holds no claim.
    claimDevice();
    return;
  }

  m_device->callMethodAsync("VerifyStart")
      .onInterface(kDeviceInterface)
      .withArguments(std::string{"any"})
      .uponReplyInvoke([this, generation = m_generation](std::optional<sdbus::Error> e) {
        if (generation != m_generation) {
          return;
        }
        if (e.has_value()) {
          kLog.info("could not start fingerprint verification: {}", e->what());
          m_verifying = false;
          // A claim dropped across suspend/resume makes VerifyStart fail with ClaimDevice; drop the
          // stale proxy and recreate+reclaim once. Destroying the proxy here would use-after-free
          // the async reply handler, so defer the reset until after it returns.
          if (!m_reclaimAttempted && m_active && !m_sleeping && !m_abort && isRecoverableVerifyStartError(*e)) {
            m_reclaimAttempted = true;
            m_retryTimer.start(kRetryDelay, [this] {
              // The claim went with the old proxy: a new Claim that fails leaves nothing to Release.
              m_claimed = false;
              m_device.reset();
              startVerify(false);
            });
            return;
          }
          if (retryAfterResume(*e, [this] { startVerify(false); })) {
            return;
          }
          emitState(FingerprintState::Unavailable);
          emitStatus({}, false); // issue loading: drop the status message
          if (isPermanentVerifyStartError(*e)) {
            // No enrolled prints: hold nothing for the rest of this run.
            m_abort = true;
            releaseLater();
          }
          return;
        }
        kLog.debug("fingerprint verification started");
        m_reclaimAttempted = false;
        emitState(FingerprintState::Ready);
        emitStatus(i18n::tr("auth.fingerprint.ready"), false);
      });
}

void FingerprintAuthenticator::stopVerify() {
  m_retryTimer.stop();
  m_verifying = false;
  if (m_device == nullptr) {
    return;
  }
  try {
    m_device->callMethod("VerifyStop").onInterface(kDeviceInterface).withTimeout(kSyncCallTimeout);
    kLog.debug("fingerprint verification stopped");
  } catch (const sdbus::Error& e) {
    kLog.debug("could not stop fingerprint verification: {}", e.what());
  }
}

void FingerprintAuthenticator::releaseDevice() {
  if (m_device == nullptr) {
    return;
  }
  // A failed Claim (another client holds the reader) leaves nothing of ours to give back.
  if (m_claimed) {
    try {
      m_device->callMethod("Release").onInterface(kDeviceInterface).withTimeout(kSyncCallTimeout);
      kLog.info("released fingerprint device");
    } catch (const sdbus::Error& e) {
      kLog.debug("could not release fingerprint device: {}", e.what());
    }
  }
  m_claimed = false;
  m_device.reset();
}

void FingerprintAuthenticator::handleVerifyStatus(const std::string& result, bool done) {
  // A status already queued when this verification was stopped or given up belongs to it: a late
  // match must not unlock, nor a late failure count or re-arm the reader.
  if (!m_active || !m_verifying || m_abort) {
    return;
  }
  if (m_sleeping) {
    stopVerify();
    return;
  }

  kLog.debug("verify status: {} (done={})", result, done);
  const MatchResult match = parseVerifyResult(result);

  bool retryInPlace = false;

  switch (match) {
  case MatchResult::Matched:
    stopVerify();
    if (m_onAuthenticated) {
      m_onAuthenticated();
    }
    return;
  case MatchResult::NoMatch:
    stopVerify();
    if (++m_mismatches >= kMaxMismatches) {
      emitState(FingerprintState::Exhausted);
      emitStatus(i18n::tr("auth.fingerprint.too-many-attempts"), true);
      m_abort = true;
      releaseLater();
    } else {
      emitState(FingerprintState::NoMatch);
      emitStatus(i18n::tr("auth.fingerprint.no-match"), true);
      m_retryTimer.start(kRetryDelay, [this] { startVerify(false); });
    }
    return;
  case MatchResult::Retry:
    retryInPlace = true;
    emitState(FingerprintState::Retry);
    emitStatus(i18n::tr("auth.fingerprint.retry"), false);
    break;
  case MatchResult::SwipeTooShort:
    retryInPlace = true;
    emitState(FingerprintState::Retry);
    emitStatus(i18n::tr("auth.fingerprint.swipe-too-short"), false);
    break;
  case MatchResult::FingerNotCentered:
    retryInPlace = true;
    emitState(FingerprintState::Retry);
    emitStatus(i18n::tr("auth.fingerprint.not-centered"), false);
    break;
  case MatchResult::RemoveAndRetry:
    retryInPlace = true;
    emitState(FingerprintState::Retry);
    emitStatus(i18n::tr("auth.fingerprint.remove-and-retry"), false);
    break;
  case MatchResult::Disconnected:
    stopVerify();
    m_abort = true;
    emitState(FingerprintState::Disconnected);
    emitStatus(i18n::tr("auth.fingerprint.disconnected"), true);
    return;
  case MatchResult::Invalid:
  case MatchResult::UnknownError:
    if (match == MatchResult::Invalid) {
      kLog.warn("unknown fingerprint verify status: {}", result);
    }
    stopVerify();
    // A reader error says nothing about the finger: its own budget, and no "did not match" cue.
    if (++m_deviceErrors > kMaxDeviceErrors) {
      emitState(FingerprintState::Disconnected);
      emitStatus(i18n::tr("auth.fingerprint.error"), true);
      m_abort = true;
      releaseLater();
    } else {
      emitState(FingerprintState::Retry);
      emitStatus(i18n::tr("auth.fingerprint.error"), true);
      m_retryTimer.start(kRetryDelay, [this] { startVerify(false); });
    }
    return;
  }

  // Placement guidance does not count as a failed match. If fprintd ended the verification with it,
  // start a new one; otherwise it keeps scanning.
  if (retryInPlace && done) {
    stopVerify();
    m_retryTimer.start(kRetryDelay, [this] { startVerify(false); });
  }
}

void FingerprintAuthenticator::emitStatus(const std::string& message, bool isError) {
  if (m_onStatus) {
    m_onStatus(message, isError);
  }
}

void FingerprintAuthenticator::emitState(FingerprintState state) {
  if (m_active && m_onState) {
    m_onState(state);
  }
}

bool FingerprintAuthenticator::retryAfterResume(const sdbus::Error& error, std::function<void()> retry) {
  if (!isPermissionDenied(error)
      || m_resumeRetries >= kMaxResumeRetries
      || std::chrono::steady_clock::now() - m_resumedAt > kResumeWindow
      || !m_active
      || m_sleeping
      || m_abort) {
    return false;
  }
  ++m_resumeRetries;
  kLog.info("fingerprint device not authorized yet after resume; retrying");
  m_retryTimer.start(kResumeRetryDelay, [this, generation = m_generation, retry = std::move(retry)] {
    if (generation == m_generation && m_active && !m_sleeping && !m_abort) {
      retry();
    }
  });
  return true;
}

void FingerprintAuthenticator::releaseLater() {
  m_releaseTimer.start(std::chrono::milliseconds(1), [this, generation = m_generation] {
    if (generation != m_generation || !m_abort) {
      return;
    }
    m_retryTimer.stop();
    m_verifying = false;
    releaseDevice();
  });
}
