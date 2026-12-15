#pragma once

#include <array>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>

#include "matchcore/book/order_book.h"
#include "matchcore/common/spsc_queue.h"
#include "matchcore/engine/sequencer.h"
#include "matchcore/persist/recovery_loader.h"

namespace matchcore {

// shard 的统一保序输出，同一命令产生的订单事件和 L2 增量保持发生顺序。
struct alignas(8) ShardOutput {
  trading::SeqNum seq_num{0};
  std::variant<trading::MatchEvent, trading::L2LevelDelta> payload;
};

static_assert(std::is_trivially_copyable_v<ShardOutput>);
static_assert(std::is_nothrow_move_assignable_v<ShardOutput>);

// 单线程撮合分片：独占输入通道和一组标的订单簿。
template <std::size_t OrderCapacity, std::size_t InputCapacity = 4096,
          std::size_t OutputCapacity = 8192>
  requires(OrderCapacity > 0)
class MatchingShard {
 public:
  using InputQueue = SequencerChannel<InputCapacity>;
  using OutputQueue = SpscRingBuffer<ShardOutput, OutputCapacity>;
  using Book = OrderBook<OrderCapacity>;
  using FeedSequenceProvider = std::function<trading::SeqNum()>;
  using size_type = std::size_t;

  explicit MatchingShard(
      InputQueue& input,
      trading::SpinWaitPolicy wait_policy =
          trading::SpinWaitPolicy::kTiered)
      : input_(input), sink_(output_, wait_policy), wait_(wait_policy) {}

  MatchingShard(const MatchingShard&) = delete;
  MatchingShard& operator=(const MatchingShard&) = delete;
  MatchingShard(MatchingShard&&) = delete;
  MatchingShard& operator=(MatchingShard&&) = delete;

  // 预热标的不发生订单簿内存分配；未注册标的首次出现时按需创建。
  void RegisterSymbol(trading::SymbolId symbol_id) {
    if (!books_.contains(symbol_id)) {
      books_.emplace(symbol_id, std::make_unique<Book>(symbol_id));
    }
  }

  void RegisterSymbols(std::span<const trading::SymbolId> symbol_ids) {
    for (const trading::SymbolId symbol_id : symbol_ids) {
      RegisterSymbol(symbol_id);
    }
  }

  // 启动前安装恢复后的订单簿和已有快照世代。
  void RestoreBook(trading::SymbolId symbol_id,
                   std::unique_ptr<Book> book,
                   std::uint64_t latest_snap_id,
                   trading::SeqNum last_seq_num = 0) {
    if (book == nullptr || book->symbol_id() != symbol_id) {
      throw std::invalid_argument("恢复订单簿与标的号不匹配");
    }
    books_.insert_or_assign(symbol_id, std::move(book));
    snapshot_generations_.insert_or_assign(symbol_id, latest_snap_id);
    trading::SeqNum current =
        last_seq_num_.load(std::memory_order_relaxed);
    while (current < last_seq_num &&
           !last_seq_num_.compare_exchange_weak(
               current, last_seq_num, std::memory_order_relaxed)) {
    }
  }

  // 启动前启用异步 WAL 和周期快照；回调只在快照边界执行。
  void EnablePersistence(SnapshotPersistenceSink& sink,
                         size_type snapshot_interval,
                         FeedSequenceProvider feed_sequence_provider = {}) {
    if (snapshot_interval == 0) {
      throw std::invalid_argument("快照间隔不能为 0");
    }
    persistence_sink_ = &sink;
    snapshot_interval_ = snapshot_interval;
    feed_sequence_provider_ = std::move(feed_sequence_provider);
    commands_since_snapshot_ = 0;
  }

  // 处理一条已定序命令；无输入时返回 false。
  bool ProcessOne() {
    SequencedCommand sequenced;
    if (!input_.TryPop(sequenced)) {
      return false;
    }

    if (persistence_sink_ != nullptr &&
        !persistence_sink_->PublishJournal(
            sequenced.command.symbol_id, sequenced.seq_num,
            sequenced.command)) {
      throw std::runtime_error("WAL 持久化队列不可用");
    }

    sink_.SetSequence(sequenced.seq_num);
    BookFor(sequenced.command.symbol_id)
        .Process(sequenced.command, sequenced.seq_num, sink_);
    last_seq_num_.store(sequenced.seq_num, std::memory_order_relaxed);
    processed_count_.fetch_add(1, std::memory_order_relaxed);
    ++commands_since_snapshot_;
    if (persistence_sink_ != nullptr &&
        commands_since_snapshot_ >= snapshot_interval_) {
      CaptureSnapshots(sequenced.seq_num);
      commands_since_snapshot_ = 0;
    }
    return true;
  }

  size_type ProcessAvailable(size_type max_commands) {
    size_type processed = 0;
    while (processed < max_commands && ProcessOne()) {
      ++processed;
    }
    return processed;
  }

