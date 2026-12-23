#include "matchcore/engine/egress_router.h"

#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <thread>
#include <utility>
#include <variant>

namespace matchcore {

namespace {

[[nodiscard]] std::uint64_t CurrentTimestampNs() noexcept {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

[[nodiscard]] bool IsValidRange(const TradeIdRange& range,
                                std::size_t min_count) noexcept {
  if (range.first == 0 || range.last < range.first || min_count == 0) {
    return false;
  }
  const auto count = range.last - range.first + 1;
  return count >= min_count;
}

}  // namespace

EgressRouter::EgressRouter(
    std::span<EgressQueue*> shard_queues,
    TradeIdRangeAllocator& trade_id_allocator, MarketFeedSink& feed_sink,
    MatchEventSink& risk_sink, MatchEventSink& oms_sink,
    trading::SeqNum first_feed_seq_num, std::size_t trade_id_block_size)
    : shard_queues_(shard_queues.begin(), shard_queues.end()),
      trade_id_allocator_(trade_id_allocator),
      feed_sink_(feed_sink),
      risk_sink_(risk_sink),
      oms_sink_(oms_sink),
      trade_id_block_size_(trade_id_block_size),
      next_feed_seq_num_(first_feed_seq_num) {
  if (shard_queues_.empty()) {
    throw std::invalid_argument("EgressRouter 至少需要一个 shard 队列");
  }
  if (first_feed_seq_num == 0) {
    throw std::invalid_argument("首个 feed_seq_num 不能为 0");
  }
  if (trade_id_block_size_ == 0) {
    throw std::invalid_argument("成交号段预分配数量不能为 0");
  }
  for (EgressQueue* queue : shard_queues_) {
    if (queue == nullptr) {
      throw std::invalid_argument("shard 输出队列不能为空指针");
    }
  }

  // 启动时预取首批成交号，避免首笔成交再触发号段申请。
  if (!EnsureTradeIdRange()) {
    throw std::runtime_error("启动时无法申请成交号段");
  }
}

std::size_t EgressRouter::PollOne() {
  if (pending_output_.has_value()) {
    if (!ProcessOutput(*pending_output_)) {
      return 0;
    }
    pending_output_.reset();
    return 1;
  }

  // 从上次处理位置之后开始扫描，避免忙 shard 长期饿死其他 shard。
  for (std::size_t offset = 0; offset < shard_queues_.size(); ++offset) {
    const std::size_t queue_index =
        (next_queue_index_ + offset) % shard_queues_.size();
    ShardOutput output;
    if (!shard_queues_[queue_index]->TryPop(output)) {
      continue;
    }

    next_queue_index_ = (queue_index + 1) % shard_queues_.size();
    if (!ProcessOutput(output)) {
      pending_output_ = std::move(output);
      return 0;
    }
    return 1;
  }
  return 0;
}

std::size_t EgressRouter::DrainAvailable(std::size_t max_outputs) {
  std::size_t processed = 0;
  while (processed < max_outputs && PollOne() != 0) {
    ++processed;
  }
  return processed;
}

void EgressRouter::Run(std::stop_token stop_token,
                       std::size_t max_outputs_per_batch) {
  while (!stop_token.stop_requested()) {
    if (DrainAvailable(max_outputs_per_batch) == 0) {
      std::this_thread::yield();
    }
  }

  // 停止前排空已进入 Egress 队列的 shard 输出。
  while (PollOne() != 0) {
  }
}

bool EgressRouter::ProcessOutput(const ShardOutput& output) {
  if (const auto* delta =
          std::get_if<trading::L2LevelDelta>(&output.payload)) {
    PublishL2Frame(*delta);
    return true;
  }

  const auto* match_event =
      std::get_if<trading::MatchEvent>(&output.payload);
  if (match_event == nullptr) {
    return true;
  }

  trading::MatchEvent forwarded = *match_event;
  const auto* trade = std::get_if<trading::TradeEvent>(&forwarded);
  if (trade != nullptr) {
    if (!EnsureTradeIdRange()) {
      return false;
    }
    auto& assigned_trade =
        std::get<trading::TradeEvent>(forwarded);
    assigned_trade.trade_id = next_trade_id_++;
    last_trade_id_.store(assigned_trade.trade_id,
                         std::memory_order_relaxed);
  }

  risk_sink_.PublishMatchEvent(forwarded);
  oms_sink_.PublishMatchEvent(forwarded);
  if (trade != nullptr) {
    PublishTradeFrame(std::get<trading::TradeEvent>(forwarded));
  }
  return true;
}

bool EgressRouter::EnsureTradeIdRange() {
  if (next_trade_id_ != 0 && next_trade_id_ <= trade_id_range_end_) {
    return true;
  }

  TradeIdRange range;
  if (!trade_id_allocator_.Acquire(trade_id_block_size_, range) ||
      !IsValidRange(range, trade_id_block_size_)) {
    return false;
  }
  next_trade_id_ = range.first;
  trade_id_range_end_ = range.last;
  return true;
}

void EgressRouter::PublishMarketFrame(trading::MarketFeedFrame frame) {
  frame.feed_seq_num = next_feed_seq_num_++;
  last_feed_seq_num_.store(frame.feed_seq_num,
                           std::memory_order_relaxed);
  feed_sink_.PublishMarketFeed(frame);
}

void EgressRouter::PublishL2Frame(const trading::L2LevelDelta& delta) {
  const bool deleted = delta.new_total_qty == 0;
  PublishMarketFrame({
      .timestamp_ns = CurrentTimestampNs(),
      .price = delta.price,
      .qty = delta.new_total_qty,
      .snapshot_id = 0,
      .symbol_id = delta.symbol_id,
      .frame_type = trading::MarketFeedFrameType::kL2LevelUpdate,
      .side = delta.side,
      .flags = deleted
                   ? trading::kMarketFeedFlagDelete
                   : static_cast<std::uint8_t>(0),
  });
}

void EgressRouter::PublishTradeFrame(const trading::TradeEvent& trade) {
  PublishMarketFrame({
      .timestamp_ns = trade.timestamp_ns,
      .price = trade.exec_price,
      .qty = trade.exec_qty,
      .snapshot_id = 0,
      .symbol_id = trade.symbol_id,
      .frame_type = trading::MarketFeedFrameType::kTrade,
      .side = trade.aggressor_side,
  });
}

}  // namespace matchcore
