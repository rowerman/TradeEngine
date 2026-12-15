#include "feedhub/aggregator/bar_aggregator.h"

#include <algorithm>
#include <iterator>
#include <limits>
#include <memory>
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
  if (periods.empty() || periods.size() > kMaxBarPeriods) {
    throw std::invalid_argument("K 线周期数量必须在支持范围内");
  }

  for (const BarPeriod period : periods) {
    const std::uint64_t duration_ns = PeriodDurationNs(period);
    const bool duplicated = std::ranges::any_of(
        period_states_.begin(),
        period_states_.begin() +
            static_cast<std::ptrdiff_t>(period_count_),
        [period](const PeriodState& state) {
          return state.period == period;
        });
    if (duplicated) {
      throw std::invalid_argument("K 线周期不能重复");
    }
    period_states_[period_count_++] = {
        .period = period,
        .duration_ns = duration_ns,
        .bucket_start_ns = 0,
        .bar = {},
        .active = false,
    };
  }
}

BarAggregator::BarAggregator(
    trading::SymbolId symbol_id,
    std::initializer_list<BarPeriod> periods)
    : BarAggregator(symbol_id, std::span<const BarPeriod>(periods)) {}

std::shared_ptr<const BarAggregator::ObserverList>
BarAggregator::LoadObservers() const {
  const auto current = observers_.AcquireRead();
  return *current;
}

void BarAggregator::PublishClosedBars(
    const ClosedBarBatch& closed_bars,
    const ObserverList& observers) {
  for (std::size_t index = 0; index < closed_bars.count; ++index) {
    for (const Observer& observer : observers.observers) {
      (*observer.callback)(closed_bars.bars[index]);
    }
  }
}

