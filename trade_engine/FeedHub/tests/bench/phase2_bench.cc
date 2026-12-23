#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <new>
#include <vector>

#include "feedhub/aggregator/bar_aggregator.h"
#include "feedhub/book/l2_order_book.h"
#include "feedhub/protocol/decoder.h"
#include "feedhub/protocol/wire_format.h"

namespace {

constexpr std::size_t kDecodeFrames = 4'096;
constexpr std::size_t kDecodeRepeats = 4'096;
constexpr std::size_t kDeepBookUpdates = 1'000'000;
constexpr std::size_t kBarTrades = 100'000;
constexpr std::uint64_t kSecond = 1'000'000'000ULL;

std::atomic<std::size_t> allocation_count{0};

void AppendBigEndian(std::vector<std::byte>& output, std::uint64_t value,
                     std::size_t byte_count) {
  for (std::size_t index = byte_count; index > 0; --index) {
    output.push_back(
        static_cast<std::byte>((value >> ((index - 1) * 8)) & 0xFFU));
  }
}

void AppendFrame(std::vector<std::byte>& output,
                 const feedhub::RawTickWire& wire) {
  AppendBigEndian(output, wire.magic, 2);
  output.push_back(static_cast<std::byte>(wire.msg_type));
  output.push_back(static_cast<std::byte>(wire.reserved));
  AppendBigEndian(output, wire.symbol_id, 4);
  AppendBigEndian(output, wire.seq_num, 8);
  AppendBigEndian(output, wire.timestamp_ns, 8);
  AppendBigEndian(output, static_cast<std::uint64_t>(wire.price), 8);
  AppendBigEndian(output, static_cast<std::uint64_t>(wire.qty), 8);
}

std::vector<std::byte> MakeDecodeBuffer() {
  std::vector<std::byte> bytes;
  bytes.reserve(kDecodeFrames * sizeof(feedhub::RawTickWire));
  for (std::size_t index = 0; index < kDecodeFrames; ++index) {
    AppendFrame(
        bytes,
        feedhub::RawTickWire{
            .magic = feedhub::kRawTickMagic,
            .msg_type =
                static_cast<std::uint8_t>(feedhub::TickMessageType::kAdd),
            .reserved = 0,
            .symbol_id = 1,
            .seq_num = index + 1,
            .timestamp_ns = index * 100,
            .price = 10'000 + static_cast<std::int64_t>(index % 100),
            .qty = 100,
        });
  }
  return bytes;
}

std::uint64_t MeasureDecode(
    const std::vector<std::byte>& bytes) {
  std::uint64_t checksum = 0;
  const auto started = std::chrono::steady_clock::now();
  for (std::size_t repeat = 0; repeat < kDecodeRepeats; ++repeat) {
    const std::size_t consumed = feedhub::DecodeBatch(
        bytes, [&checksum](const feedhub::RawTickWire& wire) {
          checksum ^= wire.seq_num + static_cast<std::uint64_t>(wire.price);
        });
    if (consumed != bytes.size()) {
      std::cerr << "decode benchmark failed\n";
      std::exit(1);
    }
  }
  const auto elapsed = std::chrono::steady_clock::now() - started;
  const auto elapsed_ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
  return static_cast<std::uint64_t>(elapsed_ns);
}

trading::L2LevelDelta MakeLevel(
    trading::Side side, trading::Price price, trading::Qty qty) {
  return {
      .symbol_id = 1,
      .side = side,
      .price = price,
      .new_total_qty = qty,
      .new_order_count = 1,
  };
}

void SeedDeepBook(feedhub::L2OrderBook& book) {
  trading::SeqNum sequence = 0;
  for (trading::Price price = 200; price > 190; --price) {
    ++sequence;
    if (!book.ApplyDelta(
            MakeLevel(trading::Side::kBuy, price, 10),
            sequence, sequence)) {
      std::exit(1);
    }
  }
  for (trading::Price price = 180; price > 100; --price) {
    ++sequence;
    if (!book.ApplyDelta(
            MakeLevel(trading::Side::kBuy, price, 10),
            sequence, sequence)) {
      std::exit(1);
    }
  }
  ++sequence;
  if (!book.ApplyDelta(
          MakeLevel(trading::Side::kSell, 500, 10),
          sequence, sequence)) {
    std::exit(1);
  }
}

std::uint64_t MeasureDeepBook(feedhub::L2OrderBook& book) {
  const auto started = std::chrono::steady_clock::now();
  for (std::size_t update = 1; update <= kDeepBookUpdates; ++update) {
    if (!book.ApplyDelta(
            MakeLevel(
                trading::Side::kBuy, 100,
                static_cast<trading::Qty>(update % 100 + 1)),
            kDecodeFrames + update,
            kDecodeFrames + update)) {
      std::cerr << "L2 benchmark update failed\n";
      std::exit(1);
    }
  }
  const auto elapsed = std::chrono::steady_clock::now() - started;
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
}

std::uint64_t MeasureBars() {
  feedhub::BarAggregator aggregator{
      1, {feedhub::BarPeriod::k1s, feedhub::BarPeriod::k1m}};
  std::uint64_t closed_count = 0;
  [[maybe_unused]] const auto observer_id =
      aggregator.AddBarClosedCallback(
          [&closed_count](const feedhub::OhlcvBar&) {
            ++closed_count;
          });

  allocation_count.store(0, std::memory_order_relaxed);
  const auto started = std::chrono::steady_clock::now();
  for (std::size_t index = 0; index < kBarTrades; ++index) {
    if (!aggregator.OnTrade({
            .symbol_id = 1,
            .timestamp_ns = index * kSecond,
            .price = 10'000,
            .qty = 1,
        })) {
      std::cerr << "bar benchmark update failed\n";
      std::exit(1);
    }
  }
  const auto elapsed = std::chrono::steady_clock::now() - started;
  if (closed_count == 0) {
    std::cerr << "bar benchmark emitted no bars\n";
    std::exit(1);
  }
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
}

}  // namespace

