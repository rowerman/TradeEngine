#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

#include "gateway/protocol/md_wire.h"
#include "gateway/protocol/order_wire.h"
#include "mm/as_pricer.h"
#include "mm/cancel_throttler.h"
#include "mm/fair_value.h"
#include "mm/kill_switch.h"
#include "mm/local_book_mirror.h"
#include "mm/pnl_tracker.h"
#include "mm/quote_manager.h"
#include "mm/toxic_flow_detector.h"
#include "mm/transport.h"
#include "trading_common/types.h"

namespace mm {

struct MultiSymbolConfig {
  std::uint64_t account_id{0};
  std::uint64_t session_id{0};
  // Global gross capital limit in yuan; <= 0 disables.
  double max_total_notional{0.0};
  KillSwitchConfig kill_switch{};
  // If true, wait until FairValueEstimator::IsWarmedUp() before quoting.
  bool require_fair_value_warmup{false};
};

struct SymbolConfig {
  trading::SymbolId symbol_id{0};
  FairValueConfig fair_value{};
  AsPricerConfig pricer{};
  ToxicFlowConfig toxic_flow{};
  CancelThrottlerConfig throttler{};
  PnlFeeConfig fees{};
  bool cancel_open_on_complete{false};
};

struct GlobalRiskSnapshot {
  double total_net_pnl{0.0};
  double total_realized_pnl{0.0};
  double total_unrealized_pnl{0.0};
  double total_fees{0.0};
  // Sum across symbols of |position| * mark_price.
  double total_gross_notional{0.0};
  bool kill_switch_tripped{false};
  KillSwitchReason kill_switch_reason{KillSwitchReason::kNone};
  std::size_t symbol_count{0};
};

// Single-threaded shard scheduler running independent market-making state
// machines per symbol with a shared kill switch and global capital limit.
class MultiSymbolMarketMaker {
 public:
  MultiSymbolMarketMaker(MultiSymbolConfig config,
                         IStrategyTransport& transport);

  // Returns false if symbol_id == 0 or the symbol is already registered.
  bool AddSymbol(const SymbolConfig& config);
  [[nodiscard]] bool HasSymbol(trading::SymbolId symbol_id) const noexcept;
  [[nodiscard]] std::size_t symbol_count() const noexcept;

  void OnMarketData(const gateway::wire::MarketDataMessage& message,
                    std::uint64_t sequence, std::uint64_t now_ns);
  void OnExecReport(const gateway::wire::ExecReportMessage& report,
                    std::uint64_t sequence, std::uint64_t now_ns);
  void OnReject(const gateway::wire::RejectMessage& reject,
                std::uint64_t sequence, std::uint64_t now_ns);

  [[nodiscard]] QuoteUpdateResult StepSymbol(
      trading::SymbolId symbol_id, std::uint64_t now_ns);
  // Evaluates global kill switch and steps all symbols in insertion order.
  // Returns the number of symbols stepped, or the number of symbols canceled
  // if the kill switch trips before or during the pass.
  std::size_t StepAll(std::uint64_t now_ns);
  std::size_t CancelAllSymbols(std::uint64_t now_ns);
  bool TripKillSwitch(std::uint64_t now_ns);
  void ResetKillSwitch() noexcept;
  void CompleteResend(std::uint64_t now_ns) noexcept;
  [[nodiscard]] RecoveryState recovery_state() const noexcept {
    return recovery_state_;
  }

  [[nodiscard]] GlobalRiskSnapshot global_risk() const noexcept;
  [[nodiscard]] const KillSwitchGuard& kill_switch() const noexcept {
    return kill_switch_;
  }
  [[nodiscard]] const PositionAndPnlTracker* pnl_tracker(
      trading::SymbolId symbol_id) const noexcept;
  [[nodiscard]] const QuoteManager* quote_manager(
      trading::SymbolId symbol_id) const noexcept;
  [[nodiscard]] const LocalBookMirror* book(
      trading::SymbolId symbol_id) const noexcept;

 private:
  struct SymbolContext {
    SymbolContext(const MultiSymbolConfig& global_config,
                  const SymbolConfig& symbol_config,
                  IStrategyTransport& transport);

    trading::SymbolId symbol_id{0};
    LocalBookMirror book;
    FairValueEstimator fair_value;
    FairValueEstimate last_fair_value{};
    AvellanedaStoikovPricer pricer;
    ToxicFlowDetector toxic_flow;
    QuoteManager quote_manager;
    CancelRateThrottler throttler;
    PositionAndPnlTracker pnl_tracker;
    bool ever_synced{false};
  };

  [[nodiscard]] SymbolContext* Find(trading::SymbolId symbol_id) noexcept;
  [[nodiscard]] const SymbolContext* Find(
      trading::SymbolId symbol_id) const noexcept;
  [[nodiscard]] double TotalNetPnl() const noexcept;
  [[nodiscard]] double TotalGrossNotional() const noexcept;
  [[nodiscard]] double TotalCommittedNotional() const noexcept;
  [[nodiscard]] double SlotRestingNotional(const SymbolContext& ctx,
                                           trading::Side side) const noexcept;
  [[nodiscard]] double CurrentMidYuan(const SymbolContext& ctx) const noexcept;
  void UpdateMarkPrice(SymbolContext& ctx) noexcept;
  void OnBookChanged(SymbolContext& ctx, std::uint64_t now_ns) noexcept;
  void EvaluateAggregateBookState(std::uint64_t now_ns);
  void CheckAggregateKillSwitch(std::uint64_t now_ns);
  [[nodiscard]] bool TrackSessionSequence(std::uint64_t sequence,
                                          std::uint64_t now_ns);

  MultiSymbolConfig config_;
  IStrategyTransport& transport_;
  KillSwitchGuard kill_switch_;
  std::unordered_map<trading::SymbolId, std::unique_ptr<SymbolContext>>
      symbols_;
  std::vector<SymbolContext*> order_;
  std::uint64_t global_last_feed_ns_{0};
  std::uint64_t last_inbound_sequence_{0};
  bool resend_in_flight_{false};
  std::uint64_t resend_end_sequence_{0};
  RecoveryState recovery_state_{RecoveryState::kNormal};
};

}  // namespace mm
