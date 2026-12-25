#include "te/io_uring/opcodes.h"
#include "te/io_uring/probe.h"
#include "te/io_uring/status.h"

// Verify public headers do not leak kernel io_uring UAPI macros.
#if defined(IORING_OP_NOP) || defined(IORING_REGISTER_PROBE) || \
    defined(__NR_io_uring_setup) || defined(IO_URING_OP_SUPPORTED)
#error "Public te/io_uring headers must not leak <linux/io_uring.h> or syscall macros"
#endif

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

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

int g_fake_errno = 0;
int g_fake_close_calls = 0;
int g_fake_register_errno = 0;

int FakeSetupFail(std::uint32_t /*entries*/,
                  struct io_uring_params* /*params*/) {
  return -g_fake_errno;
}

int FakeSetupOk(std::uint32_t /*entries*/,
                struct io_uring_params* /*params*/) {
  return 42;
}

int FakeRegisterFail(int /*fd*/, unsigned int /*opcode*/, const void* /*arg*/,
                     unsigned int /*nr_args*/) {
  return -g_fake_register_errno;
}

int FakeClose(int /*fd*/) {
  ++g_fake_close_calls;
  return 0;
}

struct SyntheticProbePlan {
  std::uint8_t last_op = 0;
  std::uint8_t ops_len = 0;
  std::vector<struct io_uring_probe_op> ops;
  unsigned int last_nr_args = 0;
};

SyntheticProbePlan g_synthetic_plan;

int FakeRegisterSynthetic(int /*fd*/, unsigned int opcode, const void* arg,
                          unsigned int nr_args) {
  if (opcode != IORING_REGISTER_PROBE || arg == nullptr) {
    return -EINVAL;
  }
  g_synthetic_plan.last_nr_args = nr_args;
  auto* dst = static_cast<std::uint8_t*>(const_cast<void*>(arg));
  struct io_uring_probe header{};
  header.last_op = g_synthetic_plan.last_op;
  header.ops_len = g_synthetic_plan.ops_len;
  std::memcpy(dst, &header, sizeof(header));

  const std::size_t to_write =
      g_synthetic_plan.ops.size() < nr_args ? g_synthetic_plan.ops.size()
                                            : nr_args;
  for (std::size_t i = 0; i < to_write; ++i) {
    const std::size_t offset =
        sizeof(struct io_uring_probe) + i * sizeof(struct io_uring_probe_op);
    std::memcpy(dst + offset, &g_synthetic_plan.ops[i],
                sizeof(struct io_uring_probe_op));
  }
  return 0;
}

void TestStatusAndStatusOr() {
  using namespace te::io_uring;

  Status ok = Status::Ok();
  TE_CHECK(ok.ok());
  TE_CHECK(static_cast<bool>(ok));
  TE_CHECK(ok.code() == StatusCode::kOk);
  TE_CHECK(ok.sys_errno() == 0);
  TE_CHECK(ok.ToString() == "OK");

  Status err = Status::InvalidArgument("bad flag", EINVAL);
  TE_CHECK(!err.ok());
  TE_CHECK(!static_cast<bool>(err));
  TE_CHECK(err.code() == StatusCode::kInvalidArgument);
  TE_CHECK(err.sys_errno() == EINVAL);
  TE_CHECK(err.ToString().find("INVALID_ARGUMENT") != std::string::npos);

  StatusOr<int> ok_val(123);
  TE_CHECK(ok_val.ok());
  TE_CHECK(*ok_val == 123);
  TE_CHECK(ok_val.value() == 123);

  StatusOr<std::unique_ptr<int>> move_only(std::make_unique<int>(7));
  TE_CHECK(move_only.ok());
  TE_CHECK(**move_only == 7);
  auto extracted = std::move(move_only).value();
  TE_CHECK(extracted != nullptr && *extracted == 7);

  StatusOr<int> err_val(Status::NotSupported("missing feature", ENOSYS));
  TE_CHECK(!err_val.ok());
  TE_CHECK(err_val.status().code() == StatusCode::kNotSupported);
  TE_CHECK(err_val.status().sys_errno() == ENOSYS);
}

