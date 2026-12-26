# BacktestEngine Deferred P2 Backlog

记录 `Gemini Helium (High)` 独立审查中发现但不阻塞当前 Feature 提交的 **P2** 改进项，待全部阶段完成后一并处理与回归验证。

## Phase 0（F0.1 / F0.2）

- [ ] **F0.1 / CMakePresets 可移植性**：`CMakePresets.json` 的 `CMAKE_TOOLCHAIN_FILE` 假设环境变量 `VCPKG_ROOT` 已定义（与 `AlgoEngine/CMakePresets.json` 保持一致）。如后续需要在无 `VCPKG_ROOT` 环境中配置，可增加 fallback 或说明。
- [ ] **F0.1 / `$<INSTALL_INTERFACE:include>`**：`CMakeLists.txt` 声明了 install interface 但暂无对应 `install()`/export 规则（与 `AlgoEngine/CMakeLists.txt` 保持一致）。如需打包安装时再补齐。
- [ ] **F0.2 / `IStrategyContext` 只读账户视图**：补充 `AvailableCash()`、`SellableQty(symbol)`、`TotalQty(symbol)`、`TotalEquity()` 等只读查询接口（与 F2.3 `SimPortfolio` 集成时统一落地）。
- [ ] **F0.2 / `sizeof(Event)` 与堆交换开销**：`kMaxBookDepth = 10` 后内联 `sizeof(Event) == 376B`。后续 F4.2 吞吐压测（目标 `>= 1M/s`）若发现堆 sift 拷贝成为瓶颈，考虑 `EventQueue::Reserve()` 或将 `BookSnapshotEvent` 改为外置池句柄。
- [ ] **F0.2 / `PriorityForPayload` 防误配辅助函数**：提供 `PriorityForPayload(const EventPayload&)` 或 typed `Push` 重载，避免生产调用点把 `payload` 与错误 `EventPriority` 配对。
- [ ] **F0.2 / `OrderUpdateEvent` 字段与终态语义**：补充 `side`（或 `price`/`avg_fill_price`）并明确终态 `kCancelled`/`kRejected` 下 `leaves_qty` 语义约定。
- [ ] **F0.2 / `RejectReason` 与 `trading::RejectReason` 对齐**：当前 `backtest::RejectReason` 的命名与枚举值与 `trading_common/events.h` 中的 `trading::RejectReason` 不同，F4.1 与 `matchcore` 交叉校验时需显式映射或统一。
- [ ] **F0.2 / 测试小项**：`MockStrategyContext::SubmitOrder` 可同步覆盖 `stored.submit_ts_ns = now_ns` 以镜像契约；`DefaultCallbacksAllowMinimalStrategy` 可顺带调用 `OnPreOpen`。
- [ ] **F0.2 / 日内涨跌停状态来源**：`BookSnapshotEvent` 与 `TradeTickEvent` 不携带 `limit_up`/`limit_down`，后续在 F1.4 中确认由 symbol metadata / 日切状态统一维护。

## Phase 1（F1.1 – F1.4）

