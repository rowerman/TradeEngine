#ifndef TE_IO_URING_ADAPTERS_NET_IO_URING_POLLER_H_
#define TE_IO_URING_ADAPTERS_NET_IO_URING_POLLER_H_

#include "te/io_uring/cqe.h"
#include "te/io_uring/io_ring.h"
#include "te/io_uring/ops_net.h"
#include "te/io_uring/sqe.h"
#include "te/io_uring/status.h"
#include "te/net/base/logging.h"
#include "te/net/channel.h"
#include "te/net/poller.h"

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <poll.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace te::net {

// Poller adapter backed by te::io_uring IORING_OP_POLL_ADD one-shot requests.
// Re-arms completed channels on the next Poll() to preserve level-triggered
// semantics. User data always encodes (slot_index, generation); raw Channel*
// pointers never cross the kernel boundary.
class IoUringPoller : public Poller {
 public:
  static std::unique_ptr<IoUringPoller> Create(
      EventLoop* loop, const io_uring::RingOptions& opts = {}) {
    if (loop == nullptr) {
      return nullptr;
    }
    auto ring = io_uring::IoUring::Create(opts);
    if (!ring) {
      LOG_ERROR << "IoUringPoller::Create() failed: "
                << ring.status().ToString();
      return nullptr;
    }
    return std::unique_ptr<IoUringPoller>(
        new IoUringPoller(loop, std::move(*ring)));
  }

  ~IoUringPoller() override = default;

  IoUringPoller(const IoUringPoller&) = delete;
  IoUringPoller& operator=(const IoUringPoller&) = delete;

  Timestamp Poll(int timeout_ms, ChannelList* active_channels) override {
    AssertInLoopThread();
    RearmPending();

    io_uring::StatusOr<int> submit_result = [this, timeout_ms]() {
      if (timeout_ms == 0) {
        return ring_->Submit();
      }
      if (timeout_ms > 0) {
        return ring_->SubmitAndWait(
            1, std::chrono::milliseconds(timeout_ms));
      }
      return ring_->SubmitAndWait(1, std::chrono::nanoseconds{-1});
    }();
    if (!submit_result.ok() &&
        submit_result.status().code() != io_uring::StatusCode::kTimedOut) {
      LOG_ERROR << "IoUringPoller::Poll() submit failed: "
                << submit_result.status().ToString();
    }

    const Timestamp now(Timestamp::Now());
    DrainCompletions(active_channels);
    return now;
  }

  void UpdateChannel(Channel* channel) override {
    AssertInLoopThread();
    if (channel == nullptr) {
      return;
    }
    const int fd = channel->Fd();
    if (fd < 0) {
      LOG_ERROR << "IoUringPoller::UpdateChannel() invalid fd=" << fd;
      return;
    }

    std::uint32_t slot_index = 0;
    const auto it = slot_by_channel_.find(channel);
    if (it == slot_by_channel_.end()) {
      if (channels_.find(fd) != channels_.end()) {
        LOG_ERROR << "IoUringPoller::UpdateChannel() fd=" << fd
                  << " already in channel map";
        return;
      }
      if (!AllocateSlot(channel, &slot_index)) {
        LOG_ERROR << "IoUringPoller::UpdateChannel() slot table exhausted";
        return;
      }
      channels_[fd] = channel;
      slot_by_channel_[channel] = slot_index;
      channel->SetIndex(static_cast<int>(slot_index));
    } else {
      slot_index = it->second;
      const auto cit = channels_.find(fd);
      if (cit == channels_.end() || cit->second != channel) {
        LOG_ERROR << "IoUringPoller::UpdateChannel() fd=" << fd
                  << " channel map mismatch";
        return;
      }
    }

    Slot& slot = slots_[slot_index];
    if (slot.armed) {
      const std::uint64_t old_user_data =
          io_uring::PackUserData(slot_index, slot.generation);
      QueuePollRemove(old_user_data);
      slot.generation = NextGeneration(slot.generation);
      slot.armed = false;
      slot.armed_events = 0;
    }

    if (channel->IsNoneEvent()) {
      slot.needs_rearm = false;
      slot.armed_events = 0;
    } else {
      slot.armed_events = static_cast<std::uint32_t>(channel->Events());
      slot.needs_rearm = true;
    }
  }

  void RemoveChannel(Channel* channel) override {
    AssertInLoopThread();
    if (channel == nullptr) {
      return;
    }
    const int fd = channel->Fd();
    const auto it = slot_by_channel_.find(channel);
    if (it == slot_by_channel_.end()) {
      LOG_ERROR << "IoUringPoller::RemoveChannel() fd=" << fd
                << " not found";
      return;
    }
    const std::uint32_t slot_index = it->second;
    slot_by_channel_.erase(it);
    const auto cit = channels_.find(fd);
    if (cit != channels_.end() && cit->second == channel) {
      channels_.erase(cit);
    }

    Slot& slot = slots_[slot_index];
    if (slot.armed) {
      const std::uint64_t old_user_data =
          io_uring::PackUserData(slot_index, slot.generation);
      QueuePollRemove(old_user_data);
    }
    slot.generation = NextGeneration(slot.generation);
    slot.channel = nullptr;
    slot.armed_events = 0;
    slot.in_use = false;
    slot.armed = false;
    slot.needs_rearm = false;
    free_slots_.push_back(slot_index);
    channel->SetIndex(-1);
  }

 private:
  struct Slot {
    Channel* channel = nullptr;
    std::uint32_t generation = 1;
    std::uint32_t armed_events = 0;
    bool in_use = false;
    bool armed = false;
    bool needs_rearm = false;
  };

  // Sentinel user_data for PrepPollRemove acks. Distinct from the timeout and
  // cancel sentinels in io_ring.h. Slot indices fit in Channel::Index() (int)
  // and stay far below the sentinel low-word range (0xFFFFFFFD..0xFFFFFFFF),
  // so any PackUserData() result can never equal kPollRemoveUserData or either
  // internal io_uring sentinel.
  static constexpr std::uint64_t kPollRemoveUserData = ~std::uint64_t{0};
  static constexpr std::size_t kMaxSlots = 0x7FFFFFFEu;
  static_assert(kPollRemoveUserData != io_uring::kTimeoutSentinelUserData,
                "poll-remove sentinel must not collide with timeout sentinel");
  static_assert(kPollRemoveUserData != io_uring::kCancelSentinelUserData,
                "poll-remove sentinel must not collide with cancel sentinel");

  IoUringPoller(EventLoop* loop, std::unique_ptr<io_uring::IoUring> ring)
      : Poller(loop), ring_(std::move(ring)) {}

  static std::uint32_t NextGeneration(std::uint32_t current) noexcept {
    const std::uint32_t next = current + 1;
    return next == 0 ? 1 : next;
  }

  bool AllocateSlot(Channel* channel, std::uint32_t* out_index) {
    std::uint32_t index = 0;
    if (!free_slots_.empty()) {
      index = free_slots_.back();
      free_slots_.pop_back();
    } else {
      if (slots_.size() >= kMaxSlots) {
        return false;
      }
      index = static_cast<std::uint32_t>(slots_.size());
      slots_.emplace_back();
    }
    Slot& slot = slots_[index];
    slot.channel = channel;
    slot.armed_events = 0;
    slot.in_use = true;
    slot.armed = false;
    slot.needs_rearm = false;
    *out_index = index;
    return true;
  }

  io_uring::Sqe* AcquireSqe() {
    for (int attempt = 0; attempt < 16; ++attempt) {
      if (io_uring::Sqe* sqe = ring_->GetSqe()) {
        return sqe;
      }
      auto submitted = ring_->Submit();
      if (!submitted.ok()) {
        LOG_ERROR << "IoUringPoller::AcquireSqe() submit failed: "
                  << submitted.status().ToString();
        return nullptr;
      }
    }
    return ring_->GetSqe();
  }

  void QueuePollRemove(std::uint64_t target_user_data) {
    io_uring::Sqe* sqe = AcquireSqe();
    if (sqe == nullptr) {
      LOG_ERROR << "IoUringPoller::QueuePollRemove() failed to acquire SQE";
      return;
    }
    io_uring::PrepPollRemove(sqe, target_user_data, kPollRemoveUserData);
  }

  void RearmPending() {
    for (std::size_t i = 0; i < slots_.size(); ++i) {
      Slot& slot = slots_[i];
      if (!slot.in_use || slot.channel == nullptr) {
        continue;
      }
      if (!slot.needs_rearm || slot.armed) {
        continue;
      }
      Channel* channel = slot.channel;
      if (channel->IsNoneEvent()) {
        slot.needs_rearm = false;
        continue;
      }
      const int fd = channel->Fd();
      if (fd < 0) {
        slot.needs_rearm = false;
        continue;
      }
      const std::uint32_t events =
          static_cast<std::uint32_t>(channel->Events());
      io_uring::Sqe* sqe = AcquireSqe();
      if (sqe == nullptr) {
        LOG_ERROR << "IoUringPoller::RearmPending() failed for fd=" << fd;
        continue;
      }
      io_uring::PrepPollAdd(sqe, fd, events,
                            io_uring::PackUserData(
                                static_cast<std::uint32_t>(i),
                                slot.generation));
      slot.armed_events = events;
      slot.armed = true;
      slot.needs_rearm = false;
    }
  }

  void DrainCompletions(ChannelList* active_channels) {
    constexpr std::size_t kBatchSize = 64;
    io_uring::CqeView batch[kBatchSize];
    for (;;) {
      std::size_t count = ring_->PeekBatchCqe(batch, kBatchSize);
      if (count == 0) {
        if (ring_->cq_overflow() != 0) {
          (void)ring_->FlushCqOverflow();
          count = ring_->PeekBatchCqe(batch, kBatchSize);
        }
        if (count == 0) {
          break;
        }
      }
      for (std::size_t i = 0; i < count; ++i) {
        HandleCqe(batch[i], active_channels);
      }
      ring_->CqAdvance(count);
    }
  }

  void HandleCqe(const io_uring::CqeView& cqe,
                 ChannelList* active_channels) noexcept {
    const std::uint64_t user_data = cqe.user_data();
    if (user_data == kPollRemoveUserData ||
        user_data == io_uring::kTimeoutSentinelUserData ||
        user_data == io_uring::kCancelSentinelUserData) {
      return;
    }
    const io_uring::UserDataKey key = io_uring::UnpackUserData(user_data);
    if (key.slot >= slots_.size()) {
      return;
    }
    Slot& slot = slots_[key.slot];
    if (!slot.in_use || slot.channel == nullptr ||
        slot.generation != key.generation) {
      return;
    }

    Channel* channel = slot.channel;
    const std::int32_t res = cqe.res();
    slot.armed = false;
    slot.armed_events = 0;
    slot.needs_rearm = !channel->IsNoneEvent();

    if (res < 0) {
      if (res == -ECANCELED || res == -ENOENT || res == -EALREADY) {
        return;
      }
      channel->SetRevents(POLLERR | POLLHUP);
    } else {
      channel->SetRevents(static_cast<int>(res));
    }
    if (active_channels != nullptr) {
      active_channels->push_back(channel);
    }
  }

  std::unique_ptr<io_uring::IoUring> ring_;
  std::vector<Slot> slots_;
  std::vector<std::uint32_t> free_slots_;
  std::unordered_map<Channel*, std::uint32_t> slot_by_channel_;
};

}  // namespace te::net

#endif  // TE_IO_URING_ADAPTERS_NET_IO_URING_POLLER_H_
