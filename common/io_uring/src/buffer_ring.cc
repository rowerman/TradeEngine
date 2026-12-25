#include "te/io_uring/buffer_ring.h"

#include <linux/io_uring.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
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
#include "sys_uring.h"

namespace te::io_uring {
namespace {

inline constexpr std::size_t kDefaultPageSize = 4096;
inline constexpr std::uint32_t kMaxPbufRingEntries = 32768;

static_assert(std::atomic<std::uint16_t>::is_always_lock_free,
              "ProvidedBufferRing tail requires lock-free uint16_t atomics");

static_assert(ToRecvIoprioBits(RecvIoprioFlag::kNone) == 0,
              "RecvIoprioFlag::kNone must be 0");
#ifdef IORING_RECV_MULTISHOT
static_assert(ToRecvIoprioBits(RecvIoprioFlag::kMultishot) ==
                  static_cast<std::uint16_t>(IORING_RECV_MULTISHOT),
              "RecvIoprioFlag::kMultishot must match IORING_RECV_MULTISHOT");
static_assert(kRecvMultishot ==
                  static_cast<std::uint16_t>(IORING_RECV_MULTISHOT),
              "kRecvMultishot must match IORING_RECV_MULTISHOT");
#endif

// Verify kernel buffer-ring ABI assumptions used by WriteSlot().
static_assert(sizeof(struct io_uring_buf) == 16,
              "io_uring_buf must be 16 bytes");
static_assert(offsetof(struct io_uring_buf, addr) == 0,
              "io_uring_buf::addr offset mismatch");
static_assert(offsetof(struct io_uring_buf, len) == 8,
              "io_uring_buf::len offset mismatch");
static_assert(offsetof(struct io_uring_buf, bid) == 12,
              "io_uring_buf::bid offset mismatch");
static_assert(offsetof(struct io_uring_buf, resv) == 14,
              "io_uring_buf::resv offset mismatch");
static_assert(sizeof(struct io_uring_buf_reg) == 40,
              "io_uring_buf_reg layout mismatch");
static_assert(offsetof(struct io_uring_buf_reg, ring_addr) == 0,
              "io_uring_buf_reg::ring_addr offset mismatch");
static_assert(offsetof(struct io_uring_buf_reg, ring_entries) == 8,
              "io_uring_buf_reg::ring_entries offset mismatch");
static_assert(offsetof(struct io_uring_buf_reg, bgid) == 12,
              "io_uring_buf_reg::bgid offset mismatch");
static_assert(offsetof(struct io_uring_buf_reg, flags) == 14,
              "io_uring_buf_reg::flags offset mismatch");
static_assert(offsetof(struct io_uring_buf_reg, resv) == 16,
              "io_uring_buf_reg::resv offset mismatch");

struct FreeDeleter {
  void operator()(void* ptr) const noexcept { std::free(ptr); }
};

struct MmapDeleter {
  std::size_t size = 0;
  void operator()(void* ptr) const noexcept {
    if (ptr != nullptr && ptr != MAP_FAILED) {
      (void)::munmap(ptr, size);
    }
  }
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

std::size_t RoundUpToPage(std::size_t bytes, std::size_t page_size) noexcept {
  return (bytes + page_size - 1) & ~(page_size - 1);
}

}  // namespace

struct ProvidedBufferRing::Impl {
  std::weak_ptr<detail::RingToken> ring_token;
  int ring_fd = -1;
  std::uint16_t buf_group = 0;
  std::uint32_t ring_entries = 0;
  std::uint32_t buffer_size = 0;
  std::uint32_t ring_mask = 0;
  std::uint16_t tail = 0;
  struct io_uring_buf_ring* ring = nullptr;
  std::unique_ptr<void, MmapDeleter> ring_storage;
  bool registered = false;
  std::vector<std::unique_ptr<void, FreeDeleter>> buffers;
  std::vector<std::uint8_t> checked_out;
  std::uint32_t in_use_count = 0;

  ~Impl() noexcept {
    if (UnregisterRaw() != 0) {
      // The ring is still alive and IORING_UNREGISTER_PBUF_RING unexpectedly
      // failed, so the kernel may still hold pinned references to the ring and
      // buffers. Intentionally leak them instead of freeing/unmapping memory
      // out from under the kernel.
      (void)ring_storage.release();
      for (auto& b : buffers) {
        (void)b.release();
      }
    }
    FreeResources();
  }

  const void* PeekBuffer(std::uint16_t bid) const noexcept {
    if (!registered || bid >= ring_entries) {
      return nullptr;
    }
    return buffers[bid].get();
  }

  void* BorrowBuffer(std::uint16_t bid) noexcept {
    if (!registered || bid >= ring_entries) {
      return nullptr;
    }
    if (checked_out[bid] == 0) {
      checked_out[bid] = 1;
      ++in_use_count;
    }
    return buffers[bid].get();
  }

