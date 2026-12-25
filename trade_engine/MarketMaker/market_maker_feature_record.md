# 策略 SDK 与 Avellaneda-Stoikov 做市引擎（MarketMaker）逐特性开发与验收清单（Rev 2）

本清单将 `trade_engine/MarketMaker/` 拆分为 **5 个阶段（Phase 0–4）、16 个细粒度 Feature**，基于 **C++20**，严格遵守 **相对量纲定价、全非终态防自成交、如实对齐 `gateway::protocol` 能力边界** 约束。

> **状态说明**：已完成首轮 `Gemini Helium (High)` 审查并按全部 P0/P1/P2 意见重构；当前全部特性仍为待开发（`[ ]`）。

---

## Phase 0：工程脚手架、会话层与盘口镜像

### [ ] F0.1 初始化 `trade_engine/MarketMaker` CMake 工程

- **目标**：搭建 `market_maker`（`STATIC`，alias `mm::market_maker`），`target_compile_features(... PUBLIC cxx_std_20)`，仅单向链接 **`trading_common::trading_common`** 与 **`gateway::protocol`**；配置 `-Wall -Wextra -Wpedantic -Werror` 及 ASan/UBSan 预设。
- **文件位置**：`trade_engine/MarketMaker/CMakeLists.txt`、`include/mm/`、`src/`、`tests/`
- **核心约束**：不反向修改 `gateway`、`FeedHub` 或 `MatchEngine`；声明面向双向做空模拟市场（或预置底仓现货模式）。
- **测试验收**：独立构建通过 `smoke_test`。

### [ ] F0.2 `IStrategyTransport` 与 `LocalBookMirror`（对齐 `md_wire.h` 快照 CRC32）

- **目标**：实现行情/报盘双通道抽象；`LocalBookMirror` 按 `LevelDeltaMessage::qty` 为**变化后总量**更新档位，完整实现 `SnapshotBeginMessage::last_incremental_sequence` 衔接、**`SnapshotEndMessage::levels_crc32`** 校验、倒挂与陈旧超时检测。
- **文件位置**：`include/mm/transport.h`、`include/mm/local_book_mirror.h`、`src/local_book_mirror.cc`
- **测试验收**：覆盖总量覆盖/删档（`qty == 0`）、快照 CRC 错误拒收、增量无缝接续快照与倒挂拦截。

---

## Phase 1：单槽位报价状态机、节流与 SDK 封装

### [ ] F1.1 `QuoteManager`（单槽位先撤后挂 + 全非终态防自成交）

- **目标**：严格单槽位替换（旧单未终态不挂新单），防自成交校验覆盖反向**`kPendingNew ∪ kLive ∪ kPendingCancel`** 全集合；支持 `cancel_requested` 延迟撤单（待 `Ack` 拿 `order_id` 后补发）与 `RejectMessage(cmd_type=kCancelOrder)` 映射。
- **文件位置**：`include/mm/quote_manager.h`、`src/quote_manager.cc`
- **测试验收**：注入 `kPendingCancel` 期间交叉新价、`kPendingNew` 撤单与 `CancelReject` 竞态，断言零交叉报价漏出。

### [ ] F1.2 撤改滞回与优先级感知 `CancelRateThrottler`

- **目标**：最小改价阈值过滤 + 滑动窗口报撤比节流（对齐 `PretradeRisk`：`max_cancel_ratio_bps = 8000`、`min_cancel_ratio_samples = 10`）；**明确豁免 `KillSwitchGuard`、毒流避险与减仓撤单**。
- **文件位置**：`include/mm/cancel_throttler.h`、`src/cancel_throttler.cc`
- **测试验收**：高频微颤被拦截，但 `KillSwitch` 触发时 100% 穿透节流发出全撤。

### [ ] F1.3 回报对齐与断线重连恢复（对齐 `gateway` 真实协议）

- **目标**：处理乱序/重复回报；真实网关路径通过 **`ResendRequest`** 补齐回报序列 + 依赖断线自动撤单策略（“导入在途挂单快照”仅作为内存桩/可选扩展，不假设 `gateway` 有快照查询协议）。
- **文件位置**：`src/quote_manager.cc`
- **测试验收**：模拟断连→`ResendRequest` 补发缺失回报→状态精确收敛无孤儿单。

### [ ] F1.4 `StrategyClient` 线程解耦事件循环 SDK

- **目标**：明确 I/O 线程与单线程策略分片循环经无锁队列解耦，封装登录、订阅、心跳与优雅停机。
- **文件位置**：`include/mm/strategy_client.h`、`src/strategy_client.cc`
- **测试验收**：内存回环桩跑通完整会话生命周期，TSan 零告警。

---

## Phase 2：相对量纲定价、库存与毒流检测

### [ ] F2.1 `FairValueEstimator`（Mid/MicroPrice + $\sqrt{\Delta t}$ 归一化 σ）

