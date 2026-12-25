#ifndef TE_IO_URING_STATUS_H_
#define TE_IO_URING_STATUS_H_

#include <cassert>
#include <cstdint>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>

namespace te::io_uring {

enum class StatusCode : std::uint8_t {
  kOk = 0,
  kInvalidArgument,
  kNotSupported,
  kPermissionDenied,
  kResourceExhausted,
  kNotFound,
  kAlreadyExists,
  kBusy,
  kCanceled,
  kTimedOut,
  kInterrupted,
  kBadFileDescriptor,
  kIoError,
  kSystemError,
};

constexpr const char* StatusCodeName(StatusCode code) noexcept {
  switch (code) {
    case StatusCode::kOk:
      return "OK";
    case StatusCode::kInvalidArgument:
      return "INVALID_ARGUMENT";
    case StatusCode::kNotSupported:
      return "NOT_SUPPORTED";
    case StatusCode::kPermissionDenied:
      return "PERMISSION_DENIED";
    case StatusCode::kResourceExhausted:
      return "RESOURCE_EXHAUSTED";
    case StatusCode::kNotFound:
      return "NOT_FOUND";
    case StatusCode::kAlreadyExists:
      return "ALREADY_EXISTS";
    case StatusCode::kBusy:
      return "BUSY";
    case StatusCode::kCanceled:
      return "CANCELED";
    case StatusCode::kTimedOut:
      return "TIMED_OUT";
    case StatusCode::kInterrupted:
      return "INTERRUPTED";
    case StatusCode::kBadFileDescriptor:
      return "BAD_FILE_DESCRIPTOR";
    case StatusCode::kIoError:
      return "IO_ERROR";
    case StatusCode::kSystemError:
      return "SYSTEM_ERROR";
  }
  return "UNKNOWN";
}

class Status {
 public:
  Status() noexcept = default;

  static Status Ok() noexcept { return Status{}; }

  static Status Error(StatusCode code, std::string message = {},
                      int sys_errno = 0) {
    assert(code != StatusCode::kOk);
    if (code == StatusCode::kOk) {
      code = StatusCode::kSystemError;
    }
    return Status(code, std::move(message), sys_errno);
  }

  static Status InvalidArgument(std::string message = {}, int sys_errno = 0) {
    return Error(StatusCode::kInvalidArgument, std::move(message), sys_errno);
  }

  static Status NotSupported(std::string message = {}, int sys_errno = 0) {
    return Error(StatusCode::kNotSupported, std::move(message), sys_errno);
  }

  static Status PermissionDenied(std::string message = {}, int sys_errno = 0) {
    return Error(StatusCode::kPermissionDenied, std::move(message), sys_errno);
  }

  bool ok() const noexcept { return code_ == StatusCode::kOk; }
  explicit operator bool() const noexcept { return ok(); }

  StatusCode code() const noexcept { return code_; }
  int sys_errno() const noexcept { return sys_errno_; }
  const std::string& message() const noexcept { return message_; }

  std::string ToString() const {
    if (ok()) {
      return "OK";
    }
    std::string out(StatusCodeName(code_));
    if (sys_errno_ != 0) {
      out += " (errno=" + std::to_string(sys_errno_) + ")";
    }
    if (!message_.empty()) {
      out += ": " + message_;
    }
    return out;
  }

 private:
  Status(StatusCode code, std::string message, int sys_errno)
      : code_(code), sys_errno_(sys_errno), message_(std::move(message)) {}

  StatusCode code_ = StatusCode::kOk;
  int sys_errno_ = 0;
  std::string message_;
};

template <typename T>
class StatusOr {
 public:
  StatusOr(const T& value) : value_(value) {}
  StatusOr(T&& value) noexcept(std::is_nothrow_move_constructible_v<T>)
      : value_(std::move(value)) {}

  StatusOr(const Status& status) : status_(NormalizeErrorStatus(status)) {}

  StatusOr(Status&& status)
      : status_(NormalizeErrorStatus(std::move(status))) {}

  bool ok() const noexcept { return status_.ok() && value_.has_value(); }
  explicit operator bool() const noexcept { return ok(); }

  const Status& status() const noexcept { return status_; }

  T& value() & {
    assert(ok());
    return *value_;
  }
  const T& value() const& {
    assert(ok());
    return *value_;
  }
  T&& value() && {
    assert(ok());
    return std::move(*value_);
  }
  const T&& value() const&& {
    assert(ok());
    return std::move(*value_);
  }

  T& operator*() & { return value(); }
  const T& operator*() const& { return value(); }
  T&& operator*() && { return std::move(value()); }
  const T&& operator*() const&& { return std::move(value()); }

  T* operator->() {
    assert(ok());
    return &(*value_);
  }
  const T* operator->() const {
    assert(ok());
    return &(*value_);
  }

 private:
  static Status NormalizeErrorStatus(Status status) {
    assert(!status.ok());
    if (status.ok()) {
      return Status::Error(StatusCode::kSystemError,
                           "StatusOr initialized with OK status");
    }
    return status;
  }

  Status status_;
  std::optional<T> value_;
};

}  // namespace te::io_uring

#endif  // TE_IO_URING_STATUS_H_
