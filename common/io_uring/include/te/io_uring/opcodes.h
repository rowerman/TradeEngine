#ifndef TE_IO_URING_OPCODES_H_
#define TE_IO_URING_OPCODES_H_

#include <cstddef>
#include <cstdint>

namespace te::io_uring {

// Public, kernel-header-independent opcode enum.
// Values MUST NOT be cast directly to Linux IORING_OP_* constants; internal
// code translates via explicit mapping in src/sys_uring.h.
enum class Opcode : std::uint8_t {
  kNop = 0,
  kReadv,
  kWritev,
  kFsync,
  kReadFixed,
  kWriteFixed,
  kPollAdd,
  kPollRemove,
  kTimeout,
  kTimeoutRemove,
  kAccept,
  kAsyncCancel,
  kLinkTimeout,
  kConnect,
  kClose,
  kRead,
  kWrite,
  kSend,
  kRecv,
  kMsgRing,
  kCount,
};

inline constexpr std::size_t kOpcodeCount = static_cast<std::size_t>(Opcode::kCount);

constexpr bool IsValidOpcode(Opcode op) noexcept {
  return static_cast<std::size_t>(op) < kOpcodeCount;
}

constexpr const char* OpcodeName(Opcode op) noexcept {
  switch (op) {
    case Opcode::kNop:
      return "kNop";
    case Opcode::kReadv:
      return "kReadv";
    case Opcode::kWritev:
      return "kWritev";
    case Opcode::kFsync:
      return "kFsync";
    case Opcode::kReadFixed:
      return "kReadFixed";
    case Opcode::kWriteFixed:
      return "kWriteFixed";
    case Opcode::kPollAdd:
      return "kPollAdd";
    case Opcode::kPollRemove:
      return "kPollRemove";
    case Opcode::kTimeout:
      return "kTimeout";
    case Opcode::kTimeoutRemove:
      return "kTimeoutRemove";
    case Opcode::kAccept:
      return "kAccept";
    case Opcode::kAsyncCancel:
      return "kAsyncCancel";
    case Opcode::kLinkTimeout:
      return "kLinkTimeout";
    case Opcode::kConnect:
      return "kConnect";
    case Opcode::kClose:
      return "kClose";
    case Opcode::kRead:
      return "kRead";
    case Opcode::kWrite:
      return "kWrite";
    case Opcode::kSend:
      return "kSend";
    case Opcode::kRecv:
      return "kRecv";
    case Opcode::kMsgRing:
      return "kMsgRing";
    case Opcode::kCount:
      return "kCount";
  }
  return "kUnknown";
}

}  // namespace te::io_uring

#endif  // TE_IO_URING_OPCODES_H_
