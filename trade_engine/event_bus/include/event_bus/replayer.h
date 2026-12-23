#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "event_bus/shm_journal.h"
#include "trading_common/events.h"

namespace event_bus {

// ord_in 日志的固定布局记录；seq_num 是撮合定序号。
struct alignas(64) SequencedOrderCommand {
  trading::OrderCommand command;
  trading::SeqNum seq_num{0};
};

static_assert(std::is_standard_layout_v<SequencedOrderCommand>);
static_assert(std::is_trivially_copyable_v<SequencedOrderCommand>);
static_assert(sizeof(SequencedOrderCommand) == 192);
static_assert(alignof(SequencedOrderCommand) == 64);
static_assert(offsetof(SequencedOrderCommand, seq_num) == 128);

// 单条指令的确定性输出，保持 MatchEvent 与 L2 增量的发生顺序。
using ReplayOutput =
    std::variant<trading::MatchEvent, trading::L2LevelDelta>;

// 单条日志指令的引擎输出。
struct ReplayStep {
  std::vector<ReplayOutput> outputs;
};

// 最终 L2 盘口的一条聚合档位。
struct ReplaySnapshotEntry {
  trading::SymbolId symbol_id{0};
  trading::Side side{trading::Side::kBuy};
  trading::Price price{0};
  trading::Qty total_qty{0};
  std::uint32_t order_count{0};

  bool operator==(const ReplaySnapshotEntry&) const = default;
};

struct ReplaySnapshot {
  std::vector<ReplaySnapshotEntry> entries;
};

struct ReplayOptions {
  // 非零时要求实际回放首条记录正好使用该 seq_no。
  trading::SeqNum expected_first_sequence{0};
  // 0 表示回放日志中当前保留的全部记录。
  std::uint64_t max_records{0};
  // ord_in 通常直接以业务 seq_no 作为 SHM 槽位序号；启用后逐条校验。
  bool validate_storage_sequence{false};
};

enum class ReplayStatus : std::uint8_t {
  kOk,
  kInvalidLayout,
  kOverrun,
  kFirstSequenceMismatch,
  kSequenceGap,
  kSequenceOutOfOrder,
  kStorageSequenceMismatch,
  kReadOverrun,
  kPrimaryEngineError,
  kShadowEngineError,
  kOutputMismatch,
  kSnapshotMismatch,
};

enum class ReplayMismatchKind : std::uint8_t {
  kNone,
  kOutput,
  kSnapshot,
};

struct ReplayResult {
  ReplayStatus status{ReplayStatus::kOk};
  std::uint64_t records{0};
  std::uint64_t outputs{0};
  trading::SeqNum first_sequence{0};
  trading::SeqNum last_sequence{0};
  std::uint64_t input_hash{0};
  std::uint64_t output_hash{0};
  std::uint64_t snapshot_hash{0};
  bool truncated{false};
  ReplayMismatchKind mismatch_kind{ReplayMismatchKind::kNone};
  trading::SeqNum mismatch_sequence{0};
  std::size_t mismatch_output_index{0};
  std::string error;

  [[nodiscard]] bool ok() const noexcept {
    return status == ReplayStatus::kOk;
  }
};

// 离线回放引擎接口；Apply 返回 false 表示引擎无法继续回放。
class ReplayEngine {
 public:
  virtual ~ReplayEngine() = default;

  [[nodiscard]] virtual std::string_view name() const noexcept = 0;
  virtual bool Apply(const SequencedOrderCommand& record,
                     ReplayStep& step,
                     std::string& error) = 0;
  virtual bool CaptureSnapshot(ReplaySnapshot& snapshot,
                               std::string& error) const = 0;
};

// 为每个标的懒创建一个真实撮合订单簿，并收集其逐笔输出。
template <typename Book>
class BookReplayEngine final : public ReplayEngine {
 public:
  using Factory =
      std::function<std::unique_ptr<Book>(trading::SymbolId)>;

  explicit BookReplayEngine(Factory factory)
      : factory_(std::move(factory)) {
    if (!factory_) {
      throw std::invalid_argument("回放订单簿工厂不能为空");
    }
  }

  [[nodiscard]] std::string_view name() const noexcept override {
    return "book";
  }

  bool Apply(const SequencedOrderCommand& record,
             ReplayStep& step,
             std::string& error) override {
    step.outputs.clear();
    try {
      Book& book = BookFor(record.command.symbol_id);
      CollectSink sink{step.outputs};
      static_cast<void>(
          book.Process(record.command, record.seq_num, sink));
      return true;
    } catch (const std::exception& exception) {
      error = exception.what();
      return false;
    }
  }

  bool CaptureSnapshot(ReplaySnapshot& snapshot,
                       std::string& error) const override {
    snapshot.entries.clear();
    try {
      for (const auto& [symbol_id, book] : books_) {
        static_cast<void>(symbol_id);
        for (const trading::Side side :
             {trading::Side::kBuy, trading::Side::kSell}) {
          for (const trading::L2LevelDelta& level :
               book->ExportL2Snapshot(side)) {
            snapshot.entries.push_back({
                .symbol_id = level.symbol_id,
                .side = level.side,
                .price = level.price,
                .total_qty = level.new_total_qty,
                .order_count = level.new_order_count,
            });
          }
        }
      }
    } catch (const std::exception& exception) {
      error = exception.what();
      return false;
    }

    std::sort(snapshot.entries.begin(), snapshot.entries.end(),
              [](const ReplaySnapshotEntry& lhs,
                 const ReplaySnapshotEntry& rhs) {
                return std::tuple{lhs.symbol_id, lhs.side, lhs.price} <
                       std::tuple{rhs.symbol_id, rhs.side, rhs.price};
              });
    return true;
  }

 private:
  struct CollectSink {
    std::vector<ReplayOutput>& outputs;

    void OnMatchEvent(const trading::MatchEvent& event) {
      outputs.emplace_back(event);
    }

    void OnL2Delta(const trading::L2LevelDelta& delta) {
      outputs.emplace_back(delta);
    }
  };

  Book& BookFor(trading::SymbolId symbol_id) {
    const auto iterator = books_.find(symbol_id);
    if (iterator != books_.end()) {
      return *iterator->second;
    }
    std::unique_ptr<Book> book = factory_(symbol_id);
    if (book == nullptr) {
      throw std::runtime_error("回放订单簿工厂返回空指针");
    }
    Book& result = *book;
    books_.emplace(symbol_id, std::move(book));
    return result;
  }

  Factory factory_;
  std::map<trading::SymbolId, std::unique_ptr<Book>> books_;
};

// 按日志定序号驱动一个或两个撮合引擎，并生成可核对的语义摘要。
class DeterministicReplayer final {
 public:
  explicit DeterministicReplayer(ReplayOptions options = {});

  [[nodiscard]] ReplayResult Replay(
      ReplayEngine& engine, const ShmJournal& journal) const;

  [[nodiscard]] ReplayResult ReplayShadow(
      ReplayEngine& primary, ReplayEngine& shadow,
      const ShmJournal& journal) const;

  [[nodiscard]] static const char* StatusName(
      ReplayStatus status) noexcept;

  [[nodiscard]] static const char* MismatchName(
      ReplayMismatchKind kind) noexcept;

 private:
  [[nodiscard]] ReplayResult Execute(
      ReplayEngine& primary, ReplayEngine* shadow,
      const ShmJournal& journal) const;

  ReplayOptions options_;
};

}  // namespace event_bus
