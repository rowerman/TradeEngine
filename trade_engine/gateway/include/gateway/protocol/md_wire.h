#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <variant>

#include "gateway/protocol/wire_frame.h"
#include "trading_common/types.h"

namespace gateway::wire {

inline constexpr std::uint8_t kMarketDeleteFlag = 0x01;
inline constexpr std::uint8_t kMarketSnapshotFlag = 0x02;
inline constexpr std::uint8_t kKnownMarketFlags =
    kMarketDeleteFlag | kMarketSnapshotFlag;

enum class MarketDataMessageType : std::uint8_t {
  kSnapshotBegin = 1,
  kSnapshotLevel = 2,
  kSnapshotEnd = 3,
  kLevelDelta = 4,
  kTrade = 5,
  kHeartbeat = 6,
};

struct SnapshotBeginMessage {
  std::uint64_t timestamp_ns{0};
  std::uint64_t snapshot_id{0};
  std::uint64_t last_incremental_sequence{0};
  trading::SymbolId symbol_id{0};
  std::uint32_t total_levels{0};

  bool operator==(const SnapshotBeginMessage&) const = default;
};

struct SnapshotLevelMessage {
  std::uint64_t timestamp_ns{0};
  std::uint64_t snapshot_id{0};
  trading::Price price{0};
  trading::Qty qty{0};
  trading::SymbolId symbol_id{0};
  std::uint32_t order_count{0};
  trading::Side side{trading::Side::kBuy};
  std::uint8_t flags{kMarketSnapshotFlag};

  bool operator==(const SnapshotLevelMessage&) const = default;
};

struct SnapshotEndMessage {
  std::uint64_t timestamp_ns{0};
  std::uint64_t snapshot_id{0};
  trading::SymbolId symbol_id{0};
  std::uint32_t level_count{0};
  std::uint32_t levels_crc32{0};

  bool operator==(const SnapshotEndMessage&) const = default;
};

struct LevelDeltaMessage {
  std::uint64_t timestamp_ns{0};
  trading::Price price{0};
  trading::Qty qty{0};
  trading::SymbolId symbol_id{0};
  std::uint32_t order_count{0};
  trading::Side side{trading::Side::kBuy};
  std::uint8_t flags{0};

  bool operator==(const LevelDeltaMessage&) const = default;
};

struct TradeMessage {
  std::uint64_t timestamp_ns{0};
  std::uint64_t trade_id{0};
  trading::Price price{0};
  trading::Qty qty{0};
  trading::SymbolId symbol_id{0};
  trading::Side side{trading::Side::kBuy};
  std::uint8_t flags{0};

  bool operator==(const TradeMessage&) const = default;
};

struct MarketHeartbeatMessage {
  std::uint64_t timestamp_ns{0};

  bool operator==(const MarketHeartbeatMessage&) const = default;
};

using MarketDataMessage =
    std::variant<SnapshotBeginMessage, SnapshotLevelMessage,
                 SnapshotEndMessage, LevelDeltaMessage, TradeMessage,
                 MarketHeartbeatMessage>;

struct DecodedMarketDataFrame {
  FrameHeader header;
  MarketDataMessage message;
};

struct MarketDataFrameDecodeResult {
  CodecStatus status{CodecStatus::kOk};
  std::size_t consumed{0};
  DecodedMarketDataFrame frame;