void* operator new(std::size_t size) {
  allocation_count.fetch_add(1, std::memory_order_relaxed);
  if (void* memory = std::malloc(size == 0 ? 1 : size)) {
    return memory;
  }
  throw std::bad_alloc{};
}

void* operator new[](std::size_t size) {
  return ::operator new(size);
}

void operator delete(void* memory) noexcept {
  std::free(memory);
}

void operator delete[](void* memory) noexcept {
  std::free(memory);
}

void operator delete(void* memory, std::size_t) noexcept {
  std::free(memory);
}

void operator delete[](void* memory, std::size_t) noexcept {
  std::free(memory);
}

int main() {
  const std::vector<std::byte> decode_buffer = MakeDecodeBuffer();
  const std::uint64_t decode_elapsed_ns =
      MeasureDecode(decode_buffer);
  feedhub::L2OrderBook book{1};
  SeedDeepBook(book);
  const std::uint64_t book_elapsed_ns = MeasureDeepBook(book);
  const std::uint64_t bar_elapsed_ns = MeasureBars();

  std::cout << "decode_frames," << kDecodeFrames * kDecodeRepeats << "\n";
  std::cout << "decode_ns_per_frame,"
            << static_cast<double>(decode_elapsed_ns) /
                   static_cast<double>(kDecodeFrames * kDecodeRepeats)
            << "\n";
  std::cout << "deep_apply_updates," << kDeepBookUpdates << "\n";
  std::cout << "deep_apply_ns_per_update,"
            << static_cast<double>(book_elapsed_ns) /
                   static_cast<double>(kDeepBookUpdates)
            << "\n";
  std::cout << "bar_trades," << kBarTrades << "\n";
  std::cout << "bar_on_trade_ns_per_trade,"
            << static_cast<double>(bar_elapsed_ns) /
                   static_cast<double>(kBarTrades)
            << "\n";
  std::cout << "bar_on_trade_allocations,"
            << allocation_count.load(std::memory_order_relaxed) << "\n";
}
