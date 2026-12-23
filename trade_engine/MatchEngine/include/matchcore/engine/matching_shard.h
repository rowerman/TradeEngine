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

#include "matchcore/auction/call_auction.h"
#include "matchcore/book/order_book.h"
#include "matchcore/common/spsc_queue.h"
#include "matchcore/engine/sequencer.h"
#include "matchcore/persist/recovery_loader.h"
#include "matchcore/session/trading_session_fsm.h"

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
  using CallAuctionCompletionSink =
      std::function<void(std::uint64_t, const CallAuctionResult&)>;
  using FeedSequenceProvider = std::function<trading::SeqNum()>;
  using size_type = std::size_t;
  static constexpr size_type kSnapshotOrdersPerStep = 256;
  static constexpr size_type kSnapshotBooksPerStep = 8;

  explicit MatchingShard(
      InputQueue& input,
      trading::SpinWaitPolicy wait_policy =
          trading::SpinWaitPolicy::kTiered,
      trading::SessionPhase initial_phase =
          trading::SessionPhase::kContinuous)
      : input_(input),
        sink_(output_, wait_policy),
        session_fsm_(initial_phase),
        wait_(wait_policy) {}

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

  // 仅用于运行时装配；集合竞价控制完成后同步回报结果。
  void SetCallAuctionCompletionSink(
      CallAuctionCompletionSink sink) {
    call_auction_completion_ = std::move(sink);
  }

  void SetTelemetryHooks(MatchTelemetryHooks hooks) noexcept {
    telemetry_hooks_ = hooks;
    sink_.SetTelemetryHooks(hooks);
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
      if (!snapshot_captures_.empty()) {
        AdvanceSnapshots(kSnapshotOrdersPerStep,
                         kSnapshotBooksPerStep);
      }
      return false;
    }
    if (telemetry_hooks_.on_queue_depth != nullptr) {
      telemetry_hooks_.on_queue_depth(telemetry_hooks_.context,
                                      input_.ApproxSize());
    }

    if (sequenced.kind ==
        SequencerCommandKind::kSessionTransition) {
      sink_.SetSequence(sequenced.seq_num);
      static_cast<void>(session_fsm_.TransitionTo(
          static_cast<trading::SessionPhase>(
              sequenced.command.meta.session_phase),
          sequenced.seq_num, sequenced.command.timestamp_ns));
      last_seq_num_.store(sequenced.seq_num,
                          std::memory_order_relaxed);
      processed_count_.fetch_add(1, std::memory_order_relaxed);
      return true;
    }

    if (sequenced.kind == SequencerCommandKind::kCallAuction) {
      ProcessCallAuction(sequenced);
      last_seq_num_.store(sequenced.seq_num,
                          std::memory_order_relaxed);
      processed_count_.fetch_add(1, std::memory_order_relaxed);
      return true;
    }

    if (persistence_sink_ != nullptr &&
        !persistence_sink_->PublishJournal(
            sequenced.command.symbol_id, sequenced.seq_num,
            sequenced.command)) {
      throw std::runtime_error("WAL 持久化队列不可用");
    }

    sink_.SetSequence(sequenced.seq_num);
    sink_.SetCommandMeta(sequenced.command.meta);
    ProcessOrderCommand(sequenced);
    sink_.SetCommandMeta(trading::TraceAndOrderMeta{});
    last_seq_num_.store(sequenced.seq_num, std::memory_order_relaxed);
    processed_count_.fetch_add(1, std::memory_order_relaxed);
    ++commands_since_snapshot_;
    if (persistence_sink_ != nullptr && snapshot_captures_.empty() &&
        commands_since_snapshot_ >= snapshot_interval_) {
      BeginSnapshots(sequenced.seq_num);
      commands_since_snapshot_ = 0;
    }
    if (!snapshot_captures_.empty()) {
      AdvanceSnapshots(kSnapshotOrdersPerStep,
                       kSnapshotBooksPerStep);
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
        if (snapshot_captures_.empty()) {
          wait_.Wait();
        }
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

    void SetCommandMeta(
        const trading::TraceAndOrderMeta& meta) noexcept {
      current_meta_ = meta;
    }

    void SetTelemetryHooks(MatchTelemetryHooks hooks) noexcept {
      telemetry_hooks_ = hooks;
    }

    void OnMatchEvent(const trading::MatchEvent& event) {
      if (telemetry_hooks_.on_event == nullptr &&
          current_meta_.ts_ingress_ns == 0 &&
          current_meta_.ts_risk_ns == 0) {
        Push({.seq_num = seq_num_, .payload = event});
        return;
      }
      trading::MatchEvent stamped = event;
      std::visit(
          [this](auto& payload) {
            if (payload.meta.ts_ingress_ns == 0 &&
                current_meta_.ts_ingress_ns != 0) {
              payload.meta.ts_ingress_ns = current_meta_.ts_ingress_ns;
            }
            if (payload.meta.ts_risk_ns == 0 &&
                current_meta_.ts_risk_ns != 0) {
              payload.meta.ts_risk_ns = current_meta_.ts_risk_ns;
            }
            if (telemetry_hooks_.on_event != nullptr) {
              telemetry_hooks_.on_event(telemetry_hooks_.context,
                                        payload.meta);
            }
          },
          stamped);
      Push({.seq_num = seq_num_, .payload = stamped});
    }

    void OnL2Delta(const trading::L2LevelDelta& delta) {
      Push({.seq_num = seq_num_, .payload = delta});
    }

   private:
    void Push(const ShardOutput& output) {
      while (!output_.TryPush(output)) {
        if (telemetry_hooks_.on_backpressure != nullptr) {
          telemetry_hooks_.on_backpressure(telemetry_hooks_.context);
        }
        wait_.Wait();
      }
      wait_.Reset();
    }

    OutputQueue& output_;
    trading::SeqNum seq_num_{0};
    trading::TraceAndOrderMeta current_meta_{};
    trading::SpinWait wait_;
    MatchTelemetryHooks telemetry_hooks_{};
  };

  [[nodiscard]] Book& BookFor(trading::SymbolId symbol_id) {
    const auto book_it = books_.find(symbol_id);
    if (book_it != books_.end()) {
      return *book_it->second;
    }
    return *books_.emplace(symbol_id, std::make_unique<Book>(symbol_id))
                .first->second;
  }

  void ProcessOrderCommand(const SequencedCommand& sequenced) {
    Book& book = BookFor(sequenced.command.symbol_id);
    const trading::OrderCommand& command = sequenced.command;
    if (command.cmd_type == trading::CmdType::kNewOrder) {
      if (!session_fsm_.CanAcceptOrder(command.order_type)) {
        sink_.OnMatchEvent(detail::MakeRejectedEvent(
            command, trading::RejectReason::kInvalidOrder));
        return;
      }
      if (session_fsm_.phase() == trading::SessionPhase::kPreOpen ||
          session_fsm_.phase() ==
              trading::SessionPhase::kOpeningAuction ||
          session_fsm_.phase() ==
              trading::SessionPhase::kClosingAuction) {
        static_cast<void>(book.StageCallAuctionOrder(
            command, sequenced.seq_num, sink_));
        return;
      }
    } else if (command.cmd_type ==
               trading::CmdType::kCancelOrder) {
      if (!session_fsm_.CanCancelOrder()) {
        sink_.OnMatchEvent(detail::MakeRejectedEvent(
            command, trading::RejectReason::kInvalidOrder));
        return;
      }
    }
    static_cast<void>(
        book.Process(command, sequenced.seq_num, sink_));
  }

  void ProcessCallAuction(const SequencedCommand& sequenced) {
    sink_.SetSequence(sequenced.seq_num);
    sink_.SetCommandMeta(trading::TraceAndOrderMeta{});
    CallAuctionResult result;
    const trading::OrderCommand& command = sequenced.command;
    const auto book = books_.find(command.symbol_id);
    if (book != books_.end()) {
      result = ExecuteCallAuction(
          *book->second, command.price, sink_,
          command.timestamp_ns);
    }
    if (call_auction_completion_) {
      call_auction_completion_(command.req_id, result);
    }
  }

  struct SnapshotCapture {
    trading::SymbolId symbol_id{0};
    std::uint64_t snap_id{0};
    trading::SeqNum last_seq_num{0};
    trading::SeqNum last_feed_seq_num{0};
    std::vector<OrderSnapshot> current_chunk;
    std::vector<std::vector<OrderSnapshot>> order_chunks;
  };

  // 在当前命令位点建立所有订单簿的一致快照任务，不复制订单内容。
  void BeginSnapshots(trading::SeqNum last_seq_num) {
    for (const auto& [symbol_id, book] : books_) {
      static_cast<void>(book);
      const auto generation_it = snapshot_generations_.find(symbol_id);
      const std::uint64_t generation =
          generation_it == snapshot_generations_.end()
              ? 0
              : generation_it->second;
      if (generation >= kMaxSnapshotId) {
        throw std::overflow_error("快照世代号已耗尽");
      }
    }

    const trading::SeqNum last_feed_seq_num =
        feed_sequence_provider_ ? feed_sequence_provider_() : 0;
    snapshot_captures_.reserve(books_.size());
    for (auto& [symbol_id, book] : books_) {
      std::uint64_t& generation =
          snapshot_generations_[symbol_id];
      SnapshotCapture capture{
          .symbol_id = symbol_id,
          .snap_id = generation + 1,
          .last_seq_num = last_seq_num,
          .last_feed_seq_num = last_feed_seq_num,
          .current_chunk = {},
          .order_chunks = {},
      };
      capture.current_chunk.reserve(kSnapshotOrdersPerStep);
      book->BeginOrderSnapshot();
      snapshot_captures_.push_back(std::move(capture));
    }
  }

  // 每步限制处理的订单数和订单簿数，避免全量快照集中阻塞撮合线程。
  void AdvanceSnapshots(size_type max_orders, size_type max_books) {
    size_type processed_books = 0;
    while (!snapshot_captures_.empty() &&
           snapshot_capture_index_ < snapshot_captures_.size() &&
           max_orders > 0 && processed_books < max_books) {
      SnapshotCapture& capture =
          snapshot_captures_[snapshot_capture_index_];
      Book& book = BookFor(capture.symbol_id);
      const size_type before = capture.current_chunk.size();
      const bool completed = book.AdvanceOrderSnapshot(
          max_orders, capture.current_chunk);
      max_orders -= capture.current_chunk.size() - before;
      ++processed_books;

      if (completed) {
        if (!capture.current_chunk.empty()) {
          capture.order_chunks.push_back(
              std::move(capture.current_chunk));
        }
        if (!persistence_sink_->PublishSnapshotOwned({
                .symbol_id = capture.symbol_id,
                .snap_id = capture.snap_id,
                .last_seq_num = capture.last_seq_num,
                .last_feed_seq_num = capture.last_feed_seq_num,
                .order_chunks = std::move(capture.order_chunks),
            })) {
          throw std::runtime_error("快照持久化队列不可用");
        }
        snapshot_generations_[capture.symbol_id] = capture.snap_id;
        ++snapshot_capture_index_;
        if (snapshot_capture_index_ == snapshot_captures_.size()) {
          snapshot_captures_.clear();
          snapshot_capture_index_ = 0;
        }
        continue;
      }

      if (!capture.current_chunk.empty()) {
        capture.order_chunks.push_back(
            std::move(capture.current_chunk));
        capture.current_chunk = {};
        capture.current_chunk.reserve(kSnapshotOrdersPerStep);
      }
    }
  }

  InputQueue& input_;
  OutputQueue output_;
  OutputSink sink_;
  TradingSessionFSM session_fsm_;
  CallAuctionCompletionSink call_auction_completion_;
  std::unordered_map<trading::SymbolId, std::unique_ptr<Book>> books_;
  std::unordered_map<trading::SymbolId, std::uint64_t>
      snapshot_generations_;
  std::vector<SnapshotCapture> snapshot_captures_;
  size_type snapshot_capture_index_{0};
  SnapshotPersistenceSink* persistence_sink_{nullptr};
  size_type snapshot_interval_{0};
  size_type commands_since_snapshot_{0};
  FeedSequenceProvider feed_sequence_provider_;
  std::atomic<size_type> processed_count_{0};
  std::atomic<trading::SeqNum> last_seq_num_{0};
  trading::SpinWait wait_;
  MatchTelemetryHooks telemetry_hooks_{};
};

}  // namespace matchcore
