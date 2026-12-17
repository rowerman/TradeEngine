#include "event_bus/replayer.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <string>
#include <type_traits>
#include <utility>

#include "event_bus/shm_channel.h"

namespace event_bus {
namespace {

inline constexpr std::uint64_t kFnvOffset =
    14695981039346656037ULL;
inline constexpr std::uint64_t kFnvPrime = 1099511628211ULL;

void MixByte(std::uint64_t& hash, std::uint8_t byte) noexcept {
  hash ^= byte;
  hash *= kFnvPrime;
}

template <typename T>
  requires(std::is_integral_v<T>)
void MixIntegral(std::uint64_t& hash, T value) noexcept {
  using Unsigned = std::make_unsigned_t<T>;
  const Unsigned encoded = static_cast<Unsigned>(value);
  for (std::size_t index = 0; index < sizeof(encoded); ++index) {
    MixByte(hash,
            static_cast<std::uint8_t>(
                encoded >> (index * 8)));
  }
}

template <typename T>
  requires(std::is_enum_v<T>)
void MixScalar(std::uint64_t& hash, T value) noexcept {
  MixIntegral(hash, static_cast<std::underlying_type_t<T>>(value));
}

template <typename T>
  requires(std::is_integral_v<T>)
void MixScalar(std::uint64_t& hash, T value) noexcept {
  MixIntegral(hash, value);
}

template <std::size_t Size>
void MixBytes(std::uint64_t& hash,
              const std::array<std::uint8_t, Size>& bytes) noexcept {
  for (const std::uint8_t byte : bytes) {
    MixByte(hash, byte);
  }
}

void MixMeta(std::uint64_t& hash,
             const trading::TraceAndOrderMeta& meta) noexcept {
  MixScalar(hash, meta.seq_no);
  MixScalar(hash, meta.term_epoch);
  MixScalar(hash, meta.ts_ingress_ns);
  MixScalar(hash, meta.ts_risk_ns);
  MixScalar(hash, meta.ts_match_ns);
  MixScalar(hash, meta.ts_egress_ns);
  MixScalar(hash, meta.event_type);
  MixScalar(hash, meta.session_phase);
  MixScalar(hash, meta.flags);
  for (const std::uint8_t byte : meta.reserved) {
    MixByte(hash, byte);
  }
}

void MixCommand(std::uint64_t& hash,
                const trading::OrderCommand& command) noexcept {
  MixScalar(hash, command.req_id);
  MixScalar(hash, command.cmd_type);
  MixScalar(hash, command.side);
  MixScalar(hash, command.order_type);
  MixScalar(hash, command.symbol_id);
  MixScalar(hash, command.order_id);
  MixScalar(hash, command.account_id);
  MixScalar(hash, command.price);
  MixScalar(hash, command.qty);
  MixScalar(hash, command.timestamp_ns);
  MixMeta(hash, command.meta);
}

bool MetaEqual(const trading::TraceAndOrderMeta& lhs,
               const trading::TraceAndOrderMeta& rhs) noexcept {
  return lhs.seq_no == rhs.seq_no &&
         lhs.term_epoch == rhs.term_epoch &&
         lhs.ts_ingress_ns == rhs.ts_ingress_ns &&
         lhs.ts_risk_ns == rhs.ts_risk_ns &&
         lhs.ts_match_ns == rhs.ts_match_ns &&
         lhs.ts_egress_ns == rhs.ts_egress_ns &&
         lhs.event_type == rhs.event_type &&
         lhs.session_phase == rhs.session_phase &&
         lhs.flags == rhs.flags &&
         std::equal(std::begin(lhs.reserved),
                    std::end(lhs.reserved),
                    std::begin(rhs.reserved));
}

void MixAck(std::uint64_t& hash,
            const trading::OrderAckEvent& event) noexcept {
  MixScalar(hash, event.req_id);
  MixScalar(hash, event.order_id);
  MixScalar(hash, event.account_id);
  MixScalar(hash, event.symbol_id);
  MixScalar(hash, event.side);
  MixScalar(hash, event.order_type);
  MixBytes(hash, event.reserved);
  MixScalar(hash, event.price);
  MixScalar(hash, event.qty);
  MixScalar(hash, event.timestamp_ns);
  MixMeta(hash, event.meta);
}

void MixTrade(std::uint64_t& hash,
              const trading::TradeEvent& event) noexcept {
  MixScalar(hash, event.trade_id);
  MixScalar(hash, event.symbol_id);
  MixScalar(hash, event.aggressor_side);
  MixScalar(hash, event.exec_price);
  MixScalar(hash, event.exec_qty);
  MixScalar(hash, event.maker_order_id);
  MixScalar(hash, event.maker_account_id);
  MixScalar(hash, event.maker_leaves_qty);
  MixScalar(hash, event.taker_order_id);
  MixScalar(hash, event.taker_account_id);
  MixScalar(hash, event.taker_leaves_qty);
  MixScalar(hash, event.timestamp_ns);
  MixMeta(hash, event.meta);
}

void MixCanceled(std::uint64_t& hash,
                 const trading::OrderCanceledEvent& event) noexcept {
  MixScalar(hash, event.req_id);
  MixScalar(hash, event.order_id);
  MixScalar(hash, event.account_id);
  MixScalar(hash, event.symbol_id);
  MixScalar(hash, event.side);
  MixBytes(hash, event.reserved);
  MixScalar(hash, event.canceled_qty);
  MixScalar(hash, event.timestamp_ns);
  MixMeta(hash, event.meta);
}

void MixRejected(std::uint64_t& hash,
                 const trading::OrderRejectedEvent& event) noexcept {
  MixScalar(hash, event.req_id);
  MixScalar(hash, event.order_id);
  MixScalar(hash, event.account_id);
  MixScalar(hash, event.symbol_id);
  MixScalar(hash, event.side);
  MixScalar(hash, event.reason);
  MixScalar(hash, event.cmd_type);
  MixScalar(hash, event.reserved);
  MixScalar(hash, event.price);
  MixScalar(hash, event.qty);
  MixScalar(hash, event.timestamp_ns);
  MixMeta(hash, event.meta);
}

void MixMatchEvent(std::uint64_t& hash,
                   const trading::MatchEvent& event) noexcept {
  MixScalar(hash, event.index());
  if (const auto* ack = std::get_if<trading::OrderAckEvent>(&event)) {
    MixAck(hash, *ack);
  } else if (const auto* trade =
                 std::get_if<trading::TradeEvent>(&event)) {
    MixTrade(hash, *trade);
  } else if (const auto* canceled =
                 std::get_if<trading::OrderCanceledEvent>(&event)) {
    MixCanceled(hash, *canceled);
  } else {
    MixRejected(hash,
                std::get<trading::OrderRejectedEvent>(event));
  }
}

void MixLevel(std::uint64_t& hash,
              const trading::L2LevelDelta& delta) noexcept {
  MixScalar(hash, delta.symbol_id);
  MixScalar(hash, delta.side);
  MixBytes(hash, delta.reserved);
  MixScalar(hash, delta.price);
  MixScalar(hash, delta.new_total_qty);
  MixScalar(hash, delta.new_order_count);
  MixBytes(hash, delta.reserved_tail);
}

void MixOutput(std::uint64_t& hash,
               const ReplayOutput& output) noexcept {
  MixScalar(hash, output.index());
  if (const auto* event = std::get_if<trading::MatchEvent>(&output)) {
    MixMatchEvent(hash, *event);
  } else {
    MixLevel(hash, std::get<trading::L2LevelDelta>(output));
  }
}

bool AckEqual(const trading::OrderAckEvent& lhs,
              const trading::OrderAckEvent& rhs) noexcept {
  return lhs.req_id == rhs.req_id &&
         lhs.order_id == rhs.order_id &&
         lhs.account_id == rhs.account_id &&
         lhs.symbol_id == rhs.symbol_id &&
         lhs.side == rhs.side &&
         lhs.order_type == rhs.order_type &&
         lhs.reserved == rhs.reserved &&
         lhs.price == rhs.price &&
         lhs.qty == rhs.qty &&
         lhs.timestamp_ns == rhs.timestamp_ns &&
         MetaEqual(lhs.meta, rhs.meta);
}

bool TradeEqual(const trading::TradeEvent& lhs,
                const trading::TradeEvent& rhs) noexcept {
  return lhs.trade_id == rhs.trade_id &&
         lhs.symbol_id == rhs.symbol_id &&
         lhs.aggressor_side == rhs.aggressor_side &&
         lhs.exec_price == rhs.exec_price &&
         lhs.exec_qty == rhs.exec_qty &&
         lhs.maker_order_id == rhs.maker_order_id &&
         lhs.maker_account_id == rhs.maker_account_id &&
         lhs.maker_leaves_qty == rhs.maker_leaves_qty &&
         lhs.taker_order_id == rhs.taker_order_id &&
         lhs.taker_account_id == rhs.taker_account_id &&
         lhs.taker_leaves_qty == rhs.taker_leaves_qty &&
         lhs.timestamp_ns == rhs.timestamp_ns &&
         MetaEqual(lhs.meta, rhs.meta);
}

bool CanceledEqual(const trading::OrderCanceledEvent& lhs,
                   const trading::OrderCanceledEvent& rhs) noexcept {
  return lhs.req_id == rhs.req_id &&
         lhs.order_id == rhs.order_id &&
         lhs.account_id == rhs.account_id &&
         lhs.symbol_id == rhs.symbol_id &&
         lhs.side == rhs.side &&
         lhs.reserved == rhs.reserved &&
         lhs.canceled_qty == rhs.canceled_qty &&
         lhs.timestamp_ns == rhs.timestamp_ns &&
         MetaEqual(lhs.meta, rhs.meta);
}

bool RejectedEqual(const trading::OrderRejectedEvent& lhs,
                   const trading::OrderRejectedEvent& rhs) noexcept {
  return lhs.req_id == rhs.req_id &&
         lhs.order_id == rhs.order_id &&
         lhs.account_id == rhs.account_id &&
         lhs.symbol_id == rhs.symbol_id &&
         lhs.side == rhs.side &&
         lhs.reason == rhs.reason &&
         lhs.cmd_type == rhs.cmd_type &&
         lhs.reserved == rhs.reserved &&
         lhs.price == rhs.price &&
         lhs.qty == rhs.qty &&
         lhs.timestamp_ns == rhs.timestamp_ns &&
         MetaEqual(lhs.meta, rhs.meta);
}

bool MatchEventEqual(const trading::MatchEvent& lhs,
                     const trading::MatchEvent& rhs) noexcept {
  if (lhs.index() != rhs.index()) {
    return false;
  }
  if (const auto* left = std::get_if<trading::OrderAckEvent>(&lhs)) {
    return AckEqual(*left, std::get<trading::OrderAckEvent>(rhs));
  }
  if (const auto* left = std::get_if<trading::TradeEvent>(&lhs)) {
    return TradeEqual(*left, std::get<trading::TradeEvent>(rhs));
  }
  if (const auto* left =
          std::get_if<trading::OrderCanceledEvent>(&lhs)) {
    return CanceledEqual(
        *left, std::get<trading::OrderCanceledEvent>(rhs));
  }
  return RejectedEqual(
      std::get<trading::OrderRejectedEvent>(lhs),
      std::get<trading::OrderRejectedEvent>(rhs));
}

bool LevelEqual(const trading::L2LevelDelta& lhs,
                const trading::L2LevelDelta& rhs) noexcept {
  return lhs.symbol_id == rhs.symbol_id &&
         lhs.side == rhs.side &&
         lhs.reserved == rhs.reserved &&
         lhs.price == rhs.price &&
         lhs.new_total_qty == rhs.new_total_qty &&
         lhs.new_order_count == rhs.new_order_count &&
         lhs.reserved_tail == rhs.reserved_tail;
}

bool OutputEqual(const ReplayOutput& lhs,
                 const ReplayOutput& rhs) noexcept {
  if (lhs.index() != rhs.index()) {
    return false;
  }
  if (const auto* event = std::get_if<trading::MatchEvent>(&lhs)) {
    return MatchEventEqual(*event,
                           std::get<trading::MatchEvent>(rhs));
  }
  return LevelEqual(std::get<trading::L2LevelDelta>(lhs),
                    std::get<trading::L2LevelDelta>(rhs));
}

void FoldStep(std::uint64_t& hash,
              trading::SeqNum seq_num,
              const std::vector<ReplayOutput>& outputs) noexcept {
  MixScalar(hash, seq_num);
  MixScalar(hash, outputs.size());
  for (const ReplayOutput& output : outputs) {
    MixOutput(hash, output);
  }
}

std::uint64_t HashSnapshot(const ReplaySnapshot& snapshot) noexcept {
  std::uint64_t hash = kFnvOffset;
  MixScalar(hash, snapshot.entries.size());
  for (const ReplaySnapshotEntry& entry : snapshot.entries) {
    MixScalar(hash, entry.symbol_id);
    MixScalar(hash, entry.side);
    MixScalar(hash, entry.price);
    MixScalar(hash, entry.total_qty);
    MixScalar(hash, entry.order_count);
  }
  return hash;
}

ReplayResult Fail(ReplayResult result,
                  ReplayStatus status,
                  std::string error) {
  result.status = status;
  result.error = std::move(error);
  return result;
}

std::string EngineError(std::string_view engine,
                        std::string_view detail) {
  return std::string(engine) + " 回放失败: " + std::string(detail);
}

}  // namespace

DeterministicReplayer::DeterministicReplayer(ReplayOptions options)
    : options_(options) {}

ReplayResult DeterministicReplayer::Replay(
    ReplayEngine& engine, const ShmJournal& journal) const {
  return Execute(engine, nullptr, journal);
}

ReplayResult DeterministicReplayer::ReplayShadow(
    ReplayEngine& primary, ReplayEngine& shadow,
    const ShmJournal& journal) const {
  return Execute(primary, &shadow, journal);
}

ReplayResult DeterministicReplayer::Execute(
    ReplayEngine& primary, ReplayEngine* shadow,
    const ShmJournal& journal) const {
  ReplayResult result;
  result.input_hash = kFnvOffset;
  result.output_hash = kFnvOffset;
  result.snapshot_hash = kFnvOffset;
  if (journal.layout().slot_size() !=
      kShmSlotSize<SequencedOrderCommand>) {
    return Fail(std::move(result), ReplayStatus::kInvalidLayout,
                "日志槽位大小与 SequencedOrderCommand 不匹配");
  }

  const std::uint64_t published = journal.write_seq();
  const std::uint64_t capacity = journal.layout().capacity();
  // 固定打开时的已发布边界，只回放当前仍保留的连续窗口。
  const std::uint64_t retained_first =
      published > capacity ? published - capacity + 1 : 1;
  ShmSubscriber<SequencedOrderCommand> reader(
      journal, retained_first - 1);
  if (!reader.valid()) {
    return Fail(std::move(result), ReplayStatus::kInvalidLayout,
                "日志布局不兼容");
  }

  ReplayStep primary_step;
  ReplayStep shadow_step;
  const bool shadow_enabled = shadow != nullptr;
  while ((options_.max_records == 0 ||
          result.records < options_.max_records) &&
         reader.read_seq() < published) {
    SequencedOrderCommand record;
    const ReadStatus read_status = reader.TryRead(record);
    if (read_status != ReadStatus::kOk) {
      return Fail(std::move(result), ReplayStatus::kReadOverrun,
                  "日志在已发布边界前无法连续读取");
    }

    const std::uint64_t storage_sequence = reader.read_seq();
    // 可选校验业务定序号与共享日志槽位序号一致，避免布局误用。
    if (options_.validate_storage_sequence &&
        record.seq_num != storage_sequence) {
      result.mismatch_sequence = record.seq_num;
      return Fail(
          std::move(result),
          ReplayStatus::kStorageSequenceMismatch,
          "日志记录 seq_no=" + std::to_string(record.seq_num) +
              " 与 SHM 槽位序号=" +
              std::to_string(storage_sequence) + " 不一致");
    }

    // 全局撮合定序号必须严格连续，重复和跳号都不能静默进入撮合。
    if (result.records == 0) {
      if (options_.expected_first_sequence != 0 &&
          record.seq_num < options_.expected_first_sequence) {
        result.mismatch_sequence = record.seq_num;
        return Fail(
            std::move(result),
            ReplayStatus::kFirstSequenceMismatch,
            "日志首条 seq_no=" + std::to_string(record.seq_num) +
                " 小于期望值 " +
                std::to_string(options_.expected_first_sequence));
      }
      if (options_.expected_first_sequence != 0 &&
          record.seq_num > options_.expected_first_sequence) {
        result.mismatch_sequence = record.seq_num;
        return Fail(
            std::move(result), ReplayStatus::kOverrun,
            "日志首条 seq_no=" + std::to_string(record.seq_num) +
                " 晚于期望值 " +
                std::to_string(options_.expected_first_sequence) +
                "，前序记录可能已被覆盖");
      }
    } else if (record.seq_num <= result.last_sequence) {
      result.mismatch_sequence = record.seq_num;
      return Fail(
          std::move(result),
          ReplayStatus::kSequenceOutOfOrder,
          "日志 seq_no 未严格递增: " +
              std::to_string(result.last_sequence) + " -> " +
              std::to_string(record.seq_num));
    } else if (record.seq_num != result.last_sequence + 1) {
      result.mismatch_sequence = record.seq_num;
      return Fail(
          std::move(result), ReplayStatus::kSequenceGap,
          "日志 seq_no 不连续: " +
              std::to_string(result.last_sequence) + " -> " +
              std::to_string(record.seq_num));
    }

    MixScalar(result.input_hash, record.seq_num);
    MixCommand(result.input_hash, record.command);
    primary_step.outputs.clear();
    std::string engine_error;
    if (!primary.Apply(record, primary_step, engine_error)) {
      result.mismatch_sequence = record.seq_num;
      return Fail(std::move(result),
                  ReplayStatus::kPrimaryEngineError,
                  EngineError(primary.name(), engine_error));
    }

    if (shadow_enabled) {
      // 影子模式按条比较全部输出字段；哈希只在校验通过后累计。
      shadow_step.outputs.clear();
      engine_error.clear();
      if (!shadow->Apply(record, shadow_step, engine_error)) {
        result.mismatch_sequence = record.seq_num;
        return Fail(std::move(result),
                    ReplayStatus::kShadowEngineError,
                    EngineError(shadow->name(), engine_error));
      }

      if (primary_step.outputs.size() !=
          shadow_step.outputs.size()) {
        result.mismatch_kind = ReplayMismatchKind::kOutput;
        result.mismatch_sequence = record.seq_num;
        result.mismatch_output_index =
            std::min(primary_step.outputs.size(),
                     shadow_step.outputs.size());
        return Fail(
            std::move(result), ReplayStatus::kOutputMismatch,
            std::string(primary.name()) + " 与 " +
                std::string(shadow->name()) +
                " 在 seq_no=" + std::to_string(record.seq_num) +
                " 的输出条数不同");
      }

      for (std::size_t index = 0;
           index < primary_step.outputs.size(); ++index) {
        if (OutputEqual(primary_step.outputs[index],
                        shadow_step.outputs[index])) {
          continue;
        }
        result.mismatch_kind = ReplayMismatchKind::kOutput;
        result.mismatch_sequence = record.seq_num;
        result.mismatch_output_index = index;
        return Fail(
            std::move(result), ReplayStatus::kOutputMismatch,
            std::string(primary.name()) + " 与 " +
                std::string(shadow->name()) +
                " 在 seq_no=" + std::to_string(record.seq_num) +
                " 第 " + std::to_string(index) +
                " 条输出字段不一致");
      }
    }

    if (result.records == 0) {
      result.first_sequence = record.seq_num;
    }
    result.last_sequence = record.seq_num;
    result.outputs += primary_step.outputs.size();
    FoldStep(result.output_hash, record.seq_num,
             primary_step.outputs);
    ++result.records;
  }

  result.truncated =
      options_.max_records != 0 &&
      reader.read_seq() < published;
  if (result.records == 0 &&
      options_.expected_first_sequence != 0) {
    return Fail(std::move(result),
                ReplayStatus::kFirstSequenceMismatch,
                "日志中不存在期望首号 " +
                    std::to_string(
                        options_.expected_first_sequence));
  }

  // 最终状态必须比较完整 L2 档位，不能只依赖逐笔输出的累积结果。
  ReplaySnapshot primary_snapshot;
  std::string engine_error;
  if (!primary.CaptureSnapshot(primary_snapshot, engine_error)) {
    return Fail(std::move(result),
                ReplayStatus::kPrimaryEngineError,
                EngineError(primary.name(), engine_error));
  }
  result.snapshot_hash = HashSnapshot(primary_snapshot);

  if (shadow_enabled) {
    ReplaySnapshot shadow_snapshot;
    engine_error.clear();
    if (!shadow->CaptureSnapshot(shadow_snapshot, engine_error)) {
      return Fail(std::move(result),
                  ReplayStatus::kShadowEngineError,
                  EngineError(shadow->name(), engine_error));
    }
    if (primary_snapshot.entries != shadow_snapshot.entries) {
      result.mismatch_kind = ReplayMismatchKind::kSnapshot;
      result.mismatch_sequence = result.last_sequence;
      return Fail(
          std::move(result), ReplayStatus::kSnapshotMismatch,
          std::string(primary.name()) + " 与 " +
              std::string(shadow->name()) +
              " 的最终盘口快照不一致");
    }
  }
  return result;
}

const char* DeterministicReplayer::StatusName(
    ReplayStatus status) noexcept {
  switch (status) {
    case ReplayStatus::kOk:
      return "ok";
    case ReplayStatus::kInvalidLayout:
      return "invalid_layout";
    case ReplayStatus::kOverrun:
      return "overrun";
    case ReplayStatus::kFirstSequenceMismatch:
      return "first_sequence_mismatch";
    case ReplayStatus::kSequenceGap:
      return "sequence_gap";
    case ReplayStatus::kSequenceOutOfOrder:
      return "sequence_out_of_order";
    case ReplayStatus::kStorageSequenceMismatch:
      return "storage_sequence_mismatch";
    case ReplayStatus::kReadOverrun:
      return "read_overrun";
    case ReplayStatus::kPrimaryEngineError:
      return "primary_engine_error";
    case ReplayStatus::kShadowEngineError:
      return "shadow_engine_error";
    case ReplayStatus::kOutputMismatch:
      return "output_mismatch";
    case ReplayStatus::kSnapshotMismatch:
      return "snapshot_mismatch";
  }
  return "unknown";
}

const char* DeterministicReplayer::MismatchName(
    ReplayMismatchKind kind) noexcept {
  switch (kind) {
    case ReplayMismatchKind::kNone:
      return "none";
    case ReplayMismatchKind::kOutput:
      return "output";
    case ReplayMismatchKind::kSnapshot:
      return "snapshot";
  }
  return "unknown";
}

}  // namespace event_bus
