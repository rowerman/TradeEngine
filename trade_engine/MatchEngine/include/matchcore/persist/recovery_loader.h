#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <span>
#include <stop_token>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "matchcore/book/order_book.h"
#include "matchcore/common/mpsc_queue.h"
#include "matchcore/persist/kv_snapshot_store.h"

namespace matchcore {

// 撮合 shard 向持久化线程投递的一条快照请求。
struct SnapshotRequest {
  trading::SymbolId symbol_id{0};
  std::uint64_t snap_id{0};
  trading::SeqNum last_seq_num{0};
  trading::SeqNum last_feed_seq_num{0};
  std::span<const OrderSnapshot> orders;
};

// 撮合线程已不再需要的快照订单；持久化端口可直接接管容器。
struct OwnedSnapshotRequest {
  trading::SymbolId symbol_id{0};
  std::uint64_t snap_id{0};
  trading::SeqNum last_seq_num{0};
  trading::SeqNum last_feed_seq_num{0};
  std::vector<std::vector<OrderSnapshot>> order_chunks;
};

// 撮合热路径使用的持久化端口；实现负责反压，不得丢弃 WAL 或快照。
class SnapshotPersistenceSink {
 public:
  virtual ~SnapshotPersistenceSink() = default;

  [[nodiscard]] virtual bool PublishJournal(
      trading::SymbolId symbol_id, trading::SeqNum seq_num,
      const trading::OrderCommand& command) = 0;
  [[nodiscard]] virtual bool PublishSnapshot(
      const SnapshotRequest& request) = 0;

  // 默认兼容仍按只读视图接收快照的旧实现。
  [[nodiscard]] virtual bool PublishSnapshotOwned(
      OwnedSnapshotRequest request) {
    std::size_t order_count = 0;
    for (const auto& chunk : request.order_chunks) {
      order_count += chunk.size();
    }
    std::vector<OrderSnapshot> orders;
    orders.reserve(order_count);
    for (auto& chunk : request.order_chunks) {
      orders.insert(orders.end(), std::make_move_iterator(chunk.begin()),
                    std::make_move_iterator(chunk.end()));
    }
    return PublishSnapshot({
        .symbol_id = request.symbol_id,
        .snap_id = request.snap_id,
        .last_seq_num = request.last_seq_num,
        .last_feed_seq_num = request.last_feed_seq_num,
        .orders = orders,
    });
  }
};

// 单线程消费多个 shard 的 WAL 和快照请求，按投递顺序写入后端。
class AsyncSnapshotWriter final : public SnapshotPersistenceSink {
 public:
  static constexpr std::size_t kQueueCapacity = 4096;

  explicit AsyncSnapshotWriter(SnapshotBackend& backend)
      : backend_(backend) {}

  AsyncSnapshotWriter(const AsyncSnapshotWriter&) = delete;
  AsyncSnapshotWriter& operator=(const AsyncSnapshotWriter&) = delete;
  AsyncSnapshotWriter(AsyncSnapshotWriter&&) = delete;
  AsyncSnapshotWriter& operator=(AsyncSnapshotWriter&&) = delete;

  [[nodiscard]] bool PublishJournal(
      trading::SymbolId symbol_id, trading::SeqNum seq_num,
      const trading::OrderCommand& command) override;
  [[nodiscard]] bool PublishSnapshot(
      const SnapshotRequest& request) override;
  [[nodiscard]] bool PublishSnapshotOwned(
      OwnedSnapshotRequest request) override;

  // 最多处理 max_work 项；可在后台线程中持续调用。
  std::size_t ProcessAvailable(std::size_t max_work = 256);

  // 收到停止请求后清空已入队工作再返回。
  void Run(std::stop_token stop_token,
           std::size_t max_work_per_batch = 256);

  [[nodiscard]] bool failed() const noexcept {
    return failed_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] std::size_t journal_count() const noexcept {
    return journal_count_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] std::size_t snapshot_count() const noexcept {
    return snapshot_count_.load(std::memory_order_relaxed);
  }

 private:
  struct SnapshotBatch {
    trading::SymbolId symbol_id{0};
    std::uint64_t snap_id{0};
    trading::SeqNum last_seq_num{0};
    trading::SeqNum last_feed_seq_num{0};
    std::vector<std::vector<OrderSnapshot>> order_chunks;
  };

