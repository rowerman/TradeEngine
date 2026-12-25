#include "te/io_uring/sqe.h"

// Verify public header does not leak <linux/io_uring.h>, IOSQE_*, or
// IORING_OP_* macros.
#if defined(LINUX_IO_URING_H) || defined(IOSQE_FIXED_FILE) ||        \
    defined(IOSQE_IO_DRAIN) || defined(IOSQE_IO_LINK) ||             \
    defined(IOSQE_IO_HARDLINK) || defined(IOSQE_ASYNC) ||            \
    defined(IOSQE_BUFFER_SELECT) || defined(IOSQE_CQE_SKIP_SUCCESS) || \
    defined(IORING_OP_NOP) || defined(IORING_OP_TIMEOUT) ||          \
    defined(IORING_OP_MSG_RING)
#error "Public te/io_uring/sqe.h must not leak <linux/io_uring.h> macros"
#endif

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "sys_uring.h"

#define TE_CHECK(expr)                                                     \
  do {                                                                     \
    if (!(expr)) {                                                         \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__,        \
                   __LINE__, #expr);                                       \
      std::abort();                                                        \
    }                                                                      \
  } while (false)

namespace {

bool AllBytesZero(const void* data, std::size_t size) {
  const auto* bytes = static_cast<const std::uint8_t*>(data);
  for (std::size_t i = 0; i < size; ++i) {
    if (bytes[i] != 0x00) {
      return false;
    }
  }
  return true;
}

void PoisonSqe(te::io_uring::Sqe* sqe) {
  std::memset(sqe, 0xAA, sizeof(te::io_uring::Sqe));
}

void TestZeroInitAndReset() {
  using namespace te::io_uring;

  Sqe sqe;
  PoisonSqe(&sqe);

  SqeBuilder builder(&sqe);
  TE_CHECK(builder.get() == &sqe);
  TE_CHECK(builder.Build() == &sqe);
  TE_CHECK(AllBytesZero(&sqe, sizeof(sqe)));

  // Populate fields, then poison and Reset().
  builder.SetOpcode(Opcode::kWrite)
      .SetFlags(SqeFlag::kIoLink | SqeFlag::kFixedFile)
      .SetIoprio(3)
      .SetFd(9)
      .SetOffset(4096)
      .SetAddr(0x12345678ULL)
      .SetLen(512)
      .SetRwFlags(7)
      .SetUserData(0xCAFEBABE11223344ULL)
      .SetBufIndex(12)
      .SetPersonality(4)
      .SetFileIndex(5)
      .SetAddr3(0xFEEDFACEULL);

  TE_CHECK(!AllBytesZero(&sqe, sizeof(sqe)));

  PoisonSqe(&sqe);
  builder.Reset();
  TE_CHECK(AllBytesZero(&sqe, sizeof(sqe)));

  // PrepNop must also clear all untouched bytes.
  PoisonSqe(&sqe);
  PrepNop(&sqe, 0xDEADBEEFCAFE0001ULL);
  TE_CHECK(sqe.opcode == detail::ToKernelOpcode(Opcode::kNop));
  TE_CHECK(sqe.user_data == 0xDEADBEEFCAFE0001ULL);
  Sqe expected{};
  expected.opcode = detail::ToKernelOpcode(Opcode::kNop);
  expected.user_data = 0xDEADBEEFCAFE0001ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);
}

void TestFieldSettersAndUntouchedBytes() {
  using namespace te::io_uring;

  Sqe sqe;
  PoisonSqe(&sqe);

  alignas(16) std::uint8_t dummy_buf[16] = {};
  SqeBuilder(&sqe)
      .SetOpcode(Opcode::kRead)
      .SetIoprio(0x1234)
      .SetFd(-2)
      .SetOffset(0x0102030405060708ULL)
      .SetAddr(dummy_buf)
      .SetLen(16)
      .SetOpFlags(0x55667788U)
      .SetUserData(42, 7)
      .SetBufGroup(0x00AB)
      .SetPersonality(0x00CD)
      .SetFileIndex(0x00010002U)
      .SetOptval(0x0908070605040302ULL);

  TE_CHECK(sqe.opcode == detail::ToKernelOpcode(Opcode::kRead));
  TE_CHECK(sqe.flags == 0);
  TE_CHECK(sqe.ioprio == 0x1234);
  TE_CHECK(sqe.fd == -2);
  TE_CHECK(sqe.off == 0x0102030405060708ULL);
  TE_CHECK(sqe.addr2 == 0x0102030405060708ULL);
  TE_CHECK(sqe.addr ==
           static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(dummy_buf)));
  TE_CHECK(sqe.splice_off_in == sqe.addr);
  TE_CHECK(sqe.len == 16);
  TE_CHECK(sqe.rw_flags == 0x55667788U);
  TE_CHECK(sqe.op_flags == 0x55667788U);
  TE_CHECK(sqe.user_data == PackUserData(42, 7));
  TE_CHECK(sqe.buf_index == 0x00AB);
  TE_CHECK(sqe.buf_group == 0x00AB);
  TE_CHECK(sqe.personality == 0x00CD);
  TE_CHECK(sqe.file_index == 0x00010002U);
  TE_CHECK(sqe.optlen == 0x00010002U);
  TE_CHECK(sqe.addr3 == 0x0908070605040302ULL);
  TE_CHECK(sqe.optval == 0x0908070605040302ULL);
  TE_CHECK(sqe.pad2 == 0);

  // Verify alias setters and zero-init on untouched bytes.
  PoisonSqe(&sqe);
  SqeBuilder(&sqe)
      .SetSpliceOffIn(99)
      .SetAddr2(88)
      .SetSpliceFdIn(-1)
      .SetOptlen(12)
      .SetUserData(UserDataKey{3, 9});
  TE_CHECK(sqe.splice_off_in == 99);
  TE_CHECK(sqe.addr2 == 88);
  TE_CHECK(sqe.optlen == 12);
  TE_CHECK(sqe.user_data == PackUserData(3, 9));
  TE_CHECK(sqe.pad2 == 0);

  PoisonSqe(&sqe);
  SqeBuilder(&sqe).SetSpliceFdIn(-5);
  TE_CHECK(sqe.splice_fd_in == -5);
  Sqe expected{};
  expected.splice_fd_in = -5;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);
}

