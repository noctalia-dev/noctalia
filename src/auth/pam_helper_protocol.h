#pragma once

// Wire format between the shell and noctalia-pam-helper.
//
// shell -> helper (stdin):  u8 version, u32 length, password bytes
// helper -> shell (stdout): u8 version, u8 Status, i32 PAM return code,
//                           u32 length, message bytes
//   (written on a private copy of stdout; the helper points fd 1 at /dev/null)
//
// The message carries the PAM_ERROR_MSG / PAM_TEXT_INFO text the stack sent
// (e.g. pam_faillock's lockout notice), at most kMaxMessageBytes.
//
// Both sides lead with kProtocolVersion so a running shell and a helper from
// a newer package fail cleanly instead of misreading each other. On a version
// mismatch the helper replies with its version only. The helper exits 0 on
// success, 1 on a reported failure and 2 on a protocol error.

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <unistd.h>

namespace pam_helper {

  constexpr std::uint8_t kProtocolVersion = 2;
  constexpr std::size_t kMaxPasswordBytes = 64 * 1024;
  constexpr std::size_t kMaxMessageBytes = 1024;

  enum class Status : std::uint8_t {
    Success = 0,
    Failed = 1,
    UserUnavailable = 2,
    StartFailed = 3,
  };

  constexpr Status kLastStatus = Status::StartFailed;

  constexpr int kExitSuccess = 0;
  constexpr int kExitFailure = 1;
  constexpr int kExitProtocolError = 2;

  [[nodiscard]] inline bool writeAll(int fd, const void* data, std::size_t len) {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    std::size_t remaining = len;
    while (remaining > 0) {
      const ssize_t n = ::write(fd, bytes, remaining);
      if (n > 0) {
        bytes += static_cast<std::size_t>(n);
        remaining -= static_cast<std::size_t>(n);
      } else if (n < 0 && errno == EINTR) {
        continue;
      } else {
        return false;
      }
    }
    return true;
  }

  [[nodiscard]] inline bool readAll(int fd, void* data, std::size_t len) {
    auto* bytes = static_cast<std::uint8_t*>(data);
    std::size_t remaining = len;
    while (remaining > 0) {
      const ssize_t n = ::read(fd, bytes, remaining);
      if (n > 0) {
        bytes += static_cast<std::size_t>(n);
        remaining -= static_cast<std::size_t>(n);
      } else if (n < 0 && errno == EINTR) {
        continue;
      } else {
        return false;
      }
    }
    return true;
  }

  // Cuts at kMaxMessageBytes without splitting a UTF-8 character.
  [[nodiscard]] inline bool writeReply(int fd, Status status, std::int32_t pamRc, std::string_view message) {
    std::size_t len = message.size();
    if (len > kMaxMessageBytes) {
      len = kMaxMessageBytes;
      while (len > 0 && (static_cast<std::uint8_t>(message[len]) & 0xC0U) == 0x80U) {
        --len;
      }
    }
    const auto wireLen = static_cast<std::uint32_t>(len);
    return writeAll(fd, &kProtocolVersion, sizeof(kProtocolVersion))
        && writeAll(fd, &status, sizeof(status))
        && writeAll(fd, &pamRc, sizeof(pamRc))
        && writeAll(fd, &wireLen, sizeof(wireLen))
        && (len == 0 || writeAll(fd, message.data(), len));
  }

} // namespace pam_helper
