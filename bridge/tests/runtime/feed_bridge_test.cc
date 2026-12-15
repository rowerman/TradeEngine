#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "feedhub/book/l2_order_book.h"
#include "feedhub/protocol/gap_detector.h"
#include "feedhub/protocol/wire_format.h"
#include "matchcore/book/order_book.h"
#include "matchcore/engine/egress_router.h"
#include "tradebridge/runtime/feed_bridge.h"

namespace {

constexpr trading::SymbolId kSymbolId = 7;
constexpr std::size_t kFeedFrameCount = 50'000;
constexpr std::size_t kLevelCount = 10;
constexpr std::size_t kActiveOrderCount = kLevelCount * 2;
constexpr trading::Price kBestBidBase = 10'000;
constexpr trading::Price kBestAskBase = 20'000;

const char* ModeName(tradebridge::FeedBridgeMode mode) {
  switch (mode) {
    case tradebridge::FeedBridgeMode::kInProcess:
      return "in_process";
    case tradebridge::FeedBridgeMode::kLoopbackTcp:
      return "loopback_tcp";
    case tradebridge::FeedBridgeMode::kLoopbackUdp:
      return "loopback_udp";
  }
  return "unknown";
}

struct ResultRecord {
  tradebridge::FeedBridgeMode mode{
      tradebridge::FeedBridgeMode::kInProcess};
  std::size_t expected_frames{0};
  std::uint64_t consumed_frames{0};
  std::uint64_t published_frames{0};
  std::uint64_t decoded_frames{0};
  std::uint64_t gaps{0};
  std::uint64_t duplicates{0};
  std::uint64_t overruns{0};
  std::uint64_t invalid_frames{0};
  std::uint64_t send_failures{0};
  std::uint64_t receive_failures{0};
  std::uint64_t network_bytes_sent{0};
  std::uint64_t network_bytes_received{0};
  trading::SeqNum last_feed_seq_num{0};
  bool l2_checked{true};
  bool l2_matches{false};
};

std::mutex kResultsMutex;
std::vector<ResultRecord> kResults;

std::string ResultPath() {
  const char* configured = std::getenv("TRADEBRIDGE_F1_2_RESULT_FILE");
  const std::filesystem::path base =
      configured == nullptr ? std::filesystem::path("results/20261210-2.json")
                            : std::filesystem::path(configured);
  const char* suffix_value = std::getenv("TRADEBRIDGE_RESULT_SUFFIX");
  if (suffix_value == nullptr || *suffix_value == '\0') {
    return base.string();
  }
  return (base.parent_path() /
          (base.stem().string() + "-" + suffix_value + base.extension().string()))
      .string();
}

class ResultEnvironment final : public testing::Environment {
 public:
  void TearDown() override {
    const std::filesystem::path path = ResultPath();
    std::error_code error;
    if (!path.parent_path().empty()) {
      std::filesystem::create_directories(path.parent_path(), error);
    }
    std::ofstream output(path);
    if (!output.is_open()) {
      ADD_FAILURE() << "无法写入结果文件: " << path;
      return;
    }

    const bool tests_passed =
        !testing::UnitTest::GetInstance()->Failed();
    output << "{\n"
           << "  \"feature\": \"F1.2\",\n"
           << "  \"result\": \""
           << (tests_passed ? "PASS" : "FAIL") << "\",\n"
           << "  \"modes\": [\n";
    std::lock_guard lock(kResultsMutex);
    for (std::size_t index = 0; index < kResults.size(); ++index) {
      const ResultRecord& result = kResults[index];
      output << "    {\n"
             << "      \"mode\": \"" << ModeName(result.mode) << "\",\n"
             << "      \"expected_frames\": " << result.expected_frames
             << ",\n"
             << "      \"consumed_frames\": " << result.consumed_frames
             << ",\n"
             << "      \"published_frames\": "
             << result.published_frames << ",\n"
             << "      \"decoded_frames\": " << result.decoded_frames
             << ",\n"
             << "      \"gaps\": " << result.gaps << ",\n"
             << "      \"duplicates\": " << result.duplicates << ",\n"
             << "      \"overruns\": " << result.overruns << ",\n"
             << "      \"invalid_frames\": "
             << result.invalid_frames << ",\n"
             << "      \"send_failures\": "
             << result.send_failures << ",\n"
             << "      \"receive_failures\": "
             << result.receive_failures << ",\n"
             << "      \"network_bytes_sent\": "
             << result.network_bytes_sent << ",\n"
             << "      \"network_bytes_received\": "
             << result.network_bytes_received << ",\n"
             << "      \"last_feed_seq_num\": "
             << result.last_feed_seq_num << ",\n"
             << "      \"l2_matches\": "
             << (result.l2_matches ? "true" : "false") << ",\n"
             << "      \"l2_checked\": "
             << (result.l2_checked ? "true" : "false") << "\n"
             << "    }"
             << (index + 1 == kResults.size() ? "\n" : ",\n");
    }
    output << "  ]\n}\n";
  }
};

class FakeTradeIdAllocator final
    : public matchcore::TradeIdRangeAllocator {
 public:
  bool Acquire(std::size_t min_count,
               matchcore::TradeIdRange& output) override {
    if (min_count == 0) {
      return false;
    }
    output = {
        .first = next_id_,
        .last = next_id_ + min_count - 1,
    };
    next_id_ = output.last + 1;
    return true;
  }

 private:
  trading::TradeId next_id_{1'000'000};
};

class NullEventSink final : public matchcore::MatchEventSink {
 public:
  void PublishMatchEvent(const trading::MatchEvent&) override {}
};

class EgressOrderBookSink {
 public:
  explicit EgressOrderBookSink(matchcore::EgressQueue& queue)
      : queue_(queue) {}

