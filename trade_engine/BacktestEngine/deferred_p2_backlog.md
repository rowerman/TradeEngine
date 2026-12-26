# BacktestEngine Deferred P2 Backlog

记录 `Gemini Helium (High)` 独立审查中发现但不阻塞单个 Feature 提交的 **P2** 改进项。已在 Phase 4 结束后完成可落地项的集中清理与回归验证（`debug` 173/173、`asan-ubsan` 173/173、`tsan` 8/8、`cross-check` 3/3 全部通过）。

## Phase 0（F0.1 / F0.2）

- [ ] **F0.1 / CMakePresets 可移植性（延后）**：`CMakePresets.json` 的 `CMAKE_TOOLCHAIN_FILE` 假设环境变量 `VCPKG_ROOT` 已定义（与 `AlgoEngine/CMakePresets.json` 保持一致）。
- [ ] **F0.1 / `$<INSTALL_INTERFACE:include>`（延后）**：`CMakeLists.txt` 声明了 install interface 但暂无对应 `install()`/export 规则（与 `AlgoEngine/CMakeLists.txt` 保持一致）。
- [ ] **F0.2 / `IStrategyContext` 只读账户视图（延后）**：后续策略有直接查询需求时可补充 `AvailableCash()`、`SellableQty(symbol)`、`TotalQty(symbol)`、`TotalEquity()`。
- [ ] **F0.2 / `sizeof(Event)` 与堆交换开销（延后）**：`kMaxBookDepth = 10` 后内联 `sizeof(Event) == 376B`；当前 F4.2 实测单核回放达 **12.24 M ticks/sec**（远超 `>= 1M/s` 目标），暂无瓶颈。
- [ ] **F0.2 / `PriorityForPayload` 防误配辅助函数（延后）**：后续接入统一引擎循环时可提供 typed `Push` 重载。
- [ ] **F0.2 / `OrderUpdateEvent` 字段与终态语义（延后）**：后续按需补充 `side`/`avg_fill_price`。
- [ ] **F0.2 / `RejectReason` 与 `trading::RejectReason` 对齐（延后）**：`backtest::RejectReason` 与 `trading_common/events.h` 当前保持解耦。
- [ ] **F0.2 / 测试小项（延后）**：`MockStrategyContext::SubmitOrder` 覆盖 `submit_ts_ns` 及 `DefaultCallbacksAllowMinimalStrategy` 调用 `OnPreOpen`。
- [ ] **F0.2 / 日内涨跌停状态来源（已完成）**：已由 F1.4 `PriceLimitBounds` 统一建模。

## Phase 1（F1.1 – F1.4）

- [x] **F1.1 / `DailyBarSourceAdapter::source_` 生命周期注释**
- [x] **F1.1 / `BinaryTickRecord` 端序静态断言**（`static_assert(std::endian::native == std::endian::little)`）
- [x] **F1.1 / `CsvBarFeed` 消除逐行堆分配**（固定 `std::array<std::string_view, 10>` + 复用 `line_buf_`）
- [x] **F1.1 / `SymbolCodeMap::Register` 异常回滚**（透明哈希 lookup 可按需延后）
- [x] **F1.1 / `DailyBarSourceAdapter` 校验 `bar.stock_code`**
- [x] **F1.1 / `WriteBinaryTickFile` 批量连续写入**（含字节数溢出防护）
- [ ] **F1.1 / `data_feed_test.cc` 额外边界测试与显式 include（延后）**
- [x] **F1.2 / `MultiSymbolMerger` eager refill 错误可见时机文档**
- [x] **F1.2 / `ImmutableMarketDataset` 消除双次 O(N) 校验**（私有 `ValidatedTag` 构造函数）
- [ ] **F1.2 / `multi_symbol_merger_test.cc` 额外覆盖（延后）**
- [ ] **F1.3 / `latency_model_test.cc` 额外边界测试（延后）**
- [x] **F1.3 / `submitted_symbols_` 生命周期（到达即移除）、`try_emplace` 与接口注释**
- [ ] **F1.3 / `RejectReason` 区分 `kTooLateToCancel` / 到达前重复撤单（延后）**
- [x] **F1.4 / `FeeBreakdown::TotalFee()` 求和溢出保护**（`UInt128` `FitsPrice`）
- [x] **F1.4 / `min_commission` 与 `rounding_unit` 向上对齐**（含溢出校验）
- [x] **F1.4 / `OrderFeeState` 校验 `side` 一致性**
- [x] **F1.4 / 涨跌停异常输入防护与移除未使用 `Int128` alias**（`bar_high < bar_low`、`exec_price <= 0`、`kIOC`/`kFOK` 注释）
- [x] **F1.4 / 测试命名修正**（`FourTrillionYuanSellBeatsUInt64IntermediateOverflow`）

