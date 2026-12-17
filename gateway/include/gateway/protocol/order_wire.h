#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <variant>

#include "gateway/protocol/wire_frame.h"
#include "trading_common/events.h"

namespace gateway::wire {

inline constexpr std::size_t kClientOrderIdBytes = 16;
inline constexpr std::size_t kCredentialBytes = 16;

enum class OrderMessageType : std::uint8_t {
  kLogon = 1,
  kHeartbeat = 2,
  kTestRequest = 3,
  kResendRequest = 4,
  kNewOrder = 5,
  kCancelOrder = 6,
  kExecReport = 7,
  kReject = 8,
};

enum class ExecType : std::uint8_t {
  kAck = 1,
  kFill = 2,
  kCanceled = 3,
};

struct LogonMessage {
  std::uint64_t session_id{0};
  std::uint64_t timestamp_ns{0};
  std::uint32_t heartbeat_interval_ms{0};
  std::array<char, kCredentialBytes> username{};
  std::array<char, kCredentialBytes> password{};

  bool operator==(const LogonMessage&) const = default;
};

struct HeartbeatMessage {
  std::uint64_t session_id{0};
  std::uint64_t timestamp_ns{0};

  bool operator==(const HeartbeatMessage&) const = default;
};

struct TestRequestMessage {
  std::uint64_t nonce{0};
  std::uint64_t timestamp_ns{0};

  bool operator==(const TestRequestMessage&) const = default;
};

struct ResendRequestMessage {
  std::uint64_t session_id{0};
  std::uint64_t begin_sequence{0};
  std::uint64_t end_sequence{0};
  std::uint64_t timestamp_ns{0};

  bool operator==(const ResendRequestMessage&) const = default;
};

struct NewOrderMessage {
  std::uint64_t request_id{0};
  std::uint64_t account_id{0};
  std::uint64_t timestamp_ns{0};
  trading::Price price{0};
  trading::Qty qty{0};
  std::array<char, kClientOrderIdBytes> client_order_id{};
  trading::SymbolId symbol_id{0};
  trading::Side side{trading::Side::kBuy};
  trading::OrderType order_type{trading::OrderType::kLimit};

  bool operator==(const NewOrderMessage&) const = default;
};

struct CancelOrderMessage {
  std::uint64_t request_id{0};
  std::uint64_t order_id{0};
  std::uint64_t timestamp_ns{0};
  trading::SymbolId symbol_id{0};

  bool operator==(const CancelOrderMessage&) const = default;
};

struct ExecReportMessage {
  std::uint64_t order_id{0};
  std::uint64_t request_id{0};
  std::uint64_t trade_id{0};
  std::uint64_t timestamp_ns{0};
  std::uint64_t account_id{0};
  trading::Price price{0};
  trading::Qty qty{0};
  trading::Price exec_price{0};
  trading::Qty exec_qty{0};
  trading::Qty leaves_qty{0};
  trading::SymbolId symbol_id{0};
  trading::Side side{trading::Side::kBuy};
  trading::OrderType order_type{trading::OrderType::kLimit};
  ExecType exec_type{ExecType::kAck};

  bool operator==(const ExecReportMessage&) const = default;
};

struct RejectMessage {
  std::uint64_t request_id{0};
  std::uint64_t order_id{0};
  std::uint64_t timestamp_ns{0};
  trading::Price price{0};
  trading::Qty qty{0};
  trading::SymbolId symbol_id{0};
  trading::Side side{trading::Side::kBuy};
  trading::CmdType cmd_type{trading::CmdType::kNewOrder};
  trading::RejectReason reason{trading::RejectReason::kNone};

  bool operator==(const RejectMessage&) const = default;
};

using OrderMessage =
    std::variant<LogonMessage, HeartbeatMessage, TestRequestMessage,
                 ResendRequestMessage, NewOrderMessage,
                 CancelOrderMessage, ExecReportMessage, RejectMessage>;

struct DecodedOrderFrame {
  FrameHeader header;
  OrderMessage message;
};

struct OrderFrameDecodeResult {
  CodecStatus status{CodecStatus::kOk};
  std::size_t consumed{0};
  DecodedOrderFrame frame;

