#ifndef TE_IO_URING_SYS_URING_H_
#define TE_IO_URING_SYS_URING_H_

#include <linux/io_uring.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <array>
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <system_error>

#include "te/io_uring/opcodes.h"
#include "te/io_uring/probe.h"
#include "te/io_uring/status.h"

#ifndef __NR_io_uring_setup
#if defined(__x86_64__) || defined(__aarch64__) || defined(__riscv) || \
    defined(__arm__) || defined(__i386__)
#define __NR_io_uring_setup 425
#else
#error "Unsupported architecture for __NR_io_uring_setup fallback"
#endif
#endif

#ifndef __NR_io_uring_enter
#if defined(__x86_64__) || defined(__aarch64__) || defined(__riscv) || \
    defined(__arm__) || defined(__i386__)
#define __NR_io_uring_enter 426
#else
#error "Unsupported architecture for __NR_io_uring_enter fallback"
#endif
#endif

#ifndef __NR_io_uring_register
#if defined(__x86_64__) || defined(__aarch64__) || defined(__riscv) || \
    defined(__arm__) || defined(__i386__)
#define __NR_io_uring_register 427
#else
#error "Unsupported architecture for __NR_io_uring_register fallback"
#endif
#endif

namespace te::io_uring::detail {

struct OpcodeMapping {
  Opcode opcode;
  std::uint8_t kernel_op;
};

inline constexpr std::array<OpcodeMapping, kOpcodeCount> kOpcodeMappings = {{
    {Opcode::kNop, IORING_OP_NOP},
    {Opcode::kReadv, IORING_OP_READV},
    {Opcode::kWritev, IORING_OP_WRITEV},
    {Opcode::kFsync, IORING_OP_FSYNC},
    {Opcode::kReadFixed, IORING_OP_READ_FIXED},
    {Opcode::kWriteFixed, IORING_OP_WRITE_FIXED},
    {Opcode::kPollAdd, IORING_OP_POLL_ADD},
    {Opcode::kPollRemove, IORING_OP_POLL_REMOVE},
    {Opcode::kTimeout, IORING_OP_TIMEOUT},
    {Opcode::kTimeoutRemove, IORING_OP_TIMEOUT_REMOVE},
    {Opcode::kAccept, IORING_OP_ACCEPT},
    {Opcode::kAsyncCancel, IORING_OP_ASYNC_CANCEL},
    {Opcode::kLinkTimeout, IORING_OP_LINK_TIMEOUT},
    {Opcode::kConnect, IORING_OP_CONNECT},
    {Opcode::kClose, IORING_OP_CLOSE},
    {Opcode::kRead, IORING_OP_READ},
    {Opcode::kWrite, IORING_OP_WRITE},
    {Opcode::kSend, IORING_OP_SEND},
    {Opcode::kRecv, IORING_OP_RECV},
    {Opcode::kMsgRing, IORING_OP_MSG_RING},
}};

constexpr bool ValidateOpcodeMappings() noexcept {
  for (std::size_t i = 0; i < kOpcodeCount; ++i) {
    if (static_cast<std::size_t>(kOpcodeMappings[i].opcode) != i) {
      return false;
    }
    for (std::size_t j = i + 1; j < kOpcodeCount; ++j) {
      if (kOpcodeMappings[i].kernel_op == kOpcodeMappings[j].kernel_op) {
        return false;
      }
    }
  }
  return true;
}

static_assert(kOpcodeMappings.size() == kOpcodeCount,
              "kOpcodeMappings must cover every Opcode");
static_assert(ValidateOpcodeMappings(),
              "kOpcodeMappings must be ordered and bijective");

constexpr std::optional<std::uint8_t> TryToKernelOpcode(Opcode op) noexcept {
  if (!IsValidOpcode(op)) {
    return std::nullopt;
  }
  return kOpcodeMappings[static_cast<std::size_t>(op)].kernel_op;
}

constexpr std::uint8_t ToKernelOpcode(Opcode op) noexcept {
  assert(IsValidOpcode(op));
  return kOpcodeMappings[static_cast<std::size_t>(op)].kernel_op;
}

inline Status ErrnoToStatus(int err, const char* context = nullptr) {
  if (err == std::numeric_limits<int>::min()) {
    std::string message = "invalid errno (INT_MIN)";
    if (context != nullptr && context[0] != '\0') {
      message = std::string(context) + ": " + message;
    }
    return Status::Error(StatusCode::kSystemError, std::move(message), err);
  }

  const int pos_err = err < 0 ? -err : err;
  if (pos_err == 0) {
    return Status::Ok();
  }

  StatusCode code = StatusCode::kSystemError;
  switch (pos_err) {
    case EINVAL:
      code = StatusCode::kInvalidArgument;
      break;
    case ENOSYS:
    case EOPNOTSUPP:
      code = StatusCode::kNotSupported;
      break;
    case EPERM:
    case EACCES:
      code = StatusCode::kPermissionDenied;
      break;
    case ENOMEM:
    case EMFILE:
    case ENFILE:
    case ENOBUFS:
    case EAGAIN:
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
    case EWOULDBLOCK:
#endif
      code = StatusCode::kResourceExhausted;
      break;
    case ENOENT:
      code = StatusCode::kNotFound;
      break;
    case EEXIST:
    case EALREADY:
      code = StatusCode::kAlreadyExists;
      break;
    case EBUSY:
      code = StatusCode::kBusy;
      break;
    case ECANCELED:
      code = StatusCode::kCanceled;
      break;
    case ETIME:
    case ETIMEDOUT:
      code = StatusCode::kTimedOut;
      break;
    case EINTR:
      code = StatusCode::kInterrupted;
      break;
    case EBADF:
      code = StatusCode::kBadFileDescriptor;
      break;
    case EIO:
      code = StatusCode::kIoError;
      break;
    default:
      code = StatusCode::kSystemError;
      break;
  }

  std::string message = std::system_category().message(pos_err);
  if (context != nullptr && context[0] != '\0') {
    message = std::string(context) + ": " + message;
  }
  return Status::Error(code, std::move(message), pos_err);
}

inline int IoUringSetup(std::uint32_t entries,
                        struct io_uring_params* params) noexcept {
  errno = 0;
  const long ret = syscall(__NR_io_uring_setup, entries, params);
  if (ret < 0) {
    const int err = errno;
    return err != 0 ? -err : -EIO;
  }
  return static_cast<int>(ret);
}

inline int IoUringEnter(int fd, std::uint32_t to_submit,
                        std::uint32_t min_complete, std::uint32_t flags,
                        const void* arg, std::size_t arg_sz) noexcept {
  errno = 0;
  const long ret = syscall(__NR_io_uring_enter, fd, to_submit, min_complete,
                           flags, arg, arg_sz);
  if (ret < 0) {
    const int err = errno;
    return err != 0 ? -err : -EIO;
  }
  return static_cast<int>(ret);
}

inline int IoUringRegister(int fd, unsigned int opcode, const void* arg,
                           unsigned int nr_args) noexcept {
  errno = 0;
  const long ret = syscall(__NR_io_uring_register, fd, opcode, arg, nr_args);
  if (ret < 0) {
    const int err = errno;
    return err != 0 ? -err : -EIO;
  }
  return static_cast<int>(ret);
}

using SetupFn = int (*)(std::uint32_t entries, struct io_uring_params* params);
using RegisterFn = int (*)(int fd, unsigned int opcode, const void* arg,
                           unsigned int nr_args);
using CloseFn = int (*)(int fd);

StatusOr<CapabilityProbe> ProbeFdWithFn(int ring_fd, RegisterFn register_fn);

StatusOr<CapabilityProbe> ProbeWithFns(SetupFn setup_fn, RegisterFn register_fn,
                                       CloseFn close_fn);

}  // namespace te::io_uring::detail

#endif  // TE_IO_URING_SYS_URING_H_
