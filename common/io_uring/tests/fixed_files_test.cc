#include "te/io_uring/fixed_files.h"

// Verify public header does not leak <linux/io_uring.h> or IORING_* / IOSQE_*
// macros.
#if defined(LINUX_IO_URING_H) || defined(IORING_REGISTER_FILES) ||        \
    defined(IORING_UNREGISTER_FILES) ||                                   \
    defined(IORING_REGISTER_FILES_UPDATE) ||                              \
    defined(IORING_REGISTER_FILES_SKIP) || defined(IORING_OP_CLOSE) ||    \
    defined(IOSQE_FIXED_FILE) || defined(IOSQE_IO_LINK)
#error "Public te/io_uring/fixed_files.h must not leak <linux/io_uring.h> macros"
#endif

#include <dirent.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "sys_uring.h"
#include "te/io_uring/io_ring.h"
#include "te/io_uring/ops_file.h"
#include "te/io_uring/sqe.h"

#define TE_CHECK(expr)                                                \
  do {                                                                \
    if (!(expr)) {                                                    \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__,   \
                   __LINE__, #expr);                                  \
      std::abort();                                                   \
    }                                                                 \
  } while (false)

namespace {

using te::io_uring::CqeView;
using te::io_uring::FixedFiles;
using te::io_uring::HasSqeFlag;
using te::io_uring::IoUring;
using te::io_uring::Opcode;
using te::io_uring::PrepCloseDirect;
using te::io_uring::PrepRead;
using te::io_uring::PrepWrite;
using te::io_uring::RingOptions;
using te::io_uring::Sqe;
using te::io_uring::SqeFlag;
using te::io_uring::Status;
using te::io_uring::StatusCode;
using te::io_uring::detail::ToKernelOpcode;

struct ScopedTempFile {
  int fd = -1;

  ScopedTempFile() {
    char tmpl[] = "/tmp/te_io_uring_fixed_files_XXXXXX";
    fd = ::mkstemp(tmpl);
    TE_CHECK(fd >= 0);
    TE_CHECK(::unlink(tmpl) == 0);
  }

  ~ScopedTempFile() noexcept { Close(); }

  void Close() noexcept {
    if (fd >= 0) {
      ::close(fd);
      fd = -1;
    }
  }

  ScopedTempFile(const ScopedTempFile&) = delete;
  ScopedTempFile& operator=(const ScopedTempFile&) = delete;
};

std::unique_ptr<IoUring> MakeRing(std::uint32_t entries = 32) {
  RingOptions opts;
  opts.entries = entries;
  auto res = IoUring::Create(opts);
  TE_CHECK(res.ok());
  return std::move(*res);
}

std::vector<CqeView> WaitAndReap(IoUring& ring, std::size_t expected) {
  std::vector<CqeView> all;
  all.reserve(expected);
  CqeView buf[16];
  while (all.size() < expected) {
    const std::size_t need = expected - all.size();
    auto sub = ring.SubmitAndWait(static_cast<std::uint32_t>(need),
                                  std::chrono::seconds(2));
    TE_CHECK(sub.ok());
    const std::size_t n =
        ring.PeekBatchCqe(buf, std::min(need, sizeof(buf) / sizeof(buf[0])));
    TE_CHECK(n > 0);
    all.insert(all.end(), buf, buf + n);
    ring.CqAdvance(n);
  }
  return all;
}

int SubmitWriteFixedFile(IoUring& ring, std::uint32_t slot,
                         const std::string& data, std::uint64_t offset,
                         std::uint64_t user_data) {
  Sqe* sqe = ring.GetSqe();
  TE_CHECK(sqe != nullptr);
  PrepWrite(sqe, static_cast<int>(slot), data.data(),
            static_cast<std::uint32_t>(data.size()), offset, user_data);
  sqe->flags |= te::io_uring::ToSqeFlagBits(SqeFlag::kFixedFile);
  auto cqes = WaitAndReap(ring, 1);
  TE_CHECK(cqes[0].user_data() == user_data);
  return cqes[0].res();
}

std::string ReadAllPread(int fd, std::size_t len, off_t offset = 0) {
  std::string out(len, '\0');
  const ssize_t n = ::pread(fd, out.data(), len, offset);
  TE_CHECK(n == static_cast<ssize_t>(len));
  return out;
}

int CountOpenFds() {
  DIR* dir = ::opendir("/proc/self/fd");
  TE_CHECK(dir != nullptr);
  int count = 0;
  while (struct dirent* ent = ::readdir(dir)) {
    if (ent->d_name[0] != '.') {
      ++count;
    }
  }
  ::closedir(dir);
  // Subtract the directory fd itself? Both before/after call opendir once, so
  // the relative difference is exact.
  return count;
}

void TestPrepCloseDirectEncoding() {
  PrepCloseDirect(nullptr, 0, 123);

  Sqe sqe;
  Sqe expected;

  constexpr std::uint32_t kSlot = 7;
  constexpr std::uint64_t kUserData = 0xCAFEBABE12345678ULL;
  std::memset(&sqe, 0xAA, sizeof(sqe));
  PrepCloseDirect(&sqe, kSlot, kUserData);

  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = IORING_OP_CLOSE;
  expected.fd = 0;
  expected.file_index = kSlot + 1U;
  expected.user_data = kUserData;

  TE_CHECK(sqe.opcode == IORING_OP_CLOSE);
  TE_CHECK(sqe.opcode == ToKernelOpcode(Opcode::kClose));
  TE_CHECK(sqe.fd == 0);
  TE_CHECK(sqe.file_index == kSlot + 1U);
  TE_CHECK((sqe.flags & IOSQE_FIXED_FILE) == 0);
  TE_CHECK(!HasSqeFlag(sqe.flags, SqeFlag::kFixedFile));
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);
}