  // Writes the next ring slot without touching `resv`, because slot 0's
  // `resv` field aliases `io_uring_buf_ring::tail`.
  void WriteSlot(std::uint16_t bid) noexcept {
    const std::uint32_t slot = static_cast<std::uint32_t>(tail) & ring_mask;
    struct io_uring_buf* entry = &ring->bufs[slot];
    entry->addr = static_cast<__u64>(
        reinterpret_cast<std::uintptr_t>(buffers[bid].get()));
    entry->len = buffer_size;
    entry->bid = bid;
    tail = static_cast<std::uint16_t>(tail + 1U);
    if (checked_out[bid] != 0) {
      checked_out[bid] = 0;
      --in_use_count;
    }
  }

  void PublishTail() noexcept {
    __atomic_store_n(&ring->tail, tail, __ATOMIC_RELEASE);
  }

  void RecycleOne(std::uint16_t bid) noexcept {
    if (!registered || ring == nullptr || bid >= ring_entries) {
      return;
    }
    WriteSlot(bid);
    PublishTail();
  }

  void RecycleMany(const std::uint16_t* bids, std::uint32_t count) noexcept {
    if (!registered || ring == nullptr) {
      return;
    }
    bool wrote = false;
    for (std::uint32_t i = 0; i < count; ++i) {
      if (bids[i] >= ring_entries) {
        continue;
      }
      WriteSlot(bids[i]);
      wrote = true;
    }
    if (wrote) {
      PublishTail();
    }
  }

  // Returns 0 on success (including already unregistered, ring already
  // closed/destroyed, or -ENXIO/-ENOENT), or the negative errno from
  // io_uring_register(UNREGISTER_PBUF_RING). Never allocates.
  int UnregisterRaw() noexcept {
    if (!registered) {
      return 0;
    }

    std::shared_ptr<detail::RingToken> token = ring_token.lock();
    if (token != nullptr && token->is_alive() && ring_fd >= 0) {
      struct io_uring_buf_reg reg{};
      reg.bgid = buf_group;
      const int ret = detail::IoUringRegister(
          ring_fd, IORING_UNREGISTER_PBUF_RING, &reg, 1);
      if (ret < 0 && ret != -ENXIO && ret != -ENOENT) {
        return ret;
      }
    }

    FreeResources();
    return 0;
  }