  [[nodiscard]] bool ok() const noexcept {
    return status == CodecStatus::kOk;
  }
};

namespace detail {

#pragma pack(push, 1)
struct SnapshotBeginWire {
  std::uint64_t timestamp_ns;
  std::uint64_t snapshot_id;
  std::uint64_t last_incremental_sequence;
  std::uint32_t symbol_id;
  std::uint32_t total_levels;
};

struct SnapshotLevelWire {
  std::uint64_t timestamp_ns;
  std::uint64_t snapshot_id;
  std::int64_t price;
  std::int64_t qty;
  std::uint32_t symbol_id;
  std::uint32_t order_count;
  std::uint32_t reserved;
  std::uint8_t side;
  std::uint8_t flags;
  std::array<std::uint8_t, 2> reserved_tail;
};

struct SnapshotEndWire {
  std::uint64_t timestamp_ns;
  std::uint64_t snapshot_id;
  std::uint32_t symbol_id;
  std::uint32_t level_count;
  std::uint32_t levels_crc32;
  std::uint32_t reserved;
};

struct LevelDeltaWire {
  std::uint64_t timestamp_ns;
  std::int64_t price;
  std::int64_t qty;
  std::uint32_t symbol_id;
  std::uint32_t order_count;
  std::uint32_t reserved;
  std::uint8_t side;
  std::uint8_t flags;
  std::array<std::uint8_t, 2> reserved_tail;
};

struct TradeWire {
  std::uint64_t timestamp_ns;
  std::uint64_t trade_id;
  std::int64_t price;
  std::int64_t qty;
  std::uint32_t symbol_id;
  std::uint32_t reserved;
  std::uint8_t side;
  std::uint8_t flags;
  std::array<std::uint8_t, 2> reserved_tail;
  std::uint32_t reserved_final;
};

struct MarketHeartbeatWire {
  std::uint64_t timestamp_ns;
  std::uint64_t reserved;
};
#pragma pack(pop)

static_assert(sizeof(SnapshotBeginWire) == 32);
static_assert(sizeof(SnapshotLevelWire) == 48);
static_assert(sizeof(SnapshotEndWire) == 32);
static_assert(sizeof(LevelDeltaWire) == 40);
static_assert(sizeof(TradeWire) == 48);
static_assert(sizeof(MarketHeartbeatWire) == 16);

[[nodiscard]] constexpr bool IsValidMarketSide(
    trading::Side side) noexcept {
  return side == trading::Side::kBuy ||
         side == trading::Side::kSell;
}

[[nodiscard]] constexpr bool IsValidFlags(
    std::uint8_t flags) noexcept {
  return (flags & static_cast<std::uint8_t>(
                      ~kKnownMarketFlags)) == 0;
}

[[nodiscard]] constexpr std::size_t MarketDataPayloadSize(
    std::uint8_t message_type) noexcept {
  switch (static_cast<MarketDataMessageType>(message_type)) {
    case MarketDataMessageType::kSnapshotBegin:
      return sizeof(SnapshotBeginWire);
    case MarketDataMessageType::kSnapshotLevel:
      return sizeof(SnapshotLevelWire);
    case MarketDataMessageType::kSnapshotEnd:
      return sizeof(SnapshotEndWire);
    case MarketDataMessageType::kLevelDelta:
      return sizeof(LevelDeltaWire);
    case MarketDataMessageType::kTrade:
      return sizeof(TradeWire);
    case MarketDataMessageType::kHeartbeat:
      return sizeof(MarketHeartbeatWire);
  }
  return 0;
}

[[nodiscard]] inline EncodeResult EncodeSnapshotBegin(
    const SnapshotBeginMessage& message, std::uint64_t sequence,
    std::uint16_t flags) noexcept {
  const SnapshotBeginWire wire{
      .timestamp_ns = ToBigEndian(message.timestamp_ns),
      .snapshot_id = ToBigEndian(message.snapshot_id),
      .last_incremental_sequence =
          ToBigEndian(message.last_incremental_sequence),
      .symbol_id = ToBigEndian(message.symbol_id),
      .total_levels = ToBigEndian(message.total_levels),
  };
  return EncodeFrame(
      kMarketDataWireMagic,
      static_cast<std::uint8_t>(
          MarketDataMessageType::kSnapshotBegin),
      sequence, flags, WriteWire(wire));
}

[[nodiscard]] inline EncodeResult EncodeSnapshotLevel(
    const SnapshotLevelMessage& message,
    std::uint64_t sequence, std::uint16_t flags) noexcept {
  if (!IsValidMarketSide(message.side) ||
      !IsValidFlags(message.flags)) {
    return {
        .status = CodecStatus::kInvalidMessage,
        .frame = {},
    };
  }
  const SnapshotLevelWire wire{
      .timestamp_ns = ToBigEndian(message.timestamp_ns),
      .snapshot_id = ToBigEndian(message.snapshot_id),
      .price = ToBigEndian(message.price),
      .qty = ToBigEndian(message.qty),
      .symbol_id = ToBigEndian(message.symbol_id),
      .order_count = ToBigEndian(message.order_count),
      .reserved = 0,
      .side = static_cast<std::uint8_t>(message.side),
      .flags = message.flags,
      .reserved_tail = {},
  };
  return EncodeFrame(
      kMarketDataWireMagic,
      static_cast<std::uint8_t>(
          MarketDataMessageType::kSnapshotLevel),
      sequence, flags, WriteWire(wire));
}

[[nodiscard]] inline EncodeResult EncodeSnapshotEnd(
    const SnapshotEndMessage& message, std::uint64_t sequence,
    std::uint16_t flags) noexcept {
  const SnapshotEndWire wire{
      .timestamp_ns = ToBigEndian(message.timestamp_ns),
      .snapshot_id = ToBigEndian(message.snapshot_id),
      .symbol_id = ToBigEndian(message.symbol_id),
      .level_count = ToBigEndian(message.level_count),
      .levels_crc32 = ToBigEndian(message.levels_crc32),
      .reserved = 0,
  };
  return EncodeFrame(
      kMarketDataWireMagic,
      static_cast<std::uint8_t>(
          MarketDataMessageType::kSnapshotEnd),
      sequence, flags, WriteWire(wire));
}

[[nodiscard]] inline EncodeResult EncodeLevelDelta(
    const LevelDeltaMessage& message, std::uint64_t sequence,
    std::uint16_t flags) noexcept {
  if (!IsValidMarketSide(message.side) ||
      !IsValidFlags(message.flags)) {
    return {
        .status = CodecStatus::kInvalidMessage,
        .frame = {},
    };
  }
  const LevelDeltaWire wire{
      .timestamp_ns = ToBigEndian(message.timestamp_ns),
      .price = ToBigEndian(message.price),
      .qty = ToBigEndian(message.qty),
      .symbol_id = ToBigEndian(message.symbol_id),
      .order_count = ToBigEndian(message.order_count),
      .reserved = 0,
      .side = static_cast<std::uint8_t>(message.side),
      .flags = message.flags,
      .reserved_tail = {},
  };
  return EncodeFrame(
      kMarketDataWireMagic,
      static_cast<std::uint8_t>(
          MarketDataMessageType::kLevelDelta),
      sequence, flags, WriteWire(wire));
}

[[nodiscard]] inline EncodeResult EncodeTrade(
    const TradeMessage& message, std::uint64_t sequence,
    std::uint16_t flags) noexcept {
  if (!IsValidMarketSide(message.side) ||
      !IsValidFlags(message.flags)) {
    return {
        .status = CodecStatus::kInvalidMessage,
        .frame = {},
    };
  }
  const TradeWire wire{
      .timestamp_ns = ToBigEndian(message.timestamp_ns),
      .trade_id = ToBigEndian(message.trade_id),
      .price = ToBigEndian(message.price),
      .qty = ToBigEndian(message.qty),
      .symbol_id = ToBigEndian(message.symbol_id),
      .reserved = 0,
      .side = static_cast<std::uint8_t>(message.side),
      .flags = message.flags,
      .reserved_tail = {},
      .reserved_final = 0,
  };
  return EncodeFrame(
      kMarketDataWireMagic,
      static_cast<std::uint8_t>(MarketDataMessageType::kTrade),
      sequence, flags, WriteWire(wire));
}

[[nodiscard]] inline EncodeResult EncodeMarketHeartbeat(
    const MarketHeartbeatMessage& message,
    std::uint64_t sequence, std::uint16_t flags) noexcept {
  const MarketHeartbeatWire wire{
      .timestamp_ns = ToBigEndian(message.timestamp_ns),
      .reserved = 0,
  };
  return EncodeFrame(
      kMarketDataWireMagic,
      static_cast<std::uint8_t>(
          MarketDataMessageType::kHeartbeat),
      sequence, flags, WriteWire(wire));
}

[[nodiscard]] inline CodecStatus DecodeSnapshotBegin(
    std::span<const std::byte> payload,
    MarketDataMessage& output) noexcept {
  const SnapshotBeginWire wire =
      ReadWire<SnapshotBeginWire>(payload);
  output = SnapshotBeginMessage{
      .timestamp_ns = FromBigEndian(wire.timestamp_ns),
      .snapshot_id = FromBigEndian(wire.snapshot_id),
      .last_incremental_sequence =
          FromBigEndian(wire.last_incremental_sequence),
      .symbol_id = FromBigEndian(wire.symbol_id),
      .total_levels = FromBigEndian(wire.total_levels),
  };
  return CodecStatus::kOk;
}

[[nodiscard]] inline CodecStatus DecodeSnapshotLevel(
    std::span<const std::byte> payload,
    MarketDataMessage& output) noexcept {
  const SnapshotLevelWire wire =
      ReadWire<SnapshotLevelWire>(payload);
  const auto side = static_cast<trading::Side>(wire.side);
  if (!IsValidMarketSide(side) || !IsValidFlags(wire.flags)) {
    return CodecStatus::kInvalidMessage;
  }
  output = SnapshotLevelMessage{
      .timestamp_ns = FromBigEndian(wire.timestamp_ns),
      .snapshot_id = FromBigEndian(wire.snapshot_id),
      .price = FromBigEndian(wire.price),
      .qty = FromBigEndian(wire.qty),
      .symbol_id = FromBigEndian(wire.symbol_id),
      .order_count = FromBigEndian(wire.order_count),
      .side = side,
      .flags = wire.flags,
  };
  return CodecStatus::kOk;
}

[[nodiscard]] inline CodecStatus DecodeSnapshotEnd(
    std::span<const std::byte> payload,
    MarketDataMessage& output) noexcept {
  const SnapshotEndWire wire =
      ReadWire<SnapshotEndWire>(payload);
  output = SnapshotEndMessage{
      .timestamp_ns = FromBigEndian(wire.timestamp_ns),
      .snapshot_id = FromBigEndian(wire.snapshot_id),
      .symbol_id = FromBigEndian(wire.symbol_id),
      .level_count = FromBigEndian(wire.level_count),
      .levels_crc32 = FromBigEndian(wire.levels_crc32),
  };
  return CodecStatus::kOk;
}

[[nodiscard]] inline CodecStatus DecodeLevelDelta(
    std::span<const std::byte> payload,
    MarketDataMessage& output) noexcept {
  const LevelDeltaWire wire =
      ReadWire<LevelDeltaWire>(payload);
  const auto side = static_cast<trading::Side>(wire.side);
  if (!IsValidMarketSide(side) || !IsValidFlags(wire.flags)) {
    return CodecStatus::kInvalidMessage;
  }
  output = LevelDeltaMessage{
      .timestamp_ns = FromBigEndian(wire.timestamp_ns),
      .price = FromBigEndian(wire.price),
      .qty = FromBigEndian(wire.qty),
      .symbol_id = FromBigEndian(wire.symbol_id),
      .order_count = FromBigEndian(wire.order_count),
      .side = side,
      .flags = wire.flags,
  };
  return CodecStatus::kOk;
}

[[nodiscard]] inline CodecStatus DecodeTrade(
    std::span<const std::byte> payload,
    MarketDataMessage& output) noexcept {
  const TradeWire wire = ReadWire<TradeWire>(payload);
  const auto side = static_cast<trading::Side>(wire.side);
  if (!IsValidMarketSide(side) || !IsValidFlags(wire.flags)) {
    return CodecStatus::kInvalidMessage;
  }
  output = TradeMessage{
      .timestamp_ns = FromBigEndian(wire.timestamp_ns),
      .trade_id = FromBigEndian(wire.trade_id),
      .price = FromBigEndian(wire.price),
      .qty = FromBigEndian(wire.qty),
      .symbol_id = FromBigEndian(wire.symbol_id),
      .side = side,
      .flags = wire.flags,
  };
  return CodecStatus::kOk;
}

[[nodiscard]] inline CodecStatus DecodeMarketHeartbeat(
    std::span<const std::byte> payload,
    MarketDataMessage& output) noexcept {
  const MarketHeartbeatWire wire =
      ReadWire<MarketHeartbeatWire>(payload);
  output = MarketHeartbeatMessage{
      .timestamp_ns = FromBigEndian(wire.timestamp_ns),
  };
  return CodecStatus::kOk;
}

}  // namespace detail

// 编码一条行情发布消息；帧头序号承载增量序号。
[[nodiscard]] inline EncodeResult EncodeMarketDataMessage(
    const MarketDataMessage& message, std::uint64_t sequence,
    std::uint16_t flags = 0) noexcept {
  return std::visit(
      [sequence, flags](const auto& value) -> EncodeResult {
        using Message = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<Message, SnapshotBeginMessage>) {
          return detail::EncodeSnapshotBegin(value, sequence, flags);
        } else if constexpr (
            std::is_same_v<Message, SnapshotLevelMessage>) {
          return detail::EncodeSnapshotLevel(value, sequence, flags);
        } else if constexpr (
            std::is_same_v<Message, SnapshotEndMessage>) {
          return detail::EncodeSnapshotEnd(value, sequence, flags);
        } else if constexpr (
            std::is_same_v<Message, LevelDeltaMessage>) {
          return detail::EncodeLevelDelta(value, sequence, flags);
        } else if constexpr (
            std::is_same_v<Message, TradeMessage>) {
          return detail::EncodeTrade(value, sequence, flags);
        } else {
          return detail::EncodeMarketHeartbeat(
              value, sequence, flags);
        }
      },
      message);
}