void TestValidationErrors() {
  auto ring = MakeRing();

  {
    auto res = FixedFiles::Create(*ring, 0);
    TE_CHECK(!res.ok());
    TE_CHECK(res.status().code() == StatusCode::kInvalidArgument);
  }
  {
    auto res = FixedFiles::Create(*ring, std::numeric_limits<std::uint32_t>::max());
    TE_CHECK(!res.ok());
    TE_CHECK(res.status().code() == StatusCode::kInvalidArgument);
  }

  auto files_or = FixedFiles::Create(*ring, 4);
  TE_CHECK(files_or.ok());
  auto files = std::move(*files_or);
  TE_CHECK(files->is_registered());
  TE_CHECK(files->capacity() == 4);
  TE_CHECK(files->active_count() == 0);

  // Invalid fd on Register.
  {
    auto r = files->Register(-1);
    TE_CHECK(!r.ok());
    TE_CHECK(r.status().code() == StatusCode::kInvalidArgument);
  }
  {
    auto r = files->Register(-2);
    TE_CHECK(!r.ok());
    TE_CHECK(r.status().code() == StatusCode::kInvalidArgument);
  }

  // Out-of-range slot and invalid fd on Update / Remove.
  ScopedTempFile f;
  TE_CHECK(files->Update(4, f.fd).code() == StatusCode::kInvalidArgument);
  TE_CHECK(files->Update(0, -2).code() == StatusCode::kInvalidArgument);
  TE_CHECK(files->Remove(4).code() == StatusCode::kInvalidArgument);
  TE_CHECK(files->Remove(0).code() == StatusCode::kInvalidArgument);
  TE_CHECK(files->active_count() == 0);
}

void TestRegisterFailureDoesNotDisturbExisting() {
  auto ring = MakeRing();
  auto first_or = FixedFiles::Create(*ring, 4);
  TE_CHECK(first_or.ok());
  auto first = std::move(*first_or);

  // Duplicate IORING_REGISTER_FILES fails with -EBUSY; failed Create must NOT
  // call IORING_UNREGISTER_FILES.
  auto dup = FixedFiles::Create(*ring, 4);
  TE_CHECK(!dup.ok());
  TE_CHECK(dup.status().code() == StatusCode::kBusy);
  TE_CHECK(first->is_registered());

  ScopedTempFile file;
  auto slot_or = first->Register(file.fd);
  TE_CHECK(slot_or.ok());
  const std::string payload = "still-registered";
  TE_CHECK(SubmitWriteFixedFile(*ring, *slot_or, payload, 0, 42) ==
           static_cast<int>(payload.size()));
  TE_CHECK(ReadAllPread(file.fd, payload.size()) == payload);
}

