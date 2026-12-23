#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "gateway/protocol/md_wire.h"
#include "gateway/protocol/order_wire.h"

namespace {

using gateway::wire::CodecStatus;

template <typename Container>
Container FillIdentifier(std::string_view prefix) {
  Container value{};
  const std::size_t count =
      prefix.size() < value.size() ? prefix.size() : value.size();
  for (std::size_t index = 0; index < count; ++index) {
    value[index] = static_cast<char>(prefix[index]);
  }
  return value;
}

std::vector<gateway::wire::OrderMessage> BuildOrderMessages() {
  using namespace gateway::wire;
  return {
      LogonMessage{
          .session_id = 0x0102030405060708ULL,
          .timestamp_ns = 0x1112131415161718ULL,
          .heartbeat_interval_ms = 5'000,
          .username = FillIdentifier<std::array<char, 16>>("alice"),
          .password = FillIdentifier<std::array<char, 16>>("secret"),
      },
      HeartbeatMessage{
          .session_id = 77,
          .timestamp_ns = 0x2122232425262728ULL,
      },
      TestRequestMessage{
          .nonce = 0x3132333435363738ULL,
          .timestamp_ns = 0x4142434445464748ULL,
      },
      ResendRequestMessage{
          .session_id = 77,
          .begin_sequence = 100,
          .end_sequence = 200,
          .timestamp_ns = 0x5152535455565758ULL,
      },
      NewOrderMessage{
          .request_id = 101,
          .account_id = 202,
          .timestamp_ns = 0x6162636465666768ULL,
          .price = -123'456'789,
          .qty = 9'876'543'210,
          .client_order_id =
              FillIdentifier<std::array<char, 16>>("client-1"),
          .symbol_id = 600'000,
          .side = trading::Side::kSell,
          .order_type = trading::OrderType::kIOC,
      },
      CancelOrderMessage{
          .request_id = 102,
          .order_id = 0x7172737475767778ULL,
          .timestamp_ns = 0x8182838485868788ULL,
          .symbol_id = 600'000,
      },
      ExecReportMessage{
          .order_id = 303,
          .request_id = 404,
          .trade_id = 505,
          .timestamp_ns = 0x9192939495969798ULL,
          .account_id = 606,
          .price = 10'001,
          .qty = 100,
          .exec_price = 10'000,
          .exec_qty = 40,
          .leaves_qty = 60,
          .symbol_id = 600'000,
          .side = trading::Side::kBuy,
          .order_type = trading::OrderType::kLimit,
          .exec_type = ExecType::kFill,
      },
      RejectMessage{
          .request_id = 103,
          .order_id = 707,
          .timestamp_ns = 0xA1A2A3A4A5A6A7A8ULL,
          .price = 10'100,
          .qty = 50,
          .symbol_id = 600'000,
          .side = trading::Side::kBuy,
          .cmd_type = trading::CmdType::kCancelOrder,
          .reason = trading::RejectReason::kInvalidOrder,
      },
  };
}

std::vector<gateway::wire::MarketDataMessage>
BuildMarketDataMessages() {
  using namespace gateway::wire;
  return {
      SnapshotBeginMessage{
          .timestamp_ns = 0x0102030405060708ULL,
          .snapshot_id = 0x1112131415161718ULL,
          .last_incremental_sequence = 1234,
          .symbol_id = 600'000,
          .total_levels = 20,
      },
      SnapshotLevelMessage{
          .timestamp_ns = 0x2122232425262728ULL,
          .snapshot_id = 0x3132333435363738ULL,
          .price = -98'765'432,
          .qty = 7'654'321,
          .symbol_id = 600'000,
          .order_count = 12,
          .side = trading::Side::kSell,
          .flags = kMarketSnapshotFlag,
      },
      SnapshotEndMessage{
          .timestamp_ns = 0x4142434445464748ULL,
          .snapshot_id = 0x5152535455565758ULL,
          .symbol_id = 600'000,
          .level_count = 20,
          .levels_crc32 = 0xCAFEBABEU,
      },
      LevelDeltaMessage{
          .timestamp_ns = 0x6162636465666768ULL,
          .price = 10'000,
          .qty = 0,
          .symbol_id = 600'000,
          .order_count = 0,
          .side = trading::Side::kBuy,
          .flags = kMarketDeleteFlag,
      },
      TradeMessage{
          .timestamp_ns = 0x7172737475767778ULL,
          .trade_id = 0x8182838485868788ULL,
          .price = 10'001,
          .qty = 300,
          .symbol_id = 600'000,
          .side = trading::Side::kSell,
          .flags = 0,
      },
      MarketHeartbeatMessage{
          .timestamp_ns = 0x9192939495969798ULL,
      },
  };
}

TEST(WireCodecTest, Crc32AndEndianHelpersUseStableEncoding) {
  constexpr std::array<std::byte, 9> kInput{
      std::byte{'1'}, std::byte{'2'}, std::byte{'3'},
      std::byte{'4'}, std::byte{'5'}, std::byte{'6'},
      std::byte{'7'}, std::byte{'8'}, std::byte{'9'},
  };
  EXPECT_EQ(gateway::wire::ComputeCrc32(kInput),
            0xCBF43926U);
  EXPECT_EQ(gateway::wire::ToBigEndian(
                static_cast<std::uint16_t>(0x1234)),
            static_cast<std::uint16_t>(
                std::endian::native == std::endian::little
                    ? 0x3412
                    : 0x1234));
  EXPECT_EQ(gateway::wire::ToBigEndian(
                static_cast<std::int64_t>(-2)),
            static_cast<std::int64_t>(
                std::endian::native == std::endian::little
                    ? -0x0100000000000001LL
                    : -2LL));
}

TEST(WireCodecTest, RoundTripsEveryOrderMessageInBigEndian) {
  using namespace gateway::wire;
  const std::vector<OrderMessage> messages =
      BuildOrderMessages();
  const std::array<std::size_t, 8> expected_payload_sizes{
      56, 16, 16, 32, 64, 32, 88, 48};
  std::uint64_t sequence = 1000;
  for (std::size_t index = 0; index < messages.size(); ++index) {
    const OrderMessage& message = messages[index];
    const EncodeResult encoded =
        EncodeOrderMessage(message, sequence, 0x5A5A);
    ASSERT_TRUE(encoded.ok());
    EXPECT_EQ(encoded.frame.size,
              kWireHeaderBytes + expected_payload_sizes[index]);
    ASSERT_GE(encoded.frame.size, kWireHeaderBytes);
    EXPECT_EQ(encoded.frame.bytes[0], std::byte{0x4F});
    EXPECT_EQ(encoded.frame.bytes[1], std::byte{0x52});
    EXPECT_EQ(encoded.frame.bytes[2],
              std::byte{kWireProtocolVersion});
    EXPECT_EQ(encoded.frame.bytes[3],
              std::byte{static_cast<std::uint8_t>(
                  message.index() + 1)});

    const OrderFrameDecodeResult decoded =
        DecodeNextOrderFrame(encoded.frame.view());
    ASSERT_TRUE(decoded.ok());
    EXPECT_EQ(decoded.consumed, encoded.frame.size);
    EXPECT_EQ(decoded.frame.header.sequence, sequence);
    EXPECT_EQ(decoded.frame.header.flags, 0x5A5A);
    EXPECT_EQ(decoded.frame.message, message);
    ++sequence;
  }

  const EncodeResult ordered =
      EncodeOrderMessage(messages[4], 1);
  ASSERT_TRUE(ordered.ok());
  EXPECT_EQ(ordered.frame.size, 24U + 64U);
  EXPECT_EQ(ordered.frame.bytes[48], std::byte{0xFF});
}

TEST(WireCodecTest, RoundTripsEveryMarketDataMessageInBigEndian) {
  using namespace gateway::wire;
  const std::vector<MarketDataMessage> messages =
      BuildMarketDataMessages();
  std::uint64_t sequence = 2000;
  const std::array<std::size_t, 6> expected_payload_sizes{
      32, 48, 32, 40, 48, 16};
  for (std::size_t index = 0; index < messages.size(); ++index) {
    const EncodeResult encoded =
        EncodeMarketDataMessage(messages[index], sequence, 0xA5A5);
    ASSERT_TRUE(encoded.ok());
    EXPECT_EQ(encoded.frame.size,
              kWireHeaderBytes + expected_payload_sizes[index]);
    EXPECT_EQ(encoded.frame.bytes[0], std::byte{0x4D});
    EXPECT_EQ(encoded.frame.bytes[1], std::byte{0x44});

    const MarketDataFrameDecodeResult decoded =
        DecodeNextMarketDataFrame(encoded.frame.view());
    ASSERT_TRUE(decoded.ok());
    EXPECT_EQ(decoded.consumed, encoded.frame.size);
    EXPECT_EQ(decoded.frame.header.sequence, sequence);
    EXPECT_EQ(decoded.frame.header.flags, 0xA5A5);
    EXPECT_EQ(decoded.frame.message, messages[index]);
    ++sequence;
  }
}

TEST(WireCodecTest, ReportsNeedMoreDataAtEveryHalfPacketBoundary) {
  using namespace gateway::wire;
  const EncodeResult order = EncodeOrderMessage(
      BuildOrderMessages().back(), 88, 0x1234);
  ASSERT_TRUE(order.ok());
  for (std::size_t size = 0; size < order.frame.size; ++size) {
    const OrderFrameDecodeResult decoded =
        DecodeNextOrderFrame(order.frame.view().first(size));
    EXPECT_EQ(decoded.status, CodecStatus::kNeedMoreData);
    EXPECT_EQ(decoded.consumed, 0U);
  }
  const OrderFrameDecodeResult complete =
      DecodeNextOrderFrame(order.frame.view());
  ASSERT_TRUE(complete.ok());
  EXPECT_EQ(complete.consumed, order.frame.size);

  const EncodeResult market = EncodeMarketDataMessage(
      BuildMarketDataMessages()[1], 99);
  ASSERT_TRUE(market.ok());
  for (std::size_t size = 0; size < market.frame.size; ++size) {
    const MarketDataFrameDecodeResult decoded =
        DecodeNextMarketDataFrame(
            market.frame.view().first(size));
    EXPECT_EQ(decoded.status, CodecStatus::kNeedMoreData);
    EXPECT_EQ(decoded.consumed, 0U);
  }
}

TEST(WireCodecTest, DecodesStickyFramesAcrossRandomChunkBoundaries) {
  using namespace gateway::wire;
  const std::vector<OrderMessage> messages =
      BuildOrderMessages();
  std::mt19937 random(0x57495245U);
  std::vector<std::pair<OrderMessage, std::uint64_t>> expected;
  std::vector<std::byte> stream;
  for (std::size_t index = 0; index < 128; ++index) {
    const OrderMessage& message =
        messages[index % messages.size()];
    const std::uint64_t sequence = index + 1;
    const EncodeResult encoded =
        EncodeOrderMessage(message, sequence);
    ASSERT_TRUE(encoded.ok());
    stream.insert(stream.end(), encoded.frame.bytes.begin(),
                  encoded.frame.bytes.begin() +
                      static_cast<std::ptrdiff_t>(
                          encoded.frame.size));
    expected.emplace_back(message, sequence);
  }

  std::vector<std::byte> pending;
  std::size_t input_offset = 0;
  std::size_t decoded_count = 0;
  while (input_offset < stream.size()) {
    const std::size_t chunk =
        std::min<std::size_t>(1 + random() % 29,
                              stream.size() - input_offset);
    pending.insert(pending.end(),
                   stream.begin() +
                       static_cast<std::ptrdiff_t>(input_offset),
                   stream.begin() +
                       static_cast<std::ptrdiff_t>(
                           input_offset + chunk));
    input_offset += chunk;

    while (!pending.empty()) {
      const OrderFrameDecodeResult decoded =
          DecodeNextOrderFrame(pending);
      if (decoded.status == CodecStatus::kNeedMoreData) {
        break;
      }
      ASSERT_TRUE(decoded.ok());
      ASSERT_LT(decoded_count, expected.size());
      EXPECT_EQ(decoded.frame.header.sequence,
                expected[decoded_count].second);
      EXPECT_EQ(decoded.frame.message,
                expected[decoded_count].first);
      pending.erase(
          pending.begin(),
          pending.begin() +
              static_cast<std::ptrdiff_t>(decoded.consumed));
      ++decoded_count;
    }
  }
  EXPECT_TRUE(pending.empty());
  EXPECT_EQ(decoded_count, expected.size());
}

TEST(WireCodecTest, DecodesStickyMarketFramesAcrossRandomChunks) {
  using namespace gateway::wire;
  const std::vector<MarketDataMessage> messages =
      BuildMarketDataMessages();
  std::mt19937 random(0x4D41524BU);
  std::vector<std::pair<MarketDataMessage, std::uint64_t>> expected;
  std::vector<std::byte> stream;
  for (std::size_t index = 0; index < 96; ++index) {
    const std::uint64_t sequence = index + 10;
    const EncodeResult encoded = EncodeMarketDataMessage(
        messages[index % messages.size()], sequence);
    ASSERT_TRUE(encoded.ok());
    stream.insert(
        stream.end(), encoded.frame.bytes.begin(),
        encoded.frame.bytes.begin() +
            static_cast<std::ptrdiff_t>(encoded.frame.size));
    expected.emplace_back(messages[index % messages.size()], sequence);
  }

  std::vector<std::byte> pending;
  std::size_t input_offset = 0;
  std::size_t decoded_count = 0;
  while (input_offset < stream.size()) {
    const std::size_t chunk =
        std::min<std::size_t>(1 + random() % 23,
                              stream.size() - input_offset);
    pending.insert(
        pending.end(),
        stream.begin() + static_cast<std::ptrdiff_t>(input_offset),
        stream.begin() +
            static_cast<std::ptrdiff_t>(input_offset + chunk));
    input_offset += chunk;

    while (!pending.empty()) {
      const MarketDataFrameDecodeResult decoded =
          DecodeNextMarketDataFrame(pending);
      if (decoded.status == CodecStatus::kNeedMoreData) {
        break;
      }
      ASSERT_TRUE(decoded.ok());
      ASSERT_LT(decoded_count, expected.size());
      EXPECT_EQ(decoded.frame.header.sequence,
                expected[decoded_count].second);
      EXPECT_EQ(decoded.frame.message,
                expected[decoded_count].first);
      pending.erase(
          pending.begin(),
          pending.begin() +
              static_cast<std::ptrdiff_t>(decoded.consumed));
      ++decoded_count;
    }
  }
  EXPECT_TRUE(pending.empty());
  EXPECT_EQ(decoded_count, expected.size());
}

TEST(WireCodecTest, RejectsMagicVersionTypeLengthAndChecksumErrors) {
  using namespace gateway::wire;
  const std::vector<std::byte> oversized(
      kMaxWireFrameBytes, std::byte{0});
  EXPECT_EQ(
      EncodeFrame(kOrderWireMagic, 1, 1, 0, oversized).status,
      CodecStatus::kInvalidPayloadLength);

  const EncodeResult valid = EncodeOrderMessage(
      BuildOrderMessages()[4], 123, 0);
  ASSERT_TRUE(valid.ok());

  EncodedFrame frame = valid.frame;
  frame.bytes[0] ^= std::byte{1};
  EXPECT_EQ(DecodeNextOrderFrame(frame.view()).status,
            CodecStatus::kInvalidMagic);

  std::vector<std::byte> split_magic;
  for (std::size_t index = 0; index < frame.size; ++index) {
    split_magic.push_back(frame.bytes[index]);
    const OrderFrameDecodeResult partial =
        DecodeNextOrderFrame(split_magic);
    EXPECT_EQ(partial.status,
              split_magic.size() < kWireHeaderBytes
                  ? CodecStatus::kNeedMoreData
                  : CodecStatus::kInvalidMagic);
  }

  frame = valid.frame;
  frame.bytes[2] = std::byte{99};
  EXPECT_EQ(DecodeNextOrderFrame(frame.view()).status,
            CodecStatus::kUnsupportedVersion);

  frame = valid.frame;
  frame.bytes[3] = std::byte{0xFF};
  EXPECT_EQ(DecodeNextOrderFrame(frame.view()).status,
            CodecStatus::kUnknownMessageType);

  frame = valid.frame;
  frame.bytes[7] ^= std::byte{1};
  EXPECT_EQ(DecodeNextOrderFrame(frame.view()).status,
            CodecStatus::kInvalidPayloadLength);

  frame = valid.frame;
  frame.bytes[frame.size - 1] ^= std::byte{1};
  EXPECT_EQ(DecodeNextOrderFrame(frame.view()).status,
            CodecStatus::kChecksumMismatch);

  std::vector<std::byte> split_frame;
  for (std::size_t index = 0; index < frame.size; ++index) {
    split_frame.push_back(frame.bytes[index]);
    const OrderFrameDecodeResult partial =
        DecodeNextOrderFrame(split_frame);
    EXPECT_EQ(partial.status,
              index + 1 == frame.size
                  ? CodecStatus::kChecksumMismatch
                  : CodecStatus::kNeedMoreData);
  }

  const EncodeResult market = EncodeMarketDataMessage(
      BuildMarketDataMessages()[3], 124, 0);
  ASSERT_TRUE(market.ok());
  frame = market.frame;
  frame.bytes[frame.size - 1] ^= std::byte{1};
  EXPECT_EQ(DecodeNextMarketDataFrame(frame.view()).status,
            CodecStatus::kChecksumMismatch);
}

TEST(WireCodecTest, RejectsInvalidDomainFieldsAfterChecksumValidation) {
  using namespace gateway::wire;
  detail::NewOrderWire wire{
      .request_id = 1,
      .account_id = 2,
      .timestamp_ns = 3,
      .price = ToBigEndian(static_cast<std::int64_t>(100)),
      .qty = ToBigEndian(static_cast<std::int64_t>(1)),
      .client_order_id = {},
      .symbol_id = ToBigEndian(static_cast<std::uint32_t>(1)),
      .side = 9,
      .order_type = static_cast<std::uint8_t>(
          trading::OrderType::kLimit),
      .reserved = {},
  };
  const auto payload = detail::WriteWire(wire);
  const EncodeResult malformed = EncodeFrame(
      kOrderWireMagic,
      static_cast<std::uint8_t>(OrderMessageType::kNewOrder),
      1, 0, payload);
  ASSERT_TRUE(malformed.ok());
  EXPECT_EQ(DecodeNextOrderFrame(malformed.frame.view()).status,
            CodecStatus::kInvalidMessage);

  const detail::LevelDeltaWire level_wire{
      .timestamp_ns = ToBigEndian(static_cast<std::uint64_t>(4)),
      .price = ToBigEndian(static_cast<std::int64_t>(100)),
      .qty = 0,
      .symbol_id = ToBigEndian(static_cast<std::uint32_t>(1)),
      .order_count = 0,
      .reserved = 0,
      .side = static_cast<std::uint8_t>(trading::Side::kBuy),
      .flags = 0x80,
      .reserved_tail = {},
  };
  const auto level_payload = detail::WriteWire(level_wire);
  const EncodeResult malformed_market = EncodeFrame(
      kMarketDataWireMagic,
      static_cast<std::uint8_t>(
          MarketDataMessageType::kLevelDelta),
      2, 0, level_payload);
  ASSERT_TRUE(malformed_market.ok());
  EXPECT_EQ(
      DecodeNextMarketDataFrame(
          malformed_market.frame.view()).status,
      CodecStatus::kInvalidMessage);

  NewOrderMessage invalid_domain;
  invalid_domain.side = static_cast<trading::Side>(9);
  EXPECT_EQ(EncodeOrderMessage(invalid_domain, 1).status,
            CodecStatus::kInvalidMessage);
  LevelDeltaMessage invalid_flags;
  invalid_flags.flags = 0x80;
  EXPECT_EQ(EncodeMarketDataMessage(invalid_flags, 1).status,
            CodecStatus::kInvalidMessage);
}

TEST(WireCodecTest, RandomInputsNeverReportOutOfBoundsConsumption) {
  using namespace gateway::wire;
  std::mt19937_64 random(0xBADC0DECAFEBABEULL);
  for (std::size_t iteration = 0; iteration < 10'000; ++iteration) {
    const std::size_t size = random() % 256;
    std::vector<std::byte> bytes(size);
    for (std::byte& byte : bytes) {
      byte = static_cast<std::byte>(random() & 0xFFU);
    }

    const OrderFrameDecodeResult order =
        DecodeNextOrderFrame(bytes);
    EXPECT_LE(order.consumed, bytes.size());
    if (!order.ok()) {
      EXPECT_EQ(order.consumed, 0U);
    }

    const MarketDataFrameDecodeResult market =
        DecodeNextMarketDataFrame(bytes);
    EXPECT_LE(market.consumed, bytes.size());
    if (!market.ok()) {
      EXPECT_EQ(market.consumed, 0U);
    }
  }
}

}  // namespace
