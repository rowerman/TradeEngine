#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "gateway/protocol/order_wire.h"
#include "mm/transport.h"
#include "trading_common/types.h"

namespace mm {

enum class QuoteSlotState : std::uint8_t {
  kIdle = 0,
  kPendingNew,
  kLive,
  kPendingCancel,
};

struct QuoteTarget {
  std::optional<trading::Price> bid_price;
  trading::Qty bid_qty{0};
  std::optional<trading::Price> ask_price;
  trading::Qty ask_qty{0};
};

struct QuoteSlotSnapshot {
  QuoteSlotState state{QuoteSlotState::kIdle};
  std::uint64_t request_id{0};
  std::uint64_t order_id{0};
  std::uint64_t cancel_request_id{0};
  trading::Price price{0};
  trading::Qty qty{0};
  trading::Qty leaves_qty{0};
  bool cancel_requested{false};
  std::uint64_t timestamp_ns{0};

  [[nodiscard]] bool IsNonTerminal() const noexcept {
    return state != QuoteSlotState::kIdle;
  }
};

using QuoteSlot = QuoteSlotSnapshot;

struct QuoteManagerConfig {
  trading::SymbolId symbol_id{0};
  std::uint64_t account_id{0};
  std::uint64_t session_id{0};
  // When true, CompleteResend() issues CancelAll() to defensively clear any
  // still-open orders after an open-ended post-reconnect replay.
  bool cancel_open_on_complete{false};
  // Hard absolute inventory cap including non-terminal resting qty. Unset
  // disables inventory-limit enforcement.
  std::optional<trading::Qty> max_abs_inventory = std::nullopt;
};

enum class RecoveryState : std::uint8_t {
  kNormal = 0,
  kDisconnected,
  kResending,
};

enum class SequencedReportStatus : std::uint8_t {
  kApplied = 0,
  kIgnoredUnmatched,
  kDuplicate,
  kGapDetected,
  kNotReady,
};

struct QuoteUpdateResult {
  bool sent_bid_new{false};
  bool sent_bid_cancel{false};
  bool sent_ask_new{false};
  bool sent_ask_cancel{false};
  bool blocked_self_trade_bid{false};
  bool blocked_self_trade_ask{false};
  bool blocked_inventory_limit_bid{false};
  bool blocked_inventory_limit_ask{false};
};

// Single-slot-per-side quote state machine for one symbol/account.
//
// Invariants:
// - Strict single-slot replace: a new order is only submitted for a side
//   whose slot is kIdle. Changing price/qty or withdrawing a kLive slot sends
//   a cancel and waits for the terminal report; a kPendingNew slot only sets
//   cancel_requested until its Ack supplies the order_id; a kPendingCancel
//   slot ignores further target updates until it reaches kIdle.
// - cancel_requested is cleared when the deferred cancel is actually sent.
//   It is preserved across a CancelReject rollback (kPendingCancel -> kLive),
//   so a withdrawal requested while cancel is in flight (CancelSide/CancelAll
//   while kPendingCancel or the original deferred cancel) is retried by the
//   next UpdateQuotes/CancelSide. If the target returns to the same price/qty
//   while kPendingNew, cancel_requested stays set (conservative: the pending
//   withdrawal is not implicitly undone).
// - CancelReject matches on symbol, not on reject.side: the gateway may report
//   the order's side as kBuy even for ask cancels, so both slots are searched
//   for a kPendingCancel slot matching the cancel request_id/order_id.
// - Self-trade prevention covers every non-terminal opposite slot
//   (kPendingNew, kLive, kPendingCancel): a new buy requires new_bid <
//   opposite.price; a new sell requires new_ask > opposite.price. A
//   self-crossed target (bid >= ask) never emits a new order on either side.
// - Failed SendNewOrder leaves the slot kIdle; failed SendCancelOrder leaves
//   the slot kLive (retryable on a later call) and preserves
//   cancel_requested for the deferred path.
// - Client order ids are deterministic 16-byte lowercase hex strings
//   (zero-padded with ASCII '0') derived from the monotonic request_id.
// - Single-threaded; hot paths perform no heap allocation.
class QuoteManager {
 public:
  QuoteManager(QuoteManagerConfig config, IStrategyTransport& transport) noexcept;

  QuoteManager(const QuoteManager&) = delete;
  QuoteManager& operator=(const QuoteManager&) = delete;
  QuoteManager(QuoteManager&&) = delete;
  QuoteManager& operator=(QuoteManager&&) = delete;

  [[nodiscard]] QuoteUpdateResult UpdateQuotes(
      const QuoteTarget& target, std::uint64_t now_ns);

  // Returns true when the report matched a non-terminal slot on this symbol.
  [[nodiscard]] bool OnExecReport(
      const gateway::wire::ExecReportMessage& report, std::uint64_t now_ns);

  // Returns true when the reject matched and mutated a slot on this symbol.
  [[nodiscard]] bool OnReject(
      const gateway::wire::RejectMessage& reject, std::uint64_t now_ns);

  // Sequence-aware order-channel entry points. sequence == 0 delegates to the
  // non-sequenced overloads above unless kDisconnected (returns kNotReady).
  // Duplicate sequences are ignored without mutating any slot; gaps trigger
  // ResendRequest and enter kResending; contiguous sequences advance
  // last_inbound_sequence_ before delegation. Out-of-order reports are not
  // buffered: the caller/transport must re-deliver the originally gapped
  // report after replay completes.
  [[nodiscard]] SequencedReportStatus OnExecReport(
      const gateway::wire::ExecReportMessage& report, std::uint64_t sequence,
      std::uint64_t now_ns);
  [[nodiscard]] SequencedReportStatus OnReject(
      const gateway::wire::RejectMessage& reject, std::uint64_t sequence,
      std::uint64_t now_ns);
  // For other order-channel messages (heartbeats, echoed acks, etc.) that
  // still consume an inbound sequence number.
  void OnSessionSequence(std::uint64_t sequence, std::uint64_t now_ns);

