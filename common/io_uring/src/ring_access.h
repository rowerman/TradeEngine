#ifndef TE_IO_URING_RING_ACCESS_H_
#define TE_IO_URING_RING_ACCESS_H_

#include <memory>

#include "ring_memory.h"
#include "te/io_uring/io_ring.h"

namespace te::io_uring::detail {

// Internal accessor granting registered-resource classes (FixedBuffers,
// FixedFiles, ProvidedBufferRing) access to IoUring's lifetime token and fd
// without exposing them on the public IoUring API.
struct RingAccess {
  static std::weak_ptr<RingToken> GetToken(const IoUring& ring) noexcept;
  static int GetRingFd(const IoUring& ring) noexcept;
};

}  // namespace te::io_uring::detail

#endif  // TE_IO_URING_RING_ACCESS_H_
