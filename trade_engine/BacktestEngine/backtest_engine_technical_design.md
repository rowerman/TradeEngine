# 事件驱动量化回测引擎（BacktestEngine）技术设计文档（Rev 2）

## 1. 项目概述与设计目标

本项目旨在构建一个 **高速、确定性、防前视偏差（Zero Lookahead Bias）** 的事件驱动量化回测引擎（目录 `trade_engine/BacktestEngine/`，命名空间 `backtest`，CMake target `backtest::engine`），支持 Bar 级快速研究与 L2 盘口队列排队近似成交模型。

### 1.1 依赖边界与既有仓库对齐

- 使用 **`target_compile_features(backtest_engine PUBLIC cxx_std_20)`**。
- 仅单向依赖**已有** **`trading_common::trading_common`**；经核对 `trade_engine/trading_common/include/trading_common/daily_bar_source.h`，实际接口名为 **`trading::IDailyBarSource`**（非 `DailyBarSource`），且 `DailyBarRecord` 使用 `std::string stock_code` + `std::chrono::year_month_day trade_date`，适配器负责建立 `stock_code <-> trading::SymbolId` 映射与交易日收盘时间戳转换。
- **显式声明 Non-goal**：v1 仅支持后复权/无公司行为数据集，不内置分红送转/配股动态复权；默认仅支持现金多头（可选开关允许模拟融券做空）。

---

## 2. 整体分层架构

```text
+-------------------------------------------------------------------+
| 策略层与研究脚本                                                     |
| - IStrategy（OnBook / OnTrade / OnBar / OnOrderUpdate / OnFill）    |
| - 内置示例策略（双均线 Bar 趋势 + L2 盘口失衡微结构策略）             |
+-------------------------------------------------------------------+
                |
                v
+-------------------------------------------------------------------+
| [Layer 3] 并行调度与绩效归因分析                                     |
| - ParameterSweep（共享只读 ImmutableMarketDataset + 按 param_index 归集）|
| - PerformanceAnalyzer（明确 rf/年化/Sortino N 分母/Calmar/换手率）   |
| - ReportExporter（权益曲线、成交明细 CSV/JSON）                       |
+-------------------------------------------------------------------+
                |
                v
+-------------------------------------------------------------------+
| [Layer 2] 仿真撮合与定点组合内核                                     |
| - MatchingSimulator（Bar t+1 改善/量上限、L2 Taker 扫盘+穿透+排队）   |
| - SlippageAndFeeModel（__int128 中间态 + 按订单累计最低 5 元佣金）    |
| - SimPortfolio（available/frozen_cash + total/frozen_sellable/T+1） |
+-------------------------------------------------------------------+
                |
                v
+-------------------------------------------------------------------+
| [Layer 1] 事件时间轴与历史数据集                                     |
| - BacktestEngine（细化因果优先级：PreOpenRoll / PostCloseEod）        |
| - IDataFeed / CsvFeed / BinaryTickFeed / IDailyBarSourceAdapter    |
| - MultiSymbolMerger（流式归并） + ImmutableMarketDataset（并行只读）  |
+-------------------------------------------------------------------+
```

---

## 3. 关键因果优先级与撮合规则（消除前视偏差）

### 3.1 严格事件全序 `(ts_ns, priority, seq)`

同时间戳下固定执行顺序（从小到大）：
1. `kPreOpenRoll`（开盘前 T+1 冻结解禁，保证跨日零延迟不乱序）
2. `kReportDeliver`（已到期的历史报单/撤单回报送达策略）
3. `kCancelArrive`（交易所到达撤单，优先处理防撤单后误成交或按配置仿真竞态）
4. `kOrderArrive`（交易所到达新单，**只针对到达后才出现的行情成交**）
5. `kMarketTick`（行情/Bar 到达；零延迟 `OnBook(t)` 产生的订单其 `seq` 更大，**严禁误吃当前已消费的旧成交 tick**）
6. `kPostCloseEod`（日终盯市结算与权益快照）

### 3.2 Bar 级与 L2 级完整撮合规范

