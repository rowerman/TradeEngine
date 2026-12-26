# 事件驱动量化回测引擎（BacktestEngine）逐特性开发与验收清单（Rev 2）

本清单将 `trade_engine/BacktestEngine/` 拆分为 **5 个阶段（Phase 0–4）、17 个细粒度 Feature**，基于 **C++20**，严格遵守 **细化因果优先级、防前视偏差、`__int128` 账本与真实 L2 排队穿透模型** 约束。

> **状态说明**：已完成首轮 `Gemini Helium (High)` 审查并按全部 P0/P1/P2 意见重构；当前全部特性仍为待开发（`[ ]`）。

---

## Phase 0：工程脚手架与策略同构契约

### [x] F0.1 初始化 `trade_engine/BacktestEngine` CMake 工程

- **目标**：搭建 `backtest_engine`（`STATIC`，alias `backtest::engine`），`target_compile_features(... PUBLIC cxx_std_20)`，仅单向链接 **`trading_common::trading_common`**；配置 `-Wall -Wextra -Wpedantic -Werror` 及 ASan/UBSan 预设。
- **文件位置**：`trade_engine/BacktestEngine/CMakeLists.txt`、`include/backtest/`、`src/`、`tests/`
- **核心约束**：不反向依赖 `AlgoEngine`、`MarketMaker` 或 `MarginClearing`。
- **测试验收**：独立构建通过 `smoke_test`。

### [x] F0.2 `IStrategy` 契约与 6 级因果优先队列时钟

- **目标**：冻结 `IStrategy`/`IStrategyContext` 与全序事件堆 `(ts_ns, priority, seq)`：`kPreOpenRoll < kReportDeliver < kCancelArrive < kOrderArrive < kMarketTick < kPostCloseEod`，严防零延迟订单误吃同刻旧成交 tick。
- **文件位置**：`include/backtest/strategy.h`、`include/backtest/events.h`、`src/event_queue.h`
- **测试验收**：同时间戳混合跨日/零延迟新单/撤单/行情严格按因果序出队，重复运行 100% 确定一致。

---

## Phase 1：多源数据加载与撮合约束

### [x] F1.1 多源历史数据读取器（CSV / 二进制 / `trading::IDailyBarSource` 适配）

- **目标**：实现 CSV 与定长二进制读取器；适配器严格对接实际接口 **`trading::IDailyBarSource`**（`stock_code <-> SymbolId` 映射表 + `trade_date -> 收盘 ts_ns` 转换，不改 `FeedHub` 源码）。
- **文件位置**：`include/backtest/data_feed.h`、`src/csv_feed.cc`、`src/binary_tick_feed.cc`、`src/daily_bar_adapter.cc`
- **测试验收**：加载含表头、异常空行及非法价格数据集精准处理；`IDailyBarSource` Mock 往返转换精确。

### [x] F1.2 `MultiSymbolMerger` 与只读 `ImmutableMarketDataset`

- **目标**：k 路最小堆流式归并多标的异步行情；同时提供物化只读 `ImmutableMarketDataset` 供多线程 `ParameterSweep` 零拷贝共享。
- **文件位置**：`include/backtest/multi_symbol_merger.h`、`include/backtest/dataset.h`、`src/multi_symbol_merger.cc`
- **测试验收**：归并 100 标的各 10,000 记录输出全局单调不减，流式模式内存 `O(标的数)`。

### [x] F1.3 网络延迟注入与撤单竞态队列

- **目标**：支持 `order_latency_ns` 与 `report_latency_ns`，准确建模“撤单在途期间原单先行成交”。
- **文件位置**：`src/latency_model.h`、`src/matching_simulator.cc`
- **测试验收**：注入 5ms 延迟后 `t=0` 报单在 `t=5ms` 前不撮合；先成后撤状态准确。

### [x] F1.4 `__int128` 费用模型与涨跌停排队/拒单区分

- **目标**：全部金额/费用经 `__extension__ __int128` 中间态计算并向上取整到分；**最低 5 元佣金按单笔订单累计成交结算**；印花税仅卖方单边征收；**超涨跌停申报拒单，等于涨跌停允许挂单排队（封板不成交、开板才成）**。
- **文件位置**：`include/backtest/fee_and_constraint.h`、`src/fee_and_constraint.cc`
- **测试验收**：10 亿元大额交易不溢出 `int64_t`；同一订单拆 3 笔部分成交只收一次最低 5 元门槛；涨停买单允许排队且开板时成交。

---

## Phase 2：成交模型、组合账本与并行扫描

### [x] F2.1 Bar `t+1` 撮合与完整 L2 排队穿透成交模型

- **目标**：
  - Bar 级：严格限定 **`bar.ts_ns > order.submit_ts_ns`** 的后续 Bar 才参与撮合（彻底消除多标的零延迟同刻跨标的前视偏差），`open` 优于限价按 `open` 改善，成交量受 `bar.volume * max_participation` 限制；
  - L2 级：Taker 逐档扫盘 → Maker 记 `queue_ahead = book_qty + own_qty_ahead` → 价格穿透直接全成 → 同价成交先扣 `queue_ahead` → 按 `denom = max(old_qty, queue_ahead)`、`delta_ahead = floor(cancel_ahead_ratio * Δcancel * queue_ahead / denom)`、`queue_ahead = max(0, queue_ahead - delta_ahead)` 折减 `Δcancel`（严禁把本策略 `leaves_qty` 当分母，防小单过乐观与下溢）。