- [ ] **F1.1 / `DailyBarSourceAdapter::source_` 生命周期注释**：在 `data_feed.h` 中显式注明非拥有引用 `source` 必须长于适配器。
- [ ] **F1.1 / `BinaryTickRecord` 端序静态断言或措辞**：增加 `static_assert(std::endian::native == std::endian::little)` 或将注释明确为 host-endian。
- [ ] **F1.1 / `CsvBarFeed` 消除逐行堆分配**：将 `SplitFields` 改为固定 `std::array<std::string_view, 10>`，并复用成员缓冲 `line_buf_`。
- [ ] **F1.1 / `SymbolCodeMap` 异常安全与透明查找**：`Register()` 在 `code_to_id_.emplace` 抛出时回滚 `id_to_code_`；`FindSymbolId()` 改用 C++20 透明哈希避免 `std::string` 临时分配。
- [ ] **F1.1 / `DailyBarSourceAdapter` 校验 `bar.stock_code`**：跳过 `bar.stock_code != stock_code_` 的记录，对齐 `FeedHub` importer。
- [ ] **F1.1 / `WriteBinaryTickFile` 批量写入**：检查字节数溢出后一次性 `out.write(records.data(), ...)` 提升大数据集写入速度。
- [ ] **F1.1 / `data_feed_test.cc` 额外边界测试与显式 include**：补充 `nan`/`inf`/`-inf`、`kFixedPoint` 溢出、11 列尾随逗号测试及显式 `#include <type_traits>`/`<variant>`。
- [ ] **F1.2 / `MultiSymbolMerger` eager refill 错误可见时机**：在 `Next()` 返回 `true` 前执行的 `Refill()` 若遇到错误会提前设置 `LastError()`；可明确文档约定（在 `Next()` 返回 `false` 后检查 `LastError()`）或改为下一次 `Next()` 开始时延迟 refill。
- [ ] **F1.2 / `ImmutableMarketDataset` 消除双次 O(N) 校验**：`Materialize()` 与 `FromEvents()` 校验并归一化 `seq` 后调用私有带 tag 的构造函数，避免重复遍历。
- [ ] **F1.2 / `multi_symbol_merger_test.cc` 补充测试**：预填充 `*out` 验证失败时不破坏原内容、多 feed 下非零下标 `Prime()` 失败时清空堆与 `ActiveFeeds() == 0`、`Reset()` 后 `SkippedLines()` 同步重置。
- [ ] **F1.3 / `latency_model_test.cc` 边界测试与显式 include**：补充 `#include <utility>` 及 `Side::kSell`、`OrderType::kMarket`、负 `qty`/`price`、多单 FIFO 消耗与跨标的隔离、重复撤已撤/已拒单、`UINT64_MAX` 饱和及 `TryFillOrderForTesting` 测试。
- [ ] **F1.3 / `submitted_symbols_` 生命周期与接口注释**：订单到达进入 `orders_` 后从 `submitted_symbols_` 移除；`ProcessOrderArrival` 用 `try_emplace` 防重复 ID 覆盖；在 `matching_simulator.h` 注明 `OnTradeTick` 为 FIFO OrderId 序与 `SubmitCancel` 恒返回 `true` 的线速语义。
- [ ] **F1.3 / `RejectReason` 区分 `kTooLateToCancel`**：当前撤已成交/已终态订单复用 `RejectReason::kOrderNotFound`，后续统一 `RejectReason` 时可扩展 `kTooLateToCancel`。
- [ ] **F1.3 / 零延迟同刻 `kMarketTick` 因果保护**：Phase 2 `BacktestEngine` 调度器需严格落实 `strategy.h` 契约，避免零延迟新单在同刻 `t` 消费已观察过的旧成交 tick。
- [ ] **F1.3 / 到达前重复撤单静默合并**：`pending_cancels_` 使用 `std::set::insert`，重复提交的未到达撤单被静默合并而不发出拒单回报，如需严格对齐到达后行为可补拒单。
- [ ] **F1.4 / `FeeBreakdown::TotalFee()` 求和溢出保护**：在 `ComputeIncrementalFee` 返回 `true` 前，用 `UInt128` 检查 `incremental_commission + incremental_stamp_tax + incremental_transfer_fee` 是否 `FitsPrice`。
- [ ] **F1.4 / `min_commission` 与 `rounding_unit` 对齐**：若自定义配置中 `min_commission % rounding_unit != 0`，向上对齐或拒绝/明确文档。
- [ ] **F1.4 / `OrderFeeState` 校验 `side` 一致性**：记录首次成交 `side`，若同一订单状态后续传入不同 `side` 返回 `false`。
- [ ] **F1.4 / 涨跌停与费用补充边界测试**：补充倒置涨跌停、`bar_high < bar_low`、`exec_price <= 0`（无界限）、`kIOC`/`kFOK` 涨跌停注释、多笔累计分位向上取整一致测试及移除未使用的 `Int128` alias。
- [ ] **F1.4 / 测试命名微调**：`TwentyBillionYuanSellBeatsUInt64IntermediateOverflow` 实为 4 万亿元（`100 yuan × 40e9 shares`），后续可重命名为 `FourTrillionYuanSellBeatsUInt64IntermediateOverflow`。

## Phase 2（F2.1 – F2.4）

