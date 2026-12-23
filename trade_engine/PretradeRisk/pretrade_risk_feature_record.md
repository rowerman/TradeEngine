# 盘前风控网关（RiskGate）逐特性开发与验收清单（v2 对齐版）

本清单将 `RiskGate` 拆分为 **4 个阶段、13 个可独立编码与验证的 Feature**。账本持久化已统一归口至 `OmsLedger`，本模块聚焦纯内存微秒级风控、新单/撤单双分支、市价单防穿仓与双缓冲配置热更新。

---

## Phase 0：工程脚手架

### [x] F0.1 初始化 C++20 工程并接入 `trading_common`

- **目标**：创建 `riskgate` 目录树与 `CMakeLists.txt`，链接 `trading_common`，开启 ASan / TSan 编译开关。
- **文件位置**：`CMakeLists.txt`、`include/riskgate/`、`src/`、`tests/`
- **测试验收**：`smoke_test` 编译通过并运行成功。

---

## Phase 1：无锁双缓冲与滑动时间窗原语

### [x] F1.1 无锁双缓冲配置容器 `DoubleBuffer<RiskConfig>`

- **目标**：实现读写无锁的配置热更新容器，并支持从 `KV-store` 键 `rg/cfg/risk_rules` 读取/保存配置；配置使用定点数、整数 BPS/PPM、带版本的显式二进制编码，标的配置包含昨收价、涨跌停价和 tick size。
- **文件位置**：`include/riskgate/common/risk_config.h`、`include/riskgate/common/double_buffer.h`、`include/riskgate/gateway/config_kv_store.h`
- **必写函数**：`ReadGuard AcquireRead()`、`void Update(const RiskConfig& new_cfg)`。
- **测试验收**：4 个读线程高频读取 + 1 个写线程每 10ms 切换配置，验证 `version` 与关联价格字段一致，TSan 零告警、零字段撕裂；配置 KV 往返、CRC、缺失键和写入失败路径测试通过。

### [x] F1.2 高精度滑动时间窗计数器 `SlidingWindowCounter`

- **目标**：基于 `std::chrono::steady_clock` 实现 1ms 环形时间桶；默认统计最近 1000ms，支持 `Record()`、`Count()`、显式 `TimePoint` 和 `Reset()`，分别实例化统计下单与撤单频率。
- **文件位置**：`include/riskgate/common/sliding_window.h`
- **测试验收**：模拟精确跨时间窗边界、环形槽复用和大时间跳跃，验证过期桶计数精确清零；非法窗口长度被拒绝。

---

## Phase 2：基于 `Concepts` 的编译期风控流水线

### [x] F2.1 `RiskRule` Concept 与 `RiskPipeline` 组合器

- **目标**：用 C++20 `Concepts` 和折叠表达式实现编译期短路风控链；规则输入为包含 `OrderCommand` 与 OmsLedger 费率条款的 `RiskOrderRequest`、可变 Context 和 `RiskConfig`，统一返回 `trading::RiskDecision`，拒绝后后续规则不执行。
- **文件位置**：`include/riskgate/rules/concepts.h`、`include/riskgate/rules/pipeline.h`
- **测试验收**：构造 3 条规则验证失败时立即短路，后续规则不执行；空流水线返回完整通过决策，非法规则在编译期被 Concept 排除。

### [x] F2.2 价格笼子校验（涨跌停与基准价偏离）

- **目标**：结合标的昨收价、涨跌停价和 tick size 校验限价/IOC/FOK 价格是否在闭区间内且 tick 对齐；市价单价格必须为 0，并以涨停价作为保守风险价；缺失标的 Fail-Closed。
- **文件位置**：`include/riskgate/rules/price_limit_rule.h`
- **测试验收**：涨停/跌停价通过，超出 1 tick 拒绝；覆盖 tick 不对齐、市价单、缺失标的、非法价格、撤单直通和流水线集成。

### [x] F2.3 自成交防范规则（`SelfTradePreventionRule`）

- **目标**：维护账户在各标的上的活跃订单、最高买价与最低卖价；限价买价不低于最低卖价、卖价不高于最高买价时拒绝，市价单遇到任意对手活跃订单时拒绝。
- **文件位置**：`include/riskgate/rules/stp_rule.h`
- **测试验收**：同账户挂 10.00 卖单后再发 10.00 买单被拒；撤掉卖单后再发买单放行；覆盖同价位多订单、剩余量更新、重复订单号和流水线组合。

### [x] F2.4 速率限制与撤单比规则（同时覆盖新单与撤单分支）

- **目标**：新单校验最近 1000ms 最大委托数；撤单同时校验最大撤单数和撤单比。撤单比达到最小样本后，恰好等于阈值放行，超过阈值返回 `kRateLimited`。
- **文件位置**：`include/riskgate/rules/rate_limit_rule.h`
- **测试验收**：分别测试高频新单、高频撤单和高撤单比拦截；覆盖阈值边界、最小样本、窗口恢复和流水线组合。

### [x] F2.5 资金/持仓预冻结规则（含市价单涨停价防穿仓）

