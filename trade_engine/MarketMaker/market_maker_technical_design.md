# 策略 SDK 与 Avellaneda-Stoikov 做市引擎（MarketMaker）技术设计文档（Rev 2）

## 1. 项目概述与设计目标

本项目旨在构建一个 **面向外部二进制网关的轻量级策略客户端 SDK 与经典双边做市引擎**（目录 `trade_engine/MarketMaker/`，命名空间 `mm`，CMake target `mm::market_maker`）。

> **市场与协议前提声明（避免与现货/既有线协议冲突）**：
> 1. **市场假设**：本做市引擎默认面向**支持双向做空的模拟/衍生品市场**（或在 A 股现货模式下要求启动前预置双边底仓库存，且受 T+1 限制）。
> 2. **既有 `gateway` 协议边界**：经核对 `trade_engine/gateway/include/gateway/protocol/order_wire.h` 与 `md_wire.h`：
>    - `ExecReportMessage` 无 `kCancelReject`（撤单拒绝走 `RejectMessage(cmd_type=kCancelOrder)`），`CancelOrderMessage` 依赖异步回填的 `order_id`；
>    - `order_wire.h` **不存在**“在途挂单快照查询”协议，真实网关断线恢复基于 `ResendRequest` 补齐回报序列 + 断线自动撤单策略（“导入挂单快照”仅作为 `IStrategyTransport` 内存桩/未来扩展）；
>    - `md_wire.h` 中 `LevelDeltaMessage::qty` 为**变化后总量**（非增量 delta），快照须完整校验 `SnapshotBeginMessage::last_incremental_sequence` 与 `SnapshotEndMessage::levels_crc32`。

### 1.1 依赖边界

- `target_compile_features(market_maker PUBLIC cxx_std_20)`，仅单向链接 **`trading_common::trading_common`** 与 **`gateway::protocol`**（不修改 `gateway`/`MatchEngine` 源码）。
- **线程模型**：明确采用 **I/O 线程 + 单线程策略分片循环**（经无锁队列投递行情/回报至策略线程），保证定价与报价状态机零锁确定执行。

---

## 2. 整体分层架构

```text
+-------------------------------------------------------------------+
| 做市策略应用与压测客户端                                             |
| - MultiSymbolMarketMaker（单线程分片调度多标的 + 全局亏损熔断）       |
| - LiveGatewayTransport（对接 gateway::protocol + ResendRequest）   |
+-------------------------------------------------------------------+
                |
                v
+-------------------------------------------------------------------+
| [Layer 3] 相对量纲做市定价、毒流检测与风控熔断                        |
| - FairValueEstimator（Mid / MicroPrice / sqrt(dt) 归一化波动率 σ）  |
| - AvellanedaStoikovPricer（相对/bps 口径预约价 + 显式最优半价差 δ）   |
| - ToxicFlowDetector（拆分 OFI 与 TFI，防同一主动成交重复计数）        |
| - KillSwitchGuard（最高优先级，绝不被 CancelRateThrottler 拦截）     |
+-------------------------------------------------------------------+
                |
                v
+-------------------------------------------------------------------+
| [Layer 2] 双边报价状态机与节流                                       |
| - QuoteManager（严格单槽位先撤后挂 + 覆盖全部非终态单防自成交）       |
| - CancelRateThrottler（对齐 PretradeRisk max_cancel_ratio_bps）     |
| - PositionAndPnlTracker（含 maker/taker 手续费的净 PnL）            |
+-------------------------------------------------------------------+
                |
                v
+-------------------------------------------------------------------+
| [Layer 1] 策略 SDK 会话与盘口镜像                                    |
| - LocalBookMirror（LevelDelta 总量覆盖 + Snapshot CRC32 校验衔接）   |
| - IStrategyTransport（内存桩 / 真实 TCP+UDP 网关客户端）             |
+-------------------------------------------------------------------+
```

---

## 3. Avellaneda-Stoikov 定价公式（量纲严格自洽）

全部采用 **相对价格（bps / 无量纲比例）与归一化库存**，彻底消除股数/股价量纲失配与负价格风险：

- **归一化库存**：$q_{\text{norm}} = \text{clamp}(q / Q_{\max},\; -1,\; +1) \in [-1, 1]$（其中 $Q_{\max} = \text{max\_abs\_inventory}$）。
- **时间归一化收益率波动率**：给定间隔 $\Delta t = \text{clamp}((t_i - t_{i-1}), \Delta t_{\min}, \Delta t_{\max})$（单位秒），单步对数收益 $r_i = \ln(s_i / s_{i-1})$，单位时间方差贡献钳位 `step_var = min(r_i² / Δt, max_step_var)` 后执行 EMA 更新：
  $$\sigma_{\text{ret}}^2 \leftarrow (1 - \alpha) \sigma_{\text{ret}}^2 + \alpha \cdot \text{step\_var}$$
  单位为 $\text{s}^{-1}$，与 `horizon_tau_sec`（$\text{s}$）相乘后**严格无量纲**！
