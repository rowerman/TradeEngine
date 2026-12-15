#include "omsledger/coro/risk_awaiter.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

#include "trading_common/spin_wait.h"

namespace oms {
namespace {

enum class SlotState : std::uint8_t {
  kFree = 0,
  kTombstone = 1,
  kClaiming = 2,
  kActive = 3,
  kSuspended = 4,
  kCompleting = 5,
  kCompleted = 6,
  kQueued = 7,
  kResuming = 8,
  kReleasing = 9,
};

constexpr std::uint64_t kStateBits = 4;
constexpr std::uint64_t kStateMask =
    (std::uint64_t{1} << kStateBits) - 1;

std::uint64_t MakeControl(std::uint64_t generation,
                          SlotState state) noexcept {
  return (generation << kStateBits) |
         static_cast<std::uint64_t>(state);
}

SlotState StateOf(std::uint64_t control) noexcept {
  return static_cast<SlotState>(control & kStateMask);
}

std::uint64_t GenerationOf(std::uint64_t control) noexcept {
  return control >> kStateBits;
}

std::uint64_t NextGeneration(std::uint64_t generation) noexcept {
  ++generation;
  if (generation == 0) {
    generation = 1;
  }
  return generation;
}

bool IsTransient(SlotState state) noexcept {
  return state == SlotState::kClaiming ||
         state == SlotState::kCompleting ||
         state == SlotState::kReleasing;
}

std::size_t InitialSlotIndex(std::uint64_t value) noexcept {
  return static_cast<std::size_t>(value);
}

std::size_t NormalizeCapacity(std::size_t requested) {
  if (requested == 0 ||
      requested > std::numeric_limits<std::size_t>::max() / 2) {
    throw std::invalid_argument("槽位表容量无效");
  }
  std::size_t capacity = 1;
  while (capacity < requested) {
    capacity <<= 1;
  }
  return capacity;
}

struct QueuedCompletion {
  std::size_t slot_index{0};
  std::uint64_t generation{0};
};

// 单生产者单消费者完成队列，队列存储构造期一次分配。
class CompletionQueue {
 public:
  explicit CompletionQueue(std::size_t capacity)
      : capacity_(capacity),
        mask_(capacity - 1),
        cells_(std::make_unique<Cell[]>(capacity)) {}

  bool TryPush(const QueuedCompletion& value) noexcept {
    const std::size_t tail =
        tail_.load(std::memory_order_relaxed);
    if (tail - producer_cached_head_ == capacity_) {
      producer_cached_head_ = head_.load(std::memory_order_acquire);
      if (tail - producer_cached_head_ == capacity_) {
        return false;
      }
    }

    std::construct_at(DataAt(CellAt(tail)), value);
    tail_.store(tail + 1, std::memory_order_release);
    return true;
  }

  bool TryPop(QueuedCompletion& value) noexcept {
    const std::size_t head =
        head_.load(std::memory_order_relaxed);
    if (head == consumer_cached_tail_) {
      consumer_cached_tail_ = tail_.load(std::memory_order_acquire);
      if (head == consumer_cached_tail_) {
        return false;
      }
    }

    QueuedCompletion* completion = DataAt(CellAt(head));
    value = *completion;
    std::destroy_at(completion);
    head_.store(head + 1, std::memory_order_release);
    return true;
  }

 private:
  struct alignas(32) Cell {
    alignas(QueuedCompletion)
        std::array<std::byte, sizeof(QueuedCompletion)> storage{};
  };

  Cell& CellAt(std::size_t position) noexcept {
    return cells_[position & mask_];
  }

  static QueuedCompletion* DataAt(Cell& cell) noexcept {
    return std::launder(
        reinterpret_cast<QueuedCompletion*>(cell.storage.data()));
  }

  std::size_t capacity_;
  std::size_t mask_;
  std::unique_ptr<Cell[]> cells_;
  alignas(64) std::atomic<std::size_t> tail_{0};
  std::size_t producer_cached_head_{0};
  alignas(64) std::atomic<std::size_t> head_{0};
  std::size_t consumer_cached_tail_{0};
};

trading::RiskDecision MakeReject(const trading::OrderCommand& command,
                                 trading::RejectReason reason) {
  return trading::RiskDecision{
      .req_id = command.req_id,
      .order_id = command.order_id,
      .account_id = command.account_id,
      .risk_price = command.price,
      .approved_qty = 0,
      .frozen_amount = 0,
      .cmd_type = command.cmd_type,
      .approved = false,
      .reject_reason = reason,
  };
}

}  // namespace

struct PendingRiskTable::Impl {
  struct alignas(64) Slot {
    std::atomic<std::uint64_t> control{0};
    std::atomic<std::uint64_t> req_id{0};
    std::coroutine_handle<> awaiting;
    trading::RiskDecision decision{};
  };

