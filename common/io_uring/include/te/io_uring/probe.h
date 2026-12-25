#ifndef TE_IO_URING_PROBE_H_
#define TE_IO_URING_PROBE_H_

#include <array>
#include <cstddef>
#include <cstdint>

#include "te/io_uring/opcodes.h"
#include "te/io_uring/status.h"

namespace te::io_uring {

class CapabilityProbe {
 public:
  CapabilityProbe() noexcept = default;
  CapabilityProbe(const std::array<bool, kOpcodeCount>& supported,
                  std::uint8_t last_kernel_op) noexcept
      : supported_(supported), last_kernel_op_(last_kernel_op) {}

  // Creates a temporary minimal io_uring instance, queries
  // IORING_REGISTER_PROBE, and closes the ring fd before returning.
  static StatusOr<CapabilityProbe> Probe();

  // Queries IORING_REGISTER_PROBE on an existing ring fd without taking
  // ownership or closing it.
  static StatusOr<CapabilityProbe> ProbeFd(int ring_fd);

  bool SupportsOpcode(Opcode op) const noexcept {
    if (!IsValidOpcode(op)) {
      return false;
    }
    return supported_[static_cast<std::size_t>(op)];
  }

  std::uint8_t last_kernel_op() const noexcept { return last_kernel_op_; }

 private:
  std::array<bool, kOpcodeCount> supported_{};
  std::uint8_t last_kernel_op_ = 0;
};

}  // namespace te::io_uring

#endif  // TE_IO_URING_PROBE_H_
