#ifndef RAFTPROXY_CORO_TE_RPC_AWAITER_H_
#define RAFTPROXY_CORO_TE_RPC_AWAITER_H_

#include <atomic>
#include <cstdint>
#include <exception>
#include <memory>
#include <type_traits>
#include <utility>
#include <variant>

#include <google/protobuf/message.h>

#include "raftkv/net/event_loop.h"
#include "raftkv/rpc/rpc_client.h"
#include "raftproxy/common/status_or.h"
#include "raftproxy/coro/event_loop_executor.h"
#include "te/coro/callback_awaiter.h"
#include "te/coro/task.h"

namespace raftproxy {

// Parses an RPC (status, frame) callback pair into an owned StatusOr<RespMsg>.
// Must be invoked synchronously inside the RPC callback while `frame` is valid.
template <typename RespMsg>
StatusOr<RespMsg> ParseRpcResponse(raftkv::Status status,
                                   const raftkv::RpcFrame& frame) {
  static_assert(std::is_base_of_v<google::protobuf::Message, RespMsg>);
  if (!status.ok()) {
    return StatusOr<RespMsg>(std::move(status));
  }
  if (frame.msg_type !=
      static_cast<uint8_t>(raftkv::RpcMessageType::kResponse)) {
    return StatusOr<RespMsg>(
        raftkv::Status::Corruption("RPC 成功状态缺少响应帧"));
  }
  RespMsg response;
  if (!response.ParseFromString(frame.payload)) {
    return StatusOr<RespMsg>(
        raftkv::Status::Corruption("RPC 响应反序列化失败"));
  }
  return StatusOr<RespMsg>(std::move(response));
}

namespace detail {

template <typename RespMsg>
struct PendingRpcCompletion {
  using CallbackType = te::coro::Callback<StatusOr<RespMsg>>;
  using OutcomeType =
      std::variant<std::monostate, StatusOr<RespMsg>, std::exception_ptr>;

  PendingRpcCompletion(CallbackType cb, OutcomeType out)
      : callback(std::move(cb)), outcome(std::move(out)) {}

  void Deliver() noexcept {
    if (outcome.index() == 1) {
      callback.SetValue(std::move(std::get<1>(outcome)));
    } else if (outcome.index() == 2) {
      callback.SetException(std::exchange(std::get<2>(outcome), nullptr));
    }
  }

  CallbackType callback;
  OutcomeType outcome;
};

}  // namespace detail

// Bridges an async RPC initiator `void(raftkv::RpcResponseCallback)` into a
// `te::coro::FromCallback<StatusOr<RespMsg>>` awaiter.
//
// Guarantees:
// - Single-shot completion: duplicate or concurrent callbacks are ignored
//   before parsing or posting onto `loop`.
// - Synchronous inline completion: if `initiate` invokes the callback on the
//   loop thread (or when `loop` is null) before returning, `await_suspend`
//   returns `false` without yielding.
// - Cross-thread affinity: if `loop` is non-null and the callback fires from
//   another thread, the parsed result is posted via EventLoopExecutor so the
//   coroutine resumes on `loop`'s thread. `loop` must outlive in-flight RPCs.
template <typename RespMsg, typename InitiateFn>
[[nodiscard]] auto MakeTeRpcAwaiter(raftkv::EventLoop* loop,
                                    InitiateFn&& initiate) {
  static_assert(std::is_base_of_v<google::protobuf::Message, RespMsg>);
  using Completion = detail::PendingRpcCompletion<RespMsg>;
  using CallbackType = typename Completion::CallbackType;
  using OutcomeType = typename Completion::OutcomeType;

  struct RpcCallState {
    RpcCallState(raftkv::EventLoop* target_loop, CallbackType callback)
        : loop(target_loop), cb(std::move(callback)) {}

    raftkv::EventLoop* loop;
    CallbackType cb;
    std::atomic<bool> completed{false};
  };

  return te::coro::FromCallback<StatusOr<RespMsg>>(
      [loop, init = std::forward<InitiateFn>(initiate)](
          CallbackType cb) mutable {
        // Pack loop, cb, and completed into a single shared control block so
        // the lambda captured by std::function (16B shared_ptr) fits in SBO
        // and avoids a separate atomic<bool> heap allocation.
        auto state = std::make_shared<RpcCallState>(loop, std::move(cb));
        raftkv::RpcResponseCallback rpc_cb =
            [state = std::move(state)](raftkv::Status status,
                                       const raftkv::RpcFrame& frame) mutable {
              if (state->completed.exchange(true, std::memory_order_relaxed)) {
                return;
              }

              OutcomeType outcome;
              try {
                outcome.template emplace<1>(
                    ParseRpcResponse<RespMsg>(std::move(status), frame));
              } catch (...) {
                outcome.template emplace<2>(std::current_exception());
              }

              if (state->loop != nullptr && !state->loop->IsInLoopThread()) {
                try {
                  // Copy `state->cb` (do not move) so it remains valid in the
                  // catch block if scheduling fails.
                  auto holder = std::make_shared<Completion>(
                      state->cb, std::move(outcome));
                  EventLoopExecutor executor(state->loop);
                  executor.Post([holder = std::move(holder)]() mutable {
                    holder->Deliver();
                  });
                } catch (...) {
                  // Resume on the callback thread to avoid permanent coroutine
                  // hang if scheduling fails. Even if QueueInLoop pushed the
                  // task before Wakeup() threw, CallbackState::called_ keeps
                  // completion strictly single-shot.
                  state->cb.SetException(std::current_exception());
                }
                return;
              }

              Completion direct(std::move(state->cb), std::move(outcome));
              direct.Deliver();
            };

        std::move(init)(std::move(rpc_cb));
      });
}

// Performs an async RPC call using te::coro::Task and te::coro::FromCallback.
// `request` must remain alive until the returned task suspends into
// `client->Call` (which serializes the request before returning).
// If `loop` is non-null, callbacks from outside `loop`'s thread are marshaled
// back onto `loop` before resuming the caller coroutine.
template <typename RespMsg, typename ReqMsg>
te::coro::Task<StatusOr<RespMsg>> TeCoCall(raftkv::RpcClient* client,
                                           uint32_t method_id,
                                           const ReqMsg& request,
                                           uint64_t timeout_ms,
                                           raftkv::EventLoop* loop = nullptr) {
  static_assert(std::is_base_of_v<google::protobuf::Message, ReqMsg>);
  static_assert(std::is_base_of_v<google::protobuf::Message, RespMsg>);
  if (client == nullptr) {
    co_return StatusOr<RespMsg>(
        raftkv::Status::InvalidArgument("RpcClient must not be null"));
  }
  co_return co_await MakeTeRpcAwaiter<RespMsg>(
      loop,
      [client, method_id, &request, timeout_ms](
          raftkv::RpcResponseCallback callback) {
        client->Call(method_id, request, std::move(callback), timeout_ms);
      });
}

}  // namespace raftproxy

#endif  // RAFTPROXY_CORO_TE_RPC_AWAITER_H_
