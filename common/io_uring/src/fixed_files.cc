#include "te/io_uring/fixed_files.h"

#include <linux/io_uring.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "ring_access.h"
#include "ring_memory.h"
#include "sys_uring.h"

namespace te::io_uring {
namespace {

static_assert(IORING_REGISTER_FILES_SKIP == -2,
              "IORING_REGISTER_FILES_SKIP must be -2");

int UpdateSingleSlot(int ring_fd, std::uint32_t slot, int fd) noexcept {
  struct io_uring_files_update up{};
  up.offset = slot;
  up.resv = 0;
  up.fds = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&fd));
  return detail::IoUringRegister(ring_fd, IORING_REGISTER_FILES_UPDATE, &up, 1);
}

}  // namespace

struct FixedFiles::Impl {
  std::weak_ptr<detail::RingToken> ring_token;
  int ring_fd = -1;
  std::uint32_t capacity = 0;
  std::uint32_t active_count = 0;
  std::uint32_t next_hint = 0;
  bool registered = false;
  std::vector<std::uint8_t> in_use;

  // Returns 0 on success (including already unregistered, ring already
  // closed/destroyed, or -ENXIO), or the negative errno from
  // io_uring_register(UNREGISTER_FILES). Never allocates.
  int UnregisterRaw() noexcept {
    if (!registered) {
      return 0;
    }

    std::shared_ptr<detail::RingToken> token = ring_token.lock();
    if (token != nullptr && token->is_alive() && ring_fd >= 0) {
      const int ret = detail::IoUringRegister(
          ring_fd, IORING_UNREGISTER_FILES, nullptr, 0);
      if (ret < 0 && ret != -ENXIO) {
        return ret;
      }
    }

    registered = false;
    in_use.clear();
    ring_token.reset();
    ring_fd = -1;
    capacity = 0;
    active_count = 0;
    next_hint = 0;
    return 0;
  }

  Status UpdateSlotChecked(std::uint32_t slot, int fd, const char* context) {
    std::shared_ptr<detail::RingToken> token = ring_token.lock();
    if (token == nullptr || !token->is_alive() || ring_fd < 0) {
      return Status::Error(StatusCode::kBadFileDescriptor,
                           std::string(context) + ": IoUring is not alive");
    }

    const int ret = UpdateSingleSlot(ring_fd, slot, fd);
    if (ret < 0) {
      return detail::ErrnoToStatus(
          ret, "io_uring_register(REGISTER_FILES_UPDATE)");
    }
    if (ret != 1) {
      return Status::Error(
          StatusCode::kIoError,
          std::string(context) + ": unexpected update count");
    }
    return Status::Ok();
  }
};