void TestFlags() {
  using namespace te::io_uring;

  TE_CHECK(ToSqeFlagBits(SqeFlag::kFixedFile) == IOSQE_FIXED_FILE);
  TE_CHECK(ToSqeFlagBits(SqeFlag::kIoDrain) == IOSQE_IO_DRAIN);
  TE_CHECK(ToSqeFlagBits(SqeFlag::kIoLink) == IOSQE_IO_LINK);
  TE_CHECK(ToSqeFlagBits(SqeFlag::kIoHardlink) == IOSQE_IO_HARDLINK);
  TE_CHECK(ToSqeFlagBits(SqeFlag::kAsync) == IOSQE_ASYNC);
  TE_CHECK(ToSqeFlagBits(SqeFlag::kBufferSelect) == IOSQE_BUFFER_SELECT);
  TE_CHECK(ToSqeFlagBits(SqeFlag::kCqeSkipSuccess) == IOSQE_CQE_SKIP_SUCCESS);

  Sqe sqe;
  PoisonSqe(&sqe);
  SqeBuilder b(&sqe);
  TE_CHECK(sqe.flags == 0);
  TE_CHECK(!HasSqeFlag(sqe.flags, SqeFlag::kNone));

  b.SetFixedFile()
      .SetIoDrain()
      .SetLink()
      .SetHardlink()
      .SetAsync()
      .SetBufferSelect()
      .SetCqeSkipSuccess();

  const std::uint8_t all_flags =
      static_cast<std::uint8_t>(IOSQE_FIXED_FILE | IOSQE_IO_DRAIN |
                                IOSQE_IO_LINK | IOSQE_IO_HARDLINK |
                                IOSQE_ASYNC | IOSQE_BUFFER_SELECT |
                                IOSQE_CQE_SKIP_SUCCESS);
  TE_CHECK(sqe.flags == all_flags);
  TE_CHECK(HasSqeFlag(sqe.flags, SqeFlag::kFixedFile));
  TE_CHECK(HasSqeFlag(sqe.flags, SqeFlag::kIoDrain));
  TE_CHECK(HasSqeFlag(sqe.flags, SqeFlag::kIoLink));
  TE_CHECK(HasSqeFlag(sqe.flags, SqeFlag::kIoHardlink));
  TE_CHECK(HasSqeFlag(sqe.flags, SqeFlag::kAsync));
  TE_CHECK(HasSqeFlag(sqe.flags, SqeFlag::kBufferSelect));
  TE_CHECK(HasSqeFlag(sqe.flags, SqeFlag::kCqeSkipSuccess));

  b.SetLink(false).ClearFlag(SqeFlag::kAsync);
  TE_CHECK(!HasSqeFlag(sqe.flags, SqeFlag::kIoLink));
  TE_CHECK(!HasSqeFlag(sqe.flags, SqeFlag::kAsync));
  TE_CHECK(HasSqeFlag(sqe.flags, SqeFlag::kIoHardlink));
  TE_CHECK(HasSqeFlag(sqe.flags, SqeFlag::kBufferSelect));

  SqeFlag combo = SqeFlag::kIoLink;
  combo |= SqeFlag::kCqeSkipSuccess;
  TE_CHECK(HasSqeFlag(combo, SqeFlag::kIoLink | SqeFlag::kCqeSkipSuccess));
  TE_CHECK((combo & SqeFlag::kIoLink) == SqeFlag::kIoLink);
  TE_CHECK((combo & SqeFlag::kAsync) == SqeFlag::kNone);
  combo &= ~SqeFlag::kIoLink;
  TE_CHECK(combo == SqeFlag::kCqeSkipSuccess);
  TE_CHECK((combo ^ SqeFlag::kCqeSkipSuccess) == SqeFlag::kNone);

  b.SetFlags(combo);
  TE_CHECK(sqe.flags == IOSQE_CQE_SKIP_SUCCESS);
  b.SetFlags(0);
  TE_CHECK(sqe.flags == 0);
  b.AddFlag(SqeFlag::kFixedFile).AddFlag(SqeFlag::kBufferSelect);
  TE_CHECK(sqe.flags == (IOSQE_FIXED_FILE | IOSQE_BUFFER_SELECT));
  b.SetFlags(static_cast<std::uint8_t>(IOSQE_IO_LINK | IOSQE_IO_DRAIN));
  TE_CHECK(sqe.flags == (IOSQE_IO_LINK | IOSQE_IO_DRAIN));
}

