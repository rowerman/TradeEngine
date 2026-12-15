#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <random>
#include <span>
#include <vector>

#include <gtest/gtest.h>

#include "feedhub/protocol/decoder.h"
#include "feedhub/protocol/wire_format.h"

namespace {

void AppendBigEndian(std::vector<std::byte>& output, std::uint64_t value,
                     std::size_t byte_count) {
  for (std::size_t index = byte_count; index > 0; --index) {
    output.push_back(
        static_cast<std::byte>((value >> ((index - 1) * 8)) & 0xFFU));
  }
}

void AppendFrame(std::vector<std::byte>& output,
                 const feedhub::RawTickWire& wire) {
  const std::size_t initial_size = output.size();
  AppendBigEndian(output, wire.magic, 2);
  output.push_back(static_cast<std::byte>(wire.msg_type));
  output.push_back(static_cast<std::byte>(wire.reserved));
  AppendBigEndian(output, wire.symbol_id, 4);
  AppendBigEndian(output, wire.seq_num, 8);
  AppendBigEndian(output, wire.timestamp_ns, 8);
  AppendBigEndian(output, static_cast<std::uint64_t>(wire.price), 8);
  AppendBigEndian(output, static_cast<std::uint64_t>(wire.qty), 8);
  ASSERT_EQ(output.size() - initial_size, sizeof(feedhub::RawTickWire));
}

feedhub::RawTickWire MakeFrame(std::size_t index) {
  return {
      .magic = feedhub::kRawTickMagic,
      .msg_type = static_cast<std::uint8_t>(
          static_cast<std::uint8_t>(feedhub::TickMessageType::kAdd) +
          index % 4),
      .reserved = 0,
      .symbol_id = static_cast<std::uint32_t>(100 + index % 17),
      .seq_num = 0x1000'0000ULL + index,
      .timestamp_ns = 0x2000'0000ULL + index * 10,
      .price = static_cast<std::int64_t>(index % 2 == 0 ? 12345 : -54321),
      .qty = static_cast<std::int64_t>(1000 + index),
  };
}

std::vector<std::byte> EncodeFrames(
    std::span<const feedhub::RawTickWire> frames) {
  std::vector<std::byte> bytes;
  bytes.reserve(frames.size() * sizeof(feedhub::RawTickWire));
  for (const auto& frame : frames) {
    AppendFrame(bytes, frame);
  }
  return bytes;
}

struct MoveOnlyCallback {
  std::unique_ptr<std::size_t> count =
      std::make_unique<std::size_t>(0);

  MoveOnlyCallback() = default;
  MoveOnlyCallback(const MoveOnlyCallback&) = delete;
  MoveOnlyCallback& operator=(const MoveOnlyCallback&) = delete;
  MoveOnlyCallback(MoveOnlyCallback&&) = default;
  MoveOnlyCallback& operator=(MoveOnlyCallback&&) = default;