- **文件位置**：`src/bar_matcher.cc`、`src/l2_queue_matcher.cc`
- **测试验收**：分别单测 Bar `open` 改善、量上限截断、L2 Taker 扫盘、价格穿透直接全成、己方二单排后位与 `Δcancel` 折减。

### [x] F2.2 市价冲击与滑点模型（含 `ADV == 0` 保护）

- **目标**：支持零滑点、固定 bps 与平方根冲击（`k * sigma_bar * sqrt(q / ADV)`，`ADV == 0` 回退至保守滑点上限），结果按保守方向对齐 tick（**买单 `CeilToTick`、卖单 `FloorToTick`**，防止四舍五入 `RoundPriceToTick` 将小滑点抹零）。
- **文件位置**：`include/backtest/slippage_model.h`、`src/slippage_model.cc`
- **测试验收**：下单量递增成交均价单调恶化；`ADV == 0` 不产生 `NaN`/`inf`。

### [x] F2.3 `SimPortfolio` 双重冻结账本与 T+1/T+0 日切

- **目标**：同时维护 `available_cash`/`frozen_cash` 与 `total_qty`/`sellable_qty`/`frozen_sellable_qty`（防重复挂卖超卖）；默认仅做多（可配允许做空）；恒等式 `total_equity == available_cash + frozen_cash + sum(total_qty * mark_px)`。
- **文件位置**：`include/backtest/portfolio.h`、`src/portfolio.cc`
- **测试验收**：同持仓重复挂两笔卖单第二笔因 `sellable_qty` 不足被拒；T+1 当日买次日可卖。

### [x] F2.4 确定性并行 `ParameterSweep`

- **目标**：多线程零拷贝共享只读 `ImmutableMarketDataset`，每 worker 独立账户与 RNG seed，结果严格按 `param_index` 归集。
- **文件位置**：`include/backtest/parameter_sweep.h`、`src/parameter_sweep.cc`
- **测试验收**：4 线程扫 24 组参数与串行运行逐组比特级一致，TSan 零告警。

---

## Phase 3：绩效归因、报告导出与示例策略

### [x] F3.1 `PerformanceAnalyzer`（严格数学口径）

- **目标**：冻结 `rf`、年化因子 `252`、Sortino 下行偏差（**分母为总样本数 `N`**）、`MDD == 0` 时 `Calmar = 0.0` 及双边换手率分母 `2 * mean_equity`；Non-goal 标注不含动态分红复权。
- **文件位置**：`include/backtest/performance_analyzer.h`、`src/performance_analyzer.cc`
- **测试验收**：手工 10 日序列核对全部指标误差 `< 1e-6`；零波动/零回撤无 `NaN`/`inf`。

### [x] F3.2 报告导出器（CSV / JSON）

- **目标**：输出权益曲线、回撤序列、逐笔成交明细与汇总指标 JSON。
- **文件位置**：`include/backtest/report_exporter.h`、`src/report_exporter.cc`
- **测试验收**：导出的 JSON/CSV 合法可回读且终值精确一致。

### [x] F3.3 样本内/样本外切分评估（`WalkForwardSplit`）

- **目标**：按严格时间戳隔离 IS / OOS 窗口，计算最优参数 OOS 衰减比。
- **文件位置**：`include/backtest/walk_forward.h`、`src/walk_forward.cc`
- **测试验收**：窗口间零时间戳重叠与零数据泄露。

### [x] F3.4 内置示例策略（双均线 + L2 盘口失衡）

- **目标**：两个完整策略分别验证 Bar 与 L2 撮合链路。
- **文件位置**：`include/backtest/examples/`、`tests/example_strategies_test.cc`
- **测试验收**：均正常完赛并生成合法报告。

---

## Phase 4：真实交叉校验、吞吐基准与验收

### [ ] F4.1 可选链接 `matchcore::matchcore` 交叉一致性校验

- **目标**：在可选开关下直接链接既有 `matchcore::matchcore`，喂入同一组确定性限价/市价混合单流校验成交价量一致性。
- **文件位置**：`trade_engine/BacktestEngine/tests/cross_check_test.cc`
- **测试验收**：全部成交价格、数量与净值守恒 100% 吻合。

### [ ] F4.2 百万级 Tick 吞吐基准测试

- **目标**：Release `-O3` 测单核 Tick/sec 吞吐（目标 `>= 1M/s`）与 4 核 `ParameterSweep` 加速比。
- **文件位置**：`trade_engine/BacktestEngine/tests/bench/backtest_bench.cc`
- **测试验收**：产出定量吞吐与内存报告。

### [ ] F4.3 全量单元测试与 Sanitizer 验收

- **目标**：Debug、ASan+UBSan 及 `ParameterSweep` TSan 全量通过。
- **文件位置**：`trade_engine/BacktestEngine/tests/`
- **测试验收**：零编译警告、全量通过。