// 解码输入缓冲区中的下一帧；半包和错误均返回 consumed=0。
[[nodiscard]] inline MarketDataFrameDecodeResult
DecodeNextMarketDataFrame(
    std::span<const std::byte> input) noexcept {
  MarketDataFrameDecodeResult result;
  const HeaderDecodeResult header_result =
      DecodeFrameHeader(input, kMarketDataWireMagic);
  if (!header_result.ok()) {
    result.status = header_result.status;
    return result;
  }

  const std::size_t payload_size =
      detail::MarketDataPayloadSize(
          header_result.header.message_type);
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
  MarketDataMessage message;
  switch (static_cast<MarketDataMessageType>(
      header_result.header.message_type)) {
    case MarketDataMessageType::kSnapshotBegin:
      message_status =
          detail::DecodeSnapshotBegin(payload_result.payload, message);
      break;
    case MarketDataMessageType::kSnapshotLevel:
      message_status =
          detail::DecodeSnapshotLevel(payload_result.payload, message);
      break;
    case MarketDataMessageType::kSnapshotEnd:
      message_status =
          detail::DecodeSnapshotEnd(payload_result.payload, message);
      break;
    case MarketDataMessageType::kLevelDelta:
      message_status =
          detail::DecodeLevelDelta(payload_result.payload, message);
      break;
    case MarketDataMessageType::kTrade:
      message_status =
          detail::DecodeTrade(payload_result.payload, message);
      break;
    case MarketDataMessageType::kHeartbeat:
      message_status = detail::DecodeMarketHeartbeat(
          payload_result.payload, message);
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