  // 持续运行直到收到停止请求；输出必须由另一线程及时消费。
  void Run(std::stop_token stop_token, size_type max_commands_per_batch = 256) {
    while (!stop_token.stop_requested()) {
      if (ProcessAvailable(max_commands_per_batch) == 0) {
        wait_.Wait();
      } else {
        wait_.Reset();
      }
    }
  }

  [[nodiscard]] bool TryPopOutput(ShardOutput& output) noexcept {
    return output_.TryPop(output);
  }

  [[nodiscard]] OutputQueue& output_queue() noexcept {
    return output_;
  }

  [[nodiscard]] InputQueue& input_queue() noexcept {
    return input_;
  }

  [[nodiscard]] size_type processed_count() const noexcept {
    return processed_count_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] trading::SeqNum last_seq_num() const noexcept {
    return last_seq_num_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] std::uint64_t latest_snapshot_id(
      trading::SymbolId symbol_id) const noexcept {
    const auto iterator = snapshot_generations_.find(symbol_id);
    return iterator == snapshot_generations_.end() ? 0
                                                   : iterator->second;
  }

  // 仅供线程停止后检查盘口状态。
  [[nodiscard]] const Book* FindBook(trading::SymbolId symbol_id) const noexcept {
    const auto book_it = books_.find(symbol_id);
    return book_it == books_.end() ? nullptr : book_it->second.get();
  }

 private:
  class OutputSink {
   public:
    OutputSink(OutputQueue& output, trading::SpinWaitPolicy wait_policy)
        : output_(output), wait_(wait_policy) {}

    void SetSequence(trading::SeqNum seq_num) noexcept {
      seq_num_ = seq_num;
    }

    void OnMatchEvent(const trading::MatchEvent& event) {
      Push({.seq_num = seq_num_, .payload = event});
    }

    void OnL2Delta(const trading::L2LevelDelta& delta) {
      Push({.seq_num = seq_num_, .payload = delta});
    }

   private:
    void Push(ShardOutput output) {
      while (!output_.TryPush(std::move(output))) {
        wait_.Wait();
      }
      wait_.Reset();
    }

    OutputQueue& output_;
    trading::SeqNum seq_num_{0};
    trading::SpinWait wait_;
  };

  [[nodiscard]] Book& BookFor(trading::SymbolId symbol_id) {
    const auto book_it = books_.find(symbol_id);
    if (book_it != books_.end()) {
      return *book_it->second;
    }
    return *books_.emplace(symbol_id, std::make_unique<Book>(symbol_id))
                .first->second;
  }

  void CaptureSnapshots(trading::SeqNum last_seq_num) {
    const trading::SeqNum last_feed_seq_num =
        feed_sequence_provider_ ? feed_sequence_provider_() : 0;
    for (auto& [symbol_id, book] : books_) {
      std::uint64_t& generation =
          snapshot_generations_[symbol_id];
      if (generation >= kMaxSnapshotId) {
        throw std::overflow_error("快照世代号已耗尽");
      }
      ++generation;

      // 两块缓冲区交替使用，保留已导出的容量给下一次快照。
      std::vector<OrderSnapshot>& orders =
          snapshot_buffers_[snapshot_buffer_index_];
      snapshot_buffer_index_ = (snapshot_buffer_index_ + 1) %
                               snapshot_buffers_.size();
      orders.clear();
      orders.reserve(book->ActiveOrderCount());
      book->ForEachActiveOrderBySequence(
          [&orders](const OrderNode& order) {
            orders.push_back({
                .seq_num = order.seq_num,
                .order_id = order.order_id,
                .account_id = order.account_id,
                .price = order.price,
                .leaves_qty = order.leaves_qty,
                .side = order.side,
            });
          });
      if (!persistence_sink_->PublishSnapshot({
              .symbol_id = symbol_id,
              .snap_id = generation,
              .last_seq_num = last_seq_num,
              .last_feed_seq_num = last_feed_seq_num,
              .orders = orders,
          })) {
        throw std::runtime_error("快照持久化队列不可用");
      }
    }
  }

  InputQueue& input_;
  OutputQueue output_;
  OutputSink sink_;
  std::unordered_map<trading::SymbolId, std::unique_ptr<Book>> books_;
  std::unordered_map<trading::SymbolId, std::uint64_t>
      snapshot_generations_;
  std::array<std::vector<OrderSnapshot>, 2> snapshot_buffers_;
  std::size_t snapshot_buffer_index_{0};
  SnapshotPersistenceSink* persistence_sink_{nullptr};
  size_type snapshot_interval_{0};
  size_type commands_since_snapshot_{0};
  FeedSequenceProvider feed_sequence_provider_;
  std::atomic<size_type> processed_count_{0};
  std::atomic<trading::SeqNum> last_seq_num_{0};
  trading::SpinWait wait_;
};

}  // namespace matchcore