  struct LocatedSlot {
    std::size_t index;
    std::uint64_t control;
  };

  explicit Impl(std::size_t requested_capacity)
      : capacity_(NormalizeCapacity(requested_capacity)),
        mask_(capacity_ - 1),
        slots_(std::make_unique<Slot[]>(capacity_)),
        home_guards_(std::make_unique<std::atomic<std::uint32_t>[]>(
            capacity_)),
        completions_(
            NormalizeCapacity(std::max<std::size_t>(
                capacity_, 16))) {
    for (std::size_t index = 0; index < capacity_; ++index) {
      home_guards_[index].store(0, std::memory_order_relaxed);
    }
  }

  [[nodiscard]] std::optional<LocatedSlot> Find(
      std::uint64_t req_id) {
    trading::SpinWait wait;
    std::size_t position =
        InitialSlotIndex(req_id) & mask_;
    for (std::size_t probe = 0; probe < capacity_; ++probe) {
      Slot& slot = slots_[position];
      std::uint64_t control = 0;
      SlotState state = SlotState::kFree;
      for (;;) {
        control = slot.control.load(std::memory_order_acquire);
        state = StateOf(control);
        if (!IsTransient(state)) {
          wait.Reset();
          break;
        }
        wait.Wait();
      }

      if (state == SlotState::kFree) {
        return std::nullopt;
      }
      if (state != SlotState::kTombstone &&
          slot.req_id.load(std::memory_order_acquire) == req_id) {
        return LocatedSlot{position, control};
      }
      position = (position + 1) & mask_;
    }
    return std::nullopt;
  }

  void ReleaseOwned(std::size_t index,
                    std::uint64_t generation) noexcept {
    Slot& slot = slots_[index];
    const std::size_t home =
        InitialSlotIndex(
            slot.req_id.load(std::memory_order_relaxed)) & mask_;
    slot.req_id.store(0, std::memory_order_relaxed);
    slot.control.store(MakeControl(generation, SlotState::kTombstone),
                       std::memory_order_release);
    if (index != home) {
      home_guards_[home].fetch_sub(
          1, std::memory_order_acq_rel);
    }
  }