void TestUserDataPackUnpack() {
  using namespace te::io_uring;

  constexpr std::uint64_t kSample = PackUserData(0x12345678U, 0x9ABCDEF0U);
  static_assert(kSample == 0x9ABCDEF012345678ULL);
  static_assert(UnpackUserDataSlot(kSample) == 0x12345678U);
  static_assert(UnpackUserDataGeneration(kSample) == 0x9ABCDEF0U);
  static_assert(UnpackUserData(kSample) ==
                UserDataKey{0x12345678U, 0x9ABCDEF0U});
  static_assert(UnpackUserData(kSample) !=
                UserDataKey{0x12345678U, 0x9ABCDEF1U});

  const struct {
    std::uint32_t slot;
    std::uint32_t gen;
  } cases[] = {
      {0U, 0U},
      {1U, 0U},
      {0U, 1U},
      {1U, 1U},
      {0xFFFFFFFFU, 0U},
      {0U, 0xFFFFFFFFU},
      {0xFFFFFFFFU, 0xFFFFFFFFU},
      {0x12345678U, 0x9ABCDEF0U},
      {0x9ABCDEF0U, 0x12345678U},
  };

  for (const auto& c : cases) {
    const std::uint64_t packed = PackUserData(c.slot, c.gen);
    const std::uint64_t expected =
        static_cast<std::uint64_t>(c.slot) |
        (static_cast<std::uint64_t>(c.gen) << 32);
    TE_CHECK(packed == expected);
    TE_CHECK(PackUserData(UserDataKey{c.slot, c.gen}) == expected);
    TE_CHECK(UnpackUserDataSlot(packed) == c.slot);
    TE_CHECK(UnpackUserDataGeneration(packed) == c.gen);
    const UserDataKey unpacked = UnpackUserData(packed);
    TE_CHECK(unpacked.slot == c.slot);
    TE_CHECK(unpacked.generation == c.gen);
  }
}

void TestOpcodeMappingUsesKernelValues() {
  using namespace te::io_uring;

  // Confirm enum ordinals differ from real Linux opcodes for these cases.
  static_assert(static_cast<std::uint8_t>(Opcode::kTimeout) !=
                IORING_OP_TIMEOUT);
  static_assert(static_cast<std::uint8_t>(Opcode::kMsgRing) !=
                IORING_OP_MSG_RING);

  Sqe sqe;
  PoisonSqe(&sqe);
  SqeBuilder(&sqe).SetOpcode(Opcode::kTimeout);
  TE_CHECK(sqe.opcode == IORING_OP_TIMEOUT);
  TE_CHECK(sqe.opcode != static_cast<std::uint8_t>(Opcode::kTimeout));

  PoisonSqe(&sqe);
  SqeBuilder(&sqe).SetOpcode(Opcode::kMsgRing);
  TE_CHECK(sqe.opcode == IORING_OP_MSG_RING);
  TE_CHECK(sqe.opcode != static_cast<std::uint8_t>(Opcode::kMsgRing));

  // Verify every public Opcode maps to its exact kernel opcode and leaves all
  // other bytes strictly zero.
  for (std::size_t i = 0; i < kOpcodeCount; ++i) {
    const auto op = static_cast<Opcode>(i);
    PoisonSqe(&sqe);
    SqeBuilder(&sqe).SetOpcode(op);
    Sqe expected{};
    expected.opcode = detail::ToKernelOpcode(op);
    TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);
  }
}

}  // namespace

int main() {
  TestZeroInitAndReset();
  TestFieldSettersAndUntouchedBytes();
  TestFlags();
  TestUserDataPackUnpack();
  TestOpcodeMappingUsesKernelValues();
  std::printf("te_io_uring_sqe_test PASSED\n");
  return 0;
}