void TestKernelSkipSentinelBehavior() {
  // Empirical Linux 6.8 ABI check:
  // 1) IORING_REGISTER_FILES rejects IORING_REGISTER_FILES_SKIP (-2) with
  //    -EBADF; empty sparse slots must use -1.
  {
    auto ring = MakeRing();
    int bad_fds[2] = {IORING_REGISTER_FILES_SKIP, IORING_REGISTER_FILES_SKIP};
    const int ret = te::io_uring::detail::IoUringRegister(
        ring->ring_fd(), IORING_REGISTER_FILES, bad_fds, 2);
    TE_CHECK(ret == -EBADF);
  }
  // 2) IORING_REGISTER_FILES_UPDATE accepts IORING_REGISTER_FILES_SKIP (-2)
  //    and leaves the existing registered slot untouched.
  {
    auto ring = MakeRing();
    auto files_or = FixedFiles::Create(*ring, 2);
    TE_CHECK(files_or.ok());
    auto files = std::move(*files_or);

    ScopedTempFile file;
    auto slot_or = files->Register(file.fd);
    TE_CHECK(slot_or.ok());

    int skip_fd = IORING_REGISTER_FILES_SKIP;
    struct io_uring_files_update up{};
    up.offset = *slot_or;
    up.resv = 0;
    up.fds =
        static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&skip_fd));
    const int ret = te::io_uring::detail::IoUringRegister(
        ring->ring_fd(), IORING_REGISTER_FILES_UPDATE, &up, 1);
    TE_CHECK(ret == 1);

    const std::string payload = "skip-preserved";
    TE_CHECK(SubmitWriteFixedFile(*ring, *slot_or, payload, 0, 43) ==
             static_cast<int>(payload.size()));
    TE_CHECK(ReadAllPread(file.fd, payload.size()) == payload);
  }
}

void TestSparseTableAndRouting() {
  auto ring = MakeRing();
  constexpr std::uint32_t kCap = 3;
  auto files_or = FixedFiles::Create(*ring, kCap);
  TE_CHECK(files_or.ok());
  auto files = std::move(*files_or);

  // Sparse empty slot must fail with -EBADF.
  TE_CHECK(SubmitWriteFixedFile(*ring, 0, "nope", 0, 1) == -EBADF);
  TE_CHECK(SubmitWriteFixedFile(*ring, 2, "nope", 0, 2) == -EBADF);

  ScopedTempFile f0;
  ScopedTempFile f1;
  ScopedTempFile f2;

  auto s0 = files->Register(f0.fd);
  auto s1 = files->Register(f1.fd);
  auto s2 = files->Register(f2.fd);
  TE_CHECK(s0.ok() && s1.ok() && s2.ok());
  TE_CHECK(*s0 != *s1 && *s1 != *s2 && *s0 != *s2);
  TE_CHECK(files->active_count() == kCap);

  const std::string d0 = "alpha-file-0";
  const std::string d1 = "bravo-file-11";
  const std::string d2 = "charlie-file-222";

  // Write via PrepWrite + SqeFlag::kFixedFile.
  TE_CHECK(SubmitWriteFixedFile(*ring, *s0, d0, 0, 10) ==
           static_cast<int>(d0.size()));
  TE_CHECK(SubmitWriteFixedFile(*ring, *s1, d1, 0, 11) ==
           static_cast<int>(d1.size()));
  TE_CHECK(SubmitWriteFixedFile(*ring, *s2, d2, 0, 12) ==
           static_cast<int>(d2.size()));

  // Read back via PrepRead + SqeFlag::kFixedFile.
  std::string r0(d0.size(), '\0');
  std::string r1(d1.size(), '\0');
  std::string r2(d2.size(), '\0');
  {
    Sqe* sqe = ring->GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepRead(sqe, static_cast<int>(*s0), r0.data(),
             static_cast<std::uint32_t>(r0.size()), 0, 20);
    sqe->flags |= te::io_uring::ToSqeFlagBits(SqeFlag::kFixedFile);

    sqe = ring->GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepRead(sqe, static_cast<int>(*s1), r1.data(),
             static_cast<std::uint32_t>(r1.size()), 0, 21);
    sqe->flags |= te::io_uring::ToSqeFlagBits(SqeFlag::kFixedFile);

    sqe = ring->GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepRead(sqe, static_cast<int>(*s2), r2.data(),
             static_cast<std::uint32_t>(r2.size()), 0, 22);
    sqe->flags |= te::io_uring::ToSqeFlagBits(SqeFlag::kFixedFile);

    auto cqes = WaitAndReap(*ring, 3);
    for (const auto& cqe : cqes) {
      if (cqe.user_data() == 20) {
        TE_CHECK(cqe.res() == static_cast<std::int32_t>(d0.size()));
      } else if (cqe.user_data() == 21) {
        TE_CHECK(cqe.res() == static_cast<std::int32_t>(d1.size()));
      } else {
        TE_CHECK(cqe.user_data() == 22);
        TE_CHECK(cqe.res() == static_cast<std::int32_t>(d2.size()));
      }
    }
  }

  TE_CHECK(r0 == d0);
  TE_CHECK(r1 == d1);
  TE_CHECK(r2 == d2);
  TE_CHECK(ReadAllPread(f0.fd, d0.size()) == d0);
  TE_CHECK(ReadAllPread(f1.fd, d1.size()) == d1);
  TE_CHECK(ReadAllPread(f2.fd, d2.size()) == d2);
}