- **目标**：限价买单按 `cmd.price * qty + est_fee` 冻结；市价买单按 `upper_limit_price * qty + est_fee` 冻结；卖单校验并冻结可用持仓；费率来自 OmsLedger 固化在 `RiskOrderRequest` 中的 maker/taker 条款，买方按两档较大值预估，并在 `OrderFreezeRecord` 保存费率快照和预估手续费。
- **文件位置**：`include/riskgate/rules/balance_rule.h`
- **测试验收**：验证市价买单 `price == 0` 仍按涨停价扣减、余额不足精确拒绝；覆盖手续费 ceil、持仓冻结、重复订单、非法参数、溢出和流水线组合。

---

## Phase 3：按 `account_id` 分片与双边回报精准解冻

### [x] F3.1 `AccountContext` 价格改善差额退还与撤单解冻

- **目标**：处理双边 `trading::TradeEvent`（按买方/卖方分别路由）与 `OrderCanceledEvent`，按 `orig_freeze_price` 释放冻结，根据订单实际 maker/taker 角色选择费率并将 `(orig_freeze_price - exec_price) * qty` 在扣除实际费用后退回 `available_cash`。
- **文件位置**：`include/riskgate/account/account_context.h`、`src/account/account_context.cc`
- **测试验收**：10.50 挂买单冻结 1050 元，分别以 10.20 成交 60 股、撤单 40 股，验证实扣 612 元、退还 438 元，冻结余额精确归零。

### [x] F3.2 M 个 `RiskShard` 线程组装与 `MatchCore` MPSC 对接

- **目标**：实现按 `account_id % M` 路由的多分片风控网关，入口队列接收
  `RiskOrderRequest`（订单命令与 OmsLedger 固化费率条款），校验完成后携带
  `req_id` 回传 `RiskDecision` 唤醒 `OmsLedger`；OmsLedger 落盘冻结后向
  `MatchCore` MPSC 入口投递不含费率的 `OrderCommand`。
- **文件位置**：`include/riskgate/account/risk_shard.h`、`include/riskgate/gateway/risk_gateway.h`
- **测试验收**：通过真实 `matchcore::MpscQueue` 跑通 10 万笔多账户并发
  买卖订单，验证请求与决策零丢失、MatchCore 入口命令字段完整、
  TSan 零竞态，并验证预冻结前后全账户资金及持仓总量守恒。

### [x] F3.3 MatchCore Egress 回报适配器

- **目标**：实现 `riskgate::MatchCoreEventAdapter`，作为 `matchcore::MatchEventSink` 接收 Egress 分发的 `trading::MatchEvent`。适配器在 Egress 返回前复制事件，并将成交回报分别路由到 `maker_account_id % M` 与 `taker_account_id % M` 对应 `RiskShard`；单边订单事件按 `account_id % M` 路由。
- **文件位置**：`include/riskgate/gateway/matchcore_event_adapter.h`、`src/gateway/matchcore_event_adapter.cc`、`tests/integration/matchcore_event_adapter_test.cc`、`CMakeLists.txt`
- **核心约束**：所有 RiskShard 入口队列均有界，队列满时阻塞反压；同一 `TradeEvent` 必须向买卖双方各投递一次，不能因账户相同而漏掉任一角色。
- **测试验收**：覆盖 Ack、Canceled、Rejected 和跨不同账户的 TradeEvent；验证路由目标、事件复制、FIFO 与会话计数一致；并发投递测试通过 TSan 和 ASan。

---

## Phase 4：冷启动头寸同步接口与性能基准

### [x] F4.1 启动状态灌入接口（`LoadInitialState`）

- **目标**：提供由联动层调用的初始化接口，从 `OmsLedger` 权威账本批量加载初始资金、持仓及未决挂单的 `OrderFreezeRecord`，确保重启后与持久化账本 100% 一致。
- **文件位置**：`include/riskgate/account/account_context.h`、`src/account/account_context.cc`、`include/riskgate/account/risk_shard.h`、`include/riskgate/gateway/risk_gateway.h`、`tests/account/account_context_test.cc`、`tests/gateway/risk_gateway_test.cc`
- **核心约束**：整批账户、持仓和活跃订单先校验后发布；买单冻结额与卖单冻结持仓必须和账户快照一致，启动后不得再次灌入。
- **测试验收**：注入含买卖活跃挂单的初始快照后，补发成交/撤单回报，验证解冻与资金计算零误差；非法批次不留下部分账户状态。

### [x] F4.2 编译期静态组合 vs 虚函数多态延迟基准测试

- **目标**：量化对比 `RiskPipeline<Rules...>` 与传统虚函数列表在 1,000 万次校验下的延迟差异。
- **文件位置**：`tests/bench/pipeline_bench.cc`、`tests/CMakeLists.txt`、`docs/rules/pipeline_benchmark.md`
- **核心约束**：两种实现使用相同请求和规则语义；预热后执行 5 轮、每轮 1,000 万次，并以中位数输出单次延迟；性能数字不作为跨机器硬阈值。
- **测试验收**：通过和拒绝场景的决策一致，热循环校验和一致；本机报告输出纳秒级延迟和静态/虚函数延迟比。
