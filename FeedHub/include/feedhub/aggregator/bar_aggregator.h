#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

#include "trading_common/types.h"

namespace feedhub {

enum class BarPeriod : std::uint8_t {
  k1s,
  k1m,
  k5m,
  k1d,
};

struct TradeTick {
  trading::SymbolId symbol_id{0};
  std::uint64_t timestamp_ns{0};
  trading::Price price{0};
  trading::Qty qty{0};
  bool is_test{false};
};

struct OhlcvBar {
  trading::SymbolId symbol_id{0};
  BarPeriod period{BarPeriod::k1s};
  std::uint64_t start_time_ns{0};
  std::uint64_t end_time_ns{0};
  trading::Price open{0};
  trading::Price high{0};
  trading::Price low{0};
  trading::Price close{0};
  trading::Qty volume{0};
  trading::Price turnover{0};
  bool is_incomplete{false};

  // 返回成交量加权均价；空 K 线返回空值。
  [[nodiscard]] std::optional<double> Vwap() const noexcept;
};

using BarClosedCallback = std::function<void(const OhlcvBar&)>;
using BarObserverId = std::uint64_t;

// 线程安全聚合单一标的的多个 OHLCV 周期。
class BarAggregator {
 public:
  BarAggregator(
      trading::SymbolId symbol_id,
      std::span<const BarPeriod> periods);
  BarAggregator(
      trading::SymbolId symbol_id,
      std::initializer_list<BarPeriod> periods);

  BarAggregator(const BarAggregator&) = delete;
  BarAggregator& operator=(const BarAggregator&) = delete;
  BarAggregator(BarAggregator&&) = delete;
  BarAggregator& operator=(BarAggregator&&) = delete;

  // 处理一笔成交；非法、倒序或会溢出的成交不修改任何周期状态。
  [[nodiscard]] bool OnTrade(const TradeTick& trade);

  // 过滤明显无效成交后逐笔聚合，返回实际接受的成交数。
  [[nodiscard]] std::size_t OnTrades(
      std::span<const TradeTick> trades);

  // 进入恢复状态；当前桶标记不完整，新成交只缓存不聚合。
  void BeginTradeRecovery();

  // 将 WAL 补算成交与实时暂存成交按时间顺序事务性合并。
  [[nodiscard]] bool CompleteTradeRecovery(
      std::span<const TradeTick> recovered_trades);

  // 注册闭合回调，返回可用于注销的非零标识。
  [[nodiscard]] BarObserverId AddBarClosedCallback(
      BarClosedCallback callback);
  bool RemoveBarClosedCallback(BarObserverId observer_id);

  // 将当前未闭合桶标记为不完整，返回受影响周期数。
  std::size_t MarkCurrentBarsIncomplete();

  [[nodiscard]] trading::SymbolId symbol_id() const noexcept;
  [[nodiscard]] bool is_recovering() const;
  [[nodiscard]] std::size_t pending_trade_count() const;

 private:
  struct PeriodState {
    BarPeriod period{BarPeriod::k1s};
    std::uint64_t duration_ns{0};
    std::uint64_t bucket_start_ns{0};
    OhlcvBar bar;
    bool active{false};
  };

  struct Observer {
    BarObserverId id{0};
    BarClosedCallback callback;
  };

  [[nodiscard]] bool ApplyTradeLocked(
      const TradeTick& trade,
      std::vector<PeriodState>* period_states,
      bool* has_last_trade_time,
      std::uint64_t* last_trade_time_ns,
      std::vector<OhlcvBar>* closed_bars) const;

  const trading::SymbolId symbol_id_;
  mutable std::mutex mutex_;
  std::vector<PeriodState> period_states_;
  std::vector<Observer> observers_;
  BarObserverId next_observer_id_{1};
  bool has_last_trade_time_{false};
  std::uint64_t last_trade_time_ns_{0};
  bool recovering_{false};
  std::vector<TradeTick> pending_trades_;
  std::vector<bool> recovery_incomplete_flags_;
};

}  // namespace feedhub