- [ ] **F2.1 / `L2QueueMatcher` symbol 不匹配保护**：`ProcessNewOrder` 增加 `symbol != book.symbol` 防护，`OnBookSnapshot` 增加 `prev_book.symbol != new_book.symbol` 防护。
- [ ] **F2.1 / `OnTrade` 尊重 `trade.aggressor_side`**：当 `aggressor_side` 有值时，`kBuy` 主动买只消耗卖方队列，`kSell` 主动卖只消耗买方队列；`std::nullopt` 时双向均消耗。
- [ ] **F2.1 / `ApplyCancelReduction` `ratio == 1.0` 整数精确分支**：当 `cancel_ahead_ratio == 1.0` 时直接用 `UInt128` 整数除法 `product / denom` 避免 `long double` 在 `> 2^64` 处的轻微舍入。
- [ ] **F2.1 / `BarMatcher::Match` 文档与限价检查**：注明 `kIOC`/`kFOK` 在 Bar 模式下有意返回 `std::nullopt`；可选补充 `CheckOrderPriceLimit` 防护直调方传入超限价订单。
- [ ] **F2.1 / `trade_qty_since_snapshot_` 上界与测试清理**：无 snapshot 输入时的长期增长说明；清理 `matcher_test.cc` 未使用的 `<cmath>`、`BarMatchFill`、`BarMatcherConfig` 及补充 `new_qty == 0` 和多标的隔离测试。
- [ ] **F2.2 / 跨平台 64 位 `long double` cast 保护**：在 MSVC/macOS ARM64 等 64 位 `long double` 平台上，当 `raw >= kMaxPrice` 时直接返回 `INT64_MAX`。
- [ ] **F2.2 / `slippage_model_test.cc` 额外边界测试**：补充 `ApplySlippage` 买单 `INT64_MAX` 溢出、卖单极小价位、负/非有限 `max_slippage_bps`/`fixed_bps`、`order_qty <= 0 && adv > 0`、`SnapNearInteger` 精确 tick 对齐测试。
- [ ] **F2.2 / 头文件卫生与注释**：移除 `slippage_model.h` 未使用的 `<cmath>`；明确 `{order_qty=0, adv=0}` 返回保守上限与极大价位 `SnapNearInteger` 容差说明。
- [ ] **F2.3 / `portfolio_test.cc` 额外覆盖**：补充 `allow_short` 多标的盈亏、部分成交后撤单、加权 `avg_cost_px`、`OnPreOpenRoll` 混合解禁与隔夜挂卖冻结测试。
- [ ] **F2.3 / `available_cash_` 暂借与 `mark_px` 刷新**：部分买单成交前置最低佣金时避免临时借用 `available_cash_`；仓位从 `0` 重开时刷新 `mark_px`（`old_total == 0 || pos.mark_px == 0`）。
- [ ] **F2.3 / 构造与不变量小项**：`!allow_short` 时校验 `initial_cash >= 0`；`CheckInvariants` 校验 `avg_cost_px >= 0`；清理未使用 include/alias（`<utility>`、`fixed_point.h`、`Qty`）。
- [ ] **F2.4 / `emplace_back` 异常时快速退出**：在 `workers.emplace_back(worker)` 的 `catch (...)` 中设置 `failed.store(true, std::memory_order_relaxed)` 让已启动 worker 尽快退出。
- [ ] **F2.4 / `RunPortfolioSweep` 重载与 `nullptr` 歧义**：文档注明两个重载在传入无类型 `nullptr` 时需显式构造空 `std::function`。
- [ ] **F2.4 / `parameter_sweep_test.cc` 额外覆盖**：补充 `num_threads > params.size()`、非空 `configs` 配空 `runner`、覆盖全部 `HashPayload` 事件分支。

## Phase 3（F3.1 – F3.4）

- [ ] **F3.1 / `PerformanceAnalyzer` 小项与测试补充**：在头文件注释明确负/非有限 `risk_free_rate_annual` 会归零；`annual_return` 显式加 `start_equity > 0.0` 判断；防范极小 denormal `annualization_factor` 导致 `rf_daily` 溢出；移除未使用的 `<cstdint>`；补充 2 点曲线、负权益、负换手额、`±inf` 配置测试。
- [ ] **F3.2 / `ReportExporter` 小项与测试补充**：`FormatFiniteNumber` 改用 `max_digits10` (17)；`report_exporter_test.cc` 改进 `ContainsOnlyFiniteNumberTokens` 只检数值 token、补充 `error == nullptr` / `INT64_MIN` / `0.0005` / `\0` & `0x1F` 控制字符测试；移除 `report_exporter.h` 未使用的 `<cstdint>`。
- [ ] **F3.3 / `WalkForwardSplit` 小项与性能优化**：`TimeWindow::Overlaps` 增加双方非空检查；`SliceByWindow` 改用 `std::lower_bound` 实现 `O(log N + K)` 精确分配；`Evaluate` 传入 `std::as_const(is_data/oos_data)`、防极端均值累加溢出、文档注明 `UINT64_MAX` 边界与全非有限 fold 跳过；清理未使用 `<utility>`/`<initializer_list>` 并补充 `embargo`/`anchored`/全 NaN/自定义 `step_ns` 测试。
- [ ] **F3.4 / 示例策略小项与测试补充**：`L2ImbalanceStrategy` 补充 `std::isfinite` 及 `entry_threshold > exit_threshold` 配置校验与 crossed book 检查；明确信号计数时机（提交前 vs `id != 0`）；`DualMaStrategy` 卖出取 `min(order_qty, net_position_)`；`example_strategies_test.cc` 显式 `#include <initializer_list>` 并补充 `pending_order_id_` 生命周期、`OnFill` symbol 过滤、`max_position` 与 `NaN` 阈值测试。

## Phase 4（F4.1 – F4.3）

- [ ] **F4.1 / `cross_check_test.cc` 与 CMake 增强**：断言 `book.Process()` 返回值与 FOK 拒单/IOC 撤单事件；校验 `l2_fills` 价格优先级单调性；校验 `kMarket`/`kIOC`/`kFOK` 在双方均未挂单；真实费率测试显式断言 `total_fees > 0`；当 `BACKTEST_ENABLE_MATCHCORE_CROSS_CHECK=ON` 但缺少 `MatchEngine/CMakeLists.txt` 时改为 `FATAL_ERROR`。
- [ ] **F4.2 / `backtest_bench.cc` 小项**：checksum 不匹配时不提前 `break`（避免打印相同前缀）；补充含实际成交/多挂单场景与 warmup/median；校验 `!resting_alive || replay_count != dataset.Size()` 返回非零；显式 `#include <cstddef>`；macOS/BSD 下 `ru_maxrss` 单位保护。
