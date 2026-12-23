#pragma once

#include <atomic>
#include <cstddef>
#include <optional>
#include <span>
#include <stop_token>
#include <vector>

#include "matchcore/common/spsc_queue.h"
#include "matchcore/engine/matching_shard.h"

namespace matchcore {

inline constexpr std::size_t kEgressQueueCapacity = 8192;
using EgressQueue = SpscRingBuffer<ShardOutput, kEgressQueueCapacity>;

// 一次向 RaftPD 申请到的闭区间成交号段。
struct TradeIdRange {
  trading::TradeId first{0};
  trading::TradeId last{0};
};

// 生产侧用 RaftPD::IdAllocator 适配；返回 false 表示号段暂时不可用。
class TradeIdRangeAllocator {
 public:
  virtual ~TradeIdRangeAllocator() = default;
  virtual bool Acquire(std::size_t min_count, TradeIdRange& output) = 0;
};

class MarketFeedSink {
 public:
  virtual ~MarketFeedSink() = default;
  virtual void PublishMarketFeed(const trading::MarketFeedFrame& frame) = 0;
};

// RiskGate 与 OmsLedger 都实现该接口，由 EgressRouter 分发完整订单事件。
class MatchEventSink {
 public:
  virtual ~MatchEventSink() = default;
  virtual void PublishMatchEvent(const trading::MatchEvent& event) = 0;
};

// 单线程汇总 N 个 shard 输出，并建立全局连续行情序号和成交序号。
class EgressRouter {
 public:
  EgressRouter(std::span<EgressQueue*> shard_queues,
               TradeIdRangeAllocator& trade_id_allocator,
               MarketFeedSink& feed_sink, MatchEventSink& risk_sink,
               MatchEventSink& oms_sink,
               trading::SeqNum first_feed_seq_num = 1,
               std::size_t trade_id_block_size = 1024);

  EgressRouter(const EgressRouter&) = delete;
  EgressRouter& operator=(const EgressRouter&) = delete;
  EgressRouter(EgressRouter&&) = delete;
  EgressRouter& operator=(EgressRouter&&) = delete;

  // 最多消费一个 shard 输出；号段暂时不可用时返回 0 并保留待处理项。
  std::size_t PollOne();

  // 单线程轮询各 shard，返回实际消费的 ShardOutput 数量。
  std::size_t DrainAvailable(std::size_t max_outputs = 256);

  // 持续汇总；收到停止请求后会清空当前 shard 输出再返回。
  void Run(std::stop_token stop_token, std::size_t max_outputs_per_batch = 256);

  [[nodiscard]] std::size_t shard_count() const noexcept {
    return shard_queues_.size();
  }

  [[nodiscard]] trading::SeqNum last_feed_seq_num() const noexcept {
    return last_feed_seq_num_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] trading::TradeId last_trade_id() const noexcept {
    return last_trade_id_.load(std::memory_order_relaxed);
  }

 private:
  bool ProcessOutput(const ShardOutput& output);
  bool EnsureTradeIdRange();
  void PublishMarketFrame(trading::MarketFeedFrame frame);
  void PublishL2Frame(const trading::L2LevelDelta& delta);
  void PublishTradeFrame(const trading::TradeEvent& trade);

  std::vector<EgressQueue*> shard_queues_;
  TradeIdRangeAllocator& trade_id_allocator_;
  MarketFeedSink& feed_sink_;
  MatchEventSink& risk_sink_;
  MatchEventSink& oms_sink_;
  std::size_t trade_id_block_size_;
  std::size_t next_queue_index_{0};
  std::optional<ShardOutput> pending_output_;
  trading::TradeId next_trade_id_{0};
  trading::TradeId trade_id_range_end_{0};
  trading::SeqNum next_feed_seq_num_;
  std::atomic<trading::SeqNum> last_feed_seq_num_{0};
  std::atomic<trading::TradeId> last_trade_id_{0};
};

}  // namespace matchcore