- **目标**：计算 `MidPrice`、`MicroPrice` 以及按时间间隔 $\Delta t$ 钳位归一化的单位时间对数收益率方差 EMA（$\text{s}^{-1}$），含冷启动预热保护。
- **文件位置**：`include/mm/fair_value.h`、`src/fair_value.cc`
- **测试验收**：不等间隔 tick（10ms vs 1000ms）下波动率估计量纲一致、买一厚时 `MicroPrice` 偏向卖一。

### [ ] F2.2 `AvellanedaStoikovPricer`（相对/bps 模型 + 显式半价差 + 方向性舍入）

- **目标**：实现 §3 指数预约价（指数项钳位）与显式最优半价差 `δ_rel`（**冻结默认 `γ=1.0, κ_rel=1500.0`（`O(10^3)` 量级）**，`δ_rel` 钳位在 `[δ_min, min(δ_max, 0.5)]`，并用 `bid = r * exp(-δ_rel), ask = r * exp(+δ_rel)` 数学杜绝负价）；转换前检查 `std::isfinite && bid > 0.0 && ask < kMaxSafePrice`（防 `ToFixedPrice` 对有限大值抛 `overflow_error`），买价 `FloorPriceToTick`（且 `>= kPriceTick`）、卖价 `CeilPriceToTick`。
- **文件位置**：`include/mm/as_pricer.h`、`src/as_pricer.cc`
- **测试验收**：分别在 1 元、100 元、1,000 元股价验证 bps 半价差一致性；显式验算 `γ=1.0, κ_rel=1500, σ=0` 下无库存基线半价差 `≈ 6.66 bps`；极端高波动/大 `γ` 注入下仍严格满足 `0 < bid < ask`、无 `NaN`/`inf`。

### [ ] F2.3 库存偏斜与计入在途量的硬上限控制

- **目标**：软上限内线性缩减增仓侧报价量；硬上限校验严格计入 **`position + non_terminal_bid_qty <= max_abs_inventory`**（卖侧对称）。
- **文件位置**：`src/as_pricer.cc`、`src/quote_manager.cc`
- **测试验收**：注入连续成交与未结挂单双重压力，断言永不突破硬库存上限。

### [ ] F2.4 毒流检测器（分离 OFI 与 TFI 指标）

- **目标**：将最优档位量变化（`OFI`）与主动成交方向失衡（`TFI`）拆分为独立特征（避免同一笔成交重复计数），超阈值自动加宽价差或单边避险撤单。
- **文件位置**：`include/mm/toxic_flow_detector.h`、`src/toxic_flow_detector.cc`
- **测试验收**：单边扫盘冲击准确拉宽逆势侧报价且不重复放大信号。

---

## Phase 3：熔断、多标的与含手续费盈亏

### [ ] F3.1 `KillSwitchGuard` 全局风控熔断器

- **目标**：监测最大亏损、行情断流、盘口异常与连续拒单，触发后穿透节流器一键全撤并永久/人工复位停报。
- **文件位置**：`include/mm/kill_switch.h`、`src/kill_switch.cc`
- **测试验收**：四类异常触发后 1 个事件周期内发出全部撤单且阻止新单。

### [ ] F3.2 多标的并发做市调度器（`MultiSymbolMarketMaker`）

- **目标**：单线程分片调度多标的独立定价与状态机，共享全局资金与总亏损熔断。
- **文件位置**：`include/mm/multi_symbol_mm.h`、`src/multi_symbol_mm.cc`
- **测试验收**：10 标的并发下总亏损触发全局熔断时全部 10 标的同步停报撤单。

### [ ] F3.3 实时库存与扣除手续费的净 PnL 统计

- **目标**：精确核算开仓均价、已实现/未实现 PnL、**maker/taker 手续费**、净价差捕获与在市报价时间占比（Uptime）。
- **文件位置**：`include/mm/pnl_tracker.h`、`src/pnl_tracker.cc`
- **测试验收**：多空翻转平仓均价与扣除手续费后的净 PnL 手算误差为零。

---

## Phase 4：网关对接与做市压测

### [ ] F4.1 内存仿真对手盘单元测试

- **目标**：噪声单 + 单边趋势冲击模拟，验证库存回归、零自成交、零超仓。
- **文件位置**：`trade_engine/MarketMaker/tests/sim_mm_test.cc`
- **测试验收**：ASan+UBSan 零异常零越限。

### [ ] F4.2 真实 `gateway::protocol` 端到端联调（含 `ResendRequest`）

- **目标**：实现 `LiveGatewayTransport` 对接回环网关，跑通登录、快照 CRC32 衔接、双边报价、`CancelReject` 映射与断线 `ResendRequest` 恢复。
- **文件位置**：`trade_engine/MarketMaker/tests/integration/gateway_mm_e2e_test.cc`
- **测试验收**：做市 + 噪声吃单客户端交互 10,000+ 笔零交叉零崩溃。

### [ ] F4.3 参数敏感性与库存风险对比报告

- **目标**：对比不同 `gamma` 及开启/关闭 OFI/TFI 的净 PnL、最大库存与回撤差异。
- **文件位置**：`trade_engine/MarketMaker/tests/bench/mm_param_bench.cc`
- **测试验收**：输出定量对比表格与单 tick 决策延迟（ns/tick）。
