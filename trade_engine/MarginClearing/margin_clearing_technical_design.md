# 保证金、实时风险度与多资产清算引擎（MarginClearing）技术设计文档（Rev 2）

## 1. 项目概述与设计目标

本项目旨在构建一个 **面向正向（Linear，U 本位）永续/期货与两融多资产场景的保证金、实时盯市（Mark-to-Market）、强平与 ADL 清算引擎**（目录 `trade_engine/MarginClearing/`，命名空间 `margin`，CMake target `margin::clearing`）。独立于现有现货 `PretradeRisk`/`OmsLedger`。

### 1.1 依赖边界与定点 Scale 冻结

- `target_compile_features(margin_clearing PUBLIC cxx_std_20)`，仅单向链接 **`trading_common::trading_common`** 与 **`common_ds::common_ds`**。
- **唯一权威定点 Scale 冻结**：核心账本价格与金额统一采用 **`kClearingScale = 100'000'000`（`1e8`，8 位小数）**，并提供与 `trading::kPriceScale = 10'000` 的精确整倍（`× 10'000`）无损转换函数；所有乘除中间态强制使用 **`__extension__ __int128`**。
- **保守舍入方向冻结（平台零亏空）**：保证金需求（IM/MM）、手续费、亏损与支付资金费一律 **向上取整（RoundUp）**；可用保证金、返还、盈利与收取资金费一律 **向下取整（RoundDown）**；所有舍入残差统一归入 **`dust_pool`**。

---

## 2. 整体分层架构

```text
+-------------------------------------------------------------------+
| 外部驱动与资金流入口                                                 |
| - Deposit/Withdraw / MarkPriceFeed / TradeFill / FundingClock      |
+-------------------------------------------------------------------+
                |
                v
+-------------------------------------------------------------------+
| [Layer 3] 清算、强平状态机与资金结算                                  |
| - LiquidationEngine（预警->撤挂单->分级减仓->接管，支持恶性跃迁）     |
| - AdlSelector（按需延迟排序，按破产价 bankruptcy_price 结算平账）     |
| - InsuranceFund（强平盈余注入 / 穿仓赔付 / 破产价核算）              |
| - FundingAndInterestSettler（残差归 dust_pool + 利息归 interest_pool）|
+-------------------------------------------------------------------+
                |
                v
+-------------------------------------------------------------------+
| [Layer 2] 账户、标记价与保证金核心                                    |
| - AccountCashLedger（Deposit/Withdraw/FeeCalculator 独立建模）      |
| - MarkPriceEngine（指数价防滞后 + median/basis 钳位过滤插针）         |
| - MarginCalculator（Linear 合约公式 + 阶梯档位不动点迭代）            |
| - PositionLedger（净仓/双向、反手拆账、symbol->accounts 倒排索引）    |
| - ClearingAuditor（统一钱包守恒式 + 独立仓位零和守恒式）              |
+-------------------------------------------------------------------+
                |
                v
+-------------------------------------------------------------------+
| [Layer 1] 多资产规范与原子参数快照                                    |
| - InstrumentSpec（contract_multiplier / T+0 vs T+1 / 档位表）      |
| - MarginParamSnapshot（打包进单个 DoubleBuffer 原子切换，短持锁）     |
| - FixedMath128（__int128 安全乘除与定向舍入）                        |
+-------------------------------------------------------------------+
```

---

## 3. 核心数学模型（Linear 正向合约冻结）

设合约乘数为 $M$（`contract_multiplier`），有符号仓位为 $Q$（多 $Q>0$，空 $Q<0$），开仓均价为 $E$，标记价为 $P_m$，平仓手续费率为 $f$，当前档位维持保证金率为 $m$、速算扣除额为 $D$。

### 3.1 统一复式记账守恒式（消除前后矛盾）

1. **全局资金守恒（严格精确到 1 个 `1e-8` 定点单位）**：
   冻结账户分账口径：**`wallet_balance` 仅指全仓/可用钱包现金，`isolated_margin` 独立分账存储（绝不混入 `wallet_balance`）**：
   $$\sum \text{users.wallet\_balance} + \sum \text{users.isolated\_margins} + \text{insurance\_fund.wallet\_balance} + \text{fee\_pool} + \text{interest\_pool} + \text{dust\_pool} \equiv \sum \text{deposits} - \sum \text{withdrawals}$$
   （未实现盈亏 `uPnL` 属于浮动估值，不混入已实现钱包现金恒等式。）
2. **独立全局仓位零和守恒（双边衍生品合约适用；`kMarginEquity` 现货模式需设托管对手户或单独跳过）**：
   $$\sum \text{users.signed\_qty} + \text{insurance\_fund.signed\_qty} \equiv 0$$

