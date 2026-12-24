#pragma once

#include "auth/gaze_protocol.h"
#include "i18n/i18n.h"

#include <string>
#include <string_view>

namespace gaze {

  [[nodiscard]] inline std::string localize(std::string_view text) {
    switch (classify(text)) {
    case Message::None:
      return std::string(text);
    case Message::LookCamera:
      return i18n::tr("auth.gaze.look-camera");
    case Message::LookOrPassword:
      return i18n::tr("auth.gaze.look-or-password");
    case Message::FaceVerified:
      return i18n::tr("auth.gaze.face-verified");
    case Message::RequireConfirmation:
      return i18n::tr("auth.gaze.confirm");
    case Message::NotRecognized:
      return i18n::tr("auth.gaze.not-recognized");
    case Message::NotDetected:
      return i18n::tr("auth.gaze.not-detected");
    case Message::TooDark:
      return i18n::tr("auth.gaze.too-dark");
    case Message::TimedOut:
      return i18n::tr("auth.gaze.timed-out");
    case Message::Unavailable:
      return i18n::tr("auth.gaze.unavailable");
    case Message::Unknown:
      break;
    }
    return i18n::tr("auth.gaze.failed");
  }

} // namespace gaze