void TestOpcodeMapping() {
  using namespace te::io_uring;

  static_assert(kOpcodeCount == 20, "expected 20 opcodes from design §3.2");
  static_assert(IsValidOpcode(Opcode::kNop));
  static_assert(IsValidOpcode(Opcode::kMsgRing));
  static_assert(!IsValidOpcode(Opcode::kCount));
  static_assert(!IsValidOpcode(static_cast<Opcode>(255)));

  TE_CHECK(detail::ToKernelOpcode(Opcode::kNop) == IORING_OP_NOP);
  TE_CHECK(detail::ToKernelOpcode(Opcode::kReadv) == IORING_OP_READV);
  TE_CHECK(detail::ToKernelOpcode(Opcode::kWritev) == IORING_OP_WRITEV);
  TE_CHECK(detail::ToKernelOpcode(Opcode::kFsync) == IORING_OP_FSYNC);
  TE_CHECK(detail::ToKernelOpcode(Opcode::kReadFixed) == IORING_OP_READ_FIXED);
  TE_CHECK(detail::ToKernelOpcode(Opcode::kWriteFixed) == IORING_OP_WRITE_FIXED);
  TE_CHECK(detail::ToKernelOpcode(Opcode::kPollAdd) == IORING_OP_POLL_ADD);
  TE_CHECK(detail::ToKernelOpcode(Opcode::kPollRemove) == IORING_OP_POLL_REMOVE);
  TE_CHECK(detail::ToKernelOpcode(Opcode::kTimeout) == IORING_OP_TIMEOUT);
  TE_CHECK(detail::ToKernelOpcode(Opcode::kTimeoutRemove) ==
         IORING_OP_TIMEOUT_REMOVE);
  TE_CHECK(detail::ToKernelOpcode(Opcode::kAccept) == IORING_OP_ACCEPT);
  TE_CHECK(detail::ToKernelOpcode(Opcode::kAsyncCancel) == IORING_OP_ASYNC_CANCEL);
  TE_CHECK(detail::ToKernelOpcode(Opcode::kLinkTimeout) == IORING_OP_LINK_TIMEOUT);
  TE_CHECK(detail::ToKernelOpcode(Opcode::kConnect) == IORING_OP_CONNECT);
  TE_CHECK(detail::ToKernelOpcode(Opcode::kClose) == IORING_OP_CLOSE);
  TE_CHECK(detail::ToKernelOpcode(Opcode::kRead) == IORING_OP_READ);
  TE_CHECK(detail::ToKernelOpcode(Opcode::kWrite) == IORING_OP_WRITE);
  TE_CHECK(detail::ToKernelOpcode(Opcode::kSend) == IORING_OP_SEND);
  TE_CHECK(detail::ToKernelOpcode(Opcode::kRecv) == IORING_OP_RECV);
  TE_CHECK(detail::ToKernelOpcode(Opcode::kMsgRing) == IORING_OP_MSG_RING);

  // Confirm decoupling: Opcode values are NOT equal to kernel IORING_OP_* here.
  static_assert(static_cast<int>(Opcode::kTimeout) != IORING_OP_TIMEOUT);
  static_assert(static_cast<int>(Opcode::kMsgRing) != IORING_OP_MSG_RING);
  TE_CHECK(!detail::TryToKernelOpcode(Opcode::kCount).has_value());
  TE_CHECK(!detail::TryToKernelOpcode(static_cast<Opcode>(255)).has_value());
}