  std::size_t capacity_;
  std::size_t mask_;
  std::unique_ptr<Slot[]> slots_;
  std::unique_ptr<std::atomic<std::uint32_t>[]> home_guards_;
  CompletionQueue completions_;
};

PendingRiskTable::PendingRiskTable(std::size_t capacity)
    : impl_(std::make_unique<Impl>(capacity)) {}

PendingRiskTable::~PendingRiskTable() = default;

RiskCompletionStatus PendingRiskTable::Complete(
    const trading::RiskDecision& decision) {
  if (decision.req_id == 0) {
    return RiskCompletionStatus::kNotFound;
  }

  trading::SpinWait wait;
  for (;;) {
    const std::optional<Impl::LocatedSlot> located =
        impl_->Find(decision.req_id);
    if (!located.has_value()) {
      return RiskCompletionStatus::kNotFound;
    }

    Impl::Slot& slot = impl_->slots_[located->index];
    const SlotState state = StateOf(located->control);
    const std::uint64_t generation =
        GenerationOf(located->control);

    if (state == SlotState::kActive) {
      std::uint64_t expected = located->control;
      if (!slot.control.compare_exchange_strong(
              expected,
              MakeControl(generation, SlotState::kCompleting),
              std::memory_order_acq_rel,
              std::memory_order_acquire)) {
        wait.Wait();
        continue;
      }
      slot.decision = decision;
      // 投递线程尚未挂起时只缓存结果，由 await_suspend 直接取走。
      slot.control.store(MakeControl(generation, SlotState::kCompleted),
                         std::memory_order_release);
      return RiskCompletionStatus::kStored;
    }

    if (state == SlotState::kSuspended) {
      std::uint64_t expected = located->control;
      if (!slot.control.compare_exchange_strong(
              expected,
              MakeControl(generation, SlotState::kCompleting),
              std::memory_order_acq_rel,
              std::memory_order_acquire)) {
        wait.Wait();
        continue;
      }
      slot.decision = decision;
      slot.control.store(MakeControl(generation, SlotState::kQueued),
                         std::memory_order_release);

      // 完成线程只排队；真正的 resume 留给单线程 CallbackLoop。
      const bool pushed = impl_->completions_.TryPush(
          QueuedCompletion{located->index, generation});
      if (pushed) {
        return RiskCompletionStatus::kQueued;
      }

      std::uint64_t queued =
          MakeControl(generation, SlotState::kQueued);
      if (slot.control.compare_exchange_strong(
              queued, MakeControl(generation, SlotState::kSuspended),
              std::memory_order_acq_rel,
              std::memory_order_acquire)) {
        return RiskCompletionStatus::kBackpressured;
      }
      return RiskCompletionStatus::kNotFound;
    }

    return RiskCompletionStatus::kNotFound;
  }
}

std::size_t PendingRiskTable::RunCallbacks() {
  std::size_t resumed = 0;
  QueuedCompletion completion;
  while (impl_->completions_.TryPop(completion)) {
    const std::size_t index = completion.slot_index;
    if (index >= impl_->capacity_) {
      continue;
    }

    Impl::Slot& slot = impl_->slots_[index];
    std::uint64_t queued =
        MakeControl(completion.generation, SlotState::kQueued);
    const std::uint64_t resuming =
        MakeControl(completion.generation, SlotState::kResuming);
    // generation 与状态共同防止已撤销槽位被陈旧完成项误恢复。
    if (!slot.control.compare_exchange_strong(
            queued, resuming, std::memory_order_acq_rel,
            std::memory_order_acquire)) {
      continue;
    }

    const std::coroutine_handle<> awaiting = slot.awaiting;
    if (awaiting && !awaiting.done()) {
      awaiting.resume();
      ++resumed;
    } else {
      Cancel(SlotHandle{index, completion.generation});
    }
  }
  return resumed;
}

std::size_t PendingRiskTable::size() const noexcept {
  std::size_t registered = 0;
  for (std::size_t index = 0; index < impl_->capacity_; ++index) {
    const SlotState state =
        StateOf(impl_->slots_[index].control.load(
            std::memory_order_acquire));
    if (state != SlotState::kFree &&
        state != SlotState::kTombstone) {
      ++registered;
    }
  }
  return registered;
}

std::size_t PendingRiskTable::capacity() const noexcept {
  return impl_->capacity_;
}

PendingRiskTable::RegistrationStatus PendingRiskTable::Register(
    std::uint64_t req_id, std::coroutine_handle<> awaiting,
    SlotHandle& handle) {
  if (req_id == 0 || !awaiting) {
    return RegistrationStatus::kInvalidRequest;
  }

  trading::SpinWait wait;
  for (;;) {
    const std::size_t initial =
        InitialSlotIndex(req_id) & impl_->mask_;

    // 无同低位冲突时直接复用主槽，保持顺序请求的缓存局部性。
    if (impl_->home_guards_[initial].load(
            std::memory_order_acquire) == 0) {
      Impl::Slot& home_slot = impl_->slots_[initial];
      std::uint64_t home_control =
          home_slot.control.load(std::memory_order_acquire);
      const SlotState home_state = StateOf(home_control);
      if (!IsTransient(home_state) &&
          (home_state == SlotState::kFree ||
           home_state == SlotState::kTombstone)) {
        const std::uint64_t generation =
            NextGeneration(GenerationOf(home_control));
        if (home_slot.control.compare_exchange_strong(
                home_control,
                MakeControl(generation, SlotState::kClaiming),
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
          if (impl_->home_guards_[initial].load(
                  std::memory_order_acquire) != 0) {
            home_slot.control.store(
                MakeControl(generation, SlotState::kTombstone),
                std::memory_order_release);
            wait.Wait();
            continue;
          }
          home_slot.req_id.store(req_id, std::memory_order_relaxed);
          home_slot.awaiting = awaiting;
          home_slot.decision = {};
          home_slot.control.store(
              MakeControl(generation, SlotState::kActive),
              std::memory_order_release);
          handle = SlotHandle{initial, generation};
          return RegistrationStatus::kRegistered;
        }
        wait.Wait();
        continue;
      }
    }

    // 冲突路径持有 home guard，防止并发快路径绕过开放寻址查重。
    impl_->home_guards_[initial].fetch_add(
        1, std::memory_order_acq_rel);
    std::size_t first_available = impl_->capacity_;
    std::uint64_t first_control = 0;

    for (std::size_t probe = 0; probe < impl_->capacity_; ++probe) {
      const std::size_t position =
          (initial + probe) & impl_->mask_;
      Impl::Slot& slot = impl_->slots_[position];

      std::uint64_t control = 0;
      SlotState state = SlotState::kFree;
      for (;;) {
        control = slot.control.load(std::memory_order_acquire);
        state = StateOf(control);
        if (!IsTransient(state)) {
          wait.Reset();
          break;
        }
        wait.Wait();
      }

      if (state == SlotState::kFree ||
          state == SlotState::kTombstone) {
        if (first_available == impl_->capacity_) {
          first_available = position;
          first_control = control;
        }
        if (state == SlotState::kFree) {
          break;
        }
        continue;
      }

      if (slot.req_id.load(std::memory_order_acquire) == req_id) {
        impl_->home_guards_[initial].fetch_sub(
            1, std::memory_order_acq_rel);
        return RegistrationStatus::kDuplicate;
      }
    }

    if (first_available == impl_->capacity_) {
      impl_->home_guards_[initial].fetch_sub(
          1, std::memory_order_acq_rel);
      return RegistrationStatus::kCapacityExhausted;
    }

    const std::uint64_t generation =
        NextGeneration(GenerationOf(first_control));
    Impl::Slot& slot = impl_->slots_[first_available];
    // 先独占槽位，再发布键和协程句柄，避免并发查找看到半写入数据。
    if (!slot.control.compare_exchange_strong(
            first_control,
            MakeControl(generation, SlotState::kClaiming),
            std::memory_order_acq_rel,
            std::memory_order_acquire)) {
      impl_->home_guards_[initial].fetch_sub(
          1, std::memory_order_acq_rel);
      wait.Wait();
      continue;
    }

    slot.req_id.store(req_id, std::memory_order_relaxed);
    slot.awaiting = awaiting;
    slot.decision = {};
    slot.control.store(MakeControl(generation, SlotState::kActive),
                       std::memory_order_release);
    if (first_available == initial) {
      impl_->home_guards_[initial].fetch_sub(
          1, std::memory_order_acq_rel);
    }
    handle = SlotHandle{first_available, generation};
    return RegistrationStatus::kRegistered;
  }
}

PendingRiskTable::SuspendStatus PendingRiskTable::MarkSuspended(
    SlotHandle handle, trading::RiskDecision& early_result) {
  if (!handle.valid() || handle.index >= impl_->capacity_) {
    return SuspendStatus::kMissing;
  }

  Impl::Slot& slot = impl_->slots_[handle.index];
  trading::SpinWait wait;
  for (;;) {
    std::uint64_t control =
        slot.control.load(std::memory_order_acquire);
    const SlotState state = StateOf(control);
    if (GenerationOf(control) != handle.generation ||
        state == SlotState::kFree ||
        state == SlotState::kTombstone) {
      return SuspendStatus::kMissing;
    }
    if (IsTransient(state)) {
      wait.Wait();
      continue;
    }

    if (state == SlotState::kActive) {
      if (slot.control.compare_exchange_strong(
              control,
              MakeControl(handle.generation, SlotState::kSuspended),
              std::memory_order_acq_rel,
              std::memory_order_acquire)) {
        return SuspendStatus::kSuspended;
      }
      continue;
    }

    if (state == SlotState::kCompleted) {
      early_result = slot.decision;
      if (slot.control.compare_exchange_strong(
              control,
              MakeControl(handle.generation, SlotState::kReleasing),
              std::memory_order_acq_rel,
              std::memory_order_acquire)) {
        impl_->ReleaseOwned(handle.index, handle.generation);
        return SuspendStatus::kCompleted;
      }
      continue;
    }

    return SuspendStatus::kMissing;
  }
}

trading::RiskDecision PendingRiskTable::TakeDecision(
    SlotHandle handle) const {
  if (!handle.valid() || handle.index >= impl_->capacity_) {
    throw std::logic_error("risk awaiter slot is invalid");
  }

  const Impl::Slot& slot = impl_->slots_[handle.index];
  const std::uint64_t control =
      slot.control.load(std::memory_order_acquire);
  const SlotState state = StateOf(control);
  if (GenerationOf(control) != handle.generation ||
      (state != SlotState::kCompleted &&
       state != SlotState::kQueued &&
       state != SlotState::kResuming)) {
    throw std::logic_error("risk awaiter completed without a decision");
  }
  return slot.decision;
}

void PendingRiskTable::Cancel(SlotHandle handle) noexcept {
  if (!handle.valid() || handle.index >= impl_->capacity_) {
    return;
  }

  Impl::Slot& slot = impl_->slots_[handle.index];
  trading::SpinWait wait;
  for (;;) {
    std::uint64_t control =
        slot.control.load(std::memory_order_acquire);
    const SlotState state = StateOf(control);
    if (GenerationOf(control) != handle.generation ||
        state == SlotState::kFree ||
        state == SlotState::kTombstone) {
      return;
    }
    if (IsTransient(state)) {
      wait.Wait();
      continue;
    }

    if (state == SlotState::kResuming) {
      slot.control.store(
          MakeControl(handle.generation, SlotState::kReleasing),
          std::memory_order_release);
      impl_->ReleaseOwned(handle.index, handle.generation);
      return;
    }

    if (state != SlotState::kActive &&
        state != SlotState::kSuspended &&
        state != SlotState::kCompleted &&
        state != SlotState::kQueued) {
      return;
    }

    if (slot.control.compare_exchange_strong(
            control,
            MakeControl(handle.generation, SlotState::kReleasing),
            std::memory_order_acq_rel,
            std::memory_order_acquire)) {
      impl_->ReleaseOwned(handle.index, handle.generation);
      return;
    }
  }
}

RiskAwaiter::RiskAwaiter(PendingRiskTable& table,
                         trading::RiskOrderRequest request,
                         Submit submit)
    : table_(&table),
      request_(std::move(request)),
      submit_(std::move(submit)) {}

RiskAwaiter::~RiskAwaiter() {
  if (slot_.valid()) {
    table_->Cancel(slot_);
  }
}

bool RiskAwaiter::await_suspend(std::coroutine_handle<> awaiting) {
  if (request_.command.req_id == 0) {
    immediate_result_ = MakeReject(
        request_.command, trading::RejectReason::kInvalidOrder);
    return false;
  }

  PendingRiskTable::SlotHandle handle;
  switch (table_->Register(request_.command.req_id, awaiting, handle)) {
    case PendingRiskTable::RegistrationStatus::kRegistered:
      slot_ = handle;
      break;
    case PendingRiskTable::RegistrationStatus::kDuplicate:
      failure_ = std::make_exception_ptr(
          std::logic_error("duplicate risk req_id"));
      return false;
    case PendingRiskTable::RegistrationStatus::kInvalidRequest:
      immediate_result_ = MakeReject(
          request_.command, trading::RejectReason::kInvalidOrder);
      return false;
    case PendingRiskTable::RegistrationStatus::kCapacityExhausted:
      immediate_result_ = MakeReject(
          request_.command,
          trading::RejectReason::kSystemUnavailable);
      return false;
  }

  bool submitted = false;
  try {
    submitted = submit_(request_);
  } catch (...) {
    table_->Cancel(handle);
    slot_ = {};
    failure_ = std::current_exception();
    return false;
  }
  if (!submitted) {
    table_->Cancel(handle);
    slot_ = {};
    immediate_result_ = MakeReject(
        request_.command, trading::RejectReason::kSystemUnavailable);
    return false;
  }

  trading::RiskDecision early_result{};
  switch (table_->MarkSuspended(slot_, early_result)) {
    case PendingRiskTable::SuspendStatus::kSuspended:
      return true;
    case PendingRiskTable::SuspendStatus::kCompleted:
      immediate_result_ = early_result;
      slot_ = {};
      return false;
    case PendingRiskTable::SuspendStatus::kMissing:
      slot_ = {};
      failure_ = std::make_exception_ptr(
          std::logic_error("risk awaiter registration disappeared"));
      return false;
  }
  return false;
}

trading::RiskDecision RiskAwaiter::await_resume() {
  if (failure_) {
    std::rethrow_exception(failure_);
  }
  if (immediate_result_.has_value()) {
    return std::move(*immediate_result_);
  }
  if (slot_.valid()) {
    return table_->TakeDecision(slot_);
  }
  throw std::logic_error("risk awaiter completed without a decision");
}

}  // namespace oms
