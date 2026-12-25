#include "te/io_uring/probe.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "sys_uring.h"

namespace te::io_uring {
namespace {

constexpr std::uint32_t kProbeRingEntries = 2;
constexpr std::size_t kProbeOpsCapacity = 256;

// Use raw aligned storage instead of a flexible-array-member struct so C++17
// builds remain clean under -Wpedantic -Werror.
struct alignas(struct io_uring_probe) ProbeStorage {
  std::uint8_t bytes[sizeof(struct io_uring_probe) +
                     kProbeOpsCapacity * sizeof(struct io_uring_probe_op)];
};

}  // namespace

namespace detail {

StatusOr<CapabilityProbe> ProbeFdWithFn(int ring_fd, RegisterFn register_fn) {
  if (ring_fd < 0) {
    return ErrnoToStatus(EBADF, "io_uring_register(IORING_REGISTER_PROBE)");
  }
  if (register_fn == nullptr) {
    return Status::InvalidArgument("probe register_fn is null");
  }

  ProbeStorage storage{};
  const int ret = register_fn(ring_fd, IORING_REGISTER_PROBE, storage.bytes,
                              static_cast<unsigned int>(kProbeOpsCapacity));
  if (ret < 0) {
    return ErrnoToStatus(ret, "io_uring_register(IORING_REGISTER_PROBE)");
  }

  struct io_uring_probe header{};
  std::memcpy(&header, storage.bytes, sizeof(header));

  std::array<bool, kOpcodeCount> supported{};

  const std::size_t ops_count =
      std::min<std::size_t>(header.ops_len, kProbeOpsCapacity);
  for (std::size_t i = 0; i < ops_count; ++i) {
    struct io_uring_probe_op op_entry{};
    const std::size_t offset =
        sizeof(struct io_uring_probe) + i * sizeof(struct io_uring_probe_op);
    std::memcpy(&op_entry, storage.bytes + offset, sizeof(op_entry));
    if ((op_entry.flags & IO_URING_OP_SUPPORTED) == 0) {
      continue;
    }
    for (const auto& mapping : kOpcodeMappings) {
      if (mapping.kernel_op == op_entry.op) {
        supported[static_cast<std::size_t>(mapping.opcode)] = true;
        break;
      }
    }
  }

  return CapabilityProbe(supported, header.last_op);
}

StatusOr<CapabilityProbe> ProbeWithFns(SetupFn setup_fn, RegisterFn register_fn,
                                       CloseFn close_fn) {
  if (setup_fn == nullptr || register_fn == nullptr || close_fn == nullptr) {
    return Status::InvalidArgument("probe syscall hooks must not be null");
  }

  struct io_uring_params params{};
  const int ring_fd = setup_fn(kProbeRingEntries, &params);
  if (ring_fd < 0) {
    return ErrnoToStatus(ring_fd, "io_uring_setup");
  }

  StatusOr<CapabilityProbe> result = ProbeFdWithFn(ring_fd, register_fn);
  (void)close_fn(ring_fd);
  return result;
}

}  // namespace detail

StatusOr<CapabilityProbe> CapabilityProbe::Probe() {
  return detail::ProbeWithFns(&detail::IoUringSetup, &detail::IoUringRegister,
                              &::close);
}

StatusOr<CapabilityProbe> CapabilityProbe::ProbeFd(int ring_fd) {
  return detail::ProbeFdWithFn(ring_fd, &detail::IoUringRegister);
}

}  // namespace te::io_uring
