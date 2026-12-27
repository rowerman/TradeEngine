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
};

struct QuoteUpdateResult {
  bool sent_bid_new{false};
  bool sent_bid_cancel{false};
  bool sent_ask_new{false};
  bool sent_ask_cancel{false};
  bool blocked_self_trade_bid{false};
  bool blocked_self_trade_ask{false};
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

  [[nodiscard]] QuoteUpdateResult CancelSide(trading::Side side,
                                             std::uint64_t now_ns);
  [[nodiscard]] QuoteUpdateResult CancelAll(std::uint64_t now_ns);

  [[nodiscard]] const QuoteSlotSnapshot& slot(trading::Side side) const noexcept;
  [[nodiscard]] trading::Qty non_terminal_qty(trading::Side side) const noexcept;
  [[nodiscard]] std::optional<trading::Price> non_terminal_price(
      trading::Side side) const noexcept;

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

  QuoteManagerConfig config_;
  IStrategyTransport& transport_;
  std::uint64_t last_request_id_{0};
  std::array<QuoteSlotSnapshot, 2> slots_{};
};

}  // namespace mm