  [[nodiscard]] bool ok() const noexcept {
    return status == CodecStatus::kOk;
  }
};

namespace detail {

#pragma pack(push, 1)
struct LogonWire {
  std::uint64_t session_id;
  std::uint64_t timestamp_ns;
  std::uint32_t heartbeat_interval_ms;
  std::uint32_t reserved;
  std::array<char, kCredentialBytes> username;
  std::array<char, kCredentialBytes> password;
};

struct HeartbeatWire {
  std::uint64_t session_id;
  std::uint64_t timestamp_ns;
};

struct TestRequestWire {
  std::uint64_t nonce;
  std::uint64_t timestamp_ns;
};

struct ResendRequestWire {
  std::uint64_t session_id;
  std::uint64_t begin_sequence;
  std::uint64_t end_sequence;
  std::uint64_t timestamp_ns;
};

struct NewOrderWire {
  std::uint64_t request_id;
  std::uint64_t account_id;
  std::uint64_t timestamp_ns;
  std::int64_t price;
  std::int64_t qty;
  std::array<char, kClientOrderIdBytes> client_order_id;
  std::uint32_t symbol_id;
  std::uint8_t side;
  std::uint8_t order_type;
  std::array<std::uint8_t, 2> reserved;
};

struct CancelOrderWire {
  std::uint64_t request_id;
  std::uint64_t order_id;
  std::uint64_t timestamp_ns;
  std::uint32_t symbol_id;
  std::uint32_t reserved;
};

struct ExecReportWire {
  std::uint64_t order_id;
  std::uint64_t request_id;
  std::uint64_t trade_id;
  std::uint64_t timestamp_ns;
  std::uint64_t account_id;
  std::int64_t price;
  std::int64_t qty;
  std::int64_t exec_price;
  std::int64_t exec_qty;
  std::int64_t leaves_qty;
  std::uint32_t symbol_id;
  std::uint8_t side;
  std::uint8_t order_type;
  std::uint8_t exec_type;
  std::uint8_t reserved;
};

struct RejectWire {
  std::uint64_t request_id;
  std::uint64_t order_id;
  std::uint64_t timestamp_ns;
  std::int64_t price;
  std::int64_t qty;
  std::uint32_t symbol_id;
  std::uint8_t side;
  std::uint8_t cmd_type;
  std::uint8_t reason;
  std::uint8_t reserved;
};
#pragma pack(pop)

static_assert(sizeof(LogonWire) == 56);
static_assert(sizeof(HeartbeatWire) == 16);
static_assert(sizeof(TestRequestWire) == 16);
static_assert(sizeof(ResendRequestWire) == 32);
static_assert(sizeof(NewOrderWire) == 64);
static_assert(sizeof(CancelOrderWire) == 32);
static_assert(sizeof(ExecReportWire) == 88);
static_assert(sizeof(RejectWire) == 48);

[[nodiscard]] constexpr bool IsValidOrderSide(
    trading::Side side) noexcept {
  return side == trading::Side::kBuy ||
         side == trading::Side::kSell;
}

[[nodiscard]] constexpr bool IsValidOrderType(
    trading::OrderType type) noexcept {
  switch (type) {
    case trading::OrderType::kLimit:
    case trading::OrderType::kMarket:
    case trading::OrderType::kIOC:
    case trading::OrderType::kFOK:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValidExecType(
    ExecType type) noexcept {
  switch (type) {
    case ExecType::kAck:
    case ExecType::kFill:
    case ExecType::kCanceled:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValidCmdType(
    trading::CmdType type) noexcept {
  return type == trading::CmdType::kNewOrder ||
         type == trading::CmdType::kCancelOrder;
}

[[nodiscard]] constexpr bool IsValidRejectReason(
    trading::RejectReason reason) noexcept {
  switch (reason) {
    case trading::RejectReason::kNone:
    case trading::RejectReason::kInvalidOrder:
    case trading::RejectReason::kPriceOutsideLimit:
    case trading::RejectReason::kInsufficientFunds:
    case trading::RejectReason::kInsufficientPosition:
    case trading::RejectReason::kRateLimited:
    case trading::RejectReason::kSelfTrade:
    case trading::RejectReason::kSystemUnavailable:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr std::size_t OrderPayloadSize(
    std::uint8_t message_type) noexcept {
  switch (static_cast<OrderMessageType>(message_type)) {
    case OrderMessageType::kLogon:
      return sizeof(LogonWire);
    case OrderMessageType::kHeartbeat:
      return sizeof(HeartbeatWire);
    case OrderMessageType::kTestRequest:
      return sizeof(TestRequestWire);
    case OrderMessageType::kResendRequest:
      return sizeof(ResendRequestWire);
    case OrderMessageType::kNewOrder:
      return sizeof(NewOrderWire);
    case OrderMessageType::kCancelOrder:
      return sizeof(CancelOrderWire);
    case OrderMessageType::kExecReport:
      return sizeof(ExecReportWire);
    case OrderMessageType::kReject:
      return sizeof(RejectWire);
  }
  return 0;
}

[[nodiscard]] inline EncodeResult EncodeLogon(
    const LogonMessage& message, std::uint64_t sequence,
    std::uint16_t flags) noexcept {
  const LogonWire wire{
      .session_id = ToBigEndian(message.session_id),
      .timestamp_ns = ToBigEndian(message.timestamp_ns),
      .heartbeat_interval_ms =
          ToBigEndian(message.heartbeat_interval_ms),
      .reserved = 0,
      .username = message.username,
      .password = message.password,
  };
  const auto bytes = WriteWire(wire);
  return EncodeFrame(
      kOrderWireMagic,
      static_cast<std::uint8_t>(OrderMessageType::kLogon),
      sequence, flags, bytes);
}

[[nodiscard]] inline EncodeResult EncodeHeartbeat(
    const HeartbeatMessage& message, std::uint64_t sequence,
    std::uint16_t flags) noexcept {
  const HeartbeatWire wire{
      .session_id = ToBigEndian(message.session_id),
      .timestamp_ns = ToBigEndian(message.timestamp_ns),
  };
  return EncodeFrame(
      kOrderWireMagic,
      static_cast<std::uint8_t>(OrderMessageType::kHeartbeat),
      sequence, flags, WriteWire(wire));
}

[[nodiscard]] inline EncodeResult EncodeTestRequest(
    const TestRequestMessage& message, std::uint64_t sequence,
    std::uint16_t flags) noexcept {
  const TestRequestWire wire{
      .nonce = ToBigEndian(message.nonce),
      .timestamp_ns = ToBigEndian(message.timestamp_ns),
  };
  return EncodeFrame(
      kOrderWireMagic,
      static_cast<std::uint8_t>(OrderMessageType::kTestRequest),
      sequence, flags, WriteWire(wire));
}

[[nodiscard]] inline EncodeResult EncodeResendRequest(
    const ResendRequestMessage& message, std::uint64_t sequence,
    std::uint16_t flags) noexcept {
  const ResendRequestWire wire{
      .session_id = ToBigEndian(message.session_id),
      .begin_sequence = ToBigEndian(message.begin_sequence),
      .end_sequence = ToBigEndian(message.end_sequence),
      .timestamp_ns = ToBigEndian(message.timestamp_ns),
  };
  return EncodeFrame(
      kOrderWireMagic,
      static_cast<std::uint8_t>(OrderMessageType::kResendRequest),
      sequence, flags, WriteWire(wire));
}

[[nodiscard]] inline EncodeResult EncodeNewOrder(
    const NewOrderMessage& message, std::uint64_t sequence,
    std::uint16_t flags) noexcept {
  if (!IsValidOrderSide(message.side) ||
      !IsValidOrderType(message.order_type)) {
    return {
        .status = CodecStatus::kInvalidMessage,
        .frame = {},
    };
  }
  const NewOrderWire wire{
      .request_id = ToBigEndian(message.request_id),
      .account_id = ToBigEndian(message.account_id),
      .timestamp_ns = ToBigEndian(message.timestamp_ns),
      .price = ToBigEndian(message.price),
      .qty = ToBigEndian(message.qty),
      .client_order_id = message.client_order_id,
      .symbol_id = ToBigEndian(message.symbol_id),
      .side = static_cast<std::uint8_t>(message.side),
      .order_type = static_cast<std::uint8_t>(message.order_type),
      .reserved = {},
  };
  return EncodeFrame(
      kOrderWireMagic,
      static_cast<std::uint8_t>(OrderMessageType::kNewOrder),
      sequence, flags, WriteWire(wire));
}

[[nodiscard]] inline EncodeResult EncodeCancelOrder(
    const CancelOrderMessage& message, std::uint64_t sequence,
    std::uint16_t flags) noexcept {
  const CancelOrderWire wire{
      .request_id = ToBigEndian(message.request_id),
      .order_id = ToBigEndian(message.order_id),
      .timestamp_ns = ToBigEndian(message.timestamp_ns),
      .symbol_id = ToBigEndian(message.symbol_id),
      .reserved = 0,
  };
  return EncodeFrame(
      kOrderWireMagic,
      static_cast<std::uint8_t>(OrderMessageType::kCancelOrder),
      sequence, flags, WriteWire(wire));
}

[[nodiscard]] inline EncodeResult EncodeExecReport(
    const ExecReportMessage& message, std::uint64_t sequence,
    std::uint16_t flags) noexcept {
  if (!IsValidOrderSide(message.side) ||
      !IsValidOrderType(message.order_type) ||
      !IsValidExecType(message.exec_type)) {
    return {
        .status = CodecStatus::kInvalidMessage,
        .frame = {},
    };
  }
  const ExecReportWire wire{
      .order_id = ToBigEndian(message.order_id),
      .request_id = ToBigEndian(message.request_id),
      .trade_id = ToBigEndian(message.trade_id),
      .timestamp_ns = ToBigEndian(message.timestamp_ns),
      .account_id = ToBigEndian(message.account_id),
      .price = ToBigEndian(message.price),
      .qty = ToBigEndian(message.qty),
      .exec_price = ToBigEndian(message.exec_price),
      .exec_qty = ToBigEndian(message.exec_qty),
      .leaves_qty = ToBigEndian(message.leaves_qty),
      .symbol_id = ToBigEndian(message.symbol_id),
      .side = static_cast<std::uint8_t>(message.side),
      .order_type = static_cast<std::uint8_t>(message.order_type),
      .exec_type = static_cast<std::uint8_t>(message.exec_type),
      .reserved = 0,
  };
  return EncodeFrame(
      kOrderWireMagic,
      static_cast<std::uint8_t>(OrderMessageType::kExecReport),
      sequence, flags, WriteWire(wire));
}

[[nodiscard]] inline EncodeResult EncodeReject(
    const RejectMessage& message, std::uint64_t sequence,
    std::uint16_t flags) noexcept {
  if (!IsValidOrderSide(message.side) ||
      !IsValidCmdType(message.cmd_type) ||
      !IsValidRejectReason(message.reason)) {
    return {
        .status = CodecStatus::kInvalidMessage,
        .frame = {},
    };
  }
  const RejectWire wire{
      .request_id = ToBigEndian(message.request_id),
      .order_id = ToBigEndian(message.order_id),
      .timestamp_ns = ToBigEndian(message.timestamp_ns),
      .price = ToBigEndian(message.price),
      .qty = ToBigEndian(message.qty),
      .symbol_id = ToBigEndian(message.symbol_id),
      .side = static_cast<std::uint8_t>(message.side),
      .cmd_type = static_cast<std::uint8_t>(message.cmd_type),
      .reason = static_cast<std::uint8_t>(message.reason),
      .reserved = 0,
  };
  return EncodeFrame(
      kOrderWireMagic,
      static_cast<std::uint8_t>(OrderMessageType::kReject),
      sequence, flags, WriteWire(wire));
}

[[nodiscard]] inline CodecStatus DecodeLogon(
    std::span<const std::byte> payload,
    OrderMessage& output) noexcept {
  const LogonWire wire = ReadWire<LogonWire>(payload);
  output = LogonMessage{
      .session_id = FromBigEndian(wire.session_id),
      .timestamp_ns = FromBigEndian(wire.timestamp_ns),
      .heartbeat_interval_ms =
          FromBigEndian(wire.heartbeat_interval_ms),
      .username = wire.username,
      .password = wire.password,
  };
  return CodecStatus::kOk;
}

[[nodiscard]] inline CodecStatus DecodeHeartbeat(
    std::span<const std::byte> payload,
    OrderMessage& output) noexcept {
  const HeartbeatWire wire = ReadWire<HeartbeatWire>(payload);
  output = HeartbeatMessage{
      .session_id = FromBigEndian(wire.session_id),
      .timestamp_ns = FromBigEndian(wire.timestamp_ns),
  };
  return CodecStatus::kOk;
}

[[nodiscard]] inline CodecStatus DecodeTestRequest(
    std::span<const std::byte> payload,
    OrderMessage& output) noexcept {
  const TestRequestWire wire = ReadWire<TestRequestWire>(payload);
  output = TestRequestMessage{
      .nonce = FromBigEndian(wire.nonce),
      .timestamp_ns = FromBigEndian(wire.timestamp_ns),
  };
  return CodecStatus::kOk;
}

[[nodiscard]] inline CodecStatus DecodeResendRequest(
    std::span<const std::byte> payload,
    OrderMessage& output) noexcept {
  const ResendRequestWire wire =
      ReadWire<ResendRequestWire>(payload);
  output = ResendRequestMessage{
      .session_id = FromBigEndian(wire.session_id),
      .begin_sequence = FromBigEndian(wire.begin_sequence),
      .end_sequence = FromBigEndian(wire.end_sequence),
      .timestamp_ns = FromBigEndian(wire.timestamp_ns),
  };
  return CodecStatus::kOk;
}

[[nodiscard]] inline CodecStatus DecodeNewOrder(
    std::span<const std::byte> payload,
    OrderMessage& output) noexcept {
  const NewOrderWire wire = ReadWire<NewOrderWire>(payload);
  const auto side = static_cast<trading::Side>(wire.side);
  const auto order_type =
      static_cast<trading::OrderType>(wire.order_type);
  if (!IsValidOrderSide(side) || !IsValidOrderType(order_type)) {
    return CodecStatus::kInvalidMessage;
  }
  output = NewOrderMessage{
      .request_id = FromBigEndian(wire.request_id),
      .account_id = FromBigEndian(wire.account_id),
      .timestamp_ns = FromBigEndian(wire.timestamp_ns),
      .price = FromBigEndian(wire.price),
      .qty = FromBigEndian(wire.qty),
      .client_order_id = wire.client_order_id,
      .symbol_id = FromBigEndian(wire.symbol_id),
      .side = side,
      .order_type = order_type,
  };
  return CodecStatus::kOk;
}

[[nodiscard]] inline CodecStatus DecodeCancelOrder(
    std::span<const std::byte> payload,
    OrderMessage& output) noexcept {
  const CancelOrderWire wire =
      ReadWire<CancelOrderWire>(payload);
  output = CancelOrderMessage{
      .request_id = FromBigEndian(wire.request_id),
      .order_id = FromBigEndian(wire.order_id),
      .timestamp_ns = FromBigEndian(wire.timestamp_ns),
      .symbol_id = FromBigEndian(wire.symbol_id),
  };
  return CodecStatus::kOk;
}

[[nodiscard]] inline CodecStatus DecodeExecReport(
    std::span<const std::byte> payload,
    OrderMessage& output) noexcept {
  const ExecReportWire wire = ReadWire<ExecReportWire>(payload);
  const auto side = static_cast<trading::Side>(wire.side);
  const auto order_type =
      static_cast<trading::OrderType>(wire.order_type);
  const auto exec_type =
      static_cast<ExecType>(wire.exec_type);
  if (!IsValidOrderSide(side) || !IsValidOrderType(order_type) ||
      !IsValidExecType(exec_type)) {
    return CodecStatus::kInvalidMessage;
  }
  output = ExecReportMessage{
      .order_id = FromBigEndian(wire.order_id),
      .request_id = FromBigEndian(wire.request_id),
      .trade_id = FromBigEndian(wire.trade_id),
      .timestamp_ns = FromBigEndian(wire.timestamp_ns),
      .account_id = FromBigEndian(wire.account_id),
      .price = FromBigEndian(wire.price),
      .qty = FromBigEndian(wire.qty),
      .exec_price = FromBigEndian(wire.exec_price),
      .exec_qty = FromBigEndian(wire.exec_qty),
      .leaves_qty = FromBigEndian(wire.leaves_qty),
      .symbol_id = FromBigEndian(wire.symbol_id),
      .side = side,
      .order_type = order_type,
      .exec_type = exec_type,
  };
  return CodecStatus::kOk;
}

[[nodiscard]] inline CodecStatus DecodeReject(
    std::span<const std::byte> payload,
    OrderMessage& output) noexcept {
  const RejectWire wire = ReadWire<RejectWire>(payload);
  const auto side = static_cast<trading::Side>(wire.side);
  const auto cmd_type =
      static_cast<trading::CmdType>(wire.cmd_type);
  const auto reason =
      static_cast<trading::RejectReason>(wire.reason);
  if (!IsValidOrderSide(side) || !IsValidCmdType(cmd_type) ||
      !IsValidRejectReason(reason)) {
    return CodecStatus::kInvalidMessage;
  }
  output = RejectMessage{
      .request_id = FromBigEndian(wire.request_id),
      .order_id = FromBigEndian(wire.order_id),
      .timestamp_ns = FromBigEndian(wire.timestamp_ns),
      .price = FromBigEndian(wire.price),
      .qty = FromBigEndian(wire.qty),
      .symbol_id = FromBigEndian(wire.symbol_id),
      .side = side,
      .cmd_type = cmd_type,
      .reason = reason,
  };
  return CodecStatus::kOk;
}

}  // namespace detail

// 编码一条报盘消息；帧头序号由调用方按输入或输出会话序号填写。
[[nodiscard]] inline EncodeResult EncodeOrderMessage(
    const OrderMessage& message, std::uint64_t sequence,
    std::uint16_t flags = 0) noexcept {
  return std::visit(
      [sequence, flags](const auto& value) -> EncodeResult {
        using Message = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<Message, LogonMessage>) {
          return detail::EncodeLogon(value, sequence, flags);
        } else if constexpr (
            std::is_same_v<Message, HeartbeatMessage>) {
          return detail::EncodeHeartbeat(value, sequence, flags);
        } else if constexpr (
            std::is_same_v<Message, TestRequestMessage>) {
          return detail::EncodeTestRequest(value, sequence, flags);
        } else if constexpr (
            std::is_same_v<Message, ResendRequestMessage>) {
          return detail::EncodeResendRequest(value, sequence, flags);
        } else if constexpr (
            std::is_same_v<Message, NewOrderMessage>) {
          return detail::EncodeNewOrder(value, sequence, flags);
        } else if constexpr (
            std::is_same_v<Message, CancelOrderMessage>) {
          return detail::EncodeCancelOrder(value, sequence, flags);
        } else if constexpr (
            std::is_same_v<Message, ExecReportMessage>) {
          return detail::EncodeExecReport(value, sequence, flags);
        } else {
          return detail::EncodeReject(value, sequence, flags);
        }
      },
      message);
}

// 解码输入缓冲区中的下一帧；半包和错误均返回 consumed=0，调用方保留数据。
[[nodiscard]] inline OrderFrameDecodeResult DecodeNextOrderFrame(
    std::span<const std::byte> input) noexcept {
  OrderFrameDecodeResult result;
  const HeaderDecodeResult header_result =
      DecodeFrameHeader(input, kOrderWireMagic);
  if (!header_result.ok()) {
    result.status = header_result.status;
    return result;
  }

  const std::size_t payload_size =
      detail::OrderPayloadSize(header_result.header.message_type);
  if (payload_size == 0) {
    result.status = CodecStatus::kUnknownMessageType;
    return result;
  }

  const PayloadDecodeResult payload_result = DecodeFramePayload(
      input, header_result.header, payload_size);
  if (!payload_result.ok()) {
    result.status = payload_result.status;
    return result;
  }

  CodecStatus message_status = CodecStatus::kOk;
  OrderMessage message;
  switch (static_cast<OrderMessageType>(
      header_result.header.message_type)) {
    case OrderMessageType::kLogon:
      message_status =
          detail::DecodeLogon(payload_result.payload, message);
      break;
    case OrderMessageType::kHeartbeat:
      message_status =
          detail::DecodeHeartbeat(payload_result.payload, message);
      break;
    case OrderMessageType::kTestRequest:
      message_status =
          detail::DecodeTestRequest(payload_result.payload, message);
      break;
    case OrderMessageType::kResendRequest:
      message_status =
          detail::DecodeResendRequest(payload_result.payload, message);
      break;
    case OrderMessageType::kNewOrder:
      message_status =
          detail::DecodeNewOrder(payload_result.payload, message);
      break;
    case OrderMessageType::kCancelOrder:
      message_status =
          detail::DecodeCancelOrder(payload_result.payload, message);
      break;
    case OrderMessageType::kExecReport:
      message_status =
          detail::DecodeExecReport(payload_result.payload, message);
      break;
    case OrderMessageType::kReject:
      message_status =
          detail::DecodeReject(payload_result.payload, message);
      break;
    default:
      result.status = CodecStatus::kUnknownMessageType;
      return result;
  }
  if (message_status != CodecStatus::kOk) {
    result.status = message_status;
    return result;
  }

  result.frame = {
      .header = header_result.header,
      .message = message,
  };
  result.consumed = payload_result.frame_size;
  return result;
}

}  // namespace gateway::wire