  void OnMatchEvent(const trading::MatchEvent&) {}

  void OnL2Delta(const trading::L2LevelDelta& delta) {
    const matchcore::ShardOutput output{
        .seq_num = seq_num_++,
        .payload = delta,
    };
    while (!queue_.TryPush(output)) {
      std::this_thread::yield();
    }
  }

 private:
  matchcore::EgressQueue& queue_;
  trading::SeqNum seq_num_{1};
};

trading::OrderCommand NewOrder(
    trading::OrderId order_id, trading::AccountId account_id,
    trading::Side side, trading::Price price,
    std::uint64_t timestamp_ns) {
  return {
      .req_id = order_id,
      .cmd_type = trading::CmdType::kNewOrder,
      .side = side,
      .order_type = trading::OrderType::kLimit,
      .symbol_id = kSymbolId,
      .order_id = order_id,
      .account_id = account_id,
      .price = price,
      .qty = 1,
      .timestamp_ns = timestamp_ns,
  };
}

trading::OrderCommand CancelOrder(
    trading::OrderId request_id, trading::OrderId target_order_id,
    trading::AccountId account_id, trading::Side side,
    trading::Price price, std::uint64_t timestamp_ns) {
  return {
      .req_id = request_id,
      .cmd_type = trading::CmdType::kCancelOrder,
      .side = side,
      .order_type = trading::OrderType::kLimit,
      .symbol_id = kSymbolId,
      .order_id = target_order_id,
      .account_id = account_id,
      .price = price,
      .qty = 1,
      .timestamp_ns = timestamp_ns,
  };
}

bool WaitUntil(const std::function<bool()>& predicate,
               std::chrono::seconds timeout = std::chrono::seconds(30)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::yield();
  }
  return predicate();
}

bool SnapshotsMatch(const matchcore::OrderBook<64>& core,
                    const feedhub::L2Snapshot& actual,
                    std::size_t depth) {
  const std::vector<trading::L2LevelDelta> expected_bids =
      core.ExportL2Snapshot(trading::Side::kBuy, depth);
  const std::vector<trading::L2LevelDelta> expected_asks =
      core.ExportL2Snapshot(trading::Side::kSell, depth);
  if (actual.bid_count != expected_bids.size() ||
      actual.ask_count != expected_asks.size()) {
    return false;
  }
  for (std::size_t index = 0; index < expected_bids.size(); ++index) {
    if (actual.bids[index].price != expected_bids[index].price ||
        actual.bids[index].total_qty !=
            expected_bids[index].new_total_qty ||
        actual.bids[index].order_count !=
            expected_bids[index].new_order_count) {
      return false;
    }
  }
  for (std::size_t index = 0; index < expected_asks.size(); ++index) {
    if (actual.asks[index].price != expected_asks[index].price ||
        actual.asks[index].total_qty !=
            expected_asks[index].new_total_qty ||
        actual.asks[index].order_count !=
            expected_asks[index].new_order_count) {
      return false;
    }
  }
  return true;
}

class FeedBridgeIntegrationTest
    : public testing::TestWithParam<tradebridge::FeedBridgeMode> {};