### 3.2 逐仓（Isolated）与全仓（Cross）爆仓价/破产价公式

- **未实现盈亏**：$\text{uPnL} = Q \cdot M \cdot (P_m - E)$。
- **维持保证金**：$\text{MM}(|Q|, P) = |Q| \cdot M \cdot P \cdot m - D$。
- **爆仓价 `P_liq`（满足 $\text{equity}(P) = \text{MM}(|Q|, P) + |Q| \cdot M \cdot P \cdot f$）**：
  - 逐仓可用权益 $W = \text{isolated\_margin}$（严格隔离，**穿仓绝不穿透其他逐仓仓位或钱包可用余额**）；
  - 全仓可用权益 $W = \text{wallet\_balance} + \sum_{k \neq i} \text{uPnL}_k - \sum_{k \neq i} (\text{MM}_k + \text{fee}_k)$（显式依赖其他持仓合约最新 MarkPrice）；
  - 解析求解：
    - 多头：$P_{\text{liq,long}} = \frac{Q \cdot M \cdot E - W - D}{Q \cdot M \cdot (1 - m - f)}$
    - 空头：$P_{\text{liq,short}} = \frac{|Q| \cdot M \cdot E + W + D}{|Q| \cdot M \cdot (1 + m + f)}$（注意分子中 **$+W + D$** 与多头相反！）
  - **档位跃迁不动点迭代**：算出 $P_{\text{liq}}$ 后重算名义价值 $|Q| \cdot M \cdot P_{\text{liq}}$，若跨入新 `RiskTier` 则用新 $(m, D)$ 迭代（最多 8 次收敛）；结果 $\le 0$ 时钳位为 `0`。
- **破产价 `P_bk`**：令 $m = 0, D = 0$ 代入求解，代表权益恰够支付平仓手续费时的价格（转 `1e8` 定点时**多头向上取整、空头向下取整**，防破产户因 1 单位舍入出现 `-1` 负余额）。

### 3.3 `RiskTier` 严格校验不变量

1. `max_notional` 严格递增且 `max_leverage > 0`；
2. **`(maint_margin_bps + close_fee_bps) * max_leverage < 10000` 且 `maint_margin_bps + close_fee_bps < 10000`**（同时确保 `IM > MM + close_fee` 防开仓瞬间即爆仓，以及爆仓价分母 `1 - m - f > 0` 防除零/符号反转）；
3. 相邻档位边界连续性校验（允许整数除法 `±1` 定点容差）。

---

## 4. 关键机制、性能优化与防死锁

- **ADL 结算价与性能策略**：
  - **结算价铁律**：触发 ADL 时，被减仓盈利对手方**必须按破产仓位的 `bankruptcy_price` 对冲结算**（非 MarkPrice），否则穿仓缺口无法平账！
  - **按需延迟排序（替代全局 O(N log N) 实时堆）**：平时零堆维护开销；仅在保险基金耗尽触发 ADL 的极低频路径中，针对受影响合约筛选盈利对手方（校验分母 `> 0` 防除零），用 `std::sort` / `std::nth_element` 按 `pnl_pct * effective_leverage` 降序扣减。
- **强平恶性跃迁**：`kCancellingOrders` 期间若挂单抢先成交加仓导致风险度恶化，允许**直接跃迁**至 `kPartialDeleveraging` 或 `kBankruptcyTakeover`。
- **`MarkPriceEngine` 区分插针与真实跳空**：用 `median(index_price, last_price, index_price + clamp(ewma_basis))` 过滤异常 `last_price` 插针；**不对指数价自身做慢速单步限幅**，防止真实 -35% 跳空时人为滞后强平放大穿仓亏损。
- **`DoubleBuffer` 短持锁与原子参数包**：核查 `common/common_ds/include/common_ds/double_buffer.h`，其 `Update()` 在写锁内自旋等待旧槽 `readers == 0`。因此：① 所有关联表（档位/费率/乘数）**打包进同一个 `MarginParamSnapshot`** 原子切换；② MTM 扫描**按小批（如每 256 账户）或单次快照拷贝指针后立即释放 `ReadGuard`**，避免长持导致写端 100% CPU 自旋阻塞。
- **受影响账户倒排索引**：维护 `symbol_id -> active_account_ids`（全仓账户订阅其持仓的任一合约），标记价更新仅精准重算关联账户。

---

## 5. 验证策略

- **极端跳空混沌测试**：10,000 个高杠杆多空混合账户遭遇真实 -35% 指数跳空 + 保险基金耗尽 + ADL 按 `bankruptcy_price` 结算，验证**两套守恒式误差严格为 0**。
- **吞吐基准**：Release `-O3` 测 100,000 活跃账户单轮 Mark-to-Market 全量重算耗时与倒排索引加速比。