bool BarAggregator::OnTrade(const TradeTick& trade) {
  if (!IsBasicValidTrade(trade, symbol_id_)) {
    return false;
  }

  if (recovering_.load(std::memory_order_acquire)) {
    trading::Price trade_amount = 0;
    if ((has_last_trade_time_ &&
         trade.timestamp_ns < last_trade_time_ns_) ||
        (!pending_trades_.empty() &&
         trade.timestamp_ns < pending_trades_.back().timestamp_ns) ||
        !CheckedTradeAmount(trade.price, trade.qty, trade_amount)) {
      return false;
    }
    pending_trades_.push_back(trade);
    pending_trade_count_.store(
        pending_trades_.size(), std::memory_order_release);
    return true;
  }

  ClosedBarBatch closed_bars;
  if (!ApplyTrade(
          trade, period_states_.data(), period_count_,
          &has_last_trade_time_, &last_trade_time_ns_, &closed_bars)) {
    return false;
  }
  if (closed_bars.count == 0) {
    return true;
  }

  const std::shared_ptr<const ObserverList> observers = LoadObservers();
  if (observers) {
    PublishClosedBars(closed_bars, *observers);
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

void BarAggregator::BeginTradeRecovery() {
  if (recovering_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  pending_trades_.clear();
  pending_trade_count_.store(0, std::memory_order_release);
  recovery_incomplete_flags_.fill(false);
  for (std::size_t index = 0; index < period_count_; ++index) {
    PeriodState& state = period_states_[index];
    if (state.active) {
      recovery_incomplete_flags_[index] = state.bar.is_incomplete;
      state.bar.is_incomplete = true;
    }
  }
}

bool BarAggregator::CompleteTradeRecovery(
    std::span<const TradeTick> recovered_trades) {
  if (!recovering_.load(std::memory_order_acquire)) {
    return false;
  }

  const auto original_states = period_states_;
  const auto original_flags = recovery_incomplete_flags_;
  const bool original_has_last = has_last_trade_time_;
  const std::uint64_t original_last_time = last_trade_time_ns_;

  auto rebuilt = original_states;
  for (std::size_t index = 0; index < period_count_; ++index) {
    if (rebuilt[index].active) {
      rebuilt[index].bar.is_incomplete = original_flags[index];
    }
  }

  bool rebuilt_has_last = original_has_last;
  std::uint64_t rebuilt_last_time = original_last_time;
  ClosedBarBatch ignored;
  const auto validate_trade = [&](const TradeTick& trade) {
    ignored.count = 0;
    return ApplyTrade(
        trade, rebuilt.data(), period_count_, &rebuilt_has_last,
        &rebuilt_last_time, &ignored);
  };
  for (const TradeTick& trade : recovered_trades) {
    if (!IsBasicValidTrade(trade, symbol_id_) || !validate_trade(trade)) {
      return false;
    }
  }
  for (const TradeTick& trade : pending_trades_) {
    if (!validate_trade(trade)) {
      return false;
    }
  }

  // 整批补算成功后才提交状态；回调执行前不再持有内部状态锁。
  period_states_ = rebuilt;
  has_last_trade_time_ = rebuilt_has_last;
  last_trade_time_ns_ = rebuilt_last_time;
  std::vector<TradeTick> pending_trades = std::move(pending_trades_);
  pending_trades_.clear();
  pending_trade_count_.store(0, std::memory_order_release);
  recovery_incomplete_flags_.fill(false);
  recovering_.store(false, std::memory_order_release);

  const std::shared_ptr<const ObserverList> observers = LoadObservers();
  if (!observers || observers->observers.empty()) {
    return true;
  }

  auto replay_states = original_states;
  for (std::size_t index = 0; index < period_count_; ++index) {
    if (replay_states[index].active) {
      replay_states[index].bar.is_incomplete = original_flags[index];
    }
  }
  bool replay_has_last = original_has_last;
  std::uint64_t replay_last_time = original_last_time;
  const auto replay_trade = [&](const TradeTick& trade) {
    ClosedBarBatch closed_bars;
    static_cast<void>(ApplyTrade(
        trade, replay_states.data(), period_count_, &replay_has_last,
        &replay_last_time, &closed_bars));
    PublishClosedBars(closed_bars, *observers);
  };
  for (const TradeTick& trade : recovered_trades) {
    replay_trade(trade);
  }
  for (const TradeTick& trade : pending_trades) {
    replay_trade(trade);
  }
  return true;
}

BarObserverId BarAggregator::AddBarClosedCallback(
    BarClosedCallback callback) {
  if (!callback) {
    throw std::invalid_argument("K 线闭合回调不能为空");
  }
  auto stored_callback =
      std::make_shared<BarClosedCallback>(std::move(callback));

  std::lock_guard lock{observer_mutex_};
  const std::shared_ptr<const ObserverList> current = LoadObservers();
  auto next = std::make_shared<ObserverList>();
  if (current) {
    next->observers = current->observers;
  }
  const BarObserverId observer_id = next_observer_id_++;
  next->observers.push_back({
      .id = observer_id,
      .callback = std::move(stored_callback),
  });
  observers_.Update(next);
  return observer_id;
}

bool BarAggregator::RemoveBarClosedCallback(
    BarObserverId observer_id) {
  if (observer_id == 0) {
    return false;
  }

  std::lock_guard lock{observer_mutex_};
  const std::shared_ptr<const ObserverList> current = LoadObservers();
  if (!current) {
    return false;
  }
  const auto observer = std::ranges::find(
      current->observers, observer_id, &Observer::id);
  if (observer == current->observers.end()) {
    return false;
  }

  auto next = std::make_shared<ObserverList>(*current);
  next->observers.erase(
      next->observers.begin() +
      std::distance(current->observers.begin(), observer));
  observers_.Update(next);
  return true;
}

std::size_t BarAggregator::MarkCurrentBarsIncomplete() {
  std::size_t marked = 0;
  for (std::size_t index = 0; index < period_count_; ++index) {
    PeriodState& state = period_states_[index];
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
  return recovering_.load(std::memory_order_acquire);
}

std::size_t BarAggregator::pending_trade_count() const {
  return pending_trade_count_.load(std::memory_order_acquire);
}

bool BarAggregator::ApplyTrade(
    const TradeTick& trade,
    PeriodState* period_states,
    std::size_t period_count,
    bool* has_last_trade_time,
    std::uint64_t* last_trade_time_ns,
    ClosedBarBatch* closed_bars) const {
  if (period_states == nullptr || period_count > kMaxBarPeriods ||
      has_last_trade_time == nullptr ||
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
  for (std::size_t index = 0; index < period_count; ++index) {
    const PeriodState& state = period_states[index];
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

  for (std::size_t index = 0; index < period_count; ++index) {
    PeriodState& state = period_states[index];
    const std::uint64_t bucket_start =
        AlignToPeriod(trade.timestamp_ns, state.duration_ns);
    if (!state.active || bucket_start != state.bucket_start_ns) {
      if (state.active) {
        state.bar.end_time_ns =
            BucketEndNs(state.bucket_start_ns, state.duration_ns);
        closed_bars->bars[closed_bars->count++] = state.bar;
      }
      state.active = false;
    }
  }

  for (std::size_t index = 0; index < period_count; ++index) {
    PeriodState& state = period_states[index];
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