  // Order-channel disconnect/reconnect recovery. The real gateway has no
  // open-orders snapshot query protocol: recovery relies on ResendRequest
  // replay of missed exec reports plus an optional defensive CancelAll on
  // CompleteResend(). (In-memory open-orders snapshot import is not part of
  // the gateway protocol and exists only as an optional test/stub extension.)
  void OnDisconnected(std::uint64_t now_ns) noexcept;
  // Real gateway SessionFSM requires closed-interval positive bounds for
  // ResendRequest (begin_seq > 0, end_seq > 0, begin_seq <= end_seq).
  // expected_end_sequence == 0 is only valid for stub/open-ended replay tests.
  // Returns false without sending a ResendRequest if last_inbound_sequence_ is
  // already UINT64_MAX, or if 0 < expected_end_sequence <= last_inbound_sequence_
  // (no missed messages; transitions to kNormal and returns true).
  [[nodiscard]] bool OnReconnected(std::uint64_t now_ns,
                                   std::uint64_t expected_end_sequence = 0);
  void CompleteResend(std::uint64_t now_ns);

  [[nodiscard]] RecoveryState recovery_state() const noexcept {
    return recovery_state_;
  }
  [[nodiscard]] std::uint64_t last_inbound_sequence() const noexcept {
    return last_inbound_sequence_;
  }
  [[nodiscard]] bool resend_in_flight() const noexcept {
    return resend_in_flight_;
  }
  [[nodiscard]] bool IsReadyToQuote() const noexcept {
    return recovery_state_ == RecoveryState::kNormal;
  }

  // CancelSide/CancelAll are permitted during kResending and are safe against
  // slot corruption; while kDisconnected they only record cancel_requested on
  // non-terminal slots without touching the dead transport.
  [[nodiscard]] QuoteUpdateResult CancelSide(trading::Side side,
                                             std::uint64_t now_ns);
  [[nodiscard]] QuoteUpdateResult CancelAll(std::uint64_t now_ns);

  [[nodiscard]] const QuoteSlotSnapshot& slot(trading::Side side) const noexcept;
  [[nodiscard]] trading::Qty non_terminal_qty(trading::Side side) const noexcept;
  [[nodiscard]] std::optional<trading::Price> non_terminal_price(
      trading::Side side) const noexcept;

  // Current signed position. Auto-updated on ExecReportMessage::kFill when
  // exec_qty > 0; SetPosition() allows explicit reconciliation.
  void SetPosition(trading::Qty position) noexcept { position_ = position; }
  [[nodiscard]] trading::Qty position() const noexcept { return position_; }

  // Remaining hard-limit capacity including non-terminal resting qty, clamped
  // to >= 0. Returns INT64_MAX when max_abs_inventory is unset (disabled).
  [[nodiscard]] trading::Qty RemainingBuyCapacity() const noexcept;
  [[nodiscard]] trading::Qty RemainingSellCapacity() const noexcept;

  [[nodiscard]] trading::SymbolId symbol_id() const noexcept {
    return config_.symbol_id;
  }
  [[nodiscard]] std::uint64_t account_id() const noexcept {
    return config_.account_id;
  }
  [[nodiscard]] std::uint64_t next_request_id() const noexcept {
    return last_request_id_ + 1;
  }

  [[nodiscard]] static std::array<char, gateway::wire::kClientOrderIdBytes>
  MakeClientOrderId(std::uint64_t request_id) noexcept;

 private:
  [[nodiscard]] std::uint64_t NextRequestId() noexcept {
    return ++last_request_id_;
  }

  bool TrySendNewOrder(trading::Side side, trading::Price price,
                       trading::Qty qty, std::uint64_t now_ns,
                       QuoteUpdateResult& result);
  bool TryCancelLiveSlot(trading::Side side, std::uint64_t now_ns,
                         QuoteUpdateResult& result);

  void SyncSide(trading::Side side, bool target_active,
                trading::Price target_price, trading::Qty target_qty,
                bool target_pair_crossed, std::uint64_t now_ns,
                QuoteUpdateResult& result);

  [[nodiscard]] SequencedReportStatus TrackSequence(std::uint64_t sequence,
                                                    std::uint64_t now_ns);
  bool RequestResend(std::uint64_t begin_sequence,
                     std::uint64_t end_sequence, std::uint64_t now_ns);
  void ResetSlot(trading::Side side) noexcept;
  [[nodiscard]] bool HasRecentTradeId(trading::Side side,
                                      std::uint64_t trade_id) const noexcept;
  void RecordTradeId(trading::Side side, std::uint64_t trade_id) noexcept;

  static constexpr std::size_t kRecentTradeIdCapacity = 8;

  QuoteManagerConfig config_;
  IStrategyTransport& transport_;
  std::uint64_t last_request_id_{0};
  std::array<QuoteSlotSnapshot, 2> slots_{};
  trading::Qty position_{0};
  std::array<std::array<std::uint64_t, kRecentTradeIdCapacity>, 2>
      recent_trade_ids_{};
  std::array<std::size_t, 2> recent_trade_id_pos_{};
  std::array<std::size_t, 2> recent_trade_id_count_{};

  std::uint64_t last_inbound_sequence_{0};
  bool resend_in_flight_{false};
  std::uint64_t resend_begin_sequence_{0};
  std::uint64_t resend_end_sequence_{0};
  RecoveryState recovery_state_{RecoveryState::kNormal};
};

}  // namespace mm
