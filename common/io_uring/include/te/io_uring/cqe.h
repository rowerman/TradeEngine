#ifndef TE_IO_URING_CQE_H_
#define TE_IO_URING_CQE_H_

#include <cstdint>
#include <type_traits>

namespace te::io_uring {

// Public, kernel-header-independent CQE flag bits matching Linux
// IORING_CQE_F_*. Exact values are verified via static_assert in src/cqe.cc.
enum class CqeFlag : std::uint32_t {
  kNone = 0,
  kBuffer = 1U << 0,
  kMore = 1U << 1,
  kSockNonempty = 1U << 2,
  kNotif = 1U << 3,
};

inline constexpr std::uint32_t kCqeBufferShift = 16;

constexpr std::uint32_t ToCqeFlagBits(CqeFlag flag) noexcept {
  return static_cast<std::uint32_t>(flag);
}

constexpr CqeFlag operator|(CqeFlag lhs, CqeFlag rhs) noexcept {
  return static_cast<CqeFlag>(ToCqeFlagBits(lhs) | ToCqeFlagBits(rhs));
}

constexpr CqeFlag operator&(CqeFlag lhs, CqeFlag rhs) noexcept {
  return static_cast<CqeFlag>(ToCqeFlagBits(lhs) & ToCqeFlagBits(rhs));
}

constexpr CqeFlag operator^(CqeFlag lhs, CqeFlag rhs) noexcept {
  return static_cast<CqeFlag>(ToCqeFlagBits(lhs) ^ ToCqeFlagBits(rhs));
}

constexpr CqeFlag operator~(CqeFlag flag) noexcept {
  return static_cast<CqeFlag>(~ToCqeFlagBits(flag));
}

constexpr CqeFlag& operator|=(CqeFlag& lhs, CqeFlag rhs) noexcept {
  lhs = lhs | rhs;
  return lhs;
}

constexpr CqeFlag& operator&=(CqeFlag& lhs, CqeFlag rhs) noexcept {
  lhs = lhs & rhs;
  return lhs;
}

constexpr bool HasCqeFlag(std::uint32_t flags, CqeFlag flag) noexcept {
  const std::uint32_t bits = ToCqeFlagBits(flag);
  return bits != 0 && (flags & bits) == bits;
}

constexpr bool HasCqeFlag(CqeFlag flags, CqeFlag flag) noexcept {
  return HasCqeFlag(ToCqeFlagBits(flags), flag);
}

// Pure C++17 value snapshot of a Linux `struct io_uring_cqe` without exposing
// <linux/io_uring.h> to public callers. Size, alignment, and field layout are
// verified against `struct io_uring_cqe` via static_assert in src/cqe.cc.
class CqeView {
 public:
  constexpr CqeView() noexcept = default;
  constexpr CqeView(std::uint64_t user_data, std::int32_t res,
                    std::uint32_t flags) noexcept
      : user_data_(user_data), res_(res), flags_(flags) {}

  constexpr std::uint64_t user_data() const noexcept { return user_data_; }
  constexpr std::int32_t res() const noexcept { return res_; }
  constexpr std::uint32_t flags() const noexcept { return flags_; }

  constexpr bool HasFlag(CqeFlag flag) const noexcept {
    return HasCqeFlag(flags_, flag);
  }

  // True if the parent SQE will generate additional CQEs (e.g. multishot).
  constexpr bool HasMore() const noexcept { return HasFlag(CqeFlag::kMore); }

  // True if the upper 16 bits of flags() hold a selected buffer ID.
  constexpr bool HasBuffer() const noexcept {
    return HasFlag(CqeFlag::kBuffer);
  }

  // True if a socket recv still has queued data available to read.
  constexpr bool HasSockNonempty() const noexcept {
    return HasFlag(CqeFlag::kSockNonempty);
  }

  // True for zero-copy notification CQEs.
  constexpr bool IsNotif() const noexcept { return HasFlag(CqeFlag::kNotif); }

  // Extracts the upper 16-bit buffer ID (`flags >> 16`).
  // Callers must check HasBuffer() before interpreting this value.
  constexpr std::uint16_t BufferId() const noexcept {
    return static_cast<std::uint16_t>(flags_ >> kCqeBufferShift);
  }

 private:
  std::uint64_t user_data_ = 0;
  std::int32_t res_ = 0;
  std::uint32_t flags_ = 0;
};

static_assert(sizeof(CqeView) == 16, "CqeView must be exactly 16 bytes");
static_assert(std::is_default_constructible_v<CqeView>,
              "CqeView must be default-constructible");
static_assert(std::is_standard_layout_v<CqeView>,
              "CqeView must be standard layout");
static_assert(std::is_trivially_copyable_v<CqeView>,
              "CqeView must be trivially copyable");

}  // namespace te::io_uring

#endif  // TE_IO_URING_CQE_H_