void TestExhaustRemoveUpdateAndReuse() {
  auto ring = MakeRing();
  constexpr std::uint32_t kCap = 2;
  auto files_or = FixedFiles::Create(*ring, kCap);
  TE_CHECK(files_or.ok());
  auto files = std::move(*files_or);

  ScopedTempFile f0;
  ScopedTempFile f1;
  ScopedTempFile f2;
  ScopedTempFile f3;

  auto s0 = files->Register(f0.fd);
  auto s1 = files->Register(f1.fd);
  TE_CHECK(s0.ok() && s1.ok());
  TE_CHECK(files->active_count() == 2);

  // Table exhausted -> kResourceExhausted.
  auto extra = files->Register(f2.fd);
  TE_CHECK(!extra.ok());
  TE_CHECK(extra.status().code() == StatusCode::kResourceExhausted);

  // Remove s0 -> double remove fails -> slot is empty in kernel.
  TE_CHECK(files->Remove(*s0).ok());
  TE_CHECK(files->active_count() == 1);
  TE_CHECK(files->Remove(*s0).code() == StatusCode::kInvalidArgument);
  TE_CHECK(SubmitWriteFixedFile(*ring, *s0, "bad", 0, 30) == -EBADF);

  // Reuse slot for f2; writes route strictly to f2, leaving f0 untouched.
  auto s2 = files->Register(f2.fd);
  TE_CHECK(s2.ok());
  TE_CHECK(*s2 == *s0);
  TE_CHECK(files->active_count() == 2);

  const std::string p2 = "routed-to-f2";
  TE_CHECK(SubmitWriteFixedFile(*ring, *s2, p2, 0, 31) ==
           static_cast<int>(p2.size()));
  TE_CHECK(ReadAllPread(f2.fd, p2.size()) == p2);
  TE_CHECK(::lseek(f0.fd, 0, SEEK_END) == 0);

  // Update occupied slot s1 -> f3.
  TE_CHECK(files->Update(*s1, f3.fd).ok());
  TE_CHECK(files->active_count() == 2);
  const std::string p3 = "updated-to-f3";
  TE_CHECK(SubmitWriteFixedFile(*ring, *s1, p3, 0, 32) ==
           static_cast<int>(p3.size()));
  TE_CHECK(ReadAllPread(f3.fd, p3.size()) == p3);
  TE_CHECK(::lseek(f1.fd, 0, SEEK_END) == 0);

  // Clear via Update(slot, -1).
  TE_CHECK(files->Update(*s1, -1).ok());
  TE_CHECK(files->active_count() == 1);
  TE_CHECK(SubmitWriteFixedFile(*ring, *s1, "gone", 0, 33) == -EBADF);
}