  void FreeResources() noexcept {
    registered = false;
    ring = nullptr;
    ring_storage.reset();
    buffers.clear();
    checked_out.clear();
    ring_token.reset();
    ring_fd = -1;
    buf_group = 0;
    ring_entries = 0;
    buffer_size = 0;
    ring_mask = 0;
    tail = 0;
    in_use_count = 0;
  }
};

ProvidedBufferRing::ProvidedBufferRing(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

ProvidedBufferRing::~ProvidedBufferRing() noexcept = default;

ProvidedBufferRing::ProvidedBufferRing(ProvidedBufferRing&& other) noexcept =
    default;

ProvidedBufferRing& ProvidedBufferRing::operator=(
    ProvidedBufferRing&& other) noexcept = default;

StatusOr<std::unique_ptr<ProvidedBufferRing>> ProvidedBufferRing::Create(
    IoUring& ring, std::uint16_t buf_group, std::uint32_t ring_entries,
    std::uint32_t buffer_size) {
  if (ring_entries == 0) {
    return Status::InvalidArgument(
        "ProvidedBufferRing::Create: ring_entries must be non-zero");
  }
  if (ring_entries > kMaxPbufRingEntries) {
    return Status::InvalidArgument(
        "ProvidedBufferRing::Create: ring_entries exceeds 32768");
  }
  if ((ring_entries & (ring_entries - 1U)) != 0) {
    return Status::InvalidArgument(
        "ProvidedBufferRing::Create: ring_entries must be a power of two");
  }
  if (buffer_size == 0) {
    return Status::InvalidArgument(
        "ProvidedBufferRing::Create: buffer_size must be non-zero");
  }
  if (ring_entries > std::numeric_limits<std::size_t>::max() / buffer_size) {
    return Status::InvalidArgument(
        "ProvidedBufferRing::Create: total buffer size overflow");
  }
  if (ring_entries >
      std::numeric_limits<std::size_t>::max() / sizeof(struct io_uring_buf)) {
    return Status::InvalidArgument(
        "ProvidedBufferRing::Create: ring memory size overflow");
  }

  std::weak_ptr<detail::RingToken> weak_token =
      detail::RingAccess::GetToken(ring);
  std::shared_ptr<detail::RingToken> token = weak_token.lock();
  const int ring_fd = detail::RingAccess::GetRingFd(ring);
  if (token == nullptr || !token->is_alive() || ring_fd < 0) {
    return Status::Error(StatusCode::kBadFileDescriptor,
                         "ProvidedBufferRing::Create: IoUring is not initialized");
  }

  const std::size_t page_size = GetPageSize();
  const std::size_t ring_raw_bytes =
      static_cast<std::size_t>(ring_entries) * sizeof(struct io_uring_buf);
  if (ring_raw_bytes > std::numeric_limits<std::size_t>::max() -
                           (page_size - 1)) {
    return Status::InvalidArgument(
        "ProvidedBufferRing::Create: ring size overflows page alignment");
  }
  const std::size_t ring_bytes = RoundUpToPage(ring_raw_bytes, page_size);

  void* raw_ring = ::mmap(nullptr, ring_bytes, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (raw_ring == MAP_FAILED) {
    const int err = errno;
    return detail::ErrnoToStatus(err != 0 ? -err : -ENOMEM,
                                 "mmap(ProvidedBufferRing)");
  }
  std::unique_ptr<void, MmapDeleter> ring_guard(
      raw_ring, MmapDeleter{ring_bytes});
  std::memset(raw_ring, 0, ring_bytes);
  auto* br = static_cast<struct io_uring_buf_ring*>(raw_ring);

  std::vector<std::unique_ptr<void, FreeDeleter>> buffers;
  buffers.reserve(ring_entries);
  for (std::uint32_t i = 0; i < ring_entries; ++i) {
    void* raw = nullptr;
    const int rc = ::posix_memalign(&raw, page_size, buffer_size);
    if (rc != 0) {
      return detail::ErrnoToStatus(rc, "posix_memalign");
    }
    std::memset(raw, 0, buffer_size);
    std::unique_ptr<void, FreeDeleter> slot(raw);
    buffers.push_back(std::move(slot));
  }

  // Pre-populate every slot and publish the initial tail with release.
  for (std::uint32_t i = 0; i < ring_entries; ++i) {
    struct io_uring_buf* entry = &br->bufs[i];
    entry->addr = static_cast<__u64>(
        reinterpret_cast<std::uintptr_t>(buffers[i].get()));
    entry->len = buffer_size;
    entry->bid = static_cast<__u16>(i);
  }
  const std::uint16_t initial_tail =
      static_cast<std::uint16_t>(ring_entries);
  __atomic_store_n(&br->tail, initial_tail, __ATOMIC_RELEASE);

  auto impl = std::make_unique<Impl>();
  impl->ring_token = weak_token;
  impl->ring_fd = ring_fd;
  impl->buf_group = buf_group;
  impl->ring_entries = ring_entries;
  impl->ring_mask = ring_entries - 1U;
  impl->buffer_size = buffer_size;
  impl->tail = initial_tail;
  impl->buffers = std::move(buffers);
  impl->checked_out.assign(ring_entries, 0);
  impl->in_use_count = 0;

  struct io_uring_buf_reg reg{};
  reg.ring_addr = static_cast<__u64>(
      reinterpret_cast<std::uintptr_t>(raw_ring));
  reg.ring_entries = ring_entries;
  reg.bgid = buf_group;
  reg.flags = 0;
  const int reg_ret = detail::IoUringRegister(
      ring_fd, IORING_REGISTER_PBUF_RING, &reg, 1);
  if (reg_ret < 0) {
    // `impl` frees all buffer storage on destruction; `ring_guard` unmaps
    // the ring because registration did not succeed.
    return detail::ErrnoToStatus(
        reg_ret, "io_uring_register(REGISTER_PBUF_RING)");
  }

  impl->ring = br;
  impl->ring_storage = std::move(ring_guard);
  impl->registered = true;

  return std::unique_ptr<ProvidedBufferRing>(
      new ProvidedBufferRing(std::move(impl)));
}

void* ProvidedBufferRing::GetBuffer(std::uint16_t bid) noexcept {
  if (impl_ == nullptr) {
    return nullptr;
  }
  return impl_->BorrowBuffer(bid);
}

const void* ProvidedBufferRing::GetBuffer(std::uint16_t bid) const noexcept {
  if (impl_ == nullptr) {
    return nullptr;
  }
  return impl_->PeekBuffer(bid);
}

void ProvidedBufferRing::Recycle(std::uint16_t bid) noexcept {
  if (impl_ == nullptr) {
    return;
  }
  impl_->RecycleOne(bid);
}

void ProvidedBufferRing::RecycleBatch(const std::uint16_t* bids,
                                      std::uint32_t count) noexcept {
  if (impl_ == nullptr || bids == nullptr || count == 0) {
    return;
  }
  impl_->RecycleMany(bids, count);
}

Status ProvidedBufferRing::Unregister() {
  if (impl_ == nullptr) {
    return Status::Ok();
  }
  const int ret = impl_->UnregisterRaw();
  if (ret == 0) {
    return Status::Ok();
  }
  return detail::ErrnoToStatus(ret,
                               "io_uring_register(UNREGISTER_PBUF_RING)");
}

std::uint16_t ProvidedBufferRing::buf_group() const noexcept {
  return impl_ != nullptr ? impl_->buf_group : 0;
}

std::uint32_t ProvidedBufferRing::ring_entries() const noexcept {
  return impl_ != nullptr ? impl_->ring_entries : 0;
}

std::uint32_t ProvidedBufferRing::buffer_size() const noexcept {
  return impl_ != nullptr ? impl_->buffer_size : 0;
}

std::uint32_t ProvidedBufferRing::in_use_count() const noexcept {
  return impl_ != nullptr ? impl_->in_use_count : 0;
}

bool ProvidedBufferRing::is_registered() const noexcept {
  return impl_ != nullptr && impl_->registered;
}

}  // namespace te::io_uring