FixedFiles::FixedFiles(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

FixedFiles::~FixedFiles() noexcept {
  if (impl_ == nullptr || !impl_->registered) {
    return;
  }
  (void)impl_->UnregisterRaw();
}

StatusOr<std::unique_ptr<FixedFiles>> FixedFiles::Create(
    IoUring& ring, std::uint32_t capacity) {
  if (capacity == 0) {
    return Status::InvalidArgument(
        "FixedFiles::Create: capacity must be non-zero");
  }
  if (capacity == std::numeric_limits<std::uint32_t>::max()) {
    return Status::InvalidArgument(
        "FixedFiles::Create: capacity must be < UINT32_MAX");
  }

  std::weak_ptr<detail::RingToken> weak_token =
      detail::RingAccess::GetToken(ring);
  std::shared_ptr<detail::RingToken> token = weak_token.lock();
  const int ring_fd = detail::RingAccess::GetRingFd(ring);
  if (token == nullptr || !token->is_alive() || ring_fd < 0) {
    return Status::Error(StatusCode::kBadFileDescriptor,
                         "FixedFiles::Create: IoUring is not initialized");
  }

  // Empirical Linux 6.8 ABI: IORING_REGISTER_FILES requires `-1` for empty
  // sparse slots; passing IORING_REGISTER_FILES_SKIP (`-2`) fails with -EBADF.
  // (`IORING_REGISTER_FILES_SKIP` is only meaningful in
  // IORING_REGISTER_FILES_UPDATE to leave a slot unchanged.)
  std::vector<int> initial_fds(capacity, -1);
  const int reg_ret =
      detail::IoUringRegister(ring_fd, IORING_REGISTER_FILES,
                              initial_fds.data(), capacity);
  if (reg_ret < 0) {
    // Do NOT call IORING_UNREGISTER_FILES because registration did not succeed.
    return detail::ErrnoToStatus(reg_ret,
                                 "io_uring_register(REGISTER_FILES)");
  }

  auto impl = std::make_unique<Impl>();
  impl->ring_token = std::move(weak_token);
  impl->ring_fd = ring_fd;
  impl->capacity = capacity;
  impl->active_count = 0;
  impl->next_hint = 0;
  impl->registered = true;
  impl->in_use.assign(capacity, 0);

  return std::unique_ptr<FixedFiles>(new FixedFiles(std::move(impl)));
}

StatusOr<std::uint32_t> FixedFiles::Register(int fd) {
  if (impl_ == nullptr || !impl_->registered) {
    return Status::InvalidArgument(
        "FixedFiles::Register: file table is not registered");
  }
  if (fd < 0) {
    return Status::InvalidArgument("FixedFiles::Register: fd must be >= 0");
  }
  if (impl_->active_count >= impl_->capacity) {
    return Status::Error(StatusCode::kResourceExhausted,
                         "FixedFiles::Register: fixed file table is full");
  }

  const std::uint32_t cap = impl_->capacity;
  for (std::uint32_t step = 0; step < cap; ++step) {
    const std::uint32_t slot = (impl_->next_hint + step) % cap;
    if (impl_->in_use[slot] == 0) {
      Status st = impl_->UpdateSlotChecked(slot, fd, "FixedFiles::Register");
      if (!st.ok()) {
        return st;
      }
      impl_->in_use[slot] = 1;
      ++impl_->active_count;
      impl_->next_hint = (slot + 1U) % cap;
      return slot;
    }
  }

  return Status::Error(StatusCode::kResourceExhausted,
                       "FixedFiles::Register: fixed file table is full");
}

Status FixedFiles::Update(std::uint32_t slot, int fd) {
  if (impl_ == nullptr || !impl_->registered) {
    return Status::InvalidArgument(
        "FixedFiles::Update: file table is not registered");
  }
  if (slot >= impl_->capacity) {
    return Status::InvalidArgument("FixedFiles::Update: slot out of range");
  }
  if (fd < -1) {
    return Status::InvalidArgument(
        "FixedFiles::Update: fd must be >= 0 or -1 to clear");
  }

  Status st = impl_->UpdateSlotChecked(slot, fd, "FixedFiles::Update");
  if (!st.ok()) {
    return st;
  }

  if (fd == -1) {
    if (impl_->in_use[slot] != 0) {
      impl_->in_use[slot] = 0;
      --impl_->active_count;
      impl_->next_hint = slot;
    }
  } else if (impl_->in_use[slot] == 0) {
    impl_->in_use[slot] = 1;
    ++impl_->active_count;
  }
  return Status::Ok();
}

Status FixedFiles::Remove(std::uint32_t slot) {
  if (impl_ == nullptr || !impl_->registered) {
    return Status::InvalidArgument(
        "FixedFiles::Remove: file table is not registered");
  }
  if (slot >= impl_->capacity) {
    return Status::InvalidArgument("FixedFiles::Remove: slot out of range");
  }
  if (impl_->in_use[slot] == 0) {
    return Status::InvalidArgument(
        "FixedFiles::Remove: slot is not currently registered");
  }

  Status st = impl_->UpdateSlotChecked(slot, -1, "FixedFiles::Remove");
  if (!st.ok()) {
    return st;
  }

  impl_->in_use[slot] = 0;
  --impl_->active_count;
  impl_->next_hint = slot;
  return Status::Ok();
}

void FixedFiles::MarkSlotClosed(std::uint32_t slot) noexcept {
  if (impl_ == nullptr || slot >= impl_->in_use.size()) {
    return;
  }
  if (impl_->in_use[slot] != 0) {
    impl_->in_use[slot] = 0;
    --impl_->active_count;
    impl_->next_hint = slot;
  }
}

Status FixedFiles::Unregister() {
  if (impl_ == nullptr) {
    return Status::Ok();
  }
  const int ret = impl_->UnregisterRaw();
  if (ret == 0) {
    return Status::Ok();
  }
  return detail::ErrnoToStatus(ret, "io_uring_register(UNREGISTER_FILES)");
}

std::uint32_t FixedFiles::capacity() const noexcept {
  return impl_ != nullptr ? impl_->capacity : 0;
}

std::uint32_t FixedFiles::active_count() const noexcept {
  return impl_ != nullptr ? impl_->active_count : 0;
}

bool FixedFiles::is_registered() const noexcept {
  return impl_ != nullptr && impl_->registered;
}

}  // namespace te::io_uring