void TestPrepCloseDirectEndToEndAndNoFdLeak() {
  const int fds_before = CountOpenFds();
  {
    auto ring = MakeRing();
    auto files_or = FixedFiles::Create(*ring, 4);
    TE_CHECK(files_or.ok());
    auto files = std::move(*files_or);

    // Register & direct-close multiple files, closing caller fds immediately
    // after registration so direct descriptors are the sole open references.
    for (int i = 0; i < 16; ++i) {
      ScopedTempFile tmp;
      auto slot_or = files->Register(tmp.fd);
      TE_CHECK(slot_or.ok());
      const std::uint32_t slot = *slot_or;
      tmp.Close();

      const std::string msg = "direct-io-" + std::to_string(i);
      TE_CHECK(SubmitWriteFixedFile(*ring, slot, msg, 0,
                                    static_cast<std::uint64_t>(100 + i)) ==
               static_cast<int>(msg.size()));

      Sqe* close_sqe = ring->GetSqe();
      TE_CHECK(close_sqe != nullptr);
      PrepCloseDirect(close_sqe, slot, static_cast<std::uint64_t>(200 + i));
      auto cqes = WaitAndReap(*ring, 1);
      TE_CHECK(cqes[0].user_data() == static_cast<std::uint64_t>(200 + i));
      TE_CHECK(cqes[0].res() == 0);

      // Subsequent fixed-file write to the closed slot must fail with -EBADF.
      TE_CHECK(SubmitWriteFixedFile(*ring, slot, "after-close", 0,
                                    static_cast<std::uint64_t>(300 + i)) ==
               -EBADF);

      // Sync user-space tracking without an extra syscall so the slot is
      // reused on the next iteration.
      files->MarkSlotClosed(slot);
      TE_CHECK(files->active_count() == 0);
    }

    TE_CHECK(files->Unregister().ok());
    TE_CHECK(!files->is_registered());
    TE_CHECK(files->Unregister().ok());  // Idempotent.
    TE_CHECK(!files->Register(0).ok());
  }
  const int fds_after = CountOpenFds();
  TE_CHECK(fds_after == fds_before);
}

void TestReversedDestructionOrder() {
  // Case 1: Destroy IoUring first, then explicit Unregister().
  {
    auto ring = MakeRing();
    auto files_or = FixedFiles::Create(*ring, 4);
    TE_CHECK(files_or.ok());
    auto files = std::move(*files_or);

    ScopedTempFile f;
    auto slot_or = files->Register(f.fd);
    TE_CHECK(slot_or.ok());

    ring.reset();

    // Mutating operations after ring destruction return kBadFileDescriptor
    // without touching any reused fd.
    TE_CHECK(files->Register(f.fd).status().code() ==
             StatusCode::kBadFileDescriptor);
    TE_CHECK(files->Update(*slot_or, f.fd).code() ==
             StatusCode::kBadFileDescriptor);
    TE_CHECK(files->Remove(*slot_or).code() == StatusCode::kBadFileDescriptor);
    TE_CHECK(files->active_count() == 1);

    Status unreg = files->Unregister();
    TE_CHECK(unreg.ok());
    TE_CHECK(!files->is_registered());
  }

  // Case 2: Destroy ring1 first, create ring2 (likely reusing ring1's fd) with
  // its own FixedFiles, then destroy files1 while ring2 is live.
  {
    ScopedTempFile file;
    auto ring1 = MakeRing();
    const int ring1_fd = ring1->ring_fd();
    auto files1_or = FixedFiles::Create(*ring1, 4);
    TE_CHECK(files1_or.ok());
    auto files1 = std::move(*files1_or);
    TE_CHECK(files1->Register(file.fd).ok());

    // Destroy ring1 BEFORE files1.
    ring1.reset();

    auto ring2 = MakeRing();
    auto files2_or = FixedFiles::Create(*ring2, 4);
    TE_CHECK(files2_or.ok());
    auto files2 = std::move(*files2_or);
    auto slot2_or = files2->Register(file.fd);
    TE_CHECK(slot2_or.ok());

    std::printf("reversed destruction: ring1_fd=%d, ring2_fd=%d\n", ring1_fd,
                ring2->ring_fd());

    // Destroy files1 while ring2 is live; MUST skip IORING_UNREGISTER_FILES.
    files1.reset();

    const std::string payload = "ring2-intact";
    TE_CHECK(SubmitWriteFixedFile(*ring2, *slot2_or, payload, 0, 505) ==
             static_cast<int>(payload.size()));
    TE_CHECK(ReadAllPread(file.fd, payload.size()) == payload);
  }
}

}  // namespace

int main() {
  TestPrepCloseDirectEncoding();
  TestValidationErrors();
  TestRegisterFailureDoesNotDisturbExisting();
  TestKernelSkipSentinelBehavior();
  TestSparseTableAndRouting();
  TestExhaustRemoveUpdateAndReuse();
  TestPrepCloseDirectEndToEndAndNoFdLeak();
  TestReversedDestructionOrder();
  std::printf("te_io_uring_fixed_files_test PASSED\n");
  return 0;
}
