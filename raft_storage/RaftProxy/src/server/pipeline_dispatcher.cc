#include "pipeline_dispatcher.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <exception>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "raftkv/net/event_loop.h"

namespace raftproxy {
namespace {

std::size_t SaturatingAdd(std::size_t lhs, std::size_t rhs) {
  if (lhs > std::numeric_limits<std::size_t>::max() - rhs) {
    return std::numeric_limits<std::size_t>::max();
  }
  return lhs + rhs;
}

std::size_t SaturatingSub(std::size_t lhs, std::size_t rhs) {
  return lhs > rhs ? lhs - rhs : 0;
}

std::size_t DecimalDigits(std::size_t value) {
  std::size_t digits = 1;
  while (value >= 10) {
    value /= 10;
    ++digits;
  }
  return digits;
}

std::size_t IntegerDigits(std::int64_t value) {
  if (value == 0) {
    return 1;
  }
  std::size_t digits = 0;
  std::uint64_t magnitude = 0;
  if (value < 0) {
    ++digits;
    magnitude = static_cast<std::uint64_t>(-(value + 1)) + 1;
  } else {
    magnitude = static_cast<std::uint64_t>(value);
  }
  while (magnitude > 0) {
    magnitude /= 10;
    ++digits;
  }
  return digits;
}

bool EqualsIgnoreCaseAscii(std::string_view text, std::string_view upper) {
  if (text.size() != upper.size()) {
    return false;
  }
  for (std::size_t i = 0; i < text.size(); ++i) {
    char c = text[i];
    if (c >= 'a' && c <= 'z') {
      c = static_cast<char>(c - 'a' + 'A');
    }
    if (c != upper[i]) {
      return false;
    }
  }
  return true;
}

std::string SingleLine(std::string_view text) {
  std::string result(text);
  for (char& c : result) {
    if (c == '\r' || c == '\n') {
      c = ' ';
    }
  }
  return result;
}

// 兜底创建错误响应，极端分配失败下仍返回可编码的错误槽值。
RespValue MakeErrorSafe(std::string_view message) noexcept {
  try {
    return MakeError(message);
  } catch (...) {
    RespValue fallback;
    fallback.type = RespType::kError;
    return fallback;
  }
}

RespValue MakeExecutionError(const std::exception& error) noexcept {
  try {
    std::string message = "ERR session execution failed: ";
    message += SingleLine(error.what());
    return MakeError(message);
  } catch (...) {
    return MakeErrorSafe("ERR session execution failed");
  }
}

RespValue MakeExecutionError() noexcept {
  return MakeErrorSafe("ERR session execution failed");
}

std::size_t EstimateValueBytes(const RespValue& value) {
  switch (value.type) {
    case RespType::kSimpleString:
    case RespType::kError:
      // +<text>\r\n 或 -<text>\r\n
      return SaturatingAdd(value.text.size(), 3);
    case RespType::kInteger:
      return SaturatingAdd(IntegerDigits(value.integer), 3);
    case RespType::kBulkString: {
      // $<len>\r\n<text>\r\n
      std::size_t total = 1;
      total = SaturatingAdd(total, DecimalDigits(value.text.size()));
      total = SaturatingAdd(total, 2);
      total = SaturatingAdd(total, value.text.size());
      return SaturatingAdd(total, 2);
    }
    case RespType::kArray: {
      // *<count>\r\n 加递归子元素
      std::size_t total = 1;
      total = SaturatingAdd(total, DecimalDigits(value.elements.size()));
      total = SaturatingAdd(total, 2);
      for (const RespValue& element : value.elements) {
        total = SaturatingAdd(total, EstimateValueBytes(element));
      }
      return total;
    }
    case RespType::kNull:
      // Null 统一编码为 $-1\r\n
      return 5;
  }
  return 0;
}

}  // namespace

bool IsPipelineReadOnlyCommand(const RespValue& command) {
  if (command.type != RespType::kArray || command.elements.empty()) {
    return false;
  }
  const RespValue& name = command.elements.front();
  if (name.type != RespType::kBulkString &&
      name.type != RespType::kSimpleString) {
    return false;
  }
  return EqualsIgnoreCaseAscii(name.text, "GET") ||
         EqualsIgnoreCaseAscii(name.text, "MGET") ||
         EqualsIgnoreCaseAscii(name.text, "PING") ||
         EqualsIgnoreCaseAscii(name.text, "INFO");
}

std::size_t EstimateRespResponseBytes(const RespValue& value) {
  return EstimateValueBytes(value);
}

struct PipelineDispatcher::Slot {
  Slot(std::uint64_t id, RespValue cmd, bool barrier)
      : slot_id(id), command(std::move(cmd)), is_barrier(barrier) {}