  enum class WorkType {
    kJournal,
    kSnapshot,
  };

  struct Work {
    WorkType type{WorkType::kJournal};
    trading::SymbolId symbol_id{0};
    trading::SeqNum seq_num{0};
    trading::OrderCommand command{};
    std::shared_ptr<const SnapshotBatch> snapshot;
  };

  static_assert(std::is_nothrow_copy_constructible_v<Work>);
  static_assert(std::is_nothrow_move_constructible_v<Work>);

  [[nodiscard]] bool Enqueue(Work work);
  bool ProcessOne();
  bool ProcessJournal(const Work& work);
  bool ProcessSnapshot(const SnapshotBatch& snapshot);

  SnapshotBackend& backend_;
  MpscQueue<Work, kQueueCapacity> queue_;
  std::atomic<bool> failed_{false};
  std::atomic<std::size_t> journal_count_{0};
  std::atomic<std::size_t> snapshot_count_{0};
};

inline bool AsyncSnapshotWriter::PublishJournal(
    trading::SymbolId symbol_id, trading::SeqNum seq_num,
    const trading::OrderCommand& command) {
  if (symbol_id != command.symbol_id || seq_num == 0) {
    return false;
  }
  return Enqueue({
      .type = WorkType::kJournal,
      .symbol_id = symbol_id,
      .seq_num = seq_num,
      .command = command,
      .snapshot = nullptr,
  });
}

inline bool AsyncSnapshotWriter::PublishSnapshot(
    const SnapshotRequest& request) {
  if (request.snap_id == 0) {
    return false;
  }

  auto snapshot = std::make_shared<SnapshotBatch>();
  snapshot->symbol_id = request.symbol_id;
  snapshot->snap_id = request.snap_id;
  snapshot->last_seq_num = request.last_seq_num;
  snapshot->last_feed_seq_num = request.last_feed_seq_num;
  snapshot->order_chunks.emplace_back(request.orders.begin(),
                                      request.orders.end());
  return Enqueue({
      .type = WorkType::kSnapshot,
      .symbol_id = request.symbol_id,
      .seq_num = request.last_seq_num,
      .command = {},
      .snapshot = std::move(snapshot),
  });
}

inline bool AsyncSnapshotWriter::PublishSnapshotOwned(
    OwnedSnapshotRequest request) {
  if (request.snap_id == 0) {
    return false;
  }

  auto snapshot = std::make_shared<SnapshotBatch>();
  snapshot->symbol_id = request.symbol_id;
  snapshot->snap_id = request.snap_id;
  snapshot->last_seq_num = request.last_seq_num;
  snapshot->last_feed_seq_num = request.last_feed_seq_num;
  snapshot->order_chunks = std::move(request.order_chunks);
  return Enqueue({
      .type = WorkType::kSnapshot,
      .symbol_id = request.symbol_id,
      .seq_num = request.last_seq_num,
      .command = {},
      .snapshot = std::move(snapshot),
  });
}

inline bool AsyncSnapshotWriter::Enqueue(Work work) {
  while (!failed_.load(std::memory_order_relaxed)) {
    if (queue_.Push(work)) {
      return true;
    }
    std::this_thread::yield();
  }
  return false;
}

inline std::size_t AsyncSnapshotWriter::ProcessAvailable(
    std::size_t max_work) {
  std::size_t processed = 0;
  while (processed < max_work && ProcessOne()) {
    ++processed;
  }
  return processed;
}

inline void AsyncSnapshotWriter::Run(
    std::stop_token stop_token, std::size_t max_work_per_batch) {
  while (!stop_token.stop_requested()) {
    if (ProcessAvailable(max_work_per_batch) == 0) {
      std::this_thread::yield();
    }
  }
  while (ProcessOne()) {
  }
}

inline bool AsyncSnapshotWriter::ProcessOne() {
  std::vector<Work> batch;
  if (queue_.PopBatch(batch, 1) == 0) {
    return false;
  }
  if (failed_.load(std::memory_order_relaxed)) {
    return true;
  }

  const Work& work = batch.front();
  const bool success =
      work.type == WorkType::kJournal ? ProcessJournal(work)
                                      : ProcessSnapshot(*work.snapshot);
  if (!success) {
    failed_.store(true, std::memory_order_relaxed);
  }
  return true;
}

inline bool AsyncSnapshotWriter::ProcessJournal(const Work& work) {
  const std::span<const trading::OrderCommand> command(&work.command, 1);
  if (!backend_.AppendJournal(work.symbol_id, work.seq_num,
                              std::as_bytes(command))) {
    return false;
  }
  journal_count_.fetch_add(1, std::memory_order_relaxed);
  return true;
}

inline bool AsyncSnapshotWriter::ProcessSnapshot(
    const SnapshotBatch& snapshot) {
  if (snapshot.order_chunks.size() == 1) {
    if (!backend_.SaveSnapshot(
            snapshot.symbol_id, snapshot.snap_id, snapshot.last_seq_num,
            snapshot.last_feed_seq_num, snapshot.order_chunks.front())) {
      return false;
    }
    if (!backend_.CleanupOldSnapshot(snapshot.symbol_id,
                                     snapshot.snap_id - 1)) {
      return false;
    }
    snapshot_count_.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  std::size_t order_count = 0;
  for (const auto& chunk : snapshot.order_chunks) {
    order_count += chunk.size();
  }
  std::vector<OrderSnapshot> orders;
  orders.reserve(order_count);
  for (const auto& chunk : snapshot.order_chunks) {
    orders.insert(orders.end(), chunk.begin(), chunk.end());
  }
  if (!backend_.SaveSnapshot(
          snapshot.symbol_id, snapshot.snap_id, snapshot.last_seq_num,
          snapshot.last_feed_seq_num, orders)) {
    return false;
  }
  if (!backend_.CleanupOldSnapshot(snapshot.symbol_id,
                                   snapshot.snap_id - 1)) {
    return false;
  }
  snapshot_count_.fetch_add(1, std::memory_order_relaxed);
  return true;
}

template <std::size_t OrderCapacity>
struct RecoveryResult {
  using Book = OrderBook<OrderCapacity>;

  SnapshotMetadata metadata;
  trading::SeqNum last_seq_num{0};
  trading::SeqNum next_feed_seq_num{0};
  std::unique_ptr<Book> book;
  std::vector<trading::MarketFeedFrame> initial_frames;
};

// 从最新世代快照恢复订单簿，并重放该快照位点之后的 WAL。
template <std::size_t OrderCapacity>
class RecoveryLoader {
 public:
  using Book = OrderBook<OrderCapacity>;
  using Result = RecoveryResult<OrderCapacity>;

  explicit RecoveryLoader(SnapshotBackend& backend)
      : backend_(backend) {}

  [[nodiscard]] bool Load(trading::SymbolId symbol_id,
                          Result* result) const;

 private:
  SnapshotBackend& backend_;
};

template <std::size_t OrderCapacity>
bool RecoveryLoader<OrderCapacity>::Load(trading::SymbolId symbol_id,
                                         Result* result) const {
  if (result == nullptr) {
    return false;
  }

  SnapshotMetadata metadata;
  std::vector<OrderSnapshot> orders;
  std::vector<JournalEntry> journal;
  if (!backend_.LoadLatest(symbol_id, &metadata, &orders, &journal)) {
    return false;
  }

  std::sort(orders.begin(), orders.end(),
            [](const OrderSnapshot& lhs, const OrderSnapshot& rhs) {
              return lhs.seq_num < rhs.seq_num;
            });
  if (std::adjacent_find(
          orders.begin(), orders.end(),
          [](const OrderSnapshot& lhs, const OrderSnapshot& rhs) {
            return lhs.seq_num == rhs.seq_num;
          }) != orders.end()) {
    return false;
  }

  auto book = std::make_unique<Book>(symbol_id);
  struct DiscardSink {
    void OnMatchEvent(const trading::MatchEvent&) const noexcept {}
    void OnL2Delta(const trading::L2LevelDelta&) const noexcept {}
  } sink;

  for (const OrderSnapshot& order : orders) {
    if (order.seq_num == 0 ||
        order.seq_num > metadata.last_seq_num) {
      return false;
    }
    const trading::OrderCommand command{
        .req_id = order.order_id,
        .cmd_type = trading::CmdType::kNewOrder,
        .side = order.side,
        .order_type = trading::OrderType::kLimit,
        .symbol_id = symbol_id,
        .order_id = order.order_id,
        .account_id = order.account_id,
        .price = order.price,
        .qty = order.leaves_qty,
        .timestamp_ns = 0,
    };
    if (!book->Process(command, order.seq_num, sink)) {
      return false;
    }
  }

  std::sort(journal.begin(), journal.end(),
            [](const JournalEntry& lhs, const JournalEntry& rhs) {
              return lhs.seq_num < rhs.seq_num;
            });
  trading::SeqNum last_journal_seq = metadata.last_seq_num;
  for (const JournalEntry& entry : journal) {
    if (entry.seq_num == 0 || entry.seq_num <= last_journal_seq ||
        entry.command.size() != sizeof(trading::OrderCommand)) {
      return false;
    }
    trading::OrderCommand command;
    std::memcpy(&command, entry.command.data(), sizeof(command));
    if (command.symbol_id != symbol_id ||
        !book->Process(command, entry.seq_num, sink)) {
      return false;
    }
    last_journal_seq = entry.seq_num;
  }

  const std::optional<trading::Price> best_bid = book->BestBid();
  const std::optional<trading::Price> best_ask = book->BestAsk();
  if (best_bid.has_value() && best_ask.has_value() &&
      *best_bid >= *best_ask) {
    return false;
  }
  if (metadata.last_feed_seq_num ==
      std::numeric_limits<trading::SeqNum>::max()) {
    return false;
  }

  const std::vector<trading::L2LevelDelta> bid_levels =
      book->ExportL2Snapshot(trading::Side::kBuy);
  const std::vector<trading::L2LevelDelta> ask_levels =
      book->ExportL2Snapshot(trading::Side::kSell);
  const std::size_t frame_count =
      2 + bid_levels.size() + ask_levels.size();
  if (metadata.last_feed_seq_num >
      std::numeric_limits<trading::SeqNum>::max() - frame_count) {
    return false;
  }

  const std::uint64_t snapshot_id = metadata.latest_snap_id;
  trading::SeqNum feed_seq_num = metadata.last_feed_seq_num + 1;
  std::vector<trading::MarketFeedFrame> frames;
  frames.push_back({
      .feed_seq_num = feed_seq_num++,
      .timestamp_ns = 0,
      .price = 0,
      .qty = 0,
      .snapshot_id = snapshot_id,
      .symbol_id = symbol_id,
      .frame_type = trading::MarketFeedFrameType::kSnapshotBegin,
      .side = trading::Side::kBuy,
      .flags = trading::kMarketFeedFlagSnapshot,
      .reserved = 0,
  });
  const auto append_levels =
      [&](trading::Side side,
          const std::vector<trading::L2LevelDelta>& levels) {
    for (const trading::L2LevelDelta& level : levels) {
      frames.push_back({
          .feed_seq_num = feed_seq_num++,
          .timestamp_ns = 0,
          .price = level.price,
          .qty = level.new_total_qty,
          .snapshot_id = snapshot_id,
          .symbol_id = symbol_id,
          .frame_type =
              trading::MarketFeedFrameType::kL2LevelUpdate,
          .side = side,
          .flags = trading::kMarketFeedFlagSnapshot,
          .reserved = 0,
      });
    }
  };
  append_levels(trading::Side::kBuy, bid_levels);
  append_levels(trading::Side::kSell, ask_levels);
  frames.push_back({
      .feed_seq_num = feed_seq_num++,
      .timestamp_ns = 0,
      .price = 0,
      .qty = 0,
      .snapshot_id = snapshot_id,
      .symbol_id = symbol_id,
      .frame_type = trading::MarketFeedFrameType::kSnapshotEnd,
      .side = trading::Side::kSell,
      .flags = trading::kMarketFeedFlagSnapshot,
      .reserved = 0,
  });

  SnapshotMetadata recovered_metadata = metadata;
  recovered_metadata.last_seq_num = last_journal_seq;
  recovered_metadata.best_bid = best_bid;
  recovered_metadata.best_ask = best_ask;
  *result = {
      .metadata = recovered_metadata,
      .last_seq_num = last_journal_seq,
      .next_feed_seq_num = feed_seq_num,
      .book = std::move(book),
      .initial_frames = std::move(frames),
  };
  return true;
}

}  // namespace matchcore
