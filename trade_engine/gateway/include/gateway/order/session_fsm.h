#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <vector>

#include "gateway/order/rate_limiter.h"
#include "gateway/protocol/order_wire.h"
#include "trading_common/events.h"

namespace gateway::order {

using SessionId = std::uint64_t;

// 会话层只接收已鉴权账户的合法交易指令对应的账户号。
using SessionAuthenticator = std::function<std::optional<trading::AccountId>(
    SessionId session_id, const wire::LogonMessage& logon)>;

struct SessionConfig {
  std::uint64_t heartbeat_timeout_ns{30'000'000'000ULL};
  std::size_t output_cache_capacity{4096};
  TokenBucketConfig rate_limit;
};

enum class SessionStatus : std::uint8_t {
  kOk,
  kAuthenticationFailed,
  kSessionMismatch,
  kNotAuthenticated,
  kDuplicateRequest,
  kSequenceGap,
  kAccountMismatch,
  kInvalidRequest,
  kUnsupportedMessage,
  kHeartbeatTimeout,
  kResendRangeInvalid,
  kResendUnavailable,
  kOutputSequenceExhausted,
  kRateLimited,
};

struct SessionOutput {
  std::uint64_t sequence{0};
  wire::OrderMessage message;
};

struct SessionResult {
  SessionStatus status{SessionStatus::kOk};
  std::optional<trading::OrderCommand> command;
  std::vector<SessionOutput> outputs;

  [[nodiscard]] bool ok() const noexcept {
    return status == SessionStatus::kOk;
  }
};

// 单个逻辑会话的鉴权、序号、心跳和回报重传状态；不持有套接字。
class SessionFSM final {
 public:
  SessionFSM(SessionId session_id, SessionAuthenticator authenticator,
             SessionConfig config = {});

  SessionFSM(const SessionFSM&) = delete;
  SessionFSM& operator=(const SessionFSM&) = delete;
  SessionFSM(SessionFSM&&) = delete;
  SessionFSM& operator=(SessionFSM&&) = delete;

  // 处理一条已通过线协议校验的客户端帧。
  [[nodiscard]] SessionResult OnClientFrame(
      const wire::DecodedOrderFrame& frame, std::uint64_t now_ns);

  // 检查客户端是否超过配置的空闲时间。
  [[nodiscard]] SessionStatus OnHeartbeatTimer(
      std::uint64_t now_ns) const noexcept;

  // 从输出缓存读取闭区间 [begin_seq, end_seq] 内的回报。
  [[nodiscard]] SessionResult HandleResendRequest(
      std::uint64_t begin_seq, std::uint64_t end_seq) const;

  // 缓存核心产生的异步回报；只接受服务端 ExecReport 与 Reject。
  [[nodiscard]] SessionResult EnqueueReport(wire::OrderMessage message);

  [[nodiscard]] SessionId session_id() const noexcept {
    return session_id_;
  }

  [[nodiscard]] bool authenticated() const noexcept {
    return authenticated_;
  }

  [[nodiscard]] std::optional<trading::AccountId> account_id() const noexcept {
    return account_id_;
  }

  [[nodiscard]] std::uint64_t next_input_sequence() const noexcept {
    return next_input_sequence_;
  }

  [[nodiscard]] std::uint64_t last_output_sequence() const noexcept {
    return last_output_sequence_;
  }

  [[nodiscard]] std::size_t cached_output_count() const noexcept {
    return output_cache_.size();
  }

 private:
  [[nodiscard]] bool ConsumeInputSequence(std::uint64_t sequence);
  [[nodiscard]] bool QueueOutput(wire::OrderMessage message,
                                 SessionResult& result);
  [[nodiscard]] wire::RejectMessage MakeReject(
      const trading::OrderCommand& command, trading::RejectReason reason,
      std::uint64_t now_ns) const noexcept;

  SessionId session_id_;
  SessionAuthenticator authenticator_;
  SessionConfig config_;
  TokenBucketRateLimiter rate_limiter_;
  bool authenticated_{false};
  bool has_input_sequence_{false};
  std::optional<trading::AccountId> account_id_;
  std::uint64_t last_input_sequence_{0};
  std::uint64_t next_input_sequence_{1};
  std::uint64_t last_client_activity_ns_{0};
  std::uint64_t last_output_sequence_{0};
  std::deque<SessionOutput> output_cache_;
};

}  // namespace gateway::order