  std::uint64_t slot_id;
  RespValue command;
  RespValue response;
  std::size_t bytes = 0;
  bool is_barrier = false;
  bool completed = false;
  std::atomic<bool> settled{false};
};

#if !RAFTPROXY_USE_TE_CORO
class PipelineDispatcher::FinishSlotAwaiter {
 public:
  FinishSlotAwaiter(raftkv::EventLoop* loop,
                    PipelineDispatcher* dispatcher,
                    std::weak_ptr<int> alive,
                    std::shared_ptr<Slot> slot)
      : loop_(loop),
        dispatcher_(dispatcher),
        alive_(std::move(alive)),
        slot_(std::move(slot)) {}

  bool await_ready() const noexcept { return false; }

  void await_suspend(std::coroutine_handle<>) {
    std::shared_ptr<Slot> slot = std::move(slot_);
    PipelineDispatcher* dispatcher = dispatcher_;
    std::weak_ptr<int> alive = std::move(alive_);
    try {
      loop_->QueueInLoop([dispatcher, alive, slot = std::move(slot)]() mutable {
        if (alive.expired()) {
          return;
        }
        // 先移出旧协程所有权但不销毁帧；FinishSlot 内可安全派发下一槽位。
        std::optional<Task<void>> finished;
        if (dispatcher->serial_task_.has_value()) {
          finished.emplace(std::move(*dispatcher->serial_task_));
          dispatcher->serial_task_.reset();
        }
        dispatcher->FinishSlot(std::move(slot));
        // finished 在回调末尾析构，绝不在 Resume 栈内自销毁协程帧。
      });
    } catch (...) {
      // 入队失败不得让异常穿透 await_suspend 逃逸到 DoPendingFunctors。
    }
  }

  void await_resume() const noexcept {}

