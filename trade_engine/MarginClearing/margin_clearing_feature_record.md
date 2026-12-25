# 保证金、实时风险度与多资产清算引擎（MarginClearing）逐特性开发与验收清单（Rev 2）

本清单将 `trade_engine/MarginClearing/` 拆分为 **5 个阶段（Phase 0–4）、19 个细粒度 Feature**，基于 **C++20**，严格遵守 **冻结 `1e8` 定点 Scale、`__int128` 运算、统一钱包与仓位双重守恒、逐仓隔离、ADL 按破产价平账** 约束。

> **状态说明**：已完成首轮 `Gemini Helium (High)` 审查并按全部 P0/P1/P2 意见重构；当前全部特性仍为待开发（`[ ]`）。

---

## Phase 0：工程脚手架、定点工具与合约规范

### [ ] F0.1 初始化 `trade_engine/MarginClearing` CMake 工程

- **目标**：搭建 `margin_clearing`（`STATIC`，alias `margin::clearing`），`target_compile_features(... PUBLIC cxx_std_20)`，仅单向链接 **`trading_common::trading_common`** 与 **`common_ds::common_ds`**；配置 `-Wall -Wextra -Wpedantic -Werror` 及 ASan/UBSan 预设。
- **文件位置**：`trade_engine/MarginClearing/CMakeLists.txt`、`include/margin/`、`src/`、`tests/`
- **核心约束**：不修改现有 `PretradeRisk`、`OmsLedger` 源码。
- **测试验收**：独立构建通过 `smoke_test`。

### [ ] F0.2 多资产 `InstrumentSpec` 与冻结 `1e8` `__int128` 定点库

- **目标**：冻结 Linear 正向合约规范（`contract_multiplier`）、唯一账本 Scale **`kClearingScale = 1e8`**（与 `trading::kPriceScale = 1e4` 无损互转）以及定向舍入 `MulDivRoundUp`/`MulDivRoundDown`（平台保守方向）。
- **文件位置**：`include/margin/types.h`、`include/margin/fixed_math.h`
- **测试验收**：覆盖大名义价值不溢出、正负舍入方向与 `1e4 ↔ 1e8` 往返无损。

---

## Phase 1：出入金/手续费、持仓账本、标记价与保证金计算

### [ ] F1.1 `AccountCashLedger`（Deposit / Withdraw / FeeCalculator）

- **目标**：独立建模出入金流水（更新 `total_deposits`/`total_withdrawals`）、maker/taker 手续费计算（归入 `fee_pool`）以及 `dust_pool`/`interest_pool` 账户。
- **文件位置**：`include/margin/cash_ledger.h`、`src/cash_ledger.cc`
- **测试验收**：覆盖入金、出金不足拒单、手续费向上取整入 `fee_pool`。

### [ ] F1.2 `PositionLedger`（净仓/双向、反手拆账与 `symbol -> accounts` 索引）

- **目标**：精确处理加仓/减仓/全平/反手两步拆账；维护 `symbol_id -> affected_account_ids` 倒排索引支撑高效局部盯市。
- **文件位置**：`include/margin/position_ledger.h`、`src/position_ledger.cc`
- **测试验收**：多空反手手算核对均价与已实现盈亏零误差；索引增删严格一致。

### [ ] F1.3 `MarkPriceEngine`（防插针但不滞后真实指数跳空）

- **目标**：计算 `median(index_price, last_price, index_price + clamp(ewma_basis))`；**不对指数价自身做慢速单步限幅**（仅钳位基差与过滤孤立异常成交），避免真实 -35% 跳空延误强平。
- **文件位置**：`include/margin/mark_price_engine.h`、`src/mark_price_engine.cc`
- **测试验收**：单笔 -50% 异常 `last_price` 插针被过滤；真实 -35% `index_price` 跳空立即跟随。

### [ ] F1.4 阶梯保证金档位校验（含 `IM > MM` 与连续性）

- **目标**：加载 `RiskTierTable` 强校验 `max_notional` 严格递增、`max_leverage > 0`、**`(maint_margin_bps + close_fee_bps) * max_leverage < 10000`**、**`maint_margin_bps + close_fee_bps < 10000`**（防开仓即爆仓与分母除零/变号）及相邻边界连续性（容许 `±1` 定点误差）。
- **文件位置**：`include/margin/risk_tier.h`、`src/risk_tier.cc`
- **测试验收**：构造 `IM <= MM` 或跳跃档位表验证拒载。

### [ ] F1.5 `MarginCalculator`（Linear 逐仓/全仓、平仓费与不动点迭代）

- **目标**：按 §3.2 冻结公式计算 IM/MM/风险度/`P_liq`/`P_bk`（含平仓手续费率 `f`、档位跃迁最多 8 次不动点迭代、多头低杠杆负值钳位 0）；强保证逐仓穿仓**绝不穿透**其他仓位/钱包余额。
- **文件位置**：`include/margin/margin_calculator.h`、`src/margin_calculator.cc`
- **测试验收**：跨档位边界反算权益精确等于 `MM + fee`；逐仓穿仓后钱包剩余余额分毫无损。

---

## Phase 2：资金费率、强平状态机与按需 ADL

