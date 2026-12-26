#pragma once

#include <cstddef>
#include <cstdint>
#include <map>

#include "algo/types.h"

namespace algo {

enum class ResidueReason : std::uint8_t {
  kNone,
  kBuyOddLot,
  kPriceLimit,
};

struct ParentOrderParams {
  ParentOrderId parent_id{};
  SymbolId symbol_id{};
  AccountId account_id{};
  AlgoType algo_type{AlgoType::kTwap};
  Side side{Side::kBuy};
  Qty total_qty{};
  Qty lot_size{100};
  Price limit_price{};  // 0 = no algo hard limit.
  Price tick_size{kPriceTick};
  TimestampMs start_ts_ms{};
  TimestampMs end_ts_ms{};
};

struct ParentOrder {
  ParentOrderId parent_id{};
  SymbolId symbol_id{};
  AccountId account_id{};
  AlgoType algo_type{AlgoType::kTwap};
  Side side{Side::kBuy};
  Qty total_qty{};
  Qty lot_size{100};
  Price limit_price{};
  Price tick_size{kPriceTick};
  TimestampMs start_ts_ms{};
  TimestampMs end_ts_ms{};

  ParentState state{ParentState::kPending};
  ResidueReason residue_reason{ResidueReason::kNone};

  Qty filled_qty{0};
  Qty pending_new_leaves{0};
  Qty live_leaves{0};
  Qty pending_cancel_leaves{0};
  Qty remaining_qty{0};

  Qty ActiveLeaves() const noexcept {
    return pending_new_leaves + live_leaves + pending_cancel_leaves;
  }

  bool CheckInvariant() const noexcept;
};

class ParentOrderManager {
 public:
  explicit ParentOrderManager(bool verify_invariants = true) noexcept;

  bool CreateParent(const ParentOrderParams& params);
  const ParentOrder* Find(ParentOrderId id) const noexcept;
  std::size_t Size() const noexcept;

  // FSM transitions. Illegal transitions return false and leave state intact.
  bool Activate(ParentOrderId id) noexcept;
  bool Reject(ParentOrderId id) noexcept;
  bool Pause(ParentOrderId id) noexcept;
  bool Resume(ParentOrderId id) noexcept;
  bool BeginCancel(ParentOrderId id) noexcept;
  bool Cancel(ParentOrderId id) noexcept;
  bool CompleteWithResidue(ParentOrderId id) noexcept;
  bool TryFinalizeBuyOddLotResidue(ParentOrderId id) noexcept;

  // Slice sizing and residue helpers.
  // For Side::kSell, when remaining_qty < lot_size this returns remaining_qty
  // even if remaining_qty > requested_qty, so the odd-lot tail can be
  // liquidated in one shot.
  Qty ComputeOrderableSlice(ParentOrderId id, Qty requested_qty) const noexcept;
  bool HasBuyOddLotResidue(ParentOrderId id) const noexcept;

  // Five-bucket accounting transitions.
  // Rebuilds buckets from recovered child state; remaining_qty is derived as
  // total_qty minus the four supplied buckets. Fails atomically.
  bool RestoreAccounting(ParentOrderId id, Qty filled_qty,
                         Qty pending_new_leaves, Qty live_leaves,
                         Qty pending_cancel_leaves) noexcept;
  bool ReserveNewChild(ParentOrderId id, Qty qty) noexcept;
  bool RollbackNewChild(ParentOrderId id, Qty qty) noexcept;
  bool OnChildAck(ParentOrderId id, Qty leaves_qty) noexcept;
  bool OnChildNewReject(ParentOrderId id, Qty leaves_qty) noexcept;
  bool OnChildPendingCancel(ParentOrderId id, Qty leaves_qty) noexcept;
  bool OnChildCancelReject(ParentOrderId id, Qty leaves_qty) noexcept;
  bool OnChildCanceled(ParentOrderId id, Qty leaves_qty,
                       ChildState from_state) noexcept;
  bool OnChildFill(ParentOrderId id, Qty exec_qty,
                   ChildState from_state) noexcept;

  bool VerifyAllInvariants() const noexcept;

 private:
  ParentOrder* FindMutable(ParentOrderId id) noexcept;
  static bool TryFinalizeLocked(ParentOrder& order) noexcept;
  bool CommitAccounting(ParentOrder* order, const ParentOrder& next) noexcept;
  bool CommitState(ParentOrder* order, const ParentOrder& next) noexcept;

  std::map<ParentOrderId, ParentOrder> orders_;
  bool verify_invariants_{true};
};

}  // namespace algo