 private:
  raftkv::EventLoop* loop_;
  PipelineDispatcher* dispatcher_;
  std::weak_ptr<int> alive_;
  std::shared_ptr<Slot> slot_;
};
#endif

PipelineDispatcher::PipelineDispatcher(
    raftkv::EventLoop* loop,
    SessionHandler* handler,
    ResponseCallback on_response,
    PipelineDispatcherOptions options,
    BoolPredicate is_authenticated,
    BoolPredicate is_transaction_active)
    : loop_(loop),
      handler_(handler),
      on_response_(std::make_shared<ResponseCallback>(std::move(on_response))),
      options_(std::move(options)),
      is_authenticated_(std::move(is_authenticated)),
      is_transaction_active_(std::move(is_transaction_active))
#if RAFTPROXY_USE_TE_CORO
      ,
      executor_(loop)
#endif
      ,
      alive_token_(std::make_shared<int>(0)) {
  if (loop_ == nullptr) {
    throw std::invalid_argument("PipelineDispatcher 缺少 EventLoop");
  }
  if (handler_ == nullptr) {
    throw std::invalid_argument("PipelineDispatcher 缺少 SessionHandler");
  }
  if (!on_response_ || !*on_response_) {
    throw std::invalid_argument("PipelineDispatcher 缺少响应回调");
  }
  if (options_.max_pipeline_depth == 0) {
    throw std::invalid_argument("PipelineDispatcher 最大深度必须大于 0");
  }
  if (options_.max_pending_response_bytes == 0) {
    throw std::invalid_argument("PipelineDispatcher 最大响应字节必须大于 0");
  }
  if (!is_authenticated_) {
    is_authenticated_ = [] { return true; };
  }
  if (!is_transaction_active_) {
    is_transaction_active_ = [] { return false; };
  }
}

PipelineDispatcher::~PipelineDispatcher() {
  closing_ = true;
  drain_requested_ = true;
  drain_callback_ = nullptr;
  pending_commands_.clear();
  alive_token_.reset();
}

void PipelineDispatcher::Submit(RespValue command) {
  if (closing_) {
    return;
  }
  pending_commands_.push_back(std::move(command));
  DispatchPending();
}

void PipelineDispatcher::SetPaused(bool paused) {
  if (paused_ == paused) {
    return;
  }
  paused_ = paused;
  if (!paused_) {
    DispatchPending();
  }
}

bool PipelineDispatcher::IsPaused() const { return paused_; }

void PipelineDispatcher::Close() {
  closing_ = true;
  drain_requested_ = true;
  pending_commands_.clear();
  MaybeFireDrainCallback();
}

bool PipelineDispatcher::IsConcurrentModeActive() const {
#if RAFTPROXY_USE_TE_CORO
  return options_.enable_concurrent_reads;
#else
  return false;
#endif
}

std::size_t PipelineDispatcher::InFlightCount() const { return slots_.size(); }

std::size_t PipelineDispatcher::RunningCount() const { return running_count_; }

std::size_t PipelineDispatcher::PendingCommandCount() const {
  return pending_commands_.size();
}

std::size_t PipelineDispatcher::PendingResponseBytes() const {
  return pending_response_bytes_;
}

bool PipelineDispatcher::IsDrained() const {
  return running_count_ == 0 && slots_.empty();
}

void PipelineDispatcher::SetDrainCallback(std::function<void()> cb) {
  drain_callback_ = std::move(cb);
  MaybeFireDrainCallback();
}

#if RAFTPROXY_USE_TE_CORO
Task<void> PipelineDispatcher::Join() {
  try {
    co_await scope_.Join();
  } catch (...) {
    // 槽位内部已捕获业务异常，吞掉 scope 传播的意外异常保证收尾。
  }
  if (!executor_.IsInExecutorThread()) {
    try {
      co_await te::coro::SwitchTo(executor_);
    } catch (...) {
    }
  }
  co_return;
}
#endif

void PipelineDispatcher::DispatchPending() {
  if (dispatching_) {
    // Spawn 同步完成时会重入，由外层循环统一继续推进。
    dispatch_requested_ = true;
    return;
  }
  std::weak_ptr<int> alive = alive_token_;
  dispatching_ = true;
  struct DispatchGuard {
    PipelineDispatcher* self;
    std::weak_ptr<int> alive;
    ~DispatchGuard() {
      if (alive.expired()) {
        return;
      }
      self->dispatching_ = false;
    }
  } guard{this, alive};

  do {
    dispatch_requested_ = false;
    while (true) {
      if (alive.expired()) {
        return;
      }
      if (closing_ || paused_ || pending_commands_.empty()) {
        break;
      }
      if (slots_.size() >= options_.max_pipeline_depth) {
        break;
      }
      // 字节上限防队头 OOM；队列为空时允许单条队头通过避免死锁。
      if (pending_response_bytes_ >= options_.max_pending_response_bytes &&
          !slots_.empty()) {
        break;
      }

      const RespValue& front = pending_commands_.front();
      const bool can_concurrent =
          IsConcurrentModeActive() && is_authenticated_() &&
          !is_transaction_active_() && IsPipelineReadOnlyCommand(front);

      // 情况 A：存在顺序屏障在途时禁止后续任何派发。
      if (barrier_in_flight_) {
        break;
      }

      if (!can_concurrent) {
        // 情况 B：屏障命令必须等待前序槽位全部排空。
        if (!slots_.empty()) {
          break;
        }
        RespValue command = std::move(pending_commands_.front());
        pending_commands_.pop_front();
        auto slot = std::make_shared<Slot>(
            next_slot_id_++, std::move(command), true);
        slots_.push_back(slot);
        ++running_count_;
        barrier_in_flight_ = true;
        LaunchSlot(slot);
        if (alive.expired()) {
          return;
        }
        // 屏障命令派发后本轮停止继续并发派发。
        break;
      }

      // 情况 C：连续只读命令允许并发派发。
      RespValue command = std::move(pending_commands_.front());
      pending_commands_.pop_front();
      auto slot = std::make_shared<Slot>(
          next_slot_id_++, std::move(command), false);
      slots_.push_back(slot);
      ++running_count_;
      LaunchSlot(slot);
      if (alive.expired()) {
        return;
      }
    }
    if (alive.expired()) {
      return;
    }
  } while (dispatch_requested_);
}

void PipelineDispatcher::LaunchSlot(const std::shared_ptr<Slot>& slot) {
#if RAFTPROXY_USE_TE_CORO
  try {
    scope_.Spawn(RunSlot(slot));
  } catch (...) {
    // Spawn 异常立即回滚槽位与在途状态。
    RollbackSlot(slot);
    throw;
  }
#else
  try {
    std::weak_ptr<int> alive = alive_token_;
    serial_task_.emplace(RunSerialSlot(slot, std::move(alive)));
    serial_task_->Resume();
  } catch (...) {
    serial_task_.reset();
    RollbackSlot(slot);
    throw;
  }
  if (serial_task_.has_value() && serial_task_->Done()) {
    // 未挂起即结束说明协程异常退出，回收帧并转为错误响应收尾。
    try {
      std::move(*serial_task_).Result();
    } catch (...) {
    }
    serial_task_.reset();
    if (!slot->settled.load(std::memory_order_acquire)) {
      slot->response = MakeErrorSafe("ERR session execution failed");
      FinishSlot(slot);
    }
  }
#endif
}

void PipelineDispatcher::RollbackSlot(const std::shared_ptr<Slot>& slot) {
  if (!slot) {
    return;
  }
  if (slot->settled.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  bool removed = false;
  for (auto it = slots_.begin(); it != slots_.end(); ++it) {
    if (*it == slot) {
      slots_.erase(it);
      removed = true;
      break;
    }
  }
  if (!removed) {
    return;
  }
  slot->completed = true;
  if (running_count_ > 0) {
    --running_count_;
  }
  if (slot->is_barrier) {
    barrier_in_flight_ = false;
  }
}

#if RAFTPROXY_USE_TE_CORO
Task<void> PipelineDispatcher::RunSlot(std::shared_ptr<Slot> slot) {
  // 启动时按值捕获存活令牌，供跨线程恢复场景安全投递收尾。
  std::weak_ptr<int> alive = alive_token_;
  RespValue response;
  try {
    response = co_await handler_->Execute(slot->command);
  } catch (const std::exception& error) {
    response = MakeExecutionError(error);
  } catch (...) {
    response = MakeExecutionError();
  }
  // 统一投递到 executor 线程收尾：一次切回 loop 线程并覆盖 handler 在别线程
  // 恢复协程的场景，同时保证 on_response 回调不在活跃协程帧栈上执行（回调
  // 内析构调度器安全）。
  try {
    executor_.Post([this, alive, slot = std::move(slot),
                    response = std::move(response)]() mutable {
      if (alive.expired()) {
        return;
      }
      slot->response = std::move(response);
      FinishSlot(std::move(slot));
    });
  } catch (...) {
    // Post 也失败时直接退出，避免在工作线程写无锁成员。
  }
  co_return;
}
#else
Task<void> PipelineDispatcher::RunSerialSlot(std::shared_ptr<Slot> slot,
                                             std::weak_ptr<int> alive) {
  RespValue response;
  try {
    response = co_await handler_->Execute(slot->command);
  } catch (const std::exception& error) {
    response = MakeExecutionError(error);
  } catch (...) {
    response = MakeExecutionError();
  }
  slot->response = std::move(response);
  // 通过 FinishSlotAwaiter 在 loop 队列中安全收尾并销毁协程帧。
  co_await FinishSlotAwaiter(loop_, this, std::move(alive), std::move(slot));
  co_return;
}
#endif

void PipelineDispatcher::FinishSlot(std::shared_ptr<Slot> slot) {
  if (!slot) {
    return;
  }
  // 幂等结算：每个槽位至多结算一次。
  if (slot->settled.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  // 回调可能析构调度器，提前保存存活令牌用于重入检查。
  std::weak_ptr<int> alive = alive_token_;
  // 标记完成并累计滞留响应字节数。
  slot->bytes = EstimateRespResponseBytes(slot->response);
  slot->completed = true;
  pending_response_bytes_ = SaturatingAdd(pending_response_bytes_, slot->bytes);
  if (running_count_ > 0) {
    --running_count_;
  }
  if (slot->is_barrier) {
    barrier_in_flight_ = false;
  }

  // 重入调用仅完成槽位结算，由外层 flush 循环继续刷出已就绪队头。
  if (flushing_) {
    return;
  }
  flushing_ = true;
  struct FlushGuard {
    PipelineDispatcher* self;
    std::weak_ptr<int> alive;
    ~FlushGuard() {
      if (alive.expired()) {
        return;
      }
      self->flushing_ = false;
    }
  } guard{this, alive};

  while (true) {
    // 队头完成才按序刷出，先弹队列并更新字节计数再回调防重入破坏。
    while (!slots_.empty() && slots_.front()->completed) {
      std::shared_ptr<Slot> front = slots_.front();
      slots_.pop_front();
      pending_response_bytes_ =
          SaturatingSub(pending_response_bytes_, front->bytes);
      RespValue response = std::move(front->response);
      if (!closing_) {
        // 保存回调副本：回调内析构调度器时闭包仍保持存活。
        std::shared_ptr<ResponseCallback> callback = on_response_;
        try {
          if (callback && *callback) {
            (*callback)(response);
          }
        } catch (...) {
        }
        if (alive.expired()) {
          return;
        }
      }
    }
    if (slots_.empty()) {
      pending_response_bytes_ = 0;
    }

    try {
      DispatchPending();
    } catch (...) {
    }
    if (alive.expired()) {
      return;
    }
    // 派发期间同步完成的槽位由本循环继续刷出。
    if (slots_.empty() || !slots_.front()->completed) {
      break;
    }
  }

  MaybeFireDrainCallback();
}

void PipelineDispatcher::MaybeFireDrainCallback() {
  if (!drain_callback_) {
    return;
  }
  if (!(closing_ || drain_requested_) || !IsDrained()) {
    return;
  }
  std::function<void()> callback = std::move(drain_callback_);
  drain_callback_ = nullptr;
  if (!callback) {
    return;
  }
  try {
    callback();
  } catch (...) {
  }
}

}  // namespace raftproxy
