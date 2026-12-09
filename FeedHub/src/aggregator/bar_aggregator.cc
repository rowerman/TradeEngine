#include "feedhub/aggregator/bar_aggregator.h"

#include <algorithm>
#include <limits>
#include <ranges>
#include <stdexcept>
#include <utility>

namespace feedhub {

namespace {

[[nodiscard]] std::uint64_t PeriodDurationNs(BarPeriod period) {
  constexpr std::uint64_t kSecond = 1'000'000'000ULL;
  switch (period) {
    case BarPeriod::k1s:
      return kSecond;
    case BarPeriod::k1m:
      return 60 * kSecond;
    case BarPeriod::k5m:
      return 300 * kSecond;
    case BarPeriod::k1d:
      return 86'400 * kSecond;
  }
  throw std::invalid_argument("未知 K 线周期");
}

[[nodiscard]] std::uint64_t AlignToPeriod(
    std::uint64_t timestamp_ns,
    std::uint64_t duration_ns) noexcept {
  return timestamp_ns - timestamp_ns % duration_ns;
}

[[nodiscard]] std::uint64_t BucketEndNs(
    std::uint64_t start_time_ns,
    std::uint64_t duration_ns) noexcept {
  constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
  return start_time_ns > kMax - duration_ns
             ? kMax
             : start_time_ns + duration_ns;
}

[[nodiscard]] bool IsBasicValidTrade(
    const TradeTick& trade,
    trading::SymbolId symbol_id) noexcept {
  return trade.symbol_id == symbol_id && !trade.is_test &&
         trade.price > 0 && trade.qty > 0;
}

[[nodiscard]] bool CheckedTradeAmount(
    trading::Price price,
    trading::Qty qty,
    trading::Price& amount) noexcept {
  constexpr trading::Price kMax =
      std::numeric_limits<trading::Price>::max();
  if (price > kMax / qty) {
    return false;
  }
  amount = price * qty;
  return true;
}

}  // namespace

std::optional<double> OhlcvBar::Vwap() const noexcept {
  if (volume <= 0) {
    return std::nullopt;
  }
  return static_cast<double>(turnover) /
         static_cast<double>(volume);
}

BarAggregator::BarAggregator(
    trading::SymbolId symbol_id,
    std::span<const BarPeriod> periods)
    : symbol_id_(symbol_id) {
  if (periods.empty()) {
    throw std::invalid_argument("至少需要配置一个 K 线周期");
  }

  period_states_.reserve(periods.size());
  for (const BarPeriod period : periods) {
    const std::uint64_t duration_ns = PeriodDurationNs(period);
    const bool duplicated = std::ranges::any_of(
        period_states_,
        [period](const PeriodState& state) {
          return state.period == period;
        });
    if (duplicated) {
      throw std::invalid_argument("K 线周期不能重复");
    }
    period_states_.push_back({
        .period = period,
        .duration_ns = duration_ns,
        .bucket_start_ns = 0,
        .bar = {},
        .active = false,
    });
  }
}

BarAggregator::BarAggregator(
    trading::SymbolId symbol_id,
    std::initializer_list<BarPeriod> periods)
    : BarAggregator(symbol_id, std::span<const BarPeriod>(periods)) {}

bool BarAggregator::OnTrade(const TradeTick& trade) {
  if (!IsBasicValidTrade(trade, symbol_id_)) {
    return false;
  }

  std::vector<OhlcvBar> closed_bars;
  std::vector<BarClosedCallback> callbacks;
  {
    std::lock_guard lock{mutex_};
    if (recovering_) {
      trading::Price trade_amount = 0;
      if ((has_last_trade_time_ &&
           trade.timestamp_ns < last_trade_time_ns_) ||
          (!pending_trades_.empty() &&
           trade.timestamp_ns < pending_trades_.back().timestamp_ns) ||
          !CheckedTradeAmount(trade.price, trade.qty, trade_amount)) {
        return false;
      }
      pending_trades_.push_back(trade);
      return true;
    }
    if (!ApplyTradeLocked(
            trade, &period_states_, &has_last_trade_time_,
            &last_trade_time_ns_, &closed_bars)) {
      return false;
    }

    if (!closed_bars.empty()) {
      callbacks.reserve(observers_.size());
      for (const Observer& observer : observers_) {
        callbacks.push_back(observer.callback);
      }
    }
  }

  // 回调在锁外执行，允许观察者安全读取或调整聚合器。
  for (const OhlcvBar& bar : closed_bars) {
    for (const BarClosedCallback& callback : callbacks) {
      callback(bar);
    }
  }
  return true;
}

void BarAggregator::BeginTradeRecovery() {
  std::lock_guard lock{mutex_};
  if (recovering_) {
    return;
  }
  recovering_ = true;
  pending_trades_.clear();
  recovery_incomplete_flags_.assign(period_states_.size(), false);
  for (std::size_t index = 0; index < period_states_.size(); ++index) {
    PeriodState& state = period_states_[index];
    if (state.active) {
      recovery_incomplete_flags_[index] = state.bar.is_incomplete;
      state.bar.is_incomplete = true;
    }
  }
}

bool BarAggregator::CompleteTradeRecovery(
    std::span<const TradeTick> recovered_trades) {
  std::vector<OhlcvBar> closed_bars;
  std::vector<BarClosedCallback> callbacks;
  {
    std::lock_guard lock{mutex_};
    if (!recovering_) {
      return false;
    }

    std::vector<PeriodState> rebuilt = period_states_;
    for (std::size_t index = 0; index < rebuilt.size(); ++index) {
      if (rebuilt[index].active) {
        rebuilt[index].bar.is_incomplete =
            recovery_incomplete_flags_[index];
      }
    }

    bool rebuilt_has_last = has_last_trade_time_;
    std::uint64_t rebuilt_last_time = last_trade_time_ns_;
    const auto apply = [&](const TradeTick& trade) {
      return ApplyTradeLocked(
          trade, &rebuilt, &rebuilt_has_last,
          &rebuilt_last_time, &closed_bars);
    };
    for (const TradeTick& trade : recovered_trades) {
      if (!IsBasicValidTrade(trade, symbol_id_) || !apply(trade)) {
        return false;
      }
    }
    for (const TradeTick& trade : pending_trades_) {
      if (!apply(trade)) {
        return false;
      }
    }

    period_states_ = std::move(rebuilt);
    has_last_trade_time_ = rebuilt_has_last;
    last_trade_time_ns_ = rebuilt_last_time;
    pending_trades_.clear();
    recovery_incomplete_flags_.clear();
    recovering_ = false;
    if (!closed_bars.empty()) {
      callbacks.reserve(observers_.size());
      for (const Observer& observer : observers_) {
        callbacks.push_back(observer.callback);
      }
    }
  }

  for (const OhlcvBar& bar : closed_bars) {
    for (const BarClosedCallback& callback : callbacks) {
      callback(bar);
    }
  }
  return true;
}

std::size_t BarAggregator::OnTrades(
    std::span<const TradeTick> trades) {
  std::size_t accepted = 0;
  auto eligible_trades =
      trades | std::views::filter([this](const TradeTick& trade) {
        return IsBasicValidTrade(trade, symbol_id_);
      });
  for (const TradeTick& trade : eligible_trades) {
    if (OnTrade(trade)) {
      ++accepted;
    }
  }
  return accepted;
}

BarObserverId BarAggregator::AddBarClosedCallback(
    BarClosedCallback callback) {
  if (!callback) {
    throw std::invalid_argument("K 线闭合回调不能为空");
  }

  std::lock_guard lock{mutex_};
  const BarObserverId observer_id = next_observer_id_++;
  observers_.push_back({
      .id = observer_id,
      .callback = std::move(callback),
  });
  return observer_id;
}

bool BarAggregator::RemoveBarClosedCallback(
    BarObserverId observer_id) {
  if (observer_id == 0) {
    return false;
  }

  std::lock_guard lock{mutex_};
  const auto observer = std::ranges::find(
      observers_, observer_id, &Observer::id);
  if (observer == observers_.end()) {
    return false;
  }
  observers_.erase(observer);
  return true;
}

std::size_t BarAggregator::MarkCurrentBarsIncomplete() {
  std::lock_guard lock{mutex_};
  std::size_t marked = 0;
  for (PeriodState& state : period_states_) {
    if (state.active) {
      state.bar.is_incomplete = true;
      ++marked;
    }
  }
  return marked;
}

trading::SymbolId BarAggregator::symbol_id() const noexcept {
  return symbol_id_;
}

bool BarAggregator::is_recovering() const {
  std::lock_guard lock{mutex_};
  return recovering_;
}

std::size_t BarAggregator::pending_trade_count() const {
  std::lock_guard lock{mutex_};
  return pending_trades_.size();
}

bool BarAggregator::ApplyTradeLocked(
    const TradeTick& trade,
    std::vector<PeriodState>* period_states,
    bool* has_last_trade_time,
    std::uint64_t* last_trade_time_ns,
    std::vector<OhlcvBar>* closed_bars) const {
  if (period_states == nullptr || has_last_trade_time == nullptr ||
      last_trade_time_ns == nullptr || closed_bars == nullptr ||
      !IsBasicValidTrade(trade, symbol_id_)) {
    return false;
  }

  trading::Price trade_amount = 0;
  if (!CheckedTradeAmount(trade.price, trade.qty, trade_amount)) {
    return false;
  }
  if (*has_last_trade_time &&
      trade.timestamp_ns < *last_trade_time_ns) {
    return false;
  }

  // 先检查所有将延续的周期，确保异常成交不会造成部分更新。
  for (const PeriodState& state : *period_states) {
    if (!state.active) {
      continue;
    }
    const std::uint64_t bucket_start =
        AlignToPeriod(trade.timestamp_ns, state.duration_ns);
    if (bucket_start != state.bucket_start_ns) {
      continue;
    }
    constexpr trading::Qty kMaxQty =
        std::numeric_limits<trading::Qty>::max();
    constexpr trading::Price kMaxPrice =
        std::numeric_limits<trading::Price>::max();
    if (state.bar.volume > kMaxQty - trade.qty ||
        state.bar.turnover > kMaxPrice - trade_amount) {
      return false;
    }
  }

  for (PeriodState& state : *period_states) {
    const std::uint64_t bucket_start =
        AlignToPeriod(trade.timestamp_ns, state.duration_ns);
    if (!state.active || bucket_start != state.bucket_start_ns) {
      if (state.active) {
        state.bar.end_time_ns =
            BucketEndNs(state.bucket_start_ns, state.duration_ns);
        closed_bars->push_back(state.bar);
      }
      state.active = false;
    }
  }

  for (PeriodState& state : *period_states) {
    const std::uint64_t bucket_start =
        AlignToPeriod(trade.timestamp_ns, state.duration_ns);
    if (!state.active) {
      state.active = true;
      state.bucket_start_ns = bucket_start;
      state.bar = {
          .symbol_id = symbol_id_,
          .period = state.period,
          .start_time_ns = bucket_start,
          .end_time_ns = BucketEndNs(bucket_start, state.duration_ns),
          .open = trade.price,
          .high = trade.price,
          .low = trade.price,
          .close = trade.price,
          .volume = trade.qty,
          .turnover = trade_amount,
          .is_incomplete = false,
      };
    } else {
      state.bar.high = std::max(state.bar.high, trade.price);
      state.bar.low = std::min(state.bar.low, trade.price);
      state.bar.close = trade.price;
      state.bar.volume += trade.qty;
      state.bar.turnover += trade_amount;
    }
  }

  *last_trade_time_ns = trade.timestamp_ns;
  *has_last_trade_time = true;
  return true;
}

}  // namespace feedhub
