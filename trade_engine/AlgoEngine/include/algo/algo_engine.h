#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "algo/child_order_tracker.h"
#include "algo/interfaces.h"
#include "algo/parent_order_manager.h"
#include "algo/timer_wheel.h"
#include "algo/types.h"

namespace algo {

// Extensible parent submission payload; Phase 2 executors consume the fields
// relevant to their strategy (participation_rate for kPov, etc.).
struct ParentSubmitRequest {
  ParentOrderId parent_id{0};
  SymbolId symbol_id{0};
  AccountId account_id{0};
  AlgoType algo_type{AlgoType::kTwap};
  Side side{Side::kBuy};
  Qty total_qty{0};
  Qty lot_size{100};
  // 0 is the "no algo hard limit" sentinel and is exempt from tick alignment;
  // otherwise must be > 0 and tick-aligned.
  Price limit_price{0};
  Price tick_size{kPriceTick};
  // kPov requires finite r in (0, 1). Other algorithms may leave 0.0 unset; a
  // non-zero value must also be finite and in (0, 1).
  double participation_rate{0.0};
  TimestampMs start_ts_ms{0};
  TimestampMs end_ts_ms{0};
};

enum class SubmitStatus : std::uint8_t {
  kAccepted,
  kRejected,
};

struct SubmitResult {
  SubmitStatus status{SubmitStatus::kRejected};
  ParentOrderId parent_id{0};
  std::string reject_reason;
};

// Event-driven runtime coordinator for parent orders and their child orders.
// Owns ParentOrderManager, ChildOrderTracker and the hierarchical timer wheel.
// The injected sender, market data view and clock are non-owning references
// and must outlive the AlgoEngine. Single-threaded and non-copyable.
class AlgoEngine {
 public:
  AlgoEngine(IOrderSender& sender, IMarketDataView& market_data,
             IClock& clock);

  AlgoEngine(const AlgoEngine&) = delete;
  AlgoEngine& operator=(const AlgoEngine&) = delete;
  AlgoEngine(AlgoEngine&&) = delete;
  AlgoEngine& operator=(AlgoEngine&&) = delete;
  ~AlgoEngine() = default;

  // Pre-trade validation plus parent creation. Invalid parameters for a new
  // parent_id are recorded as kRejected (queryable via GetParentState /
  // GetRejectReason). Duplicate parent_id is rejected without overwriting the
  // existing parent or its recorded reject reason.
  SubmitResult SubmitParent(const ParentSubmitRequest& req);

  // Runtime controls. Return false for unknown ids or illegal transitions.
  bool PauseParent(ParentOrderId id);
  bool ResumeParent(ParentOrderId id);
  bool CancelParent(ParentOrderId id);
  // Cancels every known pending/active/paused parent; returns how many
  // transitioned to cancelled/cancelling.
  std::size_t CancelAll();

  // Sends a child order on behalf of a parent. Requires a connected sender and
  // an active parent. If SendNewOrder returns false, the child reservation is
  // rolled back completely and no child record remains.
  bool SubmitChildOrder(ParentOrderId parent_id, Qty qty, Price price,
                        OrderType order_type,
                        ChildOrderId* out_child_id = nullptr);

  // Processes one exchange execution report. Records own fills exactly once
  // per unique (child_id, trade_id) fill and dispatches deferred cancels.
  ReportResult OnOrderReport(const ExecutionReport& report);

  // Restores in-flight child state from snapshots exported before a
  // disconnect, reconstructing the parent's five buckets and advancing the
  // child-id allocator past every recovered id. Atomic on failure.
  bool ImportChildSnapshots(
      ParentOrderId parent_id,
      const std::vector<ChildOrderSnapshot>& snapshots);

  std::size_t OnTimerTick();
  std::size_t OnTimerAdvanceTo(TimestampMs now_ms);

  std::optional<ParentState> GetParentState(ParentOrderId id) const noexcept;
  std::string GetRejectReason(ParentOrderId id) const;
  const ParentOrder* FindParent(ParentOrderId id) const noexcept;
  bool VerifyAllInvariants() const noexcept;

  HierarchicalTimerWheel& TimerWheel() noexcept;
  const ChildOrderTracker& ChildTracker() const noexcept;
  const ParentOrderManager& ParentManager() const noexcept;

 private:
  void RecordRejected(ParentOrderId id, std::string reason);

  IOrderSender& sender_;
  IMarketDataView& market_data_;
  IClock& clock_;
  ParentOrderManager parents_;
  ChildOrderTracker children_;
  HierarchicalTimerWheel timer_wheel_;
  ChildOrderId next_child_id_{1};
  std::vector<ParentOrderId> accepted_parent_ids_;
  std::map<ParentOrderId, std::string> rejected_parents_;
};

}  // namespace algo
