#include "gateway/order/session_fsm.h"

#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

namespace gateway::order {
namespace {

bool IsServerReport(const wire::OrderMessage& message) noexcept {
  return std::holds_alternative<wire::ExecReportMessage>(message) ||
         std::holds_alternative<wire::RejectMessage>(message);
}

bool IsNewOrderPriceValid(const wire::NewOrderMessage& message) noexcept {
  if (message.order_type == trading::OrderType::kMarket) {
    return message.price == 0;
  }
  return message.price > 0;
}

}  // namespace

SessionFSM::SessionFSM(SessionId session_id,
                       SessionAuthenticator authenticator,
                       SessionConfig config)
    : session_id_(session_id),
      authenticator_(std::move(authenticator)),
      config_(config),
      rate_limiter_(config_.rate_limit) {
  if (config_.heartbeat_timeout_ns == 0) {
    throw std::invalid_argument("会话心跳超时时间必须大于 0");
  }
  if (config_.output_cache_capacity == 0) {
    throw std::invalid_argument("会话回报缓存容量必须大于 0");
  }
}

bool SessionFSM::ConsumeInputSequence(std::uint64_t sequence) {
  last_input_sequence_ = sequence;
  has_input_sequence_ = true;
  if (sequence == std::numeric_limits<std::uint64_t>::max()) {
    next_input_sequence_ = sequence;
    return false;
  }
  next_input_sequence_ = sequence + 1;
  return true;
}

SessionResult SessionFSM::OnClientFrame(
    const wire::DecodedOrderFrame& frame, std::uint64_t now_ns) {
  SessionResult result;
  const std::uint64_t input_sequence = frame.header.sequence;

  if (const auto* logon =
          std::get_if<wire::LogonMessage>(&frame.message)) {
    if (logon->session_id != session_id_) {
      result.status = SessionStatus::kSessionMismatch;
      return result;
    }

    if (!has_input_sequence_) {
      // 新会话的第一条 Logon 固定占用输入序号 1。
      if (input_sequence != 1) {
        result.status = SessionStatus::kSequenceGap;
        return result;
      }
    } else if (input_sequence > next_input_sequence_) {
      result.status = SessionStatus::kSequenceGap;
      return result;
    } else if (input_sequence < last_input_sequence_) {
      result.status = SessionStatus::kDuplicateRequest;
      return result;
    }

    if (!authenticator_) {
      result.status = SessionStatus::kAuthenticationFailed;
      return result;
    }
    const std::optional<trading::AccountId> authenticated_account =
        authenticator_(session_id_, *logon);
    if (!authenticated_account.has_value() ||
        (account_id_.has_value() &&
         *account_id_ != *authenticated_account)) {
      result.status = SessionStatus::kAuthenticationFailed;
      return result;
    }

    if (!has_input_sequence_ || input_sequence == next_input_sequence_) {
      if (!ConsumeInputSequence(input_sequence)) {
        result.status = SessionStatus::kSequenceGap;
        return result;
      }
    }

    authenticated_ = true;
    account_id_ = authenticated_account;
    last_client_activity_ns_ = now_ns;

    // 协议暂无独立 LogonAck，以带会话号的服务端 Heartbeat 确认登录。
    wire::HeartbeatMessage heartbeat{
        .session_id = session_id_,
        .timestamp_ns = now_ns,
    };
    if (!QueueOutput(std::move(heartbeat), result)) {
      result.status = SessionStatus::kOutputSequenceExhausted;
    }
    return result;
  }

  if (!authenticated_) {
    result.status = SessionStatus::kNotAuthenticated;
    return result;
  }

  if (input_sequence < next_input_sequence_) {
    result.status = SessionStatus::kDuplicateRequest;
    return result;
  }
  if (input_sequence > next_input_sequence_) {
    result.status = SessionStatus::kSequenceGap;
    return result;
  }

  last_client_activity_ns_ = now_ns;
  if (const auto* heartbeat =
          std::get_if<wire::HeartbeatMessage>(&frame.message)) {
    if (heartbeat->session_id != session_id_) {
      result.status = SessionStatus::kSessionMismatch;
      return result;
    }
    if (!ConsumeInputSequence(input_sequence)) {
      result.status = SessionStatus::kSequenceGap;
      return result;
    }
    return result;
  }

  if (const auto* request =
          std::get_if<wire::TestRequestMessage>(&frame.message)) {
    static_cast<void>(request);
    if (!ConsumeInputSequence(input_sequence)) {
      result.status = SessionStatus::kSequenceGap;
      return result;
    }
    wire::HeartbeatMessage heartbeat{
        .session_id = session_id_,
        .timestamp_ns = now_ns,
    };
    if (!QueueOutput(std::move(heartbeat), result)) {
      result.status = SessionStatus::kOutputSequenceExhausted;
    }
    return result;
  }

  if (const auto* resend =
          std::get_if<wire::ResendRequestMessage>(&frame.message)) {
    if (resend->session_id != session_id_) {
      result.status = SessionStatus::kSessionMismatch;
      return result;
    }
    if (!ConsumeInputSequence(input_sequence)) {
      result.status = SessionStatus::kSequenceGap;
      return result;
    }
    return HandleResendRequest(resend->begin_sequence,
                               resend->end_sequence);
  }

  if (const auto* new_order =
          std::get_if<wire::NewOrderMessage>(&frame.message)) {
    if (!ConsumeInputSequence(input_sequence)) {
      result.status = SessionStatus::kSequenceGap;
      return result;
    }

    trading::OrderCommand command;
    command.req_id = new_order->request_id;
    command.cmd_type = trading::CmdType::kNewOrder;
    command.side = new_order->side;
    command.order_type = new_order->order_type;
    command.symbol_id = new_order->symbol_id;
    command.order_id = 0;
    command.account_id = *account_id_;
    command.price = new_order->price;
    command.qty = new_order->qty;
    command.timestamp_ns = new_order->timestamp_ns;
    command.meta.ts_ingress_ns = now_ns;

    trading::RejectReason reject_reason = trading::RejectReason::kNone;
    if (new_order->request_id == 0 ||
        new_order->account_id != *account_id_ ||
        new_order->qty <= 0 ||
        new_order->price < 0 ||
        !IsNewOrderPriceValid(*new_order)) {
      reject_reason = trading::RejectReason::kInvalidOrder;
    }
    if (reject_reason != trading::RejectReason::kNone) {
      // 字段错误仍占用输入序号，但不会生成可提交的核心指令。
      if (!QueueOutput(MakeReject(command, reject_reason, now_ns),
                       result)) {
        result.status = SessionStatus::kOutputSequenceExhausted;
      } else {
        result.status = new_order->account_id != *account_id_
                            ? SessionStatus::kAccountMismatch
                            : SessionStatus::kInvalidRequest;
      }
      return result;
    }

    if (!rate_limiter_.TryConsume(now_ns)) {
      if (!QueueOutput(
              MakeReject(command, trading::RejectReason::kRateLimited,
                         now_ns),
              result)) {
        result.status = SessionStatus::kOutputSequenceExhausted;
      } else {
        result.status = SessionStatus::kRateLimited;
      }
      return result;
    }

    result.command = command;
    return result;
  }

  if (const auto* cancel =
          std::get_if<wire::CancelOrderMessage>(&frame.message)) {
    if (!ConsumeInputSequence(input_sequence)) {
      result.status = SessionStatus::kSequenceGap;
      return result;
    }

    trading::OrderCommand command;
    command.req_id = cancel->request_id;
    command.cmd_type = trading::CmdType::kCancelOrder;
    command.side = trading::Side::kBuy;
    command.order_type = trading::OrderType::kLimit;
    command.symbol_id = cancel->symbol_id;
    command.order_id = cancel->order_id;
    command.account_id = *account_id_;
    command.price = 0;
    command.qty = 0;
    command.timestamp_ns = cancel->timestamp_ns;
    command.meta.ts_ingress_ns = now_ns;

    if (cancel->request_id == 0 || cancel->order_id == 0) {
      if (!QueueOutput(
              MakeReject(command, trading::RejectReason::kInvalidOrder,
                         now_ns),
              result)) {
        result.status = SessionStatus::kOutputSequenceExhausted;
      } else {
        result.status = SessionStatus::kInvalidRequest;
      }
      return result;
    }

    if (!rate_limiter_.TryConsume(now_ns)) {
      if (!QueueOutput(
              MakeReject(command, trading::RejectReason::kRateLimited,
                         now_ns),
              result)) {
        result.status = SessionStatus::kOutputSequenceExhausted;
      } else {
        result.status = SessionStatus::kRateLimited;
      }
      return result;
    }

    result.command = command;
    return result;
  }

  result.status = SessionStatus::kUnsupportedMessage;
  return result;
}

SessionStatus SessionFSM::OnHeartbeatTimer(
    std::uint64_t now_ns) const noexcept {
  if (!authenticated_) {
    return SessionStatus::kOk;
  }
  if (now_ns < last_client_activity_ns_) {
    return SessionStatus::kOk;
  }
  return now_ns - last_client_activity_ns_ >=
                 config_.heartbeat_timeout_ns
             ? SessionStatus::kHeartbeatTimeout
             : SessionStatus::kOk;
}

SessionResult SessionFSM::HandleResendRequest(
    std::uint64_t begin_seq, std::uint64_t end_seq) const {
  SessionResult result;
  if (begin_seq == 0 || end_seq == 0 || begin_seq > end_seq) {
    result.status = SessionStatus::kResendRangeInvalid;
    return result;
  }
  if (output_cache_.empty() ||
      begin_seq < output_cache_.front().sequence ||
      end_seq > output_cache_.back().sequence) {
    result.status = SessionStatus::kResendUnavailable;
    return result;
  }

  for (const SessionOutput& output : output_cache_) {
    if (output.sequence >= begin_seq && output.sequence <= end_seq) {
      result.outputs.push_back(output);
    }
  }
  if (result.outputs.empty()) {
    result.status = SessionStatus::kResendUnavailable;
  }
  return result;
}

SessionResult SessionFSM::EnqueueReport(wire::OrderMessage message) {
  SessionResult result;
  if (!authenticated_) {
    result.status = SessionStatus::kNotAuthenticated;
    return result;
  }
  if (!IsServerReport(message)) {
    result.status = SessionStatus::kUnsupportedMessage;
    return result;
  }
  if (!QueueOutput(std::move(message), result)) {
    result.status = SessionStatus::kOutputSequenceExhausted;
  }
  return result;
}

bool SessionFSM::QueueOutput(wire::OrderMessage message,
                             SessionResult& result) {
  if (last_output_sequence_ ==
      std::numeric_limits<std::uint64_t>::max()) {
    return false;
  }

  ++last_output_sequence_;
  SessionOutput output{
      .sequence = last_output_sequence_,
      .message = std::move(message),
  };
  output_cache_.push_back(output);
  while (output_cache_.size() > config_.output_cache_capacity) {
    output_cache_.pop_front();
  }
  result.outputs.push_back(std::move(output));
  return true;
}

wire::RejectMessage SessionFSM::MakeReject(
    const trading::OrderCommand& command, trading::RejectReason reason,
    std::uint64_t now_ns) const noexcept {
  return wire::RejectMessage{
      .request_id = command.req_id,
      .order_id = command.order_id,
      .timestamp_ns = now_ns,
      .price = command.price,
      .qty = command.qty,
      .symbol_id = command.symbol_id,
      .side = command.side,
      .cmd_type = command.cmd_type,
      .reason = reason,
  };
}

}  // namespace gateway::order