void TestErrnoMappingAndSimulatedErrors() {
  using namespace te::io_uring;

  TE_CHECK(detail::ErrnoToStatus(0).ok());
  TE_CHECK(detail::ErrnoToStatus(ENOSYS).code() == StatusCode::kNotSupported);
  TE_CHECK(detail::ErrnoToStatus(-ENOSYS).code() == StatusCode::kNotSupported);
  TE_CHECK(detail::ErrnoToStatus(EINVAL).code() == StatusCode::kInvalidArgument);
  TE_CHECK(detail::ErrnoToStatus(-EINVAL).sys_errno() == EINVAL);
  TE_CHECK(detail::ErrnoToStatus(EPERM).code() == StatusCode::kPermissionDenied);
  TE_CHECK(detail::ErrnoToStatus(EBADF).code() == StatusCode::kBadFileDescriptor);
  TE_CHECK(detail::ErrnoToStatus(ENOMEM).code() == StatusCode::kResourceExhausted);
  TE_CHECK(detail::ErrnoToStatus(ENOENT).code() == StatusCode::kNotFound);
  TE_CHECK(detail::ErrnoToStatus(EALREADY).code() == StatusCode::kAlreadyExists);
  TE_CHECK(detail::ErrnoToStatus(EBUSY).code() == StatusCode::kBusy);
  TE_CHECK(detail::ErrnoToStatus(ECANCELED).code() == StatusCode::kCanceled);
  TE_CHECK(detail::ErrnoToStatus(ETIME).code() == StatusCode::kTimedOut);
  TE_CHECK(detail::ErrnoToStatus(EINTR).code() == StatusCode::kInterrupted);
  TE_CHECK(detail::ErrnoToStatus(EIO).code() == StatusCode::kIoError);
  {
    Status int_min_status =
        detail::ErrnoToStatus(std::numeric_limits<int>::min(), "setup");
    TE_CHECK(!int_min_status.ok());
    TE_CHECK(int_min_status.code() == StatusCode::kSystemError);
    TE_CHECK(int_min_status.sys_errno() == std::numeric_limits<int>::min());
  }

  const struct {
    int err;
    StatusCode expected;
  } cases[] = {
      {ENOSYS, StatusCode::kNotSupported},
      {EINVAL, StatusCode::kInvalidArgument},
      {EPERM, StatusCode::kPermissionDenied},
  };

  for (const auto& c : cases) {
    g_fake_errno = c.err;
    g_fake_close_calls = 0;
    auto res =
        detail::ProbeWithFns(&FakeSetupFail, &FakeRegisterFail, &FakeClose);
    TE_CHECK(!res.ok());
    TE_CHECK(res.status().code() == c.expected);
    TE_CHECK(res.status().sys_errno() == c.err);
    TE_CHECK(g_fake_close_calls == 0);

    g_fake_register_errno = c.err;
    g_fake_close_calls = 0;
    auto reg_res =
        detail::ProbeWithFns(&FakeSetupOk, &FakeRegisterFail, &FakeClose);
    TE_CHECK(!reg_res.ok());
    TE_CHECK(reg_res.status().code() == c.expected);
    TE_CHECK(reg_res.status().sys_errno() == c.err);
    TE_CHECK(g_fake_close_calls == 1);
  }

  auto invalid_fd = CapabilityProbe::ProbeFd(-1);
  TE_CHECK(!invalid_fd.ok());
  TE_CHECK(invalid_fd.status().code() == StatusCode::kBadFileDescriptor);
}