  void operator()(const feedhub::RawTickWire&) {
    ++*count;
  }
};

void ExpectFrameEqual(const feedhub::RawTickWire& expected,
                      const feedhub::RawTickWire& actual) {
  EXPECT_EQ(actual.magic, expected.magic);
  EXPECT_EQ(actual.msg_type, expected.msg_type);
  EXPECT_EQ(actual.reserved, expected.reserved);
  EXPECT_EQ(actual.symbol_id, expected.symbol_id);
  EXPECT_EQ(actual.seq_num, expected.seq_num);
  EXPECT_EQ(actual.timestamp_ns, expected.timestamp_ns);
  EXPECT_EQ(actual.price, expected.price);
  EXPECT_EQ(actual.qty, expected.qty);
}

TEST(WireFormatTest, LayoutAndEndianConversionAreStable) {
  static_assert(sizeof(feedhub::RawTickWire) == 40);
  static_assert(offsetof(feedhub::RawTickWire, seq_num) == 8);
  static_assert(feedhub::ByteSwap16(0x1234) == 0x3412);
  static_assert(feedhub::ByteSwap32(0x12345678U) == 0x78563412U);
  static_assert(feedhub::ByteSwap64(0x0123456789ABCDEFULL) ==
                0xEFCDAB8967452301ULL);

  EXPECT_EQ(feedhub::FromBigEndian(feedhub::ToBigEndian(
                static_cast<std::int64_t>(-0x123456789LL))),
            -0x123456789LL);
}

TEST(DecoderTest, DecodesPackedFramesWithoutFieldLoss) {
  const std::array expected{
      MakeFrame(0),
      MakeFrame(1),
      MakeFrame(2),
  };
  const auto bytes = EncodeFrames(expected);
  std::vector<feedhub::RawTickWire> actual;

  const std::size_t consumed =
      feedhub::DecodeBatch(bytes, [&actual](const auto& frame) {
        actual.push_back(frame);
      });

  EXPECT_EQ(consumed, bytes.size());
  ASSERT_EQ(actual.size(), expected.size());
  for (std::size_t index = 0; index < expected.size(); ++index) {
    ExpectFrameEqual(expected[index], actual[index]);
  }
}

TEST(DecoderTest, PreservesIncompleteTailAcrossBatches) {
  const std::array expected{MakeFrame(0), MakeFrame(1), MakeFrame(2)};
  const auto complete = EncodeFrames(expected);
  constexpr std::size_t kFrameSize = sizeof(feedhub::RawTickWire);
  std::vector<std::byte> pending(
      complete.begin(), complete.begin() + 2 * kFrameSize + 39);
  std::vector<feedhub::RawTickWire> actual;

  const std::size_t consumed =
      feedhub::DecodeBatch(pending, [&actual](const auto& frame) {
        actual.push_back(frame);
      });

  EXPECT_EQ(consumed, 2 * kFrameSize);
  ASSERT_EQ(actual.size(), 2U);
  pending.erase(pending.begin(),
                pending.begin() + static_cast<std::ptrdiff_t>(consumed));
  ASSERT_EQ(pending.size(), 39U);

  pending.insert(pending.end(), complete.begin() + 3 * kFrameSize - 1,
                 complete.end());
  EXPECT_EQ(feedhub::DecodeBatch(pending, [&actual](const auto& frame) {
              actual.push_back(frame);
            }),
            kFrameSize);
  ASSERT_EQ(actual.size(), expected.size());
  for (std::size_t index = 0; index < expected.size(); ++index) {
    ExpectFrameEqual(expected[index], actual[index]);
  }
}

TEST(DecoderTest, StopsAtFirstInvalidMagic) {
  feedhub::RawTickWire invalid = MakeFrame(1);
  invalid.magic = 0x1234;
  const std::array stream{
      MakeFrame(0),
      invalid,
      MakeFrame(2),
  };
  const auto bytes = EncodeFrames(stream);
  std::size_t callback_count = 0;

  const std::size_t consumed =
      feedhub::DecodeBatch(bytes, [&callback_count](const auto& frame) {
        EXPECT_EQ(frame.magic, feedhub::kRawTickMagic);
        ++callback_count;
      });

  EXPECT_EQ(consumed, sizeof(feedhub::RawTickWire));
  EXPECT_EQ(callback_count, 1U);
}

TEST(DecoderTest, EmptyAndShortBuffersConsumeNothing) {
  std::size_t callback_count = 0;
  const auto callback = [&callback_count](const auto&) {
    ++callback_count;
  };

  EXPECT_EQ(feedhub::DecodeBatch({}, callback), 0U);
  const std::array<std::byte, 39> partial{};
  EXPECT_EQ(feedhub::DecodeBatch(partial, callback), 0U);
  EXPECT_EQ(callback_count, 0U);
}

TEST(DecoderTest, AcceptsMoveOnlyInlineCallback) {
  const std::array expected{MakeFrame(0), MakeFrame(1)};
  const auto bytes = EncodeFrames(expected);
  MoveOnlyCallback callback;

  EXPECT_EQ(feedhub::DecodeBatch(bytes, std::move(callback)),
            bytes.size());
  EXPECT_EQ(*callback.count, expected.size());
}

TEST(DecoderTest, RandomSplitsPreserveEveryDecodedFrame) {
  constexpr std::size_t kFrameCount = 500;
  std::vector<feedhub::RawTickWire> expected;
  expected.reserve(kFrameCount);
  for (std::size_t index = 0; index < kFrameCount; ++index) {
    expected.push_back(MakeFrame(index));
  }

  const auto bytes = EncodeFrames(expected);
  std::vector<std::byte> pending;
  std::vector<feedhub::RawTickWire> actual;
  std::mt19937 random{20261209U};
  std::uniform_int_distribution<std::size_t> chunk_size{1, 113};

  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const std::size_t count =
        std::min(chunk_size(random), bytes.size() - offset);
    pending.insert(pending.end(), bytes.begin() + offset,
                   bytes.begin() + offset + count);
    offset += count;

    const std::size_t consumed =
        feedhub::DecodeBatch(pending, [&actual](const auto& frame) {
          actual.push_back(frame);
        });
    pending.erase(
        pending.begin(),
        pending.begin() + static_cast<std::ptrdiff_t>(consumed));
    EXPECT_LT(pending.size(), sizeof(feedhub::RawTickWire));
  }

  EXPECT_TRUE(pending.empty());
  ASSERT_EQ(actual.size(), expected.size());
  for (std::size_t index = 0; index < expected.size(); ++index) {
    ExpectFrameEqual(expected[index], actual[index]);
  }
}

}  // namespace

