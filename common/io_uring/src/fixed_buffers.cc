#include "te/io_uring/fixed_buffers.h"

#include <linux/io_uring.h>
#include <sys/uio.h>
#include <unistd.h>

#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

#include "ring_access.h"
#include "ring_memory.h"
#include "sys_uring.h"

namespace te::io_uring {
namespace {

inline constexpr std::size_t kDefaultPageSize = 4096;
inline constexpr std::size_t kMaxFixedBufferCount =
    static_cast<std::size_t>(std::numeric_limits<std::uint16_t>::max()) + 1;

struct FreeDeleter {
  void operator()(void* ptr) const noexcept { std::free(ptr); }
};

struct BufferSlot {
  std::unique_ptr<void, FreeDeleter> ptr;
  bool in_use = false;
};

std::size_t GetPageSize() noexcept {
  const long sz = ::sysconf(_SC_PAGESIZE);
  if (sz > 0) {
    const auto page_size = static_cast<std::size_t>(sz);
    // posix_memalign requires alignment to be a power-of-two multiple of
    // sizeof(void*).
    if ((page_size & (page_size - 1)) == 0 && page_size >= sizeof(void*)) {
      return page_size;
    }
  }
  return kDefaultPageSize;
}

}  // namespace

struct FixedBuffers::Impl {
  std::weak_ptr<detail::RingToken> ring_token;
  int ring_fd = -1;
  std::size_t buffer_count = 0;
  std::size_t buffer_size = 0;
  std::size_t inflight_count = 0;
  std::size_t next_hint = 0;
  bool registered = false;
  std::vector<BufferSlot> slots;

