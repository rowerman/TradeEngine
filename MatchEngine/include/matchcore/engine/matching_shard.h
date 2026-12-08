#pragma once

#include <atomic>
#include <concepts>
#include <cstddef>
#include <memory>
#include <span>
#include <stop_token>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>

#include "matchcore/book/order_book.h"
#include "matchcore/common/spsc_queue.h"
#include "matchcore/engine/sequencer.h"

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
  using size_type = std::size_t;

  explicit MatchingShard(InputQueue& input)
      : input_(input), sink_(output_) {}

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

  // 处理一条已定序命令；无输入时返回 false。
  bool ProcessOne() {
    SequencedCommand sequenced;
    if (!input_.TryPop(sequenced)) {
      return false;
    }

    sink_.SetSequence(sequenced.seq_num);
    BookFor(sequenced.command.symbol_id)
        .Process(sequenced.command, sequenced.seq_num, sink_);
    last_seq_num_.store(sequenced.seq_num, std::memory_order_relaxed);
    processed_count_.fetch_add(1, std::memory_order_relaxed);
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
        std::this_thread::yield();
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

  // 仅供线程停止后检查盘口状态。
  [[nodiscard]] const Book* FindBook(trading::SymbolId symbol_id) const noexcept {
    const auto book_it = books_.find(symbol_id);
    return book_it == books_.end() ? nullptr : book_it->second.get();
  }

 private:
  class OutputSink {
   public:
    explicit OutputSink(OutputQueue& output) : output_(output) {}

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
        std::this_thread::yield();
      }
    }

    OutputQueue& output_;
    trading::SeqNum seq_num_{0};
  };

  [[nodiscard]] Book& BookFor(trading::SymbolId symbol_id) {
    const auto book_it = books_.find(symbol_id);
    if (book_it != books_.end()) {
      return *book_it->second;
    }
    return *books_.emplace(symbol_id, std::make_unique<Book>(symbol_id))
                .first->second;
  }

  InputQueue& input_;
  OutputQueue output_;
  OutputSink sink_;
  std::unordered_map<trading::SymbolId, std::unique_ptr<Book>> books_;
  std::atomic<size_type> processed_count_{0};
  std::atomic<trading::SeqNum> last_seq_num_{0};
};

}  // namespace matchcore