### [ ] F2.1 资金费率与两融利息结算（含 `dust_pool` 残差池）

- **目标**：资金费舍入方向按 §1.1 执行，所有 `±1` 定点舍入残差严格记入 `dust_pool`；两融利息记入 `interest_pool`。
- **文件位置**：`include/margin/funding_settler.h`、`src/funding_settler.cc`
- **测试验收**：1,000 个随机多空账户结算后验证 `sum(user_funding) + dust_pool == 0` 精确零误差。

### [ ] F2.2 基于倒排索引的风险度分级扫描

- **目标**：利用 `symbol_id -> affected_account_ids` 精准重算受影响账户（含全仓关联多合约账户），产出预警/强平列表。
- **文件位置**：`src/liquidation_engine.cc`
- **测试验收**：混合盈利/预警/爆仓账户精准筛选，无关联账户零冗余重算。

### [ ] F2.3 `LiquidationEngine`（支持撤单期风险恶化恶性跃迁）

- **目标**：实现预警→撤挂单→分级减仓→保险基金接管 FSM；**`kCancellingOrders` 期间挂单成交恶化允许直跳分级减仓/接管**；强平态禁新开仓；反弹可从预警恢复。
- **文件位置**：`include/margin/liquidation_engine.h`、`src/liquidation_engine.cc`
- **测试验收**：覆盖撤单期抢先成交恶化直跳接管、反弹回退健康态与幂等重复触发。

### [ ] F2.4 `InsuranceFund` 与按需排序 `ADL`（按破产价结算）

- **目标**：平时尚零堆维护开销；保险基金耗尽触发 ADL 时，按受影响合约盈利对手方临时排序 `pnl_pct * effective_leverage`（分母 `<= 0` 安全保护），**严格以破产仓位的 `bankruptcy_price` 结算平账**。
- **文件位置**：`include/margin/insurance_adl.h`、`src/insurance_adl.cc`
- **测试验收**：保险基金归零触发 ADL 后，验证破产仓位与盈利对手方精确平账、守恒差额严格为 0。

---

## Phase 3：双重审计、结算周期与短持锁热更新

### [ ] F3.1 `ClearingAuditor`（钱包守恒 + 独立仓位零和守恒）

- **目标**：严格校验 §3.1 两套权威方程：`sum(wallet_balance) + sum(isolated_margins) + insurance + fee + interest + dust == deposits - withdrawals` 以及衍生品合约下 `sum(users.signed_qty) + insurance.signed_qty == 0`（`wallet_balance` 与 `isolated_margins` 严格分账）。
- **文件位置**：`include/margin/clearing_auditor.h`、`src/clearing_auditor.cc`
- **测试验收**：人为篡改任意余额或仓位 1 个单位即精准报警并定位。

### [ ] F3.2 现货/两融 T+1 与衍生品 T+0 结算周期抽象

- **目标**：`ISettlementCycle` 明确 T+1 仅适用 `kMarginEquity`、T+0 无负债逐日盯市适用期货/永续。
- **文件位置**：`include/margin/settlement_cycle.h`、`src/settlement_cycle.cc`
- **测试验收**：双模式日切均通过正确性校验。

### [ ] F3.3 清算账本快照持久化与校验恢复

- **目标**：二进制紧凑快照覆盖全部账户/仓位/保险基金/三池/累计出入金，附校验和防损坏恢复。
- **文件位置**：`include/margin/snapshot.h`、`src/snapshot.cc`
- **测试验收**：1,000 账户快照→清空→恢复→通过 `ClearingAuditor` 零差额验证。

### [ ] F3.4 `DoubleBuffer<MarginParamSnapshot>` 短持锁原子热更新

- **目标**：将关联档位/费率/乘数打包进**单一快照结构体**原子切换；MTM 循环每小批释放 `ReadGuard`（防写端自旋饿死）。
- **文件位置**：`include/margin/param_store.h`
- **测试验收**：并发读（含 100k 扫描）与写端热更新 10,000 次，TSan 零告警且写端无长时间自旋阻塞。

---

## Phase 4：极端压测与性能基准

### [ ] F4.1 极端 -35% 真实跳空与连环 ADL 混沌测试

- **目标**：10,000 高杠杆多空账户模拟真实指数 -35% 跳空、撤单抢成交、保险基金耗尽与按 `bankruptcy_price` ADL。
- **文件位置**：`trade_engine/MarginClearing/tests/gap_liquidation_chaos_test.cc`
- **测试验收**：结束后双重守恒差额严格为 0，零负可用余额、零死锁中间态。

### [ ] F4.2 十万账户级 Mark-to-Market 吞吐基准

- **目标**：Release `-O3` 测 100,000 账户全量重算与倒排索引局部重算耗时（ms/round）。
- **文件位置**：`trade_engine/MarginClearing/tests/bench/mtm_bench.cc`
- **测试验收**：产出定量吞吐与内存报告。

### [ ] F4.3 全量单元测试与 Sanitizer 验收

- **目标**：Debug、ASan+UBSan、TSan 全量通过。
- **文件位置**：`trade_engine/MarginClearing/tests/`
- **测试验收**：零编译警告、全量通过。