  // Returns 0 on success (including already unregistered, ring already
  // closed/destroyed, or -ENXIO), -EBUSY when slots are still in flight, or
  // the negative errno from io_uring_register(UNREGISTER_BUFFERS). Never
  // allocates.
  int UnregisterRaw() noexcept {
    if (!registered) {
      return 0;
    }
    if (inflight_count > 0) {
      return -EBUSY;
    }

    std::shared_ptr<detail::RingToken> token = ring_token.lock();
    if (token != nullptr && token->is_alive() && ring_fd >= 0) {
      const int ret = detail::IoUringRegister(
          ring_fd, IORING_UNREGISTER_BUFFERS, nullptr, 0);
      if (ret < 0 && ret != -ENXIO) {
        return ret;
      }
    }

    registered = false;
    slots.clear();
    ring_token.reset();
    ring_fd = -1;
    buffer_count = 0;
    buffer_size = 0;
    next_hint = 0;
    return 0;
  }
};

FixedBuffers::FixedBuffers(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

FixedBuffers::~FixedBuffers() noexcept {
  if (impl_ == nullptr) {
    return;
  }
  assert(impl_->inflight_count == 0 &&
         "FixedBuffers destroyed with unreturned buffer slots");
  if (impl_->registered && impl_->inflight_count == 0) {
    (void)impl_->UnregisterRaw();
  }
}

StatusOr<std::unique_ptr<FixedBuffers>> FixedBuffers::Create(
    IoUring& ring, std::size_t buffer_count, std::size_t buffer_size) {
  if (buffer_count == 0) {
    return Status::InvalidArgument(
        "FixedBuffers::Create: buffer_count must be non-zero");
  }
  if (buffer_size == 0) {
    return Status::InvalidArgument(
        "FixedBuffers::Create: buffer_size must be non-zero");
  }
  if (buffer_count > kMaxFixedBufferCount) {
    return Status::InvalidArgument(
        "FixedBuffers::Create: buffer_count exceeds uint16_t buf_index range");
  }
  if (buffer_count > std::numeric_limits<std::size_t>::max() / buffer_size) {
    return Status::InvalidArgument(
        "FixedBuffers::Create: total buffer size overflow");
  }
  if (buffer_count >
      std::numeric_limits<std::size_t>::max() / sizeof(struct iovec)) {
    return Status::InvalidArgument(
        "FixedBuffers::Create: iovec array size overflow");
  }

  std::weak_ptr<detail::RingToken> weak_token =
      detail::RingAccess::GetToken(ring);
  std::shared_ptr<detail::RingToken> token = weak_token.lock();
  const int ring_fd = detail::RingAccess::GetRingFd(ring);
  if (token == nullptr || !token->is_alive() || ring_fd < 0) {
    return Status::Error(StatusCode::kBadFileDescriptor,
                         "FixedBuffers::Create: IoUring is not initialized");
  }

  const std::size_t page_size = GetPageSize();
  if (buffer_size > std::numeric_limits<std::size_t>::max() - page_size) {
    return Status::InvalidArgument(
        "FixedBuffers::Create: buffer_size overflows page alignment");
  }

  std::vector<BufferSlot> slots;
  slots.reserve(buffer_count);
  std::vector<struct iovec> iovs;
  iovs.reserve(buffer_count);

  for (std::size_t i = 0; i < buffer_count; ++i) {
    void* raw = nullptr;
    const int rc = ::posix_memalign(&raw, page_size, buffer_size);
    if (rc != 0) {
      return detail::ErrnoToStatus(rc, "posix_memalign");
    }
    std::memset(raw, 0, buffer_size);

    BufferSlot slot;
    slot.ptr.reset(raw);
    slot.in_use = false;
    slots.push_back(std::move(slot));

    struct iovec iov{};
    iov.iov_base = raw;
    iov.iov_len = buffer_size;
    iovs.push_back(iov);
  }

  const int reg_ret = detail::IoUringRegister(
      ring_fd, IORING_REGISTER_BUFFERS, iovs.data(),
      static_cast<unsigned int>(iovs.size()));
  if (reg_ret < 0) {
    // `slots` frees all allocated buffers automatically via FreeDeleter without
    // calling IORING_UNREGISTER_BUFFERS because registration did not succeed.
    return detail::ErrnoToStatus(reg_ret,
                                 "io_uring_register(REGISTER_BUFFERS)");
  }

  auto impl = std::make_unique<Impl>();
  impl->ring_token = std::move(weak_token);
  impl->ring_fd = ring_fd;
  impl->buffer_count = buffer_count;
  impl->buffer_size = buffer_size;
  impl->inflight_count = 0;
  impl->next_hint = 0;
  impl->registered = true;
  impl->slots = std::move(slots);

  return std::unique_ptr<FixedBuffers>(new FixedBuffers(std::move(impl)));
}

StatusOr<FixedBufferLease> FixedBuffers::Acquire() {
  if (impl_ == nullptr || !impl_->registered) {
    return Status::InvalidArgument(
        "FixedBuffers::Acquire: buffers are not registered");
  }
  const std::size_t count = impl_->slots.size();
  if (impl_->inflight_count >= count) {
    return Status::Error(StatusCode::kResourceExhausted,
                         "FixedBuffers::Acquire: all buffer slots are in use");
  }

  for (std::size_t step = 0; step < count; ++step) {
    const std::size_t idx = (impl_->next_hint + step) % count;
    if (!impl_->slots[idx].in_use) {
      impl_->slots[idx].in_use = true;
      ++impl_->inflight_count;
      impl_->next_hint = (idx + 1) % count;
      return FixedBufferLease(static_cast<std::uint16_t>(idx),
                              impl_->slots[idx].ptr.get(), impl_->buffer_size);
    }
  }

  return Status::Error(StatusCode::kResourceExhausted,
                       "FixedBuffers::Acquire: all buffer slots are in use");
}

Status FixedBuffers::Release(std::uint16_t index) {
  if (impl_ == nullptr) {
    return Status::InvalidArgument("FixedBuffers::Release: not initialized");
  }
  const std::size_t idx = static_cast<std::size_t>(index);
  if (idx >= impl_->slots.size()) {
    return Status::InvalidArgument(
        "FixedBuffers::Release: buffer index out of range");
  }
  if (!impl_->slots[idx].in_use) {
    return Status::InvalidArgument(
        "FixedBuffers::Release: buffer slot is not currently acquired");
  }
  impl_->slots[idx].in_use = false;
  --impl_->inflight_count;
  impl_->next_hint = idx;
  return Status::Ok();
}

Status FixedBuffers::Unregister() {
  if (impl_ == nullptr) {
    return Status::Ok();
  }
  const int ret = impl_->UnregisterRaw();
  if (ret == 0) {
    return Status::Ok();
  }
  if (ret == -EBUSY) {
    return Status::Error(
        StatusCode::kBusy,
        "FixedBuffers::Unregister: buffer slots are still in flight");
  }
  return detail::ErrnoToStatus(ret, "io_uring_register(UNREGISTER_BUFFERS)");
}

std::size_t FixedBuffers::buffer_count() const noexcept {
  return impl_ != nullptr ? impl_->buffer_count : 0;
}

std::size_t FixedBuffers::buffer_size() const noexcept {
  return impl_ != nullptr ? impl_->buffer_size : 0;
}

std::size_t FixedBuffers::inflight_count() const noexcept {
  return impl_ != nullptr ? impl_->inflight_count : 0;
}

bool FixedBuffers::is_registered() const noexcept {
  return impl_ != nullptr && impl_->registered;
}

}  // namespace te::io_uring