TEST_P(FeedBridgeIntegrationTest,
       ReplaysFiftyThousandEgressFramesAndMatchesOrderBook) {
  const tradebridge::FeedBridgeMode mode = GetParam();
  const auto bus = std::make_unique<tradebridge::FeedBus>();
  tradebridge::FeedBridge bridge(*bus, {.mode = mode});
  ASSERT_TRUE(bridge.Start());

  feedhub::L2OrderBook feed_book{kSymbolId};
  feedhub::GapDetector gap_detector{1};
  std::atomic<std::uint64_t> consumed_frames{0};
  std::atomic<std::uint64_t> gaps{0};
  std::atomic<std::uint64_t> duplicates{0};
  std::atomic<std::uint64_t> overruns{0};
  std::atomic<bool> apply_failed{false};
  std::atomic<trading::SeqNum> last_feed_seq_num{0};

  auto cursor =
      std::make_unique<tradebridge::FeedBus::ConsumerCursor>(*bus);
  std::jthread consumer([&](std::stop_token stop_token) {
    while (true) {
      if (stop_token.stop_requested()) {
        break;
      }
      trading::MarketFeedFrame frame;
      const feedhub::BroadcastReadStatus status = cursor->TryRead(frame);
      if (status == feedhub::BroadcastReadStatus::kRead) {
        const feedhub::GapStatus gap =
            gap_detector.OnSequence(frame.feed_seq_num);
        if (gap == feedhub::GapStatus::kGapDetected) {
          gaps.fetch_add(1, std::memory_order_relaxed);
        } else if (gap == feedhub::GapStatus::kDuplicate) {
          duplicates.fetch_add(1, std::memory_order_relaxed);
        }
        last_feed_seq_num.store(frame.feed_seq_num,
                                std::memory_order_relaxed);
        if (frame.frame_type ==
            trading::MarketFeedFrameType::kL2LevelUpdate) {
          const trading::Qty total_qty =
              (frame.flags & trading::kMarketFeedFlagDelete) != 0
                  ? 0
                  : frame.qty;
          if (!feed_book.ApplyDelta(
                  {
                      .symbol_id = frame.symbol_id,
                      .side = frame.side,
                      .price = frame.price,
                      .new_total_qty = total_qty,
                      .new_order_count = total_qty == 0 ? 0U : 1U,
                  },
                  frame.feed_seq_num, frame.timestamp_ns)) {
            apply_failed.store(true, std::memory_order_relaxed);
          }
        }
        consumed_frames.fetch_add(1, std::memory_order_relaxed);
      } else if (status == feedhub::BroadcastReadStatus::kOverrun) {
        overruns.fetch_add(1, std::memory_order_relaxed);
      } else if (bridge.IsClosed()) {
        break;
      } else {
        std::this_thread::yield();
      }
    }
  });

  auto core = std::make_unique<matchcore::OrderBook<64>>(kSymbolId);
  matchcore::EgressQueue queue;
  std::array<matchcore::EgressQueue*, 1> queues{&queue};
  FakeTradeIdAllocator trade_ids;
  NullEventSink risk_sink;
  NullEventSink oms_sink;
  matchcore::EgressRouter router(
      queues, trade_ids, bridge, risk_sink, oms_sink, 1, 128);
  EgressOrderBookSink book_sink(queue);

  std::array<trading::OrderId, kActiveOrderCount> active_order_ids{};
  trading::OrderId next_order_id = 1;
  std::uint64_t timestamp_ns = 1;
  const auto process = [&](const trading::OrderCommand& command) {
    if (!core->Process(command, book_sink)) {
      return false;
    }
    return router.DrainAvailable(1) == 1;
  };

  for (std::size_t level = 0; level < kLevelCount; ++level) {
    const trading::OrderId buy_id = next_order_id++;
    ASSERT_TRUE(process(NewOrder(
        buy_id, 1, trading::Side::kBuy,
        kBestBidBase - static_cast<trading::Price>(level),
        timestamp_ns++)));
    active_order_ids[level] = buy_id;

    const trading::OrderId sell_id = next_order_id++;
    ASSERT_TRUE(process(NewOrder(
        sell_id, 2, trading::Side::kSell,
        kBestAskBase + static_cast<trading::Price>(level),
        timestamp_ns++)));
    active_order_ids[kLevelCount + level] = sell_id;
  }

  constexpr std::size_t kReplacementPairs =
      (kFeedFrameCount - kActiveOrderCount) / 4;
  for (std::size_t step = 0; step < kReplacementPairs; ++step) {
    const std::size_t level = step % kLevelCount;
    const trading::OrderId old_buy = active_order_ids[level];
    ASSERT_TRUE(process(CancelOrder(
        next_order_id, old_buy, 1, trading::Side::kBuy,
        kBestBidBase - static_cast<trading::Price>(level),
        timestamp_ns++)));
    ++next_order_id;
    active_order_ids[level] = next_order_id;
    ASSERT_TRUE(process(NewOrder(
        active_order_ids[level], 1, trading::Side::kBuy,
        kBestBidBase - static_cast<trading::Price>(level),
        timestamp_ns++)));

    const std::size_t sell_level = kLevelCount + level;
    const trading::OrderId old_sell = active_order_ids[sell_level];
    ASSERT_TRUE(process(CancelOrder(
        next_order_id, old_sell, 2, trading::Side::kSell,
        kBestAskBase + static_cast<trading::Price>(level),
        timestamp_ns++)));
    ++next_order_id;
    active_order_ids[sell_level] = next_order_id;
    ASSERT_TRUE(process(NewOrder(
        active_order_ids[sell_level], 2, trading::Side::kSell,
        kBestAskBase + static_cast<trading::Price>(level),
        timestamp_ns++)));
  }

  bridge.Close();
  consumer.join();

  ASSERT_TRUE(WaitUntil([&] {
    return consumed_frames.load(std::memory_order_relaxed) ==
           kFeedFrameCount;
  }));
  ASSERT_FALSE(apply_failed.load(std::memory_order_relaxed));
  const feedhub::L2Snapshot actual = feed_book.GetTopN(kLevelCount);
  const bool l2_matches = SnapshotsMatch(*core, actual, kLevelCount);
  EXPECT_TRUE(l2_matches);
  EXPECT_EQ(gaps.load(std::memory_order_relaxed), 0U);
  EXPECT_EQ(duplicates.load(std::memory_order_relaxed), 0U);
  EXPECT_EQ(overruns.load(std::memory_order_relaxed), 0U);

  const tradebridge::FeedBridgeStats stats = bridge.Stats();
  EXPECT_EQ(stats.published_frames, kFeedFrameCount);
  EXPECT_EQ(stats.invalid_frames, 0U);
  EXPECT_EQ(stats.send_failures, 0U);
  EXPECT_EQ(stats.receive_failures, 0U);
  if (mode == tradebridge::FeedBridgeMode::kInProcess) {
    EXPECT_EQ(stats.network_bytes_sent, 0U);
    EXPECT_EQ(stats.network_bytes_received, 0U);
  } else {
    EXPECT_EQ(stats.decoded_frames, kFeedFrameCount);
    EXPECT_EQ(stats.network_bytes_sent,
              kFeedFrameCount * sizeof(feedhub::RawTickWire));
    EXPECT_EQ(stats.network_bytes_received,
              kFeedFrameCount * sizeof(feedhub::RawTickWire));
  }

  {
    std::lock_guard lock(kResultsMutex);
    kResults.push_back({
        .mode = mode,
        .expected_frames = kFeedFrameCount,
        .consumed_frames =
            consumed_frames.load(std::memory_order_relaxed),
        .published_frames = stats.published_frames,
        .decoded_frames = stats.decoded_frames,
        .gaps = gaps.load(std::memory_order_relaxed),
        .duplicates = duplicates.load(std::memory_order_relaxed),
        .overruns = overruns.load(std::memory_order_relaxed),
        .invalid_frames = stats.invalid_frames,
        .send_failures = stats.send_failures,
        .receive_failures = stats.receive_failures,
        .network_bytes_sent = stats.network_bytes_sent,
        .network_bytes_received = stats.network_bytes_received,
        .last_feed_seq_num =
            last_feed_seq_num.load(std::memory_order_relaxed),
        .l2_checked = true,
        .l2_matches = l2_matches,
    });
  }
}