void TestSyntheticProbeParsing() {
  using namespace te::io_uring;

  // 1) ops_len == 0: nothing supported, no crash.
  g_synthetic_plan = {};
  auto empty_or = detail::ProbeFdWithFn(10, &FakeRegisterSynthetic);
  TE_CHECK(empty_or.ok());
  TE_CHECK(empty_or->last_kernel_op() == 0);
  TE_CHECK(!empty_or->SupportsOpcode(Opcode::kNop));
  TE_CHECK(!empty_or->SupportsOpcode(Opcode::kAccept));

  // 2) flags == 0, unsorted & duplicate ops, and unknown future kernel op.
  g_synthetic_plan = {};
  g_synthetic_plan.last_op = 250;
  g_synthetic_plan.ops = {
      {IORING_OP_READ, 0, 0, 0},                        // unsupported (flags=0)
      {IORING_OP_ACCEPT, 0, IO_URING_OP_SUPPORTED, 0},  // supported, unsorted
      {250, 0, IO_URING_OP_SUPPORTED, 0},               // unknown future op
      {IORING_OP_NOP, 0, 0, 0},                         // duplicate, unsupported
      {IORING_OP_NOP, 0, IO_URING_OP_SUPPORTED, 0},     // duplicate, supported
      {IORING_OP_ACCEPT, 0, 0, 0},                      // duplicate, stays true
  };
  g_synthetic_plan.ops_len =
      static_cast<std::uint8_t>(g_synthetic_plan.ops.size());
  auto mixed_or = detail::ProbeFdWithFn(10, &FakeRegisterSynthetic);
  TE_CHECK(mixed_or.ok());
  TE_CHECK(mixed_or->last_kernel_op() == 250);
  TE_CHECK(!mixed_or->SupportsOpcode(Opcode::kRead));
  TE_CHECK(mixed_or->SupportsOpcode(Opcode::kAccept));
  TE_CHECK(mixed_or->SupportsOpcode(Opcode::kNop));
  TE_CHECK(!mixed_or->SupportsOpcode(Opcode::kWrite));
  TE_CHECK(!mixed_or->SupportsOpcode(Opcode::kCount));

  // 3) Maximum representable __u8 ops_len (255) against kProbeOpsCapacity
  //    (256): verify full boundary parsing without OOB under ASan/UBSan.
  //    (Note: io_uring_probe::ops_len is __u8, so 255 is its hard maximum.)
  g_synthetic_plan = {};
  g_synthetic_plan.last_op = 254;
  g_synthetic_plan.ops_len = std::numeric_limits<std::uint8_t>::max();
  g_synthetic_plan.ops.assign(255, {249, 0, IO_URING_OP_SUPPORTED, 0});
  g_synthetic_plan.ops[254] = {IORING_OP_MSG_RING, 0, IO_URING_OP_SUPPORTED, 0};
  auto max_or = detail::ProbeFdWithFn(10, &FakeRegisterSynthetic);
  TE_CHECK(max_or.ok());
  TE_CHECK(g_synthetic_plan.last_nr_args >= 255U);
  TE_CHECK(max_or->last_kernel_op() == 254);
  TE_CHECK(max_or->SupportsOpcode(Opcode::kMsgRing));
  TE_CHECK(!max_or->SupportsOpcode(Opcode::kNop));
}

void TestLiveCapabilityProbe() {
  using namespace te::io_uring;

  CapabilityProbe empty;
  TE_CHECK(!empty.SupportsOpcode(Opcode::kNop));
  TE_CHECK(!empty.SupportsOpcode(Opcode::kCount));
  TE_CHECK(!empty.SupportsOpcode(static_cast<Opcode>(255)));

  auto probe_or = CapabilityProbe::Probe();
  TE_CHECK(probe_or.ok());
  const CapabilityProbe& probe = *probe_or;

  TE_CHECK(probe.SupportsOpcode(Opcode::kNop));
  TE_CHECK(probe.SupportsOpcode(Opcode::kRead));
  TE_CHECK(probe.SupportsOpcode(Opcode::kWrite));
  TE_CHECK(probe.SupportsOpcode(Opcode::kPollAdd));
  TE_CHECK(probe.SupportsOpcode(Opcode::kAccept));
  TE_CHECK(!probe.SupportsOpcode(Opcode::kCount));
  TE_CHECK(!probe.SupportsOpcode(static_cast<Opcode>(255)));
  TE_CHECK(probe.last_kernel_op() >= IORING_OP_MSG_RING);

  std::printf("CapabilityProbe OK (last_kernel_op=%u)\n",
              static_cast<unsigned>(probe.last_kernel_op()));
}

}  // namespace

int main() {
  TestStatusAndStatusOr();
  TestOpcodeMapping();
  TestErrnoMappingAndSimulatedErrors();
  TestSyntheticProbeParsing();
  TestLiveCapabilityProbe();
  std::printf("te_io_uring_smoke_test PASSED\n");
  return 0;
}