- **Bar 级撮合**：在 `bar[t]` 收盘触发的订单**严格只能**在 **`bar.ts_ns > order.submit_ts_ns`**（严格大于，防多标的同刻 `t` 下 `kOrderArrive(4) < kMarketTick(5)` 触发跨标的前视偷看）的后续 Bar 参与撮合：
  - 若 `bar[t+1].open` 优于限价（买单 `open <= limit`，卖单 `open >= limit`），按 `bar[t+1].open` 改善成交；
  - 成交量硬上限受 `min(leaves_qty, bar[t+1].volume * max_bar_participation)` 约束；
  - **涨跌停区分**：**超过**涨跌停申报价格直接拒单；**等于**涨停价买入/跌停价卖出允许挂单排队（一字封板不可成交、开板才按量成交）。
- **L2 队列位置模型**：
  1. **Taker 立即成交**：买价 ≥ `best_ask` 或卖价 ≤ `best_bid` 时立即逐档扫盘成交；
  2. **Maker 排队**：挂单记录 `queue_ahead = book_qty_at_px + own_qty_ahead_at_px`（计入己方先挂单）；
  3. **价格穿透全成**：后续真实成交价**穿过**策略限价（如买 10.00，成交 9.98）时，即便 `queue_ahead > 0` 也直接全额成交；
  4. **同价位成交扣减**：同价位成交量优先扣减 `queue_ahead`（归零后保持 0），余量驱动本单成交；
  5. **撤单位置估计**：聚合 L2 下 `Δcancel = max(0, old_qty - new_qty - trade_qty)`，令 `denom = max(old_qty, queue_ahead)`（`denom == 0` 时增量为 `0`），按明确公式扣减并下界钳位：`delta_ahead = floor(cancel_ahead_ratio * Δcancel * queue_ahead / denom)`，`queue_ahead = max(0, queue_ahead - delta_ahead)`（保守模式 `cancel_ahead_ratio = 0.0`）。

---

## 4. 资金账本、溢出防护与绩效数学规范

- **强制 `__int128` 中间运算**：`Price (1e4) × qty × fee_ppm (1e6)` 在大额成交下溢出 `int64_t`，所有金额与手续费中间态统一使用 `__extension__ __int128`；手续费统一向上取整到最小货币单位（如 0.01 元）。
- **佣金与印花税规则**：最低 5 元佣金按**单笔订单累计成交金额**结算（而非每笔部分成交重复收 5 元）；卖出单边征收印花税（费率可配）。
- **`SimPortfolio` 双重冻结不变量**：
  - 挂买单冻结现金 `available_cash -> frozen_cash`（含预估手续费）；
  - 挂卖单冻结可卖股数 **`sellable_qty -> frozen_sellable_qty`**（杜绝同一持仓重复挂卖单超卖）；
  - 恒等式：`total_equity == available_cash + frozen_cash + sum(total_qty * mark_px)`。
- **绩效指标严格定义**：
  - `Sharpe = (mean(r_d - rf_d) / std(r_d)) * sqrt(252)`（零波动返回 `0.0`）；
  - `Sortino = (mean(r_d - rf_d) / sqrt(sum(min(0, r_d - rf_d)^2) / N)) * sqrt(252)`（**分母为总样本数 `N`**，非仅负收益天数）；
  - `Calmar = annual_return / max_drawdown`（`MDD == 0` 返回约定值 `0.0` 或标志位）；
  - 单边等价换手率定义为双边成交额 / `(2 * 平均权益)`（报表中明确标注口径防歧义）。
- **并行扫描确定性**：先将流式归并结果物化为只读 `ImmutableMarketDataset`（`vector` 或 `mmap`），多线程零拷贝共享；每个 worker 显式注入独立 RNG seed，结果严格按 `param_index` 归集，确保与串行运行比特级一致。

---

## 5. 验证策略

- **正确性校验**：手工构造 5 笔买卖验证 `__int128` 大额不溢出、按订单累计最低 5 元佣金、卖单 `frozen_sellable_qty` 防超卖、涨停排队/开板成交、价格穿透与 `queue_ahead`。
- **真实 `MatchEngine` 交叉校验**：F4.1 直接链接 `matchcore::matchcore`（可选测试开关），对同一定序订单流核对成交价量一致性。
- **吞吐基准**：Release `-O3` 单核 ≥ 1M Tick/sec 目标及 4 核 `ParameterSweep` 加速比。