INSTANTIATE_TEST_SUITE_P(
    Transports, FeedBridgeIntegrationTest,
    testing::Values(tradebridge::FeedBridgeMode::kInProcess,
                    tradebridge::FeedBridgeMode::kLoopbackTcp),
    [](const testing::TestParamInfo<tradebridge::FeedBridgeMode>& info) {
      return ModeName(info.param);
    });

TEST(FeedBridgeTest, ReplaysUdpFramesWithoutSequenceLoss) {
  const auto bus = std::make_unique<tradebridge::FeedBus>();
  tradebridge::FeedBridge bridge(
      *bus, {.mode = tradebridge::FeedBridgeMode::kLoopbackUdp});
  ASSERT_TRUE(bridge.Start());

  const std::array<trading::MarketFeedFrame, 4> expected{
      trading::MarketFeedFrame{
          .feed_seq_num = 1,
          .timestamp_ns = 11,
          .price = 10'001,
          .qty = 3,
          .symbol_id = kSymbolId,
          .frame_type =
              trading::MarketFeedFrameType::kL2LevelUpdate,
          .side = trading::Side::kBuy,
      },
      trading::MarketFeedFrame{
          .feed_seq_num = 2,
          .timestamp_ns = 12,
          .price = 20'001,
          .qty = 4,
          .symbol_id = kSymbolId,
          .frame_type =
              trading::MarketFeedFrameType::kL2LevelUpdate,
          .side = trading::Side::kSell,
      },
      trading::MarketFeedFrame{
          .feed_seq_num = 3,
          .timestamp_ns = 13,
          .price = 20'001,
          .qty = 0,
          .symbol_id = kSymbolId,
          .frame_type =
              trading::MarketFeedFrameType::kL2LevelUpdate,
          .side = trading::Side::kSell,
          .flags = trading::kMarketFeedFlagDelete,
      },
      trading::MarketFeedFrame{
          .feed_seq_num = 4,
          .timestamp_ns = 14,
          .price = 20'000,
          .qty = 2,
          .symbol_id = kSymbolId,
          .frame_type = trading::MarketFeedFrameType::kTrade,
          .side = trading::Side::kBuy,
      },
  };
  for (const trading::MarketFeedFrame& frame : expected) {
    bridge.PublishMarketFeed(frame);
  }
  bridge.Close();

  tradebridge::FeedBus::ConsumerCursor cursor{*bus};
  std::vector<trading::MarketFeedFrame> actual;
  while (true) {
    trading::MarketFeedFrame frame;
    const feedhub::BroadcastReadStatus status = cursor.TryRead(frame);
    if (status == feedhub::BroadcastReadStatus::kRead) {
      actual.push_back(frame);
      continue;
    }
    ASSERT_EQ(status, feedhub::BroadcastReadStatus::kEmpty);
    break;
  }

  ASSERT_EQ(actual.size(), expected.size());
  for (std::size_t index = 0; index < expected.size(); ++index) {
    EXPECT_EQ(actual[index].feed_seq_num, expected[index].feed_seq_num);
    EXPECT_EQ(actual[index].timestamp_ns, expected[index].timestamp_ns);
    EXPECT_EQ(actual[index].price, expected[index].price);
    EXPECT_EQ(actual[index].qty, expected[index].qty);
    EXPECT_EQ(actual[index].symbol_id, expected[index].symbol_id);
    EXPECT_EQ(actual[index].frame_type, expected[index].frame_type);
    EXPECT_EQ(actual[index].side, expected[index].side);
    EXPECT_EQ(actual[index].flags, expected[index].flags);
  }

  const tradebridge::FeedBridgeStats stats = bridge.Stats();
  EXPECT_EQ(stats.published_frames, expected.size());
  EXPECT_EQ(stats.decoded_frames, expected.size());
  EXPECT_EQ(stats.invalid_frames, 0U);
  EXPECT_EQ(stats.send_failures, 0U);
  EXPECT_EQ(stats.receive_failures, 0U);

  std::lock_guard lock(kResultsMutex);
  kResults.push_back({
      .mode = tradebridge::FeedBridgeMode::kLoopbackUdp,
      .expected_frames = expected.size(),
      .consumed_frames = actual.size(),
      .published_frames = stats.published_frames,
      .decoded_frames = stats.decoded_frames,
      .gaps = 0,
      .duplicates = 0,
      .overruns = 0,
      .invalid_frames = stats.invalid_frames,
      .send_failures = stats.send_failures,
      .receive_failures = stats.receive_failures,
      .network_bytes_sent = stats.network_bytes_sent,
      .network_bytes_received = stats.network_bytes_received,
      .last_feed_seq_num = expected.back().feed_seq_num,
      .l2_checked = false,
      .l2_matches = false,
  });
}

}  // namespace

int main(int argc, char** argv) {
  testing::InitGoogleTest(&argc, argv);
  testing::AddGlobalTestEnvironment(new ResultEnvironment);
  return RUN_ALL_TESTS();
}
