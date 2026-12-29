#ifndef RAFTPROXY_SERVER_PIPELINE_DISPATCHER_H_
#define RAFTPROXY_SERVER_PIPELINE_DISPATCHER_H_

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#if !RAFTPROXY_USE_TE_CORO
#include <coroutine>
#endif

#include "raftproxy/coro/task.h"
#include "raftproxy/protocol/resp_value.h"
#include "raftproxy/server/session_handler.h"

#if RAFTPROXY_USE_TE_CORO
#include "raftproxy/coro/event_loop_executor.h"
#include "te/coro/async_scope.h"
#endif

namespace raftkv {
class EventLoop;
}  // namespace raftkv

namespace raftproxy {

// Pipeline 派发约束与并发开关。
struct PipelineDispatcherOptions {
  std::size_t max_pipeline_depth = 64;
  std::size_t max_pending_response_bytes = 16U * 1024U * 1024U;
  bool enable_concurrent_reads = true;
};

// 严格只读命令白名单判定（仅 GET/MGET/PING/INFO）。
bool IsPipelineReadOnlyCommand(const RespValue& command);

// 估算 RESP 响应编码后的字节数（饱和累加防溢出）。
std::size_t EstimateRespResponseBytes(const RespValue& value);

using ResponseCallback = std::function<void(const RespValue&)>;
using BoolPredicate = std::function<bool()>;

// 顺序屏障并发 Pipeline 调度器；所有操作必须在绑定的 EventLoop 线程执行。
class PipelineDispatcher {
 public:
  // 参数非法时抛 std::invalid_argument。
  PipelineDispatcher(raftkv::EventLoop* loop,
                     SessionHandler* handler,
                     ResponseCallback on_response,
                     PipelineDispatcherOptions options = {},
                     BoolPredicate is_authenticated = {},
                     BoolPredicate is_transaction_active = {});
  ~PipelineDispatcher();

  PipelineDispatcher(const PipelineDispatcher&) = delete;
  PipelineDispatcher& operator=(const PipelineDispatcher&) = delete;

  // 入队并立即尝试推进派发；关闭后忽略。
  void Submit(RespValue command);

  // 暂停/恢复后续派发；恢复时自动推进队列。
  void SetPaused(bool paused);
  bool IsPaused() const;

  // 关闭派发并丢弃尚未派发的命令，在途槽位正常收尾。
  // USE_TE_CORO=1 下若仍有并发槽位在途（ActiveCount() > 0），调用方不可在
  // on_response 中直接同步析构本对象，须先 Close() 并 co_await Join()。
  void Close();

  // 是否启用并发只读模式（受 RAFTPROXY_USE_TE_CORO 与配置共同决定）。
  bool IsConcurrentModeActive() const;

  std::size_t InFlightCount() const;
  std::size_t RunningCount() const;
  std::size_t PendingCommandCount() const;
  std::size_t PendingResponseBytes() const;
  bool IsDrained() const;

  // 关闭且排空时触发一次并清空回调。
  void SetDrainCallback(std::function<void()> cb);

#if RAFTPROXY_USE_TE_CORO
  // 等待全部已派发协程结束，析构前必须完成。
  Task<void> Join();
#endif

 private:
  struct Slot;
#if !RAFTPROXY_USE_TE_CORO
  class FinishSlotAwaiter;
  Task<void> RunSerialSlot(std::shared_ptr<Slot> slot, std::weak_ptr<int> alive);
#else
  Task<void> RunSlot(std::shared_ptr<Slot> slot);
#endif

  void DispatchPending();
  void LaunchSlot(const std::shared_ptr<Slot>& slot);
  void RollbackSlot(const std::shared_ptr<Slot>& slot);
  void FinishSlot(std::shared_ptr<Slot> slot);
  void MaybeFireDrainCallback();

  raftkv::EventLoop* loop_;
  SessionHandler* handler_;
  std::shared_ptr<ResponseCallback> on_response_;
  PipelineDispatcherOptions options_;
  BoolPredicate is_authenticated_;
  BoolPredicate is_transaction_active_;

#if RAFTPROXY_USE_TE_CORO
  EventLoopExecutor executor_;
  te::coro::AsyncScope scope_;
#else
  std::optional<Task<void>> serial_task_;
#endif

  std::deque<RespValue> pending_commands_;
  std::deque<std::shared_ptr<Slot>> slots_;
  std::shared_ptr<int> alive_token_;
  std::function<void()> drain_callback_;

  std::uint64_t next_slot_id_ = 1;
  std::size_t running_count_ = 0;
  std::size_t pending_response_bytes_ = 0;
  bool barrier_in_flight_ = false;
  bool paused_ = false;
  bool closing_ = false;
  bool drain_requested_ = false;
  bool dispatching_ = false;
  bool dispatch_requested_ = false;
  bool flushing_ = false;
};

}  // namespace raftproxy

#endif  // RAFTPROXY_SERVER_PIPELINE_DISPATCHER_H_
