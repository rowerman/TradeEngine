#include "mm/multi_symbol_mm.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <type_traits>
#include <utility>
#include <variant>

#include "trading_common/fixed_point.h"

namespace mm {

MultiSymbolMarketMaker::SymbolContext::SymbolContext(
    const MultiSymbolConfig& global_config, const SymbolConfig& symbol_config,
    IStrategyTransport& transport)
    : symbol_id(symbol_config.symbol_id),
      book(symbol_config.symbol_id),
      fair_value(symbol_config.fair_value),
      pricer(symbol_config.pricer),
      toxic_flow(symbol_config.toxic_flow),
      quote_manager(
          QuoteManagerConfig{
              .symbol_id = symbol_config.symbol_id,
              .account_id = global_config.account_id,
              .session_id = global_config.session_id,
              .cancel_open_on_complete = symbol_config.cancel_open_on_complete,
              .max_abs_inventory = std::nullopt,
          },
          transport),
      throttler(symbol_config.throttler),
      pnl_tracker(symbol_config.fees) {}

MultiSymbolMarketMaker::MultiSymbolMarketMaker(MultiSymbolConfig config,
                                               IStrategyTransport& transport)
    : config_(std::move(config)),
      transport_(transport),
      kill_switch_(config_.kill_switch) {}

bool MultiSymbolMarketMaker::AddSymbol(const SymbolConfig& config) {
  if (config.symbol_id == 0 ||
      symbols_.find(config.symbol_id) != symbols_.end()) {
    return false;
  }
  auto context =
      std::make_unique<SymbolContext>(config_, config, transport_);
  SymbolContext* raw = context.get();
  symbols_.emplace(config.symbol_id, std::move(context));
  order_.push_back(raw);
  return true;
}

bool MultiSymbolMarketMaker::HasSymbol(
    trading::SymbolId symbol_id) const noexcept {
  return symbols_.find(symbol_id) != symbols_.end();
}

std::size_t MultiSymbolMarketMaker::symbol_count() const noexcept {
  return order_.size();
}

MultiSymbolMarketMaker::SymbolContext* MultiSymbolMarketMaker::Find(
    trading::SymbolId symbol_id) noexcept {
  const auto it = symbols_.find(symbol_id);
  return it == symbols_.end() ? nullptr : it->second.get();
}

const MultiSymbolMarketMaker::SymbolContext* MultiSymbolMarketMaker::Find(
    trading::SymbolId symbol_id) const noexcept {
  const auto it = symbols_.find(symbol_id);
  return it == symbols_.end() ? nullptr : it->second.get();
}

double MultiSymbolMarketMaker::TotalNetPnl() const noexcept {
  double total = 0.0;
  for (const SymbolContext* ctx : order_) {
    total += ctx->pnl_tracker.net_pnl();
  }
  return total;
}

double MultiSymbolMarketMaker::TotalGrossNotional() const noexcept {
  double total = 0.0;
  for (const SymbolContext* ctx : order_) {
    const PnlSnapshot snapshot = ctx->pnl_tracker.snapshot();
    total += std::fabs(static_cast<double>(snapshot.position)) *
             snapshot.mark_price;
  }
  return total;
}

double MultiSymbolMarketMaker::SlotRestingNotional(
    const SymbolContext& ctx, trading::Side side) const noexcept {
  const QuoteSlotSnapshot& slot = ctx.quote_manager.slot(side);
  if (!slot.IsNonTerminal()) {
    return 0.0;
  }
  const trading::Qty qty = ctx.quote_manager.non_terminal_qty(side);
  const std::optional<trading::Price> price =
      ctx.quote_manager.non_terminal_price(side);
  if (qty <= 0 || !price.has_value() || *price <= 0) {
    return 0.0;
  }
  const double term =
      static_cast<double>(qty) * trading::FromFixedPrice(*price);
  return std::isfinite(term) ? term : std::numeric_limits<double>::infinity();
}

double MultiSymbolMarketMaker::TotalCommittedNotional() const noexcept {
  double total = 0.0;
  for (const SymbolContext* ctx : order_) {
    const PnlSnapshot snapshot = ctx->pnl_tracker.snapshot();
    const double position_notional =
        std::fabs(static_cast<double>(snapshot.position)) *
        snapshot.mark_price;
    if (!std::isfinite(position_notional)) {
      return std::numeric_limits<double>::infinity();
    }
    total += position_notional;
    for (const trading::Side side : {trading::Side::kBuy,
                                     trading::Side::kSell}) {
      const double resting = SlotRestingNotional(*ctx, side);
      if (!std::isfinite(resting)) {
        return std::numeric_limits<double>::infinity();
      }
      total += resting;
    }
    if (!std::isfinite(total)) {
      return std::numeric_limits<double>::infinity();
    }
  }
  return total;
}

double MultiSymbolMarketMaker::CurrentMidYuan(
    const SymbolContext& ctx) const noexcept {
  if (ctx.book.IsSynced() && !ctx.book.IsCrossed()) {
    const std::optional<double> mid = ctx.book.MidPrice();
    if (mid.has_value() && std::isfinite(*mid) && *mid > 0.0) {
      const double mid_yuan =
          *mid / static_cast<double>(trading::kPriceScale);
      if (std::isfinite(mid_yuan) && mid_yuan > 0.0) {
        return mid_yuan;
      }
    }
  }
  return ctx.pnl_tracker.snapshot().mark_price;
}

void MultiSymbolMarketMaker::UpdateMarkPrice(SymbolContext& ctx) noexcept {
  if (!ctx.book.IsSynced() || ctx.book.IsCrossed()) {
    return;
  }
  const std::optional<double> mid = ctx.book.MidPrice();
  if (!mid.has_value() || !std::isfinite(*mid) || *mid <= 0.0) {
    return;
  }
  const double mark_yuan = *mid / static_cast<double>(trading::kPriceScale);
  if (!std::isfinite(mark_yuan) || mark_yuan <= 0.0) {
    return;
  }
  ctx.pnl_tracker.OnMarkPrice(mark_yuan);
}

void MultiSymbolMarketMaker::OnBookChanged(SymbolContext& ctx,
                                           std::uint64_t now_ns) noexcept {
  const TopOfBook top = ctx.book.Top();
  ctx.toxic_flow.OnBookUpdate(top, now_ns);
  ctx.last_fair_value = ctx.fair_value.Update(top, now_ns);
  UpdateMarkPrice(ctx);
}

void MultiSymbolMarketMaker::EvaluateAggregateBookState(
    std::uint64_t now_ns) {
  bool any_synced = false;
  bool all_synced = true;
  bool any_crossed = false;
  for (const SymbolContext* ctx : order_) {
    if (!ctx->ever_synced) {
      continue;
    }
    any_synced = true;
    if (!ctx->book.IsSynced()) {
      all_synced = false;
    }
    if (ctx->book.IsCrossed()) {
      any_crossed = true;
    }
  }
  if (any_synced) {
    (void)kill_switch_.OnBookState(all_synced, any_crossed, now_ns);
  }
}

void MultiSymbolMarketMaker::CheckAggregateKillSwitch(std::uint64_t now_ns) {
  bool tripped = kill_switch_.OnPnlUpdate(TotalNetPnl(), now_ns);
  EvaluateAggregateBookState(now_ns);
  if (tripped || kill_switch_.is_tripped()) {
    (void)CancelAllSymbols(now_ns);
  }
}

void MultiSymbolMarketMaker::OnMarketData(
    const gateway::wire::MarketDataMessage& message, std::uint64_t sequence,
    std::uint64_t now_ns) {
  const std::uint64_t message_ts = std::visit(
      [](const auto& value) { return value.timestamp_ns; }, message);
  const std::uint64_t feed_ts = std::max(now_ns, message_ts);
  if (feed_ts > global_last_feed_ns_) {
    global_last_feed_ns_ = feed_ts;
  }

  if (std::holds_alternative<gateway::wire::MarketHeartbeatMessage>(message)) {
    for (SymbolContext* ctx : order_) {
      (void)ctx->book.OnMarketData(message, sequence);
    }
    return;
  }

  bool has_symbol = false;
  trading::SymbolId message_symbol = 0;
  std::visit(
      [&](const auto& value) {
        using Message = std::decay_t<decltype(value)>;
        if constexpr (!std::is_same_v<Message,
                                      gateway::wire::MarketHeartbeatMessage>) {
          has_symbol = true;
          message_symbol = value.symbol_id;
        }
      },
      message);
  if (!has_symbol) {
    return;
  }

  const bool is_delta =
      std::holds_alternative<gateway::wire::LevelDeltaMessage>(message);
  const bool is_trade =
      std::holds_alternative<gateway::wire::TradeMessage>(message);

  if (!is_delta && !is_trade) {
    SymbolContext* ctx = Find(message_symbol);
    if (ctx == nullptr) {
      return;
    }
    const bool is_end =
        std::holds_alternative<gateway::wire::SnapshotEndMessage>(message);
    const MirrorStatus status = ctx->book.OnMarketData(message, sequence);
    if (is_end && status == MirrorStatus::kOk && ctx->book.IsSynced()) {
      ctx->ever_synced = true;
      OnBookChanged(*ctx, now_ns);
    } else if (ctx->book.IsSynced()) {
      ctx->ever_synced = true;
    }
    CheckAggregateKillSwitch(now_ns);
    return;
  }

  SymbolContext* matching = nullptr;
  bool book_abnormal = false;
  for (SymbolContext* ctx : order_) {
    const MirrorStatus status = ctx->book.OnMarketData(message, sequence);
    if (ctx->ever_synced &&
        (status == MirrorStatus::kSequenceGap || !ctx->book.IsSynced() ||
         ctx->book.IsCrossed())) {
      book_abnormal = true;
    }
    if (ctx->symbol_id != message_symbol) {
      continue;
    }
    matching = ctx;
    if (!ctx->book.IsSynced()) {
      continue;
    }
    ctx->ever_synced = true;
    if (is_delta) {
      if (status == MirrorStatus::kOk ||
          status == MirrorStatus::kCrossedBook) {
        OnBookChanged(*ctx, now_ns);
      }
    } else if (status == MirrorStatus::kOk) {
      if (const auto* trade =
              std::get_if<gateway::wire::TradeMessage>(&message)) {
        ctx->toxic_flow.OnTrade(*trade);
      }
      UpdateMarkPrice(*ctx);
    }
  }
  if (matching != nullptr || book_abnormal) {
    CheckAggregateKillSwitch(now_ns);
  }
}

bool MultiSymbolMarketMaker::TrackSessionSequence(std::uint64_t sequence,
                                                  std::uint64_t now_ns) {
  if (recovery_state_ == RecoveryState::kDisconnected) {
    return false;
  }
  if (sequence == 0) {
    return true;
  }
  if (sequence <= last_inbound_sequence_) {
    return false;
  }
  if (sequence - last_inbound_sequence_ > 1) {
    if (!resend_in_flight_) {
      const gateway::wire::ResendRequestMessage request{
          .session_id = config_.session_id,
          .begin_sequence = last_inbound_sequence_ + 1,
          .end_sequence = sequence - 1,
          .timestamp_ns = now_ns,
      };
      if (transport_.SendResendRequest(request)) {
        resend_in_flight_ = true;
        resend_end_sequence_ = sequence - 1;
        recovery_state_ = RecoveryState::kResending;
      }
    }
    return false;
  }
  last_inbound_sequence_ = sequence;
  if (resend_in_flight_ && last_inbound_sequence_ >= resend_end_sequence_) {
    resend_in_flight_ = false;
    resend_end_sequence_ = 0;
    recovery_state_ = RecoveryState::kNormal;
  }
  return true;
}

void MultiSymbolMarketMaker::OnExecReport(
    const gateway::wire::ExecReportMessage& report, std::uint64_t sequence,
    std::uint64_t now_ns) {
  if (!TrackSessionSequence(sequence, now_ns)) {
    return;
  }
  SymbolContext* ctx = Find(report.symbol_id);
  if (ctx == nullptr) {
    return;
  }
  const trading::Qty prev_pos = ctx->quote_manager.position();
  const QuoteSlotSnapshot prev_bid =
      ctx->quote_manager.slot(trading::Side::kBuy);
  const QuoteSlotSnapshot prev_ask =
      ctx->quote_manager.slot(trading::Side::kSell);
  const SequencedReportStatus status =
      ctx->quote_manager.OnExecReport(report, 0, now_ns);
  if (status != SequencedReportStatus::kApplied) {
    return;
  }
  const auto cancel_transitioned =
      [](const QuoteSlotSnapshot& before,
         const QuoteSlotSnapshot& after) {
        return after.state == QuoteSlotState::kPendingCancel &&
               after.cancel_request_id != 0 &&
               (before.state != QuoteSlotState::kPendingCancel ||
                before.cancel_request_id != after.cancel_request_id);
      };
  if (cancel_transitioned(prev_bid,
                          ctx->quote_manager.slot(trading::Side::kBuy))) {
    ctx->throttler.RecordCancel(now_ns);
  }
  if (cancel_transitioned(prev_ask,
                          ctx->quote_manager.slot(trading::Side::kSell))) {
    ctx->throttler.RecordCancel(now_ns);
  }
  if (report.exec_type == gateway::wire::ExecType::kAck) {
    kill_switch_.OnOrderAccepted();
  } else if (report.exec_type == gateway::wire::ExecType::kFill &&
             report.exec_qty > 0 &&
             ctx->quote_manager.position() != prev_pos) {
    ctx->pnl_tracker.OnFill(report.side, report.exec_price, report.exec_qty,
                            LiquidityRole::kMaker, CurrentMidYuan(*ctx));
  }
  if (kill_switch_.OnPnlUpdate(TotalNetPnl(), now_ns)) {
    (void)CancelAllSymbols(now_ns);
  }
}

void MultiSymbolMarketMaker::OnReject(const gateway::wire::RejectMessage& reject,
                                      std::uint64_t sequence,
                                      std::uint64_t now_ns) {
  if (!TrackSessionSequence(sequence, now_ns)) {
    return;
  }
  SymbolContext* ctx = Find(reject.symbol_id);
  if (ctx == nullptr) {
    return;
  }
  const SequencedReportStatus status =
      ctx->quote_manager.OnReject(reject, 0, now_ns);
  if (status != SequencedReportStatus::kApplied) {
    return;
  }
  if (kill_switch_.OnOrderReject(now_ns)) {
    (void)CancelAllSymbols(now_ns);
  }
}

QuoteUpdateResult MultiSymbolMarketMaker::StepSymbol(
    trading::SymbolId symbol_id, std::uint64_t now_ns) {
  SymbolContext* ctx = Find(symbol_id);
  if (ctx == nullptr) {
    return QuoteUpdateResult{};
  }

  QuoteUpdateResult result;
  const auto record_quote_state = [&]() {
    const bool active_resting =
        ctx->quote_manager.slot(trading::Side::kBuy).IsNonTerminal() ||
        ctx->quote_manager.slot(trading::Side::kSell).IsNonTerminal();
    ctx->pnl_tracker.OnQuoteState(active_resting, now_ns);
  };

  const bool tripped = kill_switch_.OnPnlUpdate(TotalNetPnl(), now_ns);
  EvaluateAggregateBookState(now_ns);
  if (tripped || kill_switch_.is_tripped()) {
    record_quote_state();
    (void)CancelAllSymbols(now_ns);
    return result;
  }

  const std::uint64_t max_feed_stale_ns =
      config_.kill_switch.max_feed_stale_ns;
  if (!ctx->book.IsSynced() || ctx->book.IsCrossed() ||
      (max_feed_stale_ns > 0 &&
       ctx->book.IsStale(now_ns, max_feed_stale_ns)) ||
      recovery_state_ != RecoveryState::kNormal ||
      !ctx->quote_manager.IsReadyToQuote()) {
    record_quote_state();
    return result;
  }

  const FairValueEstimate& estimate = ctx->last_fair_value;
  if (!estimate.valid ||
      (config_.require_fair_value_warmup && !estimate.warmed_up)) {
    record_quote_state();
    return result;
  }

  const ToxicFlowSignal toxic = ctx->toxic_flow.signal();
  const auto cancel_side_exempt = [&](trading::Side side) {
    if (!ctx->quote_manager.slot(side).IsNonTerminal()) {
      return;
    }
    const QuoteUpdateResult cancelled =
        ctx->quote_manager.CancelSide(side, now_ns);
    if (cancelled.sent_bid_cancel) {
      result.sent_bid_cancel = true;
      ctx->throttler.RecordCancel(now_ns);
    }
    if (cancelled.sent_ask_cancel) {
      result.sent_ask_cancel = true;
      ctx->throttler.RecordCancel(now_ns);
    }
  };
  if (toxic.pull_bid) {
    cancel_side_exempt(trading::Side::kBuy);
  }
  if (toxic.pull_ask) {
    cancel_side_exempt(trading::Side::kSell);
  }

  const AsQuoteOutput quote = ctx->pricer.ComputeQuote(
      estimate.fair_value, estimate.variance_per_sec,
      ctx->pnl_tracker.position(), toxic.extra_spread_bps,
      ctx->quote_manager.non_terminal_qty(trading::Side::kBuy),
      ctx->quote_manager.non_terminal_qty(trading::Side::kSell));
  if (!quote.valid) {
    record_quote_state();
    return result;
  }

  QuoteTarget target;
  if (!toxic.pull_bid && quote.bid_qty > 0 && quote.bid_price > 0) {
    target.bid_price = quote.bid_price;
    target.bid_qty = quote.bid_qty;
  }
  if (!toxic.pull_ask && quote.ask_qty > 0 && quote.ask_price > 0) {
    target.ask_price = quote.ask_price;
    target.ask_qty = quote.ask_qty;
  }

  bool bid_suppressed_by_notional = false;
  bool ask_suppressed_by_notional = false;
  if (std::isfinite(config_.max_total_notional) &&
      config_.max_total_notional > 0.0) {
    double total_notional = TotalCommittedNotional();
    const trading::Qty position = ctx->pnl_tracker.position();
    const double abs_position =
        std::fabs(static_cast<double>(position));
    const auto check_side = [&](trading::Side side,
                                std::optional<trading::Price>& price,
                                trading::Qty& qty, bool& suppressed)
        -> std::optional<double> {
      if (!price.has_value() || qty <= 0) {
        return std::nullopt;
      }
      const double slot_notional = SlotRestingNotional(*ctx, side);
      const double base = total_notional - slot_notional;
      if (!std::isfinite(total_notional) || !std::isfinite(slot_notional) ||
          !std::isfinite(base)) {
        price.reset();
        qty = 0;
        suppressed = true;
        return std::nullopt;
      }
      const bool reducing =
          (side == trading::Side::kSell && position > 0) ||
          (side == trading::Side::kBuy && position < 0);
      double check_qty = static_cast<double>(qty);
      if (reducing) {
        check_qty = std::max(0.0, check_qty - abs_position);
      }
      if (check_qty <= 0.0) {
        return 0.0;
      }
      const double add_notional =
          check_qty * trading::FromFixedPrice(*price);
      if (!std::isfinite(add_notional) ||
          base + add_notional > config_.max_total_notional) {
        price.reset();
        qty = 0;
        suppressed = true;
        return std::nullopt;
      }
      return add_notional;
    };
    const std::optional<double> buy_add = check_side(
        trading::Side::kBuy, target.bid_price, target.bid_qty,
        bid_suppressed_by_notional);
    if (buy_add.has_value()) {
      total_notional = total_notional -
                       SlotRestingNotional(*ctx, trading::Side::kBuy) +
                       *buy_add;
    }
    (void)check_side(trading::Side::kSell, target.ask_price, target.ask_qty,
                     ask_suppressed_by_notional);
  }

  const auto throttle_live_side = [&](trading::Side side,
                                      std::optional<trading::Price>& price,
                                      trading::Qty& qty,
                                      bool suppressed_by_notional) {
    const QuoteSlotSnapshot& slot = ctx->quote_manager.slot(side);
    if (slot.state != QuoteSlotState::kLive || slot.cancel_requested) {
      return;
    }
    const bool target_active = price.has_value() && qty > 0;
    const bool needs_change =
        !target_active || *price != slot.price || qty != slot.qty;
    if (!needs_change) {
      return;
    }
    const CancelPriority priority =
        suppressed_by_notional ? CancelPriority::kInventoryReducing
                               : CancelPriority::kRoutineQuote;
    const ThrottleDecision decision =
        target_active
            ? ctx->throttler.CheckCancelOrReprice(
                  slot.price, *price, now_ns, priority)
            : ctx->throttler.CheckCancel(now_ns, priority);
    if (decision == ThrottleDecision::kAllow ||
        decision == ThrottleDecision::kAllowExempt) {
      return;
    }
    price = slot.price;
    qty = slot.qty;
  };
  throttle_live_side(trading::Side::kBuy, target.bid_price, target.bid_qty,
                     bid_suppressed_by_notional);
  throttle_live_side(trading::Side::kSell, target.ask_price, target.ask_qty,
                     ask_suppressed_by_notional);

  const QuoteUpdateResult update =
      ctx->quote_manager.UpdateQuotes(target, now_ns);
  if (update.sent_bid_new) {
    ctx->throttler.RecordNewOrder(now_ns);
  }
  if (update.sent_ask_new) {
    ctx->throttler.RecordNewOrder(now_ns);
  }
  if (update.sent_bid_cancel) {
    ctx->throttler.RecordCancel(now_ns);
  }
  if (update.sent_ask_cancel) {
    ctx->throttler.RecordCancel(now_ns);
  }
  result.sent_bid_new = result.sent_bid_new || update.sent_bid_new;
  result.sent_bid_cancel = result.sent_bid_cancel || update.sent_bid_cancel;
  result.sent_ask_new = result.sent_ask_new || update.sent_ask_new;
  result.sent_ask_cancel = result.sent_ask_cancel || update.sent_ask_cancel;
  result.blocked_self_trade_bid =
      result.blocked_self_trade_bid || update.blocked_self_trade_bid;
  result.blocked_self_trade_ask =
      result.blocked_self_trade_ask || update.blocked_self_trade_ask;
  result.blocked_inventory_limit_bid =
      result.blocked_inventory_limit_bid || update.blocked_inventory_limit_bid;
  result.blocked_inventory_limit_ask =
      result.blocked_inventory_limit_ask || update.blocked_inventory_limit_ask;

  record_quote_state();
  return result;
}

std::size_t MultiSymbolMarketMaker::StepAll(std::uint64_t now_ns) {
  bool tripped = kill_switch_.OnPnlUpdate(TotalNetPnl(), now_ns);
  if (!tripped && !order_.empty()) {
    tripped = kill_switch_.OnFeedCheck(global_last_feed_ns_, now_ns);
  }
  EvaluateAggregateBookState(now_ns);
  if (tripped || kill_switch_.is_tripped()) {
    for (SymbolContext* ctx : order_) {
      const bool active_resting =
          ctx->quote_manager.slot(trading::Side::kBuy).IsNonTerminal() ||
          ctx->quote_manager.slot(trading::Side::kSell).IsNonTerminal();
      ctx->pnl_tracker.OnQuoteState(active_resting, now_ns);
    }
    return CancelAllSymbols(now_ns);
  }

  std::size_t stepped = 0;
  for (SymbolContext* ctx : order_) {
    (void)StepSymbol(ctx->symbol_id, now_ns);
    ++stepped;
    if (kill_switch_.is_tripped()) {
      for (SymbolContext* pending : order_) {
        const bool active_resting =
            pending->quote_manager.slot(trading::Side::kBuy).IsNonTerminal() ||
            pending->quote_manager.slot(trading::Side::kSell).IsNonTerminal();
        pending->pnl_tracker.OnQuoteState(active_resting, now_ns);
      }
      return CancelAllSymbols(now_ns);
    }
  }
  return stepped;
}

std::size_t MultiSymbolMarketMaker::CancelAllSymbols(std::uint64_t now_ns) {
  std::size_t canceled_symbols = 0;
  for (SymbolContext* ctx : order_) {
    const bool active =
        ctx->quote_manager.slot(trading::Side::kBuy).IsNonTerminal() ||
        ctx->quote_manager.slot(trading::Side::kSell).IsNonTerminal();
    QuoteUpdateResult result;
    if (kill_switch_.is_tripped()) {
      result = kill_switch_.EnforceOnQuoteManager(
          ctx->quote_manager, &ctx->throttler, now_ns);
    } else {
      result = ctx->quote_manager.CancelAll(now_ns);
      if (result.sent_bid_cancel) {
        ctx->throttler.RecordCancel(now_ns);
      }
      if (result.sent_ask_cancel) {
        ctx->throttler.RecordCancel(now_ns);
      }
    }
    if (active || result.sent_bid_cancel || result.sent_ask_cancel) {
      ++canceled_symbols;
    }
  }
  return canceled_symbols;
}

bool MultiSymbolMarketMaker::TripKillSwitch(std::uint64_t now_ns) {
  const bool tripped = kill_switch_.TripManual(now_ns);
  (void)CancelAllSymbols(now_ns);
  return tripped;
}

void MultiSymbolMarketMaker::ResetKillSwitch() noexcept {
  kill_switch_.ManualReset();
}

void MultiSymbolMarketMaker::CompleteResend(std::uint64_t) noexcept {
  resend_in_flight_ = false;
  resend_end_sequence_ = 0;
  recovery_state_ = RecoveryState::kNormal;
}

GlobalRiskSnapshot MultiSymbolMarketMaker::global_risk() const noexcept {
  GlobalRiskSnapshot risk;
  for (const SymbolContext* ctx : order_) {
    const PnlSnapshot snapshot = ctx->pnl_tracker.snapshot();
    risk.total_net_pnl += snapshot.net_pnl;
    risk.total_realized_pnl += snapshot.realized_pnl;
    risk.total_unrealized_pnl += snapshot.unrealized_pnl;
    risk.total_fees += snapshot.total_fees;
    risk.total_gross_notional +=
        std::fabs(static_cast<double>(snapshot.position)) *
        snapshot.mark_price;
  }
  risk.kill_switch_tripped = kill_switch_.is_tripped();
  risk.kill_switch_reason = kill_switch_.reason();
  risk.symbol_count = order_.size();
  return risk;
}

const PositionAndPnlTracker* MultiSymbolMarketMaker::pnl_tracker(
    trading::SymbolId symbol_id) const noexcept {
  const SymbolContext* ctx = Find(symbol_id);
  return ctx == nullptr ? nullptr : &ctx->pnl_tracker;
}

const QuoteManager* MultiSymbolMarketMaker::quote_manager(
    trading::SymbolId symbol_id) const noexcept {
  const SymbolContext* ctx = Find(symbol_id);
  return ctx == nullptr ? nullptr : &ctx->quote_manager;
}

const LocalBookMirror* MultiSymbolMarketMaker::book(
    trading::SymbolId symbol_id) const noexcept {
  const SymbolContext* ctx = Find(symbol_id);
  return ctx == nullptr ? nullptr : &ctx->book;
}

}  // namespace mm
