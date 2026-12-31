#pragma once

#include <string_view>

namespace gaze {

  inline constexpr std::string_view kRequireConfirmation = "GAZE_REQUIRE_CONFIRMATION";
  inline constexpr std::string_view kConfirmed = "GAZE_CONFIRMED";
  inline constexpr std::string_view kCancel = "GAZE_CANCEL";

  enum class Message {
    None,
    LookCamera,
    LookOrPassword,
    FaceVerified,
    RequireConfirmation,
    NotRecognized,
    NotDetected,
    TooDark,
    TimedOut,
    Unavailable,
    Unknown,
  };

  [[nodiscard]] constexpr std::string_view trim(std::string_view text) noexcept {
    constexpr std::string_view kSpace = " \t\r\n";
    const auto first = text.find_first_not_of(kSpace);
    if (first == std::string_view::npos) {
      return {};
    }
    return text.substr(first, text.find_last_not_of(kSpace) - first + 1);
  }

  [[nodiscard]] constexpr Message classify(std::string_view text) noexcept {
    text = trim(text);
    if (text == kRequireConfirmation) {
      return Message::RequireConfirmation;
    }
    if (!text.starts_with("GAZE_MSG_")) {
      return Message::None;
    }
    if (text == "GAZE_MSG_LOOK_OR_PASSWORD") {
      return Message::LookOrPassword;
    }
    if (text.starts_with("GAZE_MSG_LOOK")) {
      return Message::LookCamera;
    }
    if (text == "GAZE_MSG_FACE_VERIFIED") {
      return Message::FaceVerified;
    }
    if (text == "GAZE_MSG_FACE_NOT_RECOGNIZED") {
      return Message::NotRecognized;
    }
    if (text == "GAZE_MSG_FACE_NOT_DETECTED") {
      return Message::NotDetected;
    }
    if (text == "GAZE_MSG_FACE_TOO_DARK") {
      return Message::TooDark;
    }
    if (text == "GAZE_MSG_FACE_TIMED_OUT") {
      return Message::TimedOut;
    }
    if (text == "GAZE_MSG_FACE_UNAVAILABLE") {
      return Message::Unavailable;
    }
    return Message::Unknown;
  }

  [[nodiscard]] constexpr bool isConfirmationRequest(std::string_view text) noexcept {
    return classify(text) == Message::RequireConfirmation;
  }

} // namespace gaze