## Phase 2（F2.1 – F2.4）

- [x] **F2.1 / `L2QueueMatcher` symbol 不匹配保护**（`ProcessNewOrder` / `OnBookSnapshot`）
- [x] **F2.1 / `OnTrade` 尊重 `trade.aggressor_side`**
- [x] **F2.1 / `ApplyCancelReduction` `ratio == 1.0` `UInt128` 整数精确分支**
- [x] **F2.1 / `BarMatcher::Match` 文档说明 `kIOC`/`kFOK` 返回 `std::nullopt`**
- [x] **F2.2 / 跨平台 64 位 `long double` cast 溢出保护**
- [x] **F2.2 / 移除 `slippage_model.h` 未使用的 `<cmath>`**
- [x] **F2.3 / `old_total == 0` 刷新 `mark_px`、`avg_cost_px >= 0` 校验与清理未使用 include**
- [ ] **F2.3 / `available_cash_` 暂借与额外单测（延后）**
- [x] **F2.4 / `emplace_back` 异常路径设置 `failed.store(true)` 快速退出**
- [ ] **F2.4 / `RunPortfolioSweep` 文档与额外单测（延后）**

## Phase 3（F3.1 – F3.4）

- [x] **F3.1 / `PerformanceAnalyzer` 小项**（`rf` 消毒文档、`start_equity > 0.0`、`denormal` `annualization_factor` 保护、移除 `<cstdint>`）
- [x] **F3.2 / `ReportExporter` 小项**（`max_digits10` 精度、移除 `<cstdint>`）
- [x] **F3.3 / `WalkForwardSplit` 小项与性能优化**（非空 `Overlaps`、`lower_bound` `O(log N + K)` 切片、`std::as_const`、防溢出均值累加、文档边界说明）
- [x] **F3.4 / 示例策略小项**（`DualMaStrategy` 卖出取 `min(order_qty, net_position_)`、`L2ImbalanceStrategy` `HasValidConfig()` 与 crossed/locked book 拦截）

## Phase 4（F4.1 – F4.3）

- [x] **F4.1 / `cross_check_test.cc` 与 CMake 增强**（缺失 MatchEngine `FATAL_ERROR`、非挂单断言、`total_fees > 0`、成交价单调性）
- [x] **F4.2 / `backtest_bench.cc` 小项**（checksum 全量哈希、退出码检查、`#include <cstddef>`、macOS `ru_maxrss` 单位保护）

## 集中清理审查新记录（非阻塞 P2）

- [ ] **P2 / `OrderFeeState::side` 置于结构体末尾**以兼容位置聚合初始化。
- [ ] **P2 / `MatchingSimulator::ProcessOrderArrival`** 检查 `try_emplace(...).second` 并在重复 ID 直调时早退。
- [ ] **P2 / `trade_qty_since_snapshot_` 按 `(symbol, price, passive_side)` 建键**以提升 crossed/stale 盘口撤单估计精度。
- [ ] **P2 / `SimPortfolio` flat 状态期间 `UpdateMarkPrice` 语义确认**（是否保留 flat 期间的新 mark）。
- [ ] **P2 / `backtest_bench.cc` `parallel_combined` 遍历全长 `parallel_results`**。