- **相对预约价（Reservation Price）**：
  $$r = s \cdot \exp\big(-q_{\text{norm}} \cdot \gamma \cdot \sigma_{\text{ret}}^2 \cdot \tau\big)$$
  （永远严格 $> 0$，绝不会算出负买价！）
- **显式最优半价差（Optimal Half-Spread，相对比例，含硬上界）**：
  $$\delta_{\text{raw}} = \frac{1}{2}\gamma \sigma_{\text{ret}}^2 \tau + \frac{1}{\gamma} \ln\!\left(1 + \frac{\gamma}{\kappa_{\text{rel}}}\right)$$
  $$\delta_{\text{rel}} = \text{clamp}\big(\delta_{\text{raw}},\; \delta_{\min\_\text{bps}} \times 10^{-4},\; \min(\delta_{\max\_\text{bps}} \times 10^{-4},\; 0.5)\big)$$
  - **无量纲量级冻结**：`γ` 为归一化库存厌恶系数（默认 `0.5 ~ 2.0`），`κ_rel` 单位为 `1/fraction`（默认 **`1500.0`、`O(10^3)` 量级**——严禁沿用绝对价口径的 `1.5`！）；验算例：`γ = 1.0, κ_rel = 1500, σ_ret²·τ ≈ 0` 时，`(1/γ)ln(1 + γ/κ_rel) ≈ 6.66 bps`（双边价差 `≈ 13.3 bps`）。
  - **双边报价采用指数映射**（数学上永保 `0 < bid < ask`）：`bid = r * exp(-δ_rel)`，`ask = r * exp(+δ_rel)`（小 `δ_rel` 时与 `r * (1 ± δ_rel)` 一致，且极端情况下绝无负买价）。
- **安全转定点与方向性舍入**：对预约价指数 `-q_norm * γ * σ_ret² * τ` 做安全钳位；转换前必须检查 `std::isfinite(bid) && std::isfinite(ask) && bid > 0.0 && ask < kMaxSafePrice`（仅 `std::isfinite` 不足以拦截有限大值触发 `trading::ToFixedPrice` 抛 `std::overflow_error`），然后买价 **`FloorPriceToTick`**（并校验 `bid >= kPriceTick` 防下溢为 `0`）、卖价 **`CeilPriceToTick`**；若结果仍 `bid >= ask` 则至少拉宽 1 个 `kPriceTick`。

---

## 4. 关键状态机与风控不变量

- **单槽位先撤后挂 + 全集合防自成交**：
  - 每侧默认严格单槽位（`kIdle → kPendingNew → kLive → kPendingCancel → kIdle`），改价必须等旧单终态确认后再发新单（绝不产生双倍挂单超仓）。
  - 发出买单前校验 `new_bid < min_price(opposite non-terminal orders)`（覆盖反向 **`kPendingNew ∪ kLive ∪ kPendingCancel`** 全集合，绝不仅比对目标 `QuotePair`）；卖单对称。
- **库存硬上限计入全部在途量**：买侧可挂上限 `max(0, max_abs_inventory - (position + non_terminal_bid_qty))`，卖侧对称。
- **`kPendingNew` 延迟撤单与 `CancelReject`**：未收到 `Ack` 拿到 `order_id` 前只置 `cancel_requested = true`，`Ack` 到达后立即补发撤单；收到 `RejectMessage(cmd_type = kCancelOrder)` 时回退至 `kLive`（若已全成保持终态）。
- **节流器优先级豁免**：`CancelRateThrottler` 对齐 `PretradeRisk` 语义（`max_cancel_ratio_bps = 8000`, `min_cancel_ratio_samples = 10`，分母含总申报笔数），但**绝不拦截 `KillSwitchGuard`、毒流避险撤单和减仓撤单**。
- **OFI 与 TFI 分离**：将最优档位量变化（OFI）与主动成交方向失衡（TFI）拆分为两个独立指标，避免同一笔主动吃单被重复计算两次。
- **净 PnL 核算**：明确扣除每笔成交的 maker/taker 手续费（`net_pnl = spread_capture + inventory_mtm - fees`）。

---

## 5. 验证策略

- **量纲与数值单测**：分别在 1 元、100 元、1,000 元三种股价下验证 `AvellanedaStoikovPricer` 价差（bps）高度一致、永不为负、满足 `bid < ask`。
- **端到端网关压测**：对接 `gateway::protocol` 回环服务 + 噪声吃单机器人，验证 10,000+ 笔报价零自成交、零超仓、断线经 `ResendRequest` 安全收敛。
