# TradeEngine 版本更新记录（CHANGELOG）

本文档按功能实现脉络将仓库自首个提交（`a26864d`，2026-11-24）至当前的核心演进划分为 **27 个演进批次**（合计 **461 个批次内 commit**；另含 Batch 12 与 Batch 13 之间的 3 个文档/目录重构提交 `04bdef7`、`84dd0db`、`7fd172a`、Batch 14 与 Batch 15 之间的文档提交 `ca8471a`、Batch 15 之后的文档/审查修复提交 `d59685b`、`909bb61`、Batch 16 与 Batch 17 之间的收尾/规划文档提交 `a59c0bf`、`7937d87`、Batch 17 与 Batch 18 之间的文档提交 `50d88a2`、Batch 20 之后的文档提交 `c9d1a34`、Batch 21 之后的文档提交 `87a587d`、Batch 22 之后的文档提交 `7de09ca` 以及 Batch 23 与 Batch 24 之间的 `common_ds::DoubleBuffer` 内存序修复提交 `60af07b`），用于追踪整个交易系统从分布式存储底座到核心交易引擎、V2 架构演进、全链路可观测性接入、通用 Reactor 网络库（`common/net`）、轻量级 C++20 协程库（`common/coro`）、分层内存分配器（`common/tcmalloc_lite`）、三者向主体模块的可选接入与基准对比（`refine/20261225`）、零依赖原生 Linux 异步 I/O 引擎（`common/io_uring`）、零拷贝 SBE 二进制编解码库（`common/sbe`）、纳秒级无锁 Flight Recorder 与链路追踪库（`common/tracing`）、协程化异步 RPC 框架（`common/rpc`）、算法交易与智能拆单引擎（`trade_engine/AlgoEngine`）、事件驱动量化回测引擎（`trade_engine/BacktestEngine`）、策略 SDK 与 Avellaneda-Stoikov 做市引擎（`trade_engine/MarketMaker`）、保证金、实时风险度与多资产清算引擎（`trade_engine/MarginClearing`）、旁路异常交易监控与合规审计引擎（`trade_engine/Surveillance`）、`RaftKV` 时序存储与压缩增强（`refine/20261225_raftkv_ts`）以及 `RaftProxy` 协议增强、管理面与 `te::net` 接入（`refine/20261225_raftproxy_ext`）的完整历程。

## 演进路线总览

```mermaid
flowchart LR
    B1["Batch 1: RaftKV\n(34 commits)"] --> B2["Batch 2: RaftPD\n(18 commits)"]
    B2 --> B3["Batch 3: RaftProxy\n(21 commits)"]
    B3 --> B4["Batch 4: common +\nMatchEngine (17)"]
    B4 --> B5["Batch 5: FeedHub\n(10 commits)"]
    B5 --> B6["Batch 6: RiskGate\n(15 commits)"]
    B6 --> B7["Batch 7: OmsLedger\n(13 commits)"]
    B7 --> B8["Batch 8: TradeBridge\n(11 commits)"]
    B8 --> B9["Batch 9: Monorepo\n整合 (4)"]
    B9 --> B10["Batch 10: V2 演进\nrefine/20261215 (29)"]
    B10 --> B11["Batch 11: 学习文档\n(2 commits)"]
    B11 --> B12["Batch 12: Telemetry 接入\nrefine/20261223 (12)"]
    B12 --> B13["Batch 13: common/net\nReactor 网络库 (24)"]
    B13 --> B14["Batch 14: common/coro\nC++20 协程库 (19)"]
    B14 --> B15["Batch 15: common/tcmalloc_lite\n分层内存分配器 (17)"]
    B15 --> B16["Batch 16: 公共基础库接入\nrefine/20261225 (12)"]
    B16 --> B17["Batch 17: common/io_uring\n异步 I/O 引擎 (19)"]
    B17 --> B18["Batch 18: common/sbe\n零拷贝编解码库 (17)"]
    B18 --> B19["Batch 19: common/tracing\nFlight Recorder 与追踪 (18)"]
    B19 --> B20["Batch 20: common/rpc\n协程化异步 RPC 框架 (17)"]
    B20 --> B21["Batch 21: trade_engine/AlgoEngine\n算法交易与拆单引擎 (18)"]
    B21 --> B22["Batch 22: trade_engine/BacktestEngine\n事件驱动量化回测引擎 (18)"]
    B22 --> B23["Batch 23: trade_engine/MarketMaker\n策略 SDK 与做市引擎 (17)"]
    B23 --> B24["Batch 24: trade_engine/MarginClearing\n保证金与多资产清算引擎 (17)"]
    B24 --> B25["Batch 25: trade_engine/Surveillance\n旁路监控与合规审计引擎 (17)"]
    B25 --> B26["Batch 26: RaftKV\n时序存储与压缩增强 (22)"]
    B26 --> B27["Batch 27: RaftProxy\n协议增强与 te::net 接入 (23)"]
```

| 批次 | 主题 | 时间范围 | Commit 数 | 范围（起 → 止） |
| :--- | :--- | :--- | ---: | :--- |
| **Batch 1** | `RaftKV`（分布式 Raft + LSM 存储引擎） | 2026-11-24 ~ 2026-11-29 | 34 | `a26864d` → `0c03a17` |
| **Batch 2** | `RaftPD`（分布式调度、Lease 与 TSO 控制面） | 2026-11-29 ~ 2026-11-30 | 18 | `2ef400a` → `b357962` |
| **Batch 3** | `RaftProxy`（协程 RESP 代理与 MVCC 事务） | 2026-12-01 | 21 | `2a72a0d` → `f27395e` |
| **Batch 4** | `trading_common` 与 `MatchEngine`（撮合核心） | 2026-12-07 ~ 2026-12-08 | 17 | `cf1e71b` → `98f4437` |
| **Batch 5** | `FeedHub`（低延迟行情分发与 L2/K 线） | 2026-12-08 ~ 2026-12-09 | 10 | `9f069ed` → `4572629` |
| **Batch 6** | `PretradeRisk` / `RiskGate`（盘前风控） | 2026-12-09 | 15 | `2c518b9` → `2286cec` |
| **Batch 7** | `OmsLedger`（协程 OMS 与清结算账本） | 2026-12-09 | 13 | `57366fc` → `18803d7` |
| **Batch 8** | `TradeBridge`（一期四模块联调与混沌验收） | 2026-12-10 ~ 2026-12-15 | 11 | `48df7e9` → `21e0291` |
| **Batch 9** | Monorepo 历史整合（合入 Raft 三件套） | 2026-12-15 | 4 | `ed1bf58` → `e4deb82` |
| **Batch 10** | TradeEngine V2 演进（`refine/20261215`） | 2026-12-15 ~ 2026-12-21 | 29 | `bb74fc4` → `46ae18f` |
| **Batch 11** | 学习文档与交互式拓扑图 | 2026-12-21 ~ 2026-12-22 | 2 | `abb83ab` → `dd96052` |
| **Batch 12** | Telemetry 全链路观测接入（`refine/20261223`） | 2026-12-23 | 12 | `a583b63` → `72b48b9` |
| **Batch 13** | `common/net`（轻量级 Reactor 网络库，F0.1–F5.4） | 2026-12-23 ~ 2026-12-24 | 24 | `3691d2c` → `2834f24` |
| **Batch 14** | `common/coro`（轻量级 C++20 无栈协程库，F0.1–F4.2 + 审查收尾） | 2026-12-24 | 19 | `7c27623` → `91b0e14` |
| **Batch 15** | `common/tcmalloc_lite`（简化版 TCMalloc 分层内存分配器，F0.1–F4.2 + 审查收尾） | 2026-12-24 | 17 | `f23da48` → `65c4e32` |
| **Batch 16** | 公共基础库接入主体模块（`refine/20261225`，I0.1–I4.3） | 2026-12-25 | 12 | `fd2c7b9` → `bed62f5` |
| **Batch 17** | `common/io_uring`（零依赖原生 Linux 异步 I/O 引擎，F0.1–F4.4） | 2026-12-25 | 19 | `6807f0b` → `7dee31f` |
| **Batch 18** | `common/sbe`（零拷贝 SBE 二进制编解码库，F0.1–F4.3 + P2 收口） | 2026-12-25 | 17 | `b77dc27` → `9c0b14d` |
| **Batch 19** | `common/tracing`（纳秒级无锁 Flight Recorder 与链路追踪，F0.1–F4.3 + 热路径优化） | 2026-12-25 ~ 2026-12-26 | 18 | `b76e1a3` → `d6e4688` |
| **Batch 20** | `common/rpc`（C++20 协程化异步 RPC 框架，F0.1–F4.4） | 2026-12-26 | 17 | `856caa0` → `c7ac284` |
| **Batch 21** | `trade_engine/AlgoEngine`（算法交易与智能拆单引擎，F0.1–F4.4） | 2026-12-26 | 18 | `8ba4dd4` → `baf1f5c` |
| **Batch 22** | `trade_engine/BacktestEngine`（事件驱动量化回测引擎，F0.1–F4.3 + P2 清理） | 2026-12-26 | 18 | `01079ad` → `a2b966a` |
| **Batch 23** | `trade_engine/MarketMaker`（策略 SDK 与 Avellaneda-Stoikov 做市引擎，F0.1–F4.3 + P2 收尾） | 2026-12-27 | 17 | `e58b9a9` → `a535ce0` |
| **Batch 24** | `trade_engine/MarginClearing`（保证金、实时风险度与多资产清算引擎，F0.1–F4.3） | 2026-12-27 | 17 | `f9a6c60` → `a2bf0eb` |
| **Batch 25** | `trade_engine/Surveillance`（旁路异常交易监控与合规审计引擎，F0.1–F4.2 + P2 清理） | 2026-12-27 | 17 | `f5c13e8` → `08ee5c6` |
| **Batch 26** | `raft_storage/RaftKV`（时序存储与压缩增强，`refine/20261225_raftkv_ts`，F0.1–F4.2） | 2026-12-29 | 22 | `56a7dec` → `69710c0` |
| **Batch 27** | `raft_storage/RaftProxy`（协议增强、管理面与 `te::net` 接入，`refine/20261225_raftproxy_ext`，F0.1–F4.3） | 2026-12-29 | 23 | `f0d8d75` → `9d85b20` |
| **合计** | — | 2026-11-24 ~ 2026-12-29 | **461** | `a26864d` → `9d85b20` |

---

## Batch 1：`RaftKV` — 分布式 Raft + LSM 存储引擎（34 commits）

从零构建非阻塞网络层、RPC 框架、LSM-Tree 持久化引擎、Raft 共识协议以及 KV 服务端/客户端与压测工具。

- `a26864d` (2026-11-24) `Phase0: env setup`
- `a7551ee` (2026-11-24) `feat: P1.1+P1.2, common struct`
- `918c885` (2026-11-24) `feat: P1.3 logger+MPSC`
- `0f850e1` (2026-11-24) `feat: P2.1 TCP Bytes buffer`
- `2e8f87b` (2026-11-24) `feat: P2.2 Channel+Poller机制 实现非阻塞的文件读写`
- `1be39e1` (2026-11-24) `feat: P2.3 Eventloop+TimerQueue 负责处理所有fd`
- `361f7ca` (2026-11-24) `feat: P2.4 Tcpserver`
- `6d1f13c` (2026-11-25) `feat: P2.5 tcpclient`
- `c82f0ae` (2026-11-25) `feat: P2.6 proto and frame`
- `1350ee9` (2026-11-25) `feat: P2.7 rpcclient+rpcserver`
- `aa098a9` (2026-11-25) `feat: P3.1 skiplist and memtable`
- `85c19fe` (2026-11-25) `feat: P3.2 wal: disk pre write`
- `1bd541b` (2026-11-25) `feat: P3.3 bloom filter and lru cache`
- `7d8f828` (2026-11-25) `feat: P3.4 sstable`
- `95d5a04` (2026-11-26) `feat: P3.5 merging iterator`
- `b8a3018` (2026-11-26) `feat: P3.6 VersionSet and Leveled Compaction`
- `f676f57` (2026-11-27) `feat: P2.7 LSMTree(top wrapper)`
- `cd9d021` (2026-11-27) `feat: P4.1 raft log`
- `dd31fe7` (2026-11-27) `feat: P4.2 raft_transport layer`
- `c86606b` (2026-11-27) `feat: P4.3 raft_node`
- `bb3f12b` (2026-11-27) `feat: P4.4 raft vote priciple`
- `d4994c2` (2026-11-27) `feat: P4.5 log copy and quick back`
- `ac0ad96` (2026-11-28) `feat: P4.6 readindex`
- `dd91788` (2026-11-28) `feat: P4.7 raft log snapshot zip and unzip`
- `2b4602a` (2026-11-28) `feat: P4.8 dymanic node add and delete`
- `2fdaf1f` (2026-11-28) `feat: P5.1 session table and kv state machine`
- `2009c94` (2026-11-28) `feat: P5.2 real raft transport`
- `274d8af` (2026-11-28) `feat: P5.3 kv server and executable`
- `9bebda6` (2026-11-28) `feat: P5.4 kv client and cli`
- `24475d5` (2026-11-29) `feat: P6.1 cluster demo and failover drill`
- `db3bec4` (2026-11-29) `feat: P6.2 whole test`
- `0e58bf5` (2026-11-29) `feat: P6.3.2-P6.3.6 压测前运行时工具`
- `145beba` (2026-11-29) `feat: P6.3.7 benchmark and raft config optimization`
- `0c03a17` (2026-11-29) `update readme`

---

## Batch 2：`RaftPD` — 分布式调度、Lease 与 TSO 控制面（18 commits）

实现集群元数据状态机、ID 分配器、Leader Lease、TSO 时间戳分配、副本/均衡/分裂调度器，并与 `RaftKV` 完成联调。

- `2ef400a` (2026-11-29) `feat: P0 project initial`
- `b7f48ad` (2026-11-29) `feat: P1.2 region info`
- `9c3873d` (2026-11-30) `feat: P1.3 cluster info--manage region & store read`
- `87d93b7` (2026-11-30) `feat: P2.1 metadata_state_machine`
- `62c83ec` (2026-11-30) `feat: P2.2 id allocator`
- `d884859` (2026-11-30) `feat: P3.1 lease manager`
- `53db64e` (2026-11-30) `feat: P3.2 tso allocator`
- `689c6ab` (2026-11-30) `feat: P4.1 operator`
- `ff1e235` (2026-11-30) `feat: P4.2 operator controller`
- `d345f00` (2026-11-30) `feat: P4.3 replica checker`
- `c26673b` (2026-11-30) `feat: P4.4 balance scheduler`
- `d424e65` (2026-11-30) `feat: P4.5 split checker`
- `87cf55d` (2026-11-30) `feat: P5.1 config`
- `549fc40` (2026-11-30) `feat: P5.2 pd server`
- `ce8de89` (2026-11-30) `feat: P6.1 pass`
- `4435c0b` (2026-11-30) `feat: P6.2 tso pass`
- `812caf4` (2026-11-30) `feat: support RaftPD integration`
- `b357962` (2026-11-30) `feat: P6.3 integrate with RaftKV`

---

## Batch 3：`RaftProxy` — 协程 RESP 代理与 MVCC 分布式事务层（21 commits）

基于 C++20 协程实现 `Task`/`Executor`/`WhenAll`、RESP 协议解析、PD 路由缓存、熔断后端客户端以及 MVCC 两阶段提交与锁解析。

- `2a72a0d` (2026-12-01) `feat: P0 initial`
- `96e4f5a` (2026-12-01) `feat: implement Task coroutine primitive`
- `f7c671e` (2026-12-01) `feat: P1.2 executor`
- `9ef37db` (2026-12-01) `feat: P1.3 whenall`
- `fb2d365` (2026-12-01) `feat: P2.1 protocol resp value`
- `1b60649` (2026-12-01) `feat: P2.2 protocol resp parser`
- `7402b39` (2026-12-01) `feat: P3.1 status and rpc-waiter`
- `5b35c96` (2026-12-01) `feat: P3.2 pd client`
- `2bcf9dd` (2026-12-01) `feat: P3.3 region cache`
- `0691de9` (2026-12-01) `fix: P3.2 GetRegionKey bug`
- `cfe4cbf` (2026-12-01) `feat: P3.4 circuit_breaker and kv backend client`
- `1b3e21c` (2026-12-01) `feat: P4.1 Key GET SET DEL`
- `77aad49` (2026-12-01) `feat: P4.2 MGET MSET`
- `cebbcc7` (2026-12-01) `feat: P5.1 mvcc batch write`
- `1e4aff2` (2026-12-01) `feat: cooperation with RaftProxy`
- `a325af6` (2026-12-01) `feat: P5.2 txn context snapshot read`
- `a7efc96` (2026-12-01) `feat: conditional batch write for transactions`
- `f4a7570` (2026-12-01) `feat: P5.3 transaction coordinator`
- `f26d296` (2026-12-01) `feat: P5.4 lock resolver`
- `3bba80b` (2026-12-01) `feat: P6.1 proxyserver`
- `f27395e` (2026-12-01) `feat: P6.2 whole test`

---

## Batch 4：`trading_common` 与 `MatchEngine` — 公共契约与撮合核心（17 commits）

定义跨模块公共交易类型与事件，构建无锁 SPSC/MPSC 队列、PMR 对象池、`OrderBook`、`Sequencer`、`MatchingShard`、`EgressRouter` 及快照/恢复适配器。

- `cf1e71b` (2026-12-07) `feat: TradeEngine common define, which is used in all modules`
- `03102f9` (2026-12-07) `feat-Match Engine: P0 architechture`
- `a364365` (2026-12-07) `feat-Match Engine: P1.1 spsc`
- `04644ee` (2026-12-07) `feat-Match Engine: P1.2 mpsc`
- `bbc5908` (2026-12-07) `feat-Match Engine: P1.3 pmr object pool`
- `97e4773` (2026-12-07) `feat-Match Engine: P2.1 OrderNode and PriceLevel`
- `9e83ca4` (2026-12-07) `feat-Match Engine: P2.2 OrderBook`
- `67ee1c3` (2026-12-07) `feat-Match Engine: P2.3 L2 Level Delta`
- `d2b02a8` (2026-12-08) `feat-Match Engine: P3.1 matching shard and sequencer`
- `8e69721` (2026-12-08) `feat: range id allocator`
- `6fb894f` (2026-12-08) `update agents.md`
- `36adfd0` (2026-12-08) `update agents.md`
- `b2099fa` (2026-12-08) `feat-Match Engine: P3.2 EgressRouter and other three modules init`
- `792a931` (2026-12-08) `feat-Match Engine: P3.3 compare speed between orderpool and allocator`
- `41c333a` (2026-12-08) `feat-Match Engine: P3.4 adapter for raftpd's range id allocator`
- `83181af` (2026-12-08) `feat-Match Engine: P4.1 snapshotBackend adapter`
- `98f4437` (2026-12-08) `feat-Match Engine: P4.2 recoveryloader`

---

## Batch 5：`FeedHub` — 低延迟行情分发与 L2/K 线引擎（10 commits）

实现行情协议解码、序列号缺口检测、SPMC 无锁广播环、`L2OrderBook`、K 线聚合器、KV/DuckDB 适配器以及追平恢复管理。

- `9f069ed` (2026-12-08) `feat-Feedhub: P0 initial`
- `24a22c2` (2026-12-09) `feat-FeedHub: P1.1 protocol and decoder`
- `a8a469f` (2026-12-09) `feat-FeedHub: P1.2 SeqnumDetect`
- `73af1be` (2026-12-09) `feat-FeedHub: P1.3 SPMC no lock ring buffer`
- `882c6aa` (2026-12-09) `feat-FeedHub: P2.1 simple L2 Orderbook`
- `2db8545` (2026-12-09) `feat-FeedHub: P2.2 K bar and trade tick`
- `342bf65` (2026-12-09) `feat-FeedHub: P3.1 & P3.3 KVMarketStore and adaptor`
- `2a633ff` (2026-12-09) `feat-FeedHub: P3.2 duckdb adapter`
- `4aa16ad` (2026-12-09) `feat-FeedHub: P4.1 recovery manager`
- `4572629` (2026-12-09) `feat-FeedHub: P4.2 three consumers Overrun`

---

## Batch 6：`PretradeRisk` / `RiskGate` — 盘前风控引擎（15 commits）

实现 `DoubleBuffer` 热更新配置、滑动窗口计数、C++20 `RiskRule` Concept 静态流水线（限价/防自成交/限流/撤单比/资金持仓预冻结）与 `RiskShard`。

- `2c518b9` (2026-12-09) `feat-RiskGate: P0 initial`
- `62222d2` (2026-12-09) `feat-RiskGate: P1.1 doublebuffer`
- `5c9b63b` (2026-12-09) `feat-RiskGate: P1.2 sliding windows counter`
- `94f4807` (2026-12-09) `feat-RiskGate: P2.1 riskrule concept and riskpipeline`
- `9238216` (2026-12-09) `feat-RiskGate: P2.2 price_limit_rule`
- `fdf1cf1` (2026-12-09) `feat-RiskGate: P2.3 self trade prevention rule`
- `da139c3` (2026-12-09) `feat-RiskGate: P2.4 rate limit and cancel ratio limit`
- `62184fc` (2026-12-09) `feat-RiskGate: P2.5 cash and position pre froze`
- `b383943` (2026-12-09) `feat-RiskGate: P3.1 cancel defroze and return cash`
- `65577b9` (2026-12-09) `feat-RiskGate: add actual fee`
- `173d0e6` (2026-12-09) `feat-RiskGate: P3.2 riskshard`
- `4050e29` (2026-12-09) `feat-RiskGate: P3.3 matchcore egress event adaptor`
- `d2c4c69` (2026-12-09) `feat-RiskGate: P4.1 loadinitialstate`
- `05f45ce` (2026-12-09) `feat-RiskGate: P4.2 compare`
- `2286cec` (2026-12-09) `fix: remove duplicate kNotFound case`

---

## Batch 7：`OmsLedger` — 协程 OMS 与清结算账本（13 commits）

实现强类型订单状态机、幂等守卫、协程风控等待与流水线、`ReportDispatcher`、清算引擎、启动恢复与日终对账（`EodReconciler`）。

- `57366fc` (2026-12-09) `feat-OmsLedger: P0.1 initialize project`
- `21b36c7` (2026-12-09) `feat-OmsLedger: P1.1 add typed order state`
- `e435484` (2026-12-09) `feat-OmsLedger: P1.2 Order state machine`
- `357229d` (2026-12-09) `feat-OmsLedger: P1.3 IdempotencyGuard`
- `e85e1d1` (2026-12-09) `feat-OmsLedger: P2.1 riskawaiter and pendingrisktable`
- `a8f0144` (2026-12-09) `feat-OmsLedger: P2.2 OrderCoroPipeline`
- `cba6f42` (2026-12-09) `feat-OmsLedger: P2.3 ReportDispatcher`
- `04ef94c` (2026-12-09) `feat-OmsLedger: P2.4 Matchcore Egress callback adapter`
- `12add69` (2026-12-09) `fix: serialize concurrent KV writes by session order`
- `1818e06` (2026-12-09) `feat-OmsLedger: F3.1 settlement engine`
- `9c004b3` (2026-12-09) `update doc`
- `f215257` (2026-12-09) `feat-OmsLedger: P3.2 start recovery`
- `18803d7` (2026-12-09) `feat-OmsLedger: P4.1 EodReconciler`

---

## Batch 8：`TradeBridge` — 一期四模块联调、A 股回放与运维入口（11 commits）

打通 `OmsLedger`、`RiskGate`、`MatchCore`、`FeedHub` 全链路联动，构建 A 股日线合成订单流、不变量审计器、恢复编排、集群脚本与混沌演练。

- `48df7e9` (2026-12-10) `feat-bridge: P1.1 four modules cooperation`
- `34d55fd` (2026-12-10) `feat-bridge: P1.2 0 copy bridge and network replay adapter`
- `37da6ae` (2026-12-10) `feat-bridge: P2.1 A daily bar make order stream`
- `b432493` (2026-12-10) `feat-bridge: P2.2 SystemInvariantAuditor`
- `d3a8c9d` (2026-12-10) `feat-bridge: P3.1 RecoveryOrchestrator`
- `6cd0b7d` (2026-12-10) `feat-bridge: P3.2 run_full_trading_cluster.sh`
- `132efd2` (2026-12-10) `feat-bridge: P3.3 chaos play`
- `895ddaf` (2026-12-14) `feat: add manager entry`
- `e55629f` (2026-12-14) `feat: entry and management script`
- `48c6a62` (2026-12-15) `feat: add standalone runtime config and persist session table`
- `21e0291` (2026-12-15) `feat: add kv agent config file support`

---

## Batch 9：Monorepo 历史整合（4 commits）

将此前独立开发的 `RaftKV`、`RaftPD`、`RaftProxy` 带完整提交历史合入 `TradeEngine` 仓库，形成统一工程。

- `ed1bf58` (2026-12-15) `feat: import RaftKV with full history`
- `e6c831c` (2026-12-15) `feat: import RaftPD with full history`
- `e8574fd` (2026-12-15) `feat: import RaftProxy with full history`
- `e4deb82` (2026-12-15) `feat: integrate Raft modules into TradeEngine`

---

## Batch 10：TradeEngine V2 演进（`refine/20261215`，29 commits）

按 7 个解耦阶段推进准生产级核心交易系统演进（详见 `refine/20261215/`）：

### Phase 0 — 公共契约冻结与传输抽象（3 commits）
- `bb74fc4` (2026-12-15) `feat-refine-20261215: add context to trading_common`
- `0161335` (2026-12-15) `feat-refine-20261215: add QueueChannel for current no-lock queue`
- `c9cbf2e` (2026-12-15) `feat-refine-20261215: add two mode and Cmake turn on/off`

### Phase 1 — `telemetry` 独立观测库构建（4 commits）
- `42f87d8` (2026-12-15) `feat-refine-20261215: low cost clock and LatencyTracker`
- `94aa72e` (2026-12-15) `feat-refine-20261215: HdrHistogram`
- `b99d5ba` (2026-12-15) `feat-refine-20261215: CPU affinity and mlockall`
- `90bc027` (2026-12-15) `feat-refine-20261215: metrics registry`

### Phase 2 — 四大核心模块热路径微架构性能优化（6 commits）
- `3fd32e4` (2026-12-15) `feat-refine-20261215: riskgate pipeline refactor`
- `62db618` (2026-12-15) `feat-refine-20261215: transform this_thread::yield to SpinWaitPolicy`
- `45e0a94` (2026-12-15) `feat-refine-20261215: remove Omsledger lock and mutex`
- `3da23de` (2026-12-15) `feat-refine-20261215: replace OmsLedger::ReportDispatcher condition_variable pending queue with no lock ring queue`
- `2138dd3` (2026-12-15) `feat-refine-20261215: feedhub inline decode and L2OrderBook/BarAggregator remove lock and zero heap allocate`
- `3aeeaf5` (2026-12-15) `feat-refine-20261215: matchcore and orderbook hot zone cache refine`

### Phase 3 — 交易时段状态机、集合竞价与风控增强（4 commits）
- `4e8018d` (2026-12-16) `feat-refine-20261215: TradingSessionFSM and timechange`
- `837bd2a` (2026-12-16) `feat-refine-20261215: CallAuctionEngine`
- `39eb3a8` (2026-12-16) `feat-refine-20261215: A price cage and bad cancel ratio control`
- `b404d7f` (2026-12-16) `feat-refine-20261215: update AShareReplayDriver`

### Phase 4 — SHM `mmap` 定序事件总线与确定性回放（4 commits）
- `0713598` (2026-12-16) `feat-refine-20261215: SHM mmap ring log memory layout and ShmJournal`
- `4190bb1` (2026-12-16) `feat-refine-20261215: SRMR SHM main bus`
- `a20aa26` (2026-12-17) `feat-refine-20261215: fast journal async persistence`
- `9852678` (2026-12-17) `feat-refine-20261215: deterministic journal replay`

### Phase 5 — 对外二进制报盘网关、行情发布网关与 Drop Copy（5 commits）
- `6c3d7b5` (2026-12-17) `feat-refine-20261215: binary wire protocol codecs`
- `9b40c15` (2026-12-17) `feat-refine-20261215: epoll order entry gateway`
- `c0fec97` (2026-12-17) `feat-refine-20261215: session rate limit and drop copy`
- `cb6a70a` (2026-12-17) `feat-refine-20261215: market data gateway`
- `5283fd7` (2026-12-21) `feat-refine-20261215: external mock client and stop order bot e2e test`

### Phase 6 — 撮合主备热切换与 `RaftPD` 防脑裂仲裁（3 commits）
- `92360c8` (2026-12-21) `feat-refine-20261215: leader lease client and RaftPD fencing token RPCs`
- `94f2e99` (2026-12-21) `feat-refine-20261215: standby runner and silent egress gate`
- `46ae18f` (2026-12-21) `feat-refine-20261215: EpochFence and HA failover chaos test`

---

## Batch 11：学习文档与交互式拓扑图（2 commits）

沉淀项目交互式架构拓扑 HTML、设计哲学说明与数据结构/C++20 学习手册。

- `abb83ab` (2026-12-21) `docs: add interactive topology, design philosophy, and data structures study guides`
- `dd96052` (2026-12-22) `fix: docs/study/html`

---

## Batch 12：Telemetry 全链路观测接入（`refine/20261223`，12 commits）

将此前独立未接入主链路的 `telemetry` 模块系统性接入交易核心引擎与 Raft 存储三件套（详见 `refine/20261223/` 与 `bridge/results/telemetry_integration_report.md`）：

### Phase 0 — C++17 `telemetry::core` 分层与指标扩展（2 commits）
- `a583b63` (2026-12-23) `feat(telemetry): split C++17 telemetry_core from C++20 telemetry target (F0.1)`
- `359af9a` (2026-12-23) `feat(telemetry): extend MetricsRegistry with Raft and storage metrics (F0.2)`

### Phase 1 — 交易核心引擎四阶段打点与可空 Hook 接入（3 commits）
- `12bbb24` (2026-12-23) `feat(bridge): inject optional telemetry options into TradingRuntime (F1.1)`
- `771a1dc` (2026-12-23) `feat(bridge): wire OMS ingress/egress latency and kOms metrics (F1.2)`
- `0163e02` (2026-12-23) `feat(telemetry): add optional Risk, Match, and Feed hooks (F1.3)`

### Phase 2 — 线程调优与 `TradeCore` Prometheus 服务装配（2 commits）
- `ff41c68` (2026-12-23) `feat(bridge): add optional thread affinity, mlock, and RT tuning (F2.1)`
- `92f28d4` (2026-12-23) `feat(bridge): wire MetricsHttpServer and telemetry CLI flags (F2.2)`

### Phase 3 — Raft 存储底座接入 `telemetry::core`（3 commits）
- `0b6140d` (2026-12-23) `feat(raftkv): integrate telemetry::core and /metrics endpoint (F3.1)`
- `dc73c03` (2026-12-23) `feat(raftpd): integrate telemetry::core and /metrics endpoint (F3.2)`
- `02b91dd` (2026-12-23) `feat(raftproxy): integrate telemetry::core and /metrics endpoint (F3.3)`

### Phase 4 — 四端口集成测试与观测开销回归报告（2 commits）
- `2b625e6` (2026-12-23) `test(bridge): add 4-endpoint Prometheus scrape integration test (F4.1)`
- `72b48b9` (2026-12-23) `docs(bridge): add telemetry overhead and scrape jitter report (F4.2)`

---

## Batch 13：`common/net` — 轻量级 Reactor 网络库（24 commits）

参考 `muduo` 的 One Loop Per Thread + Reactor 架构，从零构建 **C++17 核心、兼容 C++20 编译与链接、零 Boost、零业务耦合** 的独立通用网络库 `te::net`（详见 `common/net/net_technical_design.md` 与 `common/net/net_feature_record.md`）。全量 **22/22 测试** 在 Debug C++17、ASan+UBSan+LSan、TSan（`setarch x86_64 -R`）、Release C++20 四种配置下零警告通过；`F5.5`（`IoUringPoller`）作为扩展预留暂未实现。

### Phase 0 — 工程脚手架与构建规范（1 commit）
- `3691d2c` (2026-12-23) `feat(net): initialize CMake scaffold and smoke test (F0.1)`

### Phase 1 — 基础工具库与双缓冲异步日志（6 commits）
- `55fc4f9` (2026-12-23) `feat(net): add NonCopyable, Copyable, and Timestamp (F1.1)`
- `8bd755b` (2026-12-23) `feat(net): add CurrentThread, Thread, and CountDownLatch (F1.2)`
- `3ad3e03` (2026-12-23) `feat(net): add LogStream and synchronous Logging (F1.3)`
- `2f4dda2` (2026-12-23) `feat(net): add WeakCallback, Singleton, ThreadLocal, and ThreadLocalSingleton (F1.4)`
- `6023fbf` (2026-12-23) `feat(net): add BlockingQueue, BoundedBlockingQueue, and ThreadPool (F1.5)`
- `26cf23f` (2026-12-23) `feat(net): add FileUtil, LogFile, and AsyncLogging (F1.6)`

### Phase 2 — Socket 封装、应用层 `Buffer` 与 `UdpSocket`（4 commits）
- `25f02c1` (2026-12-24) `feat(net): add Endian and InetAddress with getaddrinfo Resolve (F2.1)`
- `9da3ad0` (2026-12-24) `feat(net): add SocketsOps and RAII Socket with non-fatal Bind/Listen (F2.2)`
- `a072b1e` (2026-12-24) `feat(net): add auto-growing Buffer with readv and endian helpers (F2.3)`
- `dcad103` (2026-12-24) `feat(net): add UdpSocket with non-blocking I/O and multicast options (F2.4)`

### Phase 3 — 单线程 Reactor 核心（4 commits）
- `a74583a` (2026-12-24) `feat(net): add Channel and callbacks with Tie lifetime guard (F3.1)`
- `f62a5fc` (2026-12-24) `feat(net): add Poller interface with EPollPoller and PollPoller (F3.2)`
- `a7dc69f` (2026-12-24) `feat(net): add EventLoop with eventfd wakeup, LoopOnce, and IgnoreSigPipe (F3.3)`
- `946dc78` (2026-12-24) `feat(net): add Timer, TimerId, and monotonic TimerQueue (F3.4)`

### Phase 4 — 多线程 Reactor 与 TCP 服务端 / 客户端（5 commits）
- `393d174` (2026-12-24) `feat(net): add EventLoopThread and EventLoopThreadPool (F4.1)`
- `2c5442f` (2026-12-24) `feat(net): add Acceptor with EMFILE idle fd fallback and non-fatal Listen (F4.2)`
- `376f0dc` (2026-12-24) `feat(net): add TcpConnection with atomic state, backpressure, and zero-copy Send (F4.3)`
- `ca08624` (2026-12-24) `feat(net): add TcpServer with non-fatal Start and safe worker drain (F4.4)`
- `315c063` (2026-12-24) `feat(net): add Connector with backoff retry and C++20-safe TcpClient (F4.5)`

### Phase 5 — 通用协议、基准测试、独立性验收与 HTTP/1.1 服务端（4 commits）
- `9813d90` (2026-12-24) `feat(net): add LengthHeaderCodec with overflow-safe decoding (F5.1)`
- `7bb521e` (2026-12-24) `feat(net): add Ping-Pong throughput and latency benchmark (F5.2)`
- `fc31907` (2026-12-24) `chore(net): verify standalone C++17/C++20 integration and zero deps (F5.3)`
- `2834f24` (2026-12-24) `feat(net): add lightweight HTTP/1.1 server with Content-Length body parsing (F5.4)`

**Ping-Pong 回环基线（`F5.2`，Release C++17，`127.0.0.1`）**：

| 线程 | 会话 | 包大小 | 吞吐 | QPS | RTT P50 | RTT P99 |
|---:|---:|---:|---:|---:|---:|---:|
| 1 | 1 | 256 B | 7.27 MiB/s (7.62 MB/s) | 29,764.74 msg/s | 32.63 us | 45.85 us |
| 1 | 1 | 4096 B | 107.75 MiB/s (112.98 MB/s) | 27,583.73 msg/s | 34.35 us | 50.40 us |
| 4 | 4 | 256 B | 28.10 MiB/s (29.46 MB/s) | 115,086.66 msg/s | 32.98 us | 47.40 us |
| 4 | 4 | 4096 B | 431.85 MiB/s (452.83 MB/s) | 110,553.19 msg/s | 34.41 us | 50.27 us |

---

## Batch 14：`common/coro` — 轻量级 C++20 无栈协程库（19 commits）

从零构建 **C++20、零 Boost、零反向业务依赖** 的独立无栈协程基础设施 `te::coro`（详见 `common/coro/coro_technical_design.md`、`common/coro/coro_feature_record.md` 与 `common/coro/review_suggestions.md`）。涵盖 `Task<T>`/`Task<void>`/`Task<T&>`、对称转移与 `thread_local` Trampoline 兜底、`Generator<T>`、`SyncWait`、`Executor`/`ThreadPoolExecutor`、`FromCallback`、协作式取消、`AsyncScope`、`WhenAll`、`AsyncEvent`、`AsyncMutex`、`AsyncChannel<T>`、性能基准与 Mock EventLoop 联调。审查收尾后全量 **15/15 测试** 在 Debug、ASan+UBSan、TSan 三种配置下零警告通过。

### Phase 0 — CMake 脚手架与协程探测（1 commit）
- `7c27623` (2026-12-24) `feat(coro): initialize CMake project with C++20 coroutine probe (F0.1)`

### Phase 1 — 核心 `Task` 与 `Generator` 原语（5 commits）
- `606e45e` (2026-12-24) `feat(coro): add Task<T> and Task<void> core frame with noexcept contract (F1.1)`
- `570a45b` (2026-12-24) `feat(coro): add symmetric transfer with thread-local trampoline fallback (F1.2)`
- `ef76e44` (2026-12-24) `feat(coro): add Task<T&> specialization and deduplicate TaskBase (F1.3)`
- `bee3986` (2026-12-24) `feat(coro): add lazy Generator<T> with C++20 input_iterator and view support (F1.4)`
- `927820e` (2026-12-24) `docs(coro): record Phase 0-1 non-blocking review suggestions`

### Phase 2 — 驱动器、执行器、回调桥接、取消与结构化并发（6 commits）
- `40b3395` (2026-12-24) `feat(coro): add SyncWait with lock-held cv notification (F2.1)`
- `3d2bdca` (2026-12-24) `feat(coro): add Executor, InlineExecutor, and SwitchTo (F2.2)`
- `879596e` (2026-12-24) `feat(coro): add ThreadPoolExecutor with graceful drain stop (F2.3)`
- `6320f2c` (2026-12-24) `feat(coro): add FromCallback with single-writer 3-state atomic machine (F2.4)`
- `1ffdce0` (2026-12-24) `feat(coro): add cooperative cancellation with safe stop_callback lifecycle (F2.5)`
- `b8e77d4` (2026-12-24) `feat(coro): add AsyncScope structured concurrency with self-destroying frames (F2.6)`

### Phase 3 — 并发组合子与协程同步原语（4 commits）
- `27a3122` (2026-12-24) `feat(coro): add heterogeneous and homogeneous WhenAll combinator (F3.1)`
- `bca653f` (2026-12-24) `feat(coro): add lock-free manual-reset AsyncEvent (F3.2)`
- `a49b5cf` (2026-12-24) `feat(coro): add starvation-free dual-list FIFO AsyncMutex (F3.3)`
- `4e38f85` (2026-12-24) `feat(coro): add bounded MPMC AsyncChannel with preallocated ring buffer (F3.4)`

### Phase 4 — 基准测试、零依赖验收与审查建议收尾（3 commits）
- `3ef3e41` (2026-12-24) `bench(coro): add switch, sync primitive, and frame alloc benchmarks (F4.1)`
- `a133c32` (2026-12-24) `test(coro): verify zero reverse deps with Mock EventLoop adapter (F4.2)`
- `91b0e14` (2026-12-24) `chore(coro): address high-value review items and add edge-case tests`

---

## Batch 15：`common/tcmalloc_lite` — 简化版 TCMalloc 分层内存分配器（17 commits）

从零构建 **C++17 核心（兼容 C++20）、零业务耦合、Linux 4KB 页对齐（`kPageShift = 12`）、`noexcept` 释放契约** 的三层缓存高并发内存分配器 `te::mem`（详见 `common/tcmalloc_lite/tcmalloc_lite_technical_design.md` 与 `common/tcmalloc_lite/tcmalloc_lite_feature_record.md`）。涵盖 `SystemAlloc`/`SystemAllocAligned`/`SystemFree`、内部定长 `ObjectPool<T>`、`SizeClass`（208 桶）、UBSan 安全 `FreeList`、`Span`/`SpanList`、`PageCache`（合并分裂与超大 Span 安全释放）、`CentralCache`（分桶锁与安全切分）、`ThreadCache`（TLS 无锁快路径、独立 `tls_destroyed` 安全析构与消费端批回收）、统一对外 API、3 层懒分配原子 `RadixPageMap`（`12+12+12` 位）、`TcMallocResource`、`ObjectAllocator<T>` 以及多线程性能基准测试。全量 **12/12 测试** 在普通、ASan+UBSan、TSan（`setarch x86_64 -R`）三种配置下零警告通过。

### Phase 0 — CMake 脚手架与零依赖基座（4 commits）
- `f23da48` (2026-12-24) `feat(tcmalloc_lite): initialize CMake scaffold and smoke test (F0.1)`
- `126f156` (2026-12-24) `feat(tcmalloc_lite): add Linux SystemAlloc/SystemAllocAligned/SystemFree (F0.2)`
- `37080ec` (2026-12-24) `feat(tcmalloc_lite): add internal fixed-size ObjectPool<T> (F0.3)`
- `4a844a0` (2026-12-24) `chore(tcmalloc_lite): address Phase 0 review minor/nit items`

### Phase 1 — 大小类映射与核心数据结构（4 commits）
- `07b9702` (2026-12-24) `feat(tcmalloc_lite): add segmented SizeClass mapping (F1.1)`
- `1165e36` (2026-12-24) `feat(tcmalloc_lite): add UBSan-safe intrusive FreeList (F1.2)`
- `5219a7f` (2026-12-24) `feat(tcmalloc_lite): add Span and circular sentinel SpanList (F1.3)`
- `e5c78f5` (2026-12-24) `feat(tcmalloc_lite): add transitional HashPageMap abstraction (F1.4)`

### Phase 2 — 三层缓存核心实现（5 commits）
- `567486c` (2026-12-24) `feat(tcmalloc_lite): add immortal PageCache::NewSpan/NewSpanLocked (F2.1)`
- `129b9b2` (2026-12-24) `feat(tcmalloc_lite): add PageCache::ReleaseSpanToPageCache coalescing (F2.2)`
- `1c5b000` (2026-12-24) `feat(tcmalloc_lite): add CentralCache::GetOneSpan with safe slicing (F2.3)`
- `844d914` (2026-12-24) `feat(tcmalloc_lite): add CentralCache::FetchRangeObj/ReleaseListToSpans (F2.4)`
- `479b14e` (2026-12-24) `feat(tcmalloc_lite): add TLS ThreadCache with safe teardown (F2.5)`

### Phase 3 — 对外 API、大对象路径与 3 层原子基数树（2 commits）
- `ca9090c` (2026-12-24) `feat(tcmalloc_lite): add unified public API and large-object paths (F3.1)`
- `086a597` (2026-12-24) `feat(tcmalloc_lite): add lock-free 3-level atomic RadixPageMap (F3.2)`

### Phase 4 — 标准适配器与多线程性能基准（2 commits）
- `dddf8da` (2026-12-24) `feat(tcmalloc_lite): add TcMallocResource and ObjectAllocator<T> (F4.1)`
- `65c4e32` (2026-12-24) `bench(tcmalloc_lite): add multi-threaded benchmark vs glibc/pmr (F4.2)`

**多线程基准测试结果（`F4.2`，Release，`te_tcmalloc_lite_bench`，每 batch = 64 个 alloc/free 对）**：

| 场景 | 线程 | `tcmalloc_lite` (M ops/s, P50/P99 ns) | `glibc_malloc` (M ops/s, P50/P99 ns) | `pmr_new_delete` (M ops/s, P50/P99 ns) |
| :--- | ---: | ---: | ---: | ---: |
| `fixed_64b` | 1 | 57.428 (1091 / 2179) | 27.527 (2280 / 2323) | 19.545 (3241 / 3352) |
| `fixed_64b` | 4 | 204.641 (1189 / 2212) | 105.075 (2340 / 3409) | 76.281 (3293 / 6120) |
| `fixed_64b` | 8 | 352.148 (1492 / 2309) | 205.476 (2429 / 4130) | 132.235 (3282 / 7044) |
| `mixed_sizes` | 8 | 113.568 (2192 / 33709) | 92.365 (5380 / 9312) | 80.881 (6186 / 10977) |
| `cross_thread_free` | 1 (1P+1C) | 29.241 (621 / 2140) | 7.422 (3978 / 5033) | 6.442 (4098 / 5018) |
| `cross_thread_free` | 8 | 22.348 (677 / 38951) | 11.785 (4190 / 23361) | 8.208 (2659 / 21470) |

---

## Batch 16：公共基础库（`net` / `coro` / `tcmalloc_lite`）接入主体模块（`refine/20261225`，12 commits）

按“可选开关默认 `OFF`、调用方单向适配、`common/*` 零反向修改、每特性双子 Agent（Implementer + Reviewer）独立审查”原则，完成 `common/net` ↔ `trade_engine/gateway`、`common/tcmalloc_lite` ↔ `trade_engine/MatchEngine`、`common/coro` ↔ `raft_storage/RaftProxy` 的可选接入、横向基准对比以及 `net` ↔ `coro` 真实 `EventLoop` 联调（详见 `refine/20261225/common_infra_integration_summary_report.md`）。

### Phase 0 — 根构建开关统一接入（1 commit）
- `fd2c7b9` (2026-12-25) `build: add optional root CMake switches for net, coro, and tcmalloc_lite (I0.1)`

### Phase 1 — `common/net` ↔ `trade_engine/gateway`（3 commits）
- `1f6e4a6` (2026-12-25) `feat(gateway): add optional te::net backend for OrderEntryGateway (I1.1)`
- `7204d41` (2026-12-25) `feat(gateway): add optional te::net backend for MarketDataGateway (I1.2)`
- `b65f7ae` (2026-12-25) `bench(gateway): add raw_epoll vs te::net comparison benchmark and report (I1.3)`

### Phase 2 — `common/tcmalloc_lite` ↔ `trade_engine/MatchEngine`（3 commits）
- `7e3e72c` (2026-12-25) `feat(matchcore): add OrderBook ReleaseAll/destructor and external pmr resource injection (I2.1)`
- `3a17332` (2026-12-25) `feat(matchcore): add optional te::tcmalloc_lite OrderNode allocator adapter (I2.2)`
- `4d1f01b` (2026-12-25) `bench(matchcore): add four-way allocator benchmark and report (I2.3)`

### Phase 3 — `common/coro` ↔ `raft_storage/RaftProxy`（3 commits）
- `469e6da` (2026-12-25) `feat(raftproxy): add optional te::coro EventLoopExecutor and RpcAwaiter adapter (I3.1)`
- `fd79eb6` (2026-12-25) `feat(raftproxy): migrate Task/WhenAll/AsyncEvent/RpcAwaiter to te::coro and AsyncScope (I3.2)`
- `c8c85e6` (2026-12-25) `bench(raftproxy): add legacy_coro vs te::coro benchmark and report (I3.3)`

### Phase 4 — 真实 `EventLoop` 联调、全链路回归与总结报告（2 commits）
- `ea0fe54` (2026-12-25) `test(bridge): add real EventLoop net+coro integration test (I4.1)`
- `bed62f5` (2026-12-25) `docs(refine): add full-chain regression and summary report (I4.2, I4.3)`

### 收尾修复（紧随 Batch 16）
- 为 `trade_engine/bridge/include/tradebridge/runtime/trading_runtime.h` 中 `TradingRuntimeOptions::fast_journal` 补上 `{}` 默认初始化器，修复 GCC 13 `-Werror=missing-field-initializers` 下 2 个既有测试（`ashare_replay_driver_test`、`session_auction_integration_test`）无法编译的问题。
- 在 `raft_storage/RaftKV/src/net/tcp_connection.cc` 构造函数中启用 `TCP_NODELAY`，将 `rpc_c64` P99.9 尾延迟从 `40.58 ms` 降至 `0.76 ms`（**~53×**）。
- 优化 `raft_storage/RaftProxy/include/raftproxy/coro/te_rpc_awaiter.h`，将 `{loop, cb, completed}` 合并进单个 `RpcCallState` 控制块，使 `std::function` 捕获收敛至 16B SBO。

---

## Batch 17：`common/io_uring` — 零依赖原生 Linux 异步 I/O 引擎（19 commits）

基于纯原生 Linux syscall + `mmap`（**零 `liburing`、零 Boost、零反向业务依赖**）实现 C++17 核心（兼容 C++20）的轻量级 `te::io_uring` 异步 I/O 引擎，完成 Phase 0–4（`F0.1`–`F4.4`）全部 19 个 Feature、独立代码审查修复（Phase 3–4 采用 `qoderclicn` `DeepSeek-Flash` 执行 + `Gemini Helium (High)` 独立审查）以及五配置全量验证与零依赖审计（详见 `common/io_uring/io_uring_technical_design.md` 与 `common/io_uring/io_uring_feature_record.md`）。

### Phase 0 — 工程脚手架与内核基座（1 commit）
- `6807f0b` (2026-12-25) `feat(io_uring): implement Phase 0 CMake scaffold, syscall wrapper, and CapabilityProbe (F0.1, F0.2)`

### Phase 1 — SQ/CQ 环形缓冲与核心 `IoUring` 引擎（4 commits）
- `d5c487c` (2026-12-25) `feat(io_uring): implement F1.1 SQ/CQ mmap, atomic ring pointers, and RingToken`
- `968d808` (2026-12-25) `feat(io_uring): implement F1.2 Sqe, SqeFlag, SqeBuilder, and user_data packing`
- `f3e3903` (2026-12-25) `feat(io_uring): implement F1.3 CqeView batch reaping and CQ_OVERFLOW flush`
- `29741f5` (2026-12-25) `feat(io_uring): implement F1.4 IoUring core instance, SQPOLL fence, and deadline timeout`

### Phase 2 — 文件异步 I/O 与内核注册资源（4 commits）
- `15b7f99` (2026-12-25) `feat(io_uring): implement F2.1 file async I/O ops and sync short-I/O link docs`
- `00b5eed` (2026-12-25) `feat(io_uring): implement F2.2 FixedBuffers with RingToken and inflight guard`
- `d3d536a` (2026-12-25) `feat(io_uring): implement F2.3 FixedFiles sparse table and direct close, sync ABI docs`
- `f0278a1` (2026-12-25) `feat(io_uring): implement F2.4 async timeout and cancel control ops`

### Phase 3 — 网络异步 I/O 与高级内核特性（7 commits）
- `474a31b` (2026-12-25) `feat(io_uring): implement F3.1 basic socket async I/O and poll ops`
- `bdfa7a5` (2026-12-25) `feat(io_uring): implement F3.2 multishot accept and poll`
- `bab2c48` (2026-12-25) `feat(io_uring): complete F3.3 SQPOLL enter accounting and live tests`
- `64b5fb9` (2026-12-25) `fix(io_uring): include io_ring_test_access.h declarations for F3.3`
- `3983801` (2026-12-25) `feat(io_uring): implement F3.4 ProvidedBufferRing with RingToken guard`
- `e4ab29d` (2026-12-25) `feat(io_uring): implement F3.5 MSG_RING cross-ring wakeup`
- `21671e1` (2026-12-25) `chore(io_uring): address Phase 3 P2 review polish items`

### Phase 4 — 生态适配、异步 WAL、性能基准与五配置验收（3 commits）
- `1f69d23` (2026-12-25) `feat(io_uring): implement F4.1 IoUringPoller adapter and EventLoop PollerFactory seam`
- `177e547` (2026-12-25) `feat(io_uring): implement F4.2 AsyncWalWriter with short-write recovery`
- `7dee31f` (2026-12-25) `feat(io_uring): implement F4.3 epoll vs io_uring bench and pass F4.4 five-config verification`

**关键测试与基准结果（`F4.3`–`F4.4`，Linux `6.8.0-155-generic`，Release `-O3`）**：

| Benchmark | Backend | Threads | Size/Batch | Ops | QPS | MB/s | P50(us) | P99(us) | P99.9(us) |
| :--- | :--- | ---: | :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| TCP PingPong | `epoll` | 1 | 256B | 2000 | 83003.4 | 42.50 | 11.56 | 24.69 | 54.04 |
| TCP PingPong | `io_uring` | 1 | 256B | 2000 | 120447.5 | 61.67 | 8.01 | 13.73 | 19.42 |
| TCP PingPong | `epoll` | 1 | 4KB | 2000 | 77236.6 | 632.72 | 13.17 | 26.34 | 31.41 |
| TCP PingPong | `io_uring` | 1 | 4KB | 2000 | 107698.5 | 882.27 | 8.75 | 14.58 | 21.21 |
| TCP PingPong | `epoll` | 4 | 256B | 8000 | 320688.8 | 164.19 | 9.11 | 20.05 | 29.53 |
| TCP PingPong | `io_uring` | 4 | 256B | 8000 | 366561.7 | 187.68 | 8.02 | 16.44 | 26.63 |
| TCP PingPong | `epoll` | 4 | 4KB | 8000 | 287381.9 | 2354.23 | 9.74 | 18.48 | 31.93 |
| TCP PingPong | `io_uring` | 4 | 4KB | 8000 | 301230.7 | 2467.68 | 8.78 | 18.64 | 30.74 |
| WAL append+fdatasync | `sync` | 1 | 16×256B | 500 | 23898.3 | 6.12 | 638.17 | 1026.87 | 1026.87 |
| WAL append+fdatasync | `io_uring` | 1 | 16×256B | 500 | 21040.5 | 5.39 | 676.50 | 1305.74 | 1305.74 |

- **五配置回归**：Debug C++17 / ASan+UBSan / TSan（`setarch x86_64 -R`）/ Release C++17 / Release C++20 均 **13/13 通过，零编译警告**；`common/net` 22/22 与 `IoUringPoller` 可选适配器 Debug / ASan+UBSan / TSan 全通过。
- **环境说明**：宿主机 `6.8.0-155-generic` 支持 live `SQPOLL`（活跃态 `enter_calls=0`）与 `MSG_RING`（双环双向 10,000 条零丢失）；对 `io_uring_register` op 22–26（含 `IORING_REGISTER_PBUF_RING`）连 `arg == NULL` 均返回 `-EINVAL`，F3.4 live 用例优雅 `[SKIP]`。

---

## Batch 18：`common/sbe` — 零拷贝 SBE 二进制编解码库（17 commits）

基于 **C++20、纯 header-only（`INTERFACE` target `te::sbe`）、零外部依赖、零堆分配、零异常热路径、零反向业务耦合** 实现 `te::sbe` 二进制协议编解码库，完成 Phase 0–4（`F0.1`–`F4.3`）全部 16 个 Feature 以及独立代码审查 P2 收口（Phase 3–4 与 P2 修复采用 `qoderclicn` `DeepSeek-Flash` 独立新会话执行 + 新开 `Gemini Helium (High)` 审查子 Agent 独立审查）（详见 `common/sbe/sbe_technical_design.md` 与 `common/sbe/sbe_feature_record.md`）。

### Phase 0 — 工程脚手架与编译期基座（2 commits）
- `b77dc27` (2026-12-25) `feat(sbe): implement F0.1 header-only CMake scaffold and smoke test`
- `b7409cd` (2026-12-25) `feat(sbe): implement F0.2 endianness, sNaN-safe unaligned access, and status contract`

### Phase 1 — 定长消息头、Flyweight 视图与基本字段类型（4 commits）
- `843c37c` (2026-12-25) `feat(sbe): implement F1.1 MessageHeader codec and validation`
- `955fc1c` (2026-12-25) `feat(sbe): implement F1.2 DecoderCursor, EncoderCursor, and FixedBlock views`
- `2b41646` (2026-12-25) `feat(sbe): implement F1.3 FieldDesc, FixedAscii, and ScaledDecimal`
- `0a21fab` (2026-12-25) `feat(sbe): implement F1.4 BitSetView zero-copy bitfield flags`

### Phase 2 — 重复组、变长数据与 Schema 演化（4 commits）
- `b0d7757` (2026-12-25) `feat(sbe): implement F2.1 RepeatingGroupReader and RepeatingGroupWriter`
- `5ad8d31` (2026-12-25) `feat(sbe): implement F2.2 VarDataReader and VarDataWriter`
- `dfcd229` (2026-12-25) `feat(sbe): implement F2.3 schema evolution verification and ReadBitSetRaw`
- `a21f7b5` (2026-12-25) `feat(sbe): implement F2.4 SchemaBounds and TemplateDispatcher`

### Phase 3 — 完整性校验与批量帧编解码（3 commits）
- `3a6a1f0` (2026-12-25) `feat(sbe): implement F3.1 standalone Castagnoli CRC32C`
- `0d8d6e0` (2026-12-25) `feat(sbe): implement F3.2 frozen 24B EnvelopeCodec with CRC32C`
- `6b51f06` (2026-12-25) `feat(sbe): implement F3.3 zero-copy BatchFrameCodec`

### Phase 4 — 协议对照、Fuzz 边界、性能基准与 P2 收口（4 commits）
- `7cb49e0` (2026-12-25) `test(sbe): implement F4.1 gateway wire semantic equivalence test`
- `304c780` (2026-12-25) `test(sbe): implement F4.2 deterministic 1M-iteration fuzz decode test`
- `8f41fb3` (2026-12-25) `bench(sbe): implement F4.3 te::sbe vs gateway::wire benchmark`
- `9c0b14d` (2026-12-25) `fix(sbe): address Phase 3 and Phase 4 P2 review suggestions`

**关键测试与基准结果（`F4.1`–`F4.3`，Release 优化构建，`common/sbe/tests/bench/sbe_bench.cc`）**：

| Scenario | Codec | Checksum | Frame Bytes | Encode ns/msg | Encode M/s | Decode ns/msg | Decode M/s | Heap Allocs |
| :--- | :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| NewOrderMessage | `gateway::wire` | IEEE CRC32 (`0xEDB88320`) | 88 | 326.74 | 3.06 | 323.48 | 3.09 | 0/0 |
| NewOrderMessage | `te::sbe` | CRC32C (`0x82F63B78`) | 96 | 35.51 | 28.16 | 25.31 | 39.51 | 0/0 |
| NewOrderMessage | `gateway::wire` (raw) | none | 64 | 29.80 | 33.56 | 11.82 | 84.64 | 0/0 |
| NewOrderMessage | `te::sbe` (raw) | none | 72 | 4.76 | 209.94 | 5.27 | 189.89 | 0/0 |
| L2 Snapshot (10 levels) | `gateway::wire` | IEEE CRC32 (`0xEDB88320`) | 832 | 2419.95 | 0.41 | 2647.01 | 0.38 | 0/0 |
| L2 Snapshot (10 levels) | `te::sbe` | CRC32C (`0x82F63B78`) | 580 | 335.09 | 2.98 | 110.85 | 9.02 | 0/0 |
| L2 Snapshot (10 levels) | `gateway::wire` (raw) | none | 544 | 255.94 | 3.91 | 49.28 | 20.29 | 0/0 |
| L2 Snapshot (10 levels) | `te::sbe` (raw) | none | 556 | 217.65 | 4.59 | 21.14 | 47.31 | 0/0 |

- **校验与边界说明**：`gateway::wire` 使用大端序 + `WriteWire`（`std::bit_cast`）+ IEEE CRC32（`0xEDB88320`，`"123456789"` → `0xCBF43926`）；`te::sbe` 使用小端序直接未对齐写入 + Castagnoli CRC32C（`0x82F63B78`，`"123456789"` → `0xE3069283`）。两者校验和不可混用；`Heap Allocs` 为全部测量迭代的累计堆分配次数，启动时通过全局 `operator new`（含标准与过对齐）自检确认计数器有效。
- **回归验收**：Debug 与 ASan+UBSan 均 **15/15 测试通过**（含 10,000 订单 + 10,000 多档 L2 快照语义等价对照与 1,000,000 次固定种子 Fuzz 畸形输入注入）；Release `te_sbe_bench` 热路径零堆分配（0/0）。

---

## Batch 19：`common/tracing` — 纳秒级无锁 Flight Recorder 与链路追踪（18 commits）

基于 **C++17 核心（`te::tracing_core`）+ C++20 扩展（`te::tracing`）、零锁零堆分配热路径、drop-newest、零反向业务耦合** 实现 `common/tracing/`，完成 Phase 0–4（`F0.1`–`F4.3`）全部 16 个 Feature、模块设计说明文档以及基于 F4.3 基准的热路径性能优化（Phase 3–4 与热路径优化采用 `Codex CLI` `deepseek-flash` 独立新会话实现 + 新开 `Gemini Helium (High)` 审查子 Agent 独立审查）（详见 `common/tracing/tracing_technical_design.md` 与 `common/tracing/tracing_feature_record.md`）。

### Phase 0 — 工程脚手架与核心契约（2 commits）
- `b76e1a3` (2026-12-25) `feat(tracing): implement F0.1 CMake scaffold and smoke tests`
- `468ef1c` (2026-12-25) `feat(tracing): implement F0.2 ID generator and TraceRecord/RingSlot contracts`

### Phase 1 — 低开销时钟与无锁多生产者采集（4 commits）
- `18bfc5c` (2026-12-25) `feat(tracing): implement F1.1 TraceClock with invariant TSC detection and calibration`
- `fe0c667` (2026-12-25) `feat(tracing): implement F1.2 ThreadTraceBuffer with epoch and detach-safe reaping`
- `948498a` (2026-12-25) `feat(tracing): implement F1.3 RecorderAggregator with watermark and idle grace`
- `4d3d6d1` (2026-12-25) `feat(tracing): implement F1.4 FlightRecorder lifecycle and safe teardown`

### Phase 2 — `mmap` 环形存储、采样与 RAII 埋点（4 commits）
- `1c41d3f` (2026-12-25) `feat(tracing): implement F2.1 MmapRingFile with tear-free atomic RingSlot`
- `5fa673b` (2026-12-25) `feat(tracing): implement F2.2 crash retention, corrupt slot stats, and msync`
- `51d1c94` (2026-12-25) `feat(tracing): implement F2.3 RollingFileSink with size/time rotation and quotas`
- `a521033` (2026-12-25) `feat(tracing): implement F2.4 coroutine-safe ScopedSpan and zero-side-effect macros`

### Phase 3 — 上下文传播、离线解码与归因工具（3 commits）
- `b470c13` (2026-12-25) `feat(tracing): implement F3.1 24B TraceContext with little-endian serialization`
- `5f8d192` (2026-12-25) `feat(tracing): implement F3.2 TraceDecoder and te_trace_dump Perfetto JSON CLI`
- `c9b0e91` (2026-12-25) `feat(tracing): implement F3.3 SegmentAttribution call-tree and percentile stats`

### Phase 4 — 示例集成、定量基准与文档（4 commits）
- `9051caf` (2026-12-26) `feat(tracing): implement F4.1 trading pipeline 4-stage trace example`
- `a088c2d` (2026-12-26) `feat(tracing): implement F4.2 cross-process RPC TraceContext propagation test`
- `0e5b028` (2026-12-26) `feat(tracing): implement F4.3 Release hot-path latency benchmark`
- `657c95d` (2026-12-26) `docs(tracing): add design notes for mmap ring file, rolling sink, and span`

### 热路径性能优化（1 commit）

内联 `IsAnyRecorderRunning()` 全局快路径消除运行期关闭时的 out-of-line 调用，并消除 `FlightRecorder::Emit()` 热路径上的 `std::shared_ptr<ThreadTraceBuffer>` 引用计数拷贝开销。

**Release `-O3` 实测对比（Intel Xeon Gold 6330 @ 2.00 GHz KVM，`invariant_tsc=no`，`kvm-clock`，`TraceClock=monotonic_raw`）**：

| Mode | Mean Before (ns/ev) | Mean After (ns/ev) | Median Before (ns/ev) | Median After (ns/ev) | Speedup (Median) | Emitted | Dropped |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `baseline` | 0.751 | 0.748 | 0.750 | 0.744 | 1.008× | 0 | 0 |
| `compile-time disabled` (`TE_TRACING_ENABLED=0`) | 0.883 | 0.887 | 0.794 | 0.807 | 0.984× | 0 | 0 |
| `runtime disabled` | 3.251 | **1.317** | 3.119 | **1.190** | **2.621×** | 0 | 0 |
| `1/1000 sampling` | 4.916 | 4.902 | 4.783 | 4.764 | 1.004× | 166 | 0 |
| `full enabled` | 84.856 | **79.144** | 85.769 | **80.167** | **1.070×** | 131,072 | 0 |

- **验收状态**：Release `-O3`、Debug、ASan+UBSan、TSan（`setarch x86_64 -R`）均 **20/20 测试通过**；`-DTE_TRACING_ENABLED=OFF` **18/18 测试通过**。
- **`runtime disabled`** 优化后稳定低于 `< 2 ns/ev`；`full enabled` 受当前 KVM 环境无 `invariant_tsc` 回退 `CLOCK_MONOTONIC_RAW` 及 `seq_cst` 握手协议主导（零丢包）。

---

## Batch 20：`common/rpc` — 协程化异步 RPC 框架（17 commits）

基于 **C++20** 与既有 **`common/net`（`te::net`）+ `common/coro`（`te::coro`）** 构建轻量级、零 Boost、零业务耦合、零改动既有模块的协程化异步 RPC 框架 `common/rpc/`（CMake target `te::rpc`），完成 **Phase 0–4（`F0.1`–`F4.4`）全部 18 个 Feature** 及模块说明文档。Phase 3–4 采用 `Codex CLI`（`deepseek-flash`）独立新会话实现 + 新开 `Gemini Helium (High)` 审查子 Agent 独立审查并修复至全通过（详见 `common/rpc/rpc_technical_design.md` 与 `common/rpc/rpc_feature_record.md`）。

### Phase 0 — 工程脚手架与协议契约（1 commit）
- `856caa0` (2026-12-26) `feat(rpc): implement Phase 0 CMake scaffold and 24B protocol header`

### Phase 1 — 编解码、多路复用通道与竞态安全协程桥接（4 commits）
- `18a0d70` (2026-12-26) `feat(rpc): implement F1.1 zero-copy RpcCodec with standalone CRC32C`
- `283c8eb` (2026-12-26) `feat(rpc): implement F1.2 EventLoopExecutor with LoopAlive guard and AsyncSleep`
- `3ae2b6d` (2026-12-26) `feat(rpc): implement F1.3 PendingCallTable with single control block and race guards`
- `a8206c1` (2026-12-26) `feat(rpc): implement F1.4 RpcChannel with TCP_NODELAY and heartbeat routing`

### Phase 2 — 服务端运行时与可靠性治理（4 commits）
- `fcb8c10` (2026-12-26) `feat(rpc): implement F2.1 RpcServer with immutable MethodRegistry`
- `dbffada` (2026-12-26) `feat(rpc): implement F2.2 EventLoop to ThreadPoolExecutor offloading`
- `4b143ec` (2026-12-26) `feat(rpc): implement F2.3 idempotent StopAndDrain with admission gate`
- `5e7a530` (2026-12-26) `feat(rpc): implement F2.4 heartbeat, idle reaper, and TCP backpressure hysteresis`

### Phase 3 — 客户端连接池与集群容错（4 commits）
- `48d29f5` (2026-12-26) `feat(rpc): implement F3.1 RpcClient with TcpClient retry and lifetime guards`
- `f98cbdf` (2026-12-26) `feat(rpc): implement F3.2 ConnectionPool with single-loop ownership and health probes`（含 `common/rpc/docs/connection_pool.md`）
- `f880882` (2026-12-26) `feat(rpc): implement F3.3 RetryPolicy with fresh req_id, AsyncSleep backoff, and budget tracking`
- `681e169` (2026-12-26) `feat(rpc): implement F3.4 CircuitBreaker with epoch permits and LoadBalancer`（含 `common/rpc/docs/circuit_breaker.md`、`common/rpc/docs/load_balancer.md`）

### Phase 4 — 竞态压测、性能基准与零依赖验收（4 commits）
- `d7eed03` (2026-12-26) `test(rpc): implement F4.1 100k five-way race stress test`
- `9eda04b` (2026-12-26) `test(rpc): implement F4.2 cluster failover and backpressure integration test`
- `f2b0b83` (2026-12-26) `test(rpc): implement F4.3 throughput and tail-latency benchmark`
- `c7ac284` (2026-12-26) `chore(rpc): mark F4.4 standalone zero-dependency acceptance complete`

### Release `-O3` 基准摘要（`te_rpc_bench`，裸载荷 + CRC32C）

> 与 `RaftKV` 基线参考对比时注意：`RaftKV` 使用 Protobuf + IEEE CRC32，两者协议开销不同。

| IO threads | Concurrency | Payload (B) | QPS (req/s) | P50 (µs) | P99 (µs) | P99.9 (µs) | Errors | Tail (< 40 ms) |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| 1 | 1 | 256 | 21,819.4 | 42.1 | 65.4 | 77.5 | 0 | PASS |
| 1 | 16 | 256 | 105,998.7 | 143.3 | 239.1 | 329.7 | 0 | PASS |
| 1 | 64 | 256 | 115,286.2 | 556.4 | 865.1 | 900.7 | 0 | PASS |
| 4 | 1 | 256 | 23,107.7 | 42.0 | 55.1 | 62.1 | 0 | PASS |
| 4 | 16 | 256 | 376,484.5 | 41.1 | 69.4 | 92.5 | 0 | PASS |
| 4 | 64 | 256 | 423,053.8 | 149.2 | 188.8 | 256.5 | 0 | PASS |
| 4 | 64 | 4096 | 112,812.0 | 556.7 | 704.7 | 761.0 | 0 | PASS |

- **验收状态**：Debug（10.17s）、ASan+UBSan、TSan（`setarch x86_64 -R`，16.53s）、Release（9.55s）四配置均 **13/13 测试通过**（零编译警告、零竞态/内存告警）；100,000 次五方竞态压测 `invalid=0`；独立外部 CMake 工程（仅 `add_subdirectory(common/rpc)` 链接 `te::rpc`）51/51 零警告编译并运行通过。

---

## Batch 21：`trade_engine/AlgoEngine` — 算法交易与智能拆单引擎（18 commits）

基于 **C++20**、仅单向链接 `trading_common::trading_common`（零强耦合 `BacktestEngine`/`MarketMaker`/`common/sbe`，不改 `gateway` 源码），围绕 **五桶严格守恒不变量**、**A 股整手/午休/涨跌停规则** 与 **`gateway::wire` 无 `cum_qty` 协议契约**，完成 Phase 0–4 全部 18 个特性及多轮 `Gemini Helium (High)` 独立审查与修复（详见 [algo_engine_technical_design.md](trade_engine/AlgoEngine/algo_engine_technical_design.md) 与 [algo_engine_feature_record.md](trade_engine/AlgoEngine/algo_engine_feature_record.md)）。

### Phase 0 — 工程脚手架与领域契约（2 commits）
- `8ba4dd4` (2026-12-26) `feat(algo): implement F0.1 CMake scaffold and smoke test`
- `cf66e88` (2026-12-26) `feat(algo): implement F0.2 core contracts, directional tick rounding, and session calendar`

### Phase 1 — 父子单管理、层级时间轮与运行时内核（4 commits）
- `55599df` (2026-12-26) `feat(algo): implement F1.1 ParentOrderManager with five-bucket invariant`
- `930d157` (2026-12-26) `feat(algo): implement F1.2 ChildOrderTracker with idempotency and deferred cancel`
- `2e44ea9` (2026-12-26) `feat(algo): implement F1.3 HierarchicalTimerWheel with O(1) cancel and re-entrancy`
- `994ea56` (2026-12-26) `feat(algo): implement F1.4 AlgoEngine validation, runtime controls, and cancel rollback`

### Phase 2 — 核心拆单执行算法（4 commits）
- `47fac7c` (2026-12-26) `feat(algo): implement F2.1 TwapExecutor with lunch-skipping and seeded jitter`
- `029cb8a` (2026-12-26) `feat(algo): implement F2.2 VwapExecutor with U-shape curve and catchup cap`
- `c457ac4` (2026-12-26) `feat(algo): implement F2.3 PovExecutor with self-trade exclusion and active-leaf deduction`
- `03c585e` (2026-12-26) `feat(algo): implement F2.4 IcebergExecutor with strict display cap and jitter`

### Phase 3 — 高级执行策略、独立风控守护与 TCA（4 commits）
- `e6870cb` (2026-12-26) `feat(algo): implement F3.1 SniperExecutor with exact-touch L2 kIOC sweep`
- `1bbf87e` (2026-12-26) `feat(algo): implement F3.2 ChasePolicy with three-stage directional tick ladder`
- `655ef4f` (2026-12-26) `feat(algo): implement F3.3 RiskGuard with disconnect, reject backoff, cancel ratio, and deviation guards`
- `c94d77e` (2026-12-26) `feat(algo): implement F3.4 ExecutionMetrics with unified TCA sign convention and IS decomposition`

### Phase 4 — 不变量压测、基准与联调验收（4 commits）
- `0171c8d` (2026-12-26) `test(algo): implement F4.1 100k-event randomized invariant fuzz test`
- `51a27af` (2026-12-26) `test(algo): implement F4.2 synthetic execution quality and POV self-trade benchmark`
- `e984197` (2026-12-26) `test(algo): implement F4.3 gateway::protocol wire adapter and loopback e2e test`
- `baf1f5c` (2026-12-26) `feat(algo): implement F4.4 atomic snapshot recovery API and reconciliation tests`

### 验证与基准摘要（`algo_quality_bench`，U 型量曲线 / 240 步 / 买单 `total_qty = 20,000`）

- **POV 自成交剔除对比（Choppy，`r = 20%`，`total_qty = 60,000`）**：`cum_other_volume`（剔除自成交）成交 **29,700 股（+0.00% vs 目标 29,700）**；朴素 `cum_market_volume` 正反馈口径成交 **39,300 股（+32.32%）**。
- **事件延迟（Debug，单次预热后按实际处理事件归一化）**：Sniper **270–281 ns/event**、TWAP **317–334 ns/event**、Iceberg **495–543 ns/event**、POV **662–688 ns/event**、VWAP **926–934 ns/event**。
- **验收状态**：Debug 与 ASan+UBSan 双预设均 **258/258 测试通过**（零警告、零内存/UB 告警）；100,000 事件随机竞态 Fuzz（5 种算法 + 子单快照与父单五桶逐事件对账）通过；`gateway::protocol` 回环联调与断线快照原子恢复均通过（`trade_engine/gateway/` 零修改）。

---

## Batch 22：`trade_engine/BacktestEngine` — 事件驱动量化回测引擎（18 commits）

基于 **C++20**、仅单向链接 `trading_common::trading_common`（`Threads::Threads` 为 `PRIVATE`，可选测试开关 `BACKTEST_ENABLE_MATCHCORE_CROSS_CHECK` 链接 `matchcore::matchcore`），围绕 **6 级因果优先队列**、**严格防前视偏差**、**`__int128` 账本与按单累计最低佣金**、**L2 排队穿透撮合模型** 与 **确定性并行参数扫描**，由 `qodercn`（`DeepSeek-Flash`）实现并经多轮 `Gemini Helium (High)` 独立审查与修复，完成 Phase 0–4 全部 17 个特性及集中 P2 清理（详见 [backtest_engine_technical_design.md](trade_engine/BacktestEngine/backtest_engine_technical_design.md)、[backtest_engine_feature_record.md](trade_engine/BacktestEngine/backtest_engine_feature_record.md) 与 [deferred_p2_backlog.md](trade_engine/BacktestEngine/deferred_p2_backlog.md)）。

### Phase 0 — 工程脚手架与策略同构契约（2 commits）
- `01079ad` (2026-12-26) `feat(backtest): implement F0.1 CMake scaffold, presets, and smoke test`
- `fc5fc4d` (2026-12-26) `feat(backtest): implement F0.2 IStrategy contract and 6-level causal EventQueue`

### Phase 1 — 多源数据加载与撮合约束（4 commits）
- `c51ba94` (2026-12-26) `feat(backtest): implement F1.1 CSV, binary tick, and IDailyBarSource feeds`
- `6cb2e80` (2026-12-26) `feat(backtest): implement F1.2 MultiSymbolMerger and ImmutableMarketDataset`
- `cef2089` (2026-12-26) `feat(backtest): implement F1.3 latency model and cancel-vs-fill race handling`
- `a7cd217` (2026-12-26) `feat(backtest): implement F1.4 int128 fee model and price-limit constraints`

### Phase 2 — 成交模型、组合账本与并行扫描（4 commits）
- `1f1a648` (2026-12-26) `feat(backtest): implement F2.1 Bar t+1 and L2 queue-penetration matchers`
- `5508879` (2026-12-26) `feat(backtest): implement F2.2 slippage and sqrt-impact model`
- `a014884` (2026-12-26) `feat(backtest): implement F2.3 SimPortfolio dual-freeze ledger and T+1/T+0 roll`
- `d417f73` (2026-12-26) `feat(backtest): implement F2.4 deterministic parallel ParameterSweep`

### Phase 3 — 绩效归因、报告导出与示例策略（4 commits）
- `c59faf6` (2026-12-26) `feat(backtest): implement F3.1 PerformanceAnalyzer with strict math conventions`
- `328d189` (2026-12-26) `feat(backtest): implement F3.2 CSV and RFC 8259 JSON ReportExporter`
- `da88862` (2026-12-26) `feat(backtest): implement F3.3 WalkForwardSplit with strict IS/OOS isolation`
- `020eb80` (2026-12-26) `feat(backtest): implement F3.4 DualMA and L2 imbalance example strategies`

### Phase 4 — 交叉校验、吞吐基准、验收与 P2 收尾（4 commits）
- `ee6db2b` (2026-12-26) `test(backtest): implement F4.1 optional matchcore cross-check test`
- `13c730c` (2026-12-26) `test(backtest): implement F4.2 1M-tick throughput and sweep speedup benchmark`
- `7f74a4f` (2026-12-26) `chore(backtest): complete F4.3 full unit test and sanitizer acceptance`
- `a2b966a` (2026-12-26) `refactor(backtest): apply deferred P2 cleanups and guards across Phase 0-4`

### 验证与基准摘要（`backtest_bench`，Release `-O3`）

- **单核回放吞吐（`ImmutableDatasetFeed` + `L2QueueMatcher::OnTrade`）**：**12.24 M ticks/sec**（100 万 tick / 81.73 ms；原始扫描 **32.58 M ticks/sec**，目标 `>= 1M/s`）。
- **4 核 `ParameterSweep` 加速比（16 参数 × 20 万 tick）**：串行 `261.63 ms` → 4 线程 `67.62 ms`，加速比 **3.87×**，checksum 比特级一致。
- **内存占用**：`sizeof(Event) = 376 B`，100 万事件数据集 **358.58 MiB**，Peak RSS **362.12 MiB**。
- **验收状态**：Debug 与 ASan+UBSan 双预设均 **173/173 测试通过**（零警告、零内存/UB 告警）；TSan（`setarch -R`）`ParameterSweepTest` **8/8 通过**；可选 `matchcore::matchcore` 交叉一致性校验 `CrossCheckTest` **3/3 通过**（`trade_engine/MatchEngine/`、`FeedHub/`、`trading_common/` 零修改）。

---

## Batch 23：`trade_engine/MarketMaker` — 策略 SDK 与 Avellaneda-Stoikov 做市引擎（17 commits）

基于 **C++20**、仅单向链接 `trading_common::trading_common` 与 `gateway::protocol`（`Threads::Threads` 为 `PRIVATE`，不反向修改 `gateway`/`FeedHub`/`MatchEngine`），围绕 **相对/bps 量纲 Avellaneda-Stoikov 定价**、**全非终态防自成交单槽位状态机**、**分离式 OFI/TFI 毒流检测**、**豁免节流的全局熔断器**、**多标的并发分片调度与含手续费净 PnL 核算** 以及 **非阻塞 POSIX TCP `LiveGatewayTransport`**，由 `qodercn`（`DeepSeek-Flash`）实现并经多轮独立 `Gemini Helium (High)` 审查与修复（严格遵守 >40% 上下文开新 session/子 Agent），完成 Phase 0–4 全部 16 个特性及残留 P2 清理（详见 [market_maker_technical_design.md](trade_engine/MarketMaker/market_maker_technical_design.md) 与 [market_maker_feature_record.md](trade_engine/MarketMaker/market_maker_feature_record.md)）。

### Phase 0 — 工程脚手架、会话层与盘口镜像（2 commits）
- `e58b9a9` (2026-12-27) `feat(mm): implement F0.1 MarketMaker CMake scaffold and smoke test`
- `44b9951` (2026-12-27) `feat(mm): implement F0.2 IStrategyTransport and LocalBookMirror with global feed_seq and CRC32`

### Phase 1 — 单槽位报价状态机、节流与 SDK 封装（4 commits）
- `06680b6` (2026-12-27) `feat(mm): implement F1.1 QuoteManager single-slot state machine and STP`
- `e2fc45f` (2026-12-27) `feat(mm): implement F1.2 CancelRateThrottler with hysteresis and exempt priorities`
- `48c2bd3` (2026-12-27) `feat(mm): implement F1.3 order-channel sequence tracking and ResendRequest recovery`
- `6d80125` (2026-12-27) `feat(mm): implement F1.4 StrategyClient lock-free IO/strategy decoupling`

### Phase 2 — 相对量纲定价、库存与毒流检测（4 commits）
- `0209b06` (2026-12-27) `feat(mm): implement F2.1 FairValueEstimator with dt-normalized variance EMA`
- `c65483b` (2026-12-27) `feat(mm): implement F2.2 AvellanedaStoikovPricer with relative bps spread and directional rounding`
- `41ea0f2` (2026-12-27) `feat(mm): implement F2.3 soft inventory taper and hard limit with in-flight qty`
- `fc2642a` (2026-12-27) `feat(mm): implement F2.4 ToxicFlowDetector with separated OFI and TFI signals`

### Phase 3 — 熔断、多标的与含手续费盈亏（3 commits）
- `0e4ca36` (2026-12-27) `feat(mm): implement F3.1 KillSwitchGuard with throttler bypass and reject latch preservation`
- `1315d17` (2026-12-27) `feat(mm): implement F3.3 PositionAndPnlTracker with fee-adjusted net PnL and uptime`
- `7302aa4` (2026-12-27) `feat(mm): implement F3.2 MultiSymbolMarketMaker with session sequence recovery and global risk limits`

### Phase 4 — 仿真对抗、网关回环联调、参数基准与 P2 收尾（4 commits）
- `33d85be` (2026-12-27) `test(mm): implement F4.1 deterministic simulated counterparty and risk invariant tests`
- `93df81c` (2026-12-27) `feat(mm): implement F4.2 LiveGatewayTransport and real gateway::protocol E2E tests`
- `dafbe36` (2026-12-27) `bench(mm): implement F4.3 gamma and toxic-flow sensitivity benchmark report`
- `a535ce0` (2026-12-27) `refactor(mm): apply remaining P2 safety guards and cleanup items across Phase 3-4`

### 验证与基准摘要（`mm_param_bench`，ASan+UBSan）

- **全量测试**：`trade_engine/MarketMaker/build/asan-ubsan`（`-Wall -Wextra -Wpedantic -Werror`）**206/206 测试通过**（5.49s），覆盖 10,000+ 笔回环 `gateway::protocol` 交互零自成交、零协议解码错误、零崩溃；断线 `ResendRequest` 恢复精确收敛；EOF 前最后一帧有效数据完整交付。
- **参数敏感性对比（5,000 ticks/组，零 NaN/inf、零自成交）**：开启 OFI/TFI 毒流防御后，`max_drawdown` 从 `~32.87` 降至 `~23.88–24.20`，`gamma = 1.0, toxic_flow = ON` 取得最优 `net_pnl = 1068.0415`（OFF 时 `1015.0864`）。

---

## Batch 24：`trade_engine/MarginClearing` — 保证金、实时风险度与多资产清算引擎（17 commits）

基于 **C++20**、仅单向链接 `trading_common::trading_common` 与 `common_ds::common_ds`（`Threads::Threads` 为 `PRIVATE`，不反向修改 `PretradeRisk`/`OmsLedger`），严格遵守冻结 **`kClearingScale = 1e8`** 定点精度与 **`__int128`** 精确运算、平台保守舍入、`wallet_balance` 与 `isolated_margin` 严格分账、衍生品零和仓位守恒与按破产价 ADL 结算，完成 Phase 0–4 全部 19 个特性（详见 [margin_clearing_technical_design.md](trade_engine/MarginClearing/margin_clearing_technical_design.md) 与 [margin_clearing_feature_record.md](trade_engine/MarginClearing/margin_clearing_feature_record.md)）；期间同步修复了依赖库 `common_ds::DoubleBuffer` 的 `seq_cst` Dekker 内存序隐患（`60af07b`）。

### Phase 0 — 工程脚手架、定点工具与合约规范（2 commits）
- `f9a6c60` (2026-12-27) `feat(margin): initialize F0.1 MarginClearing CMake scaffold and smoke test`
- `dd42d33` (2026-12-27) `feat(margin): implement F0.2 InstrumentSpec and 1e8 __int128 fixed-point math`

### Phase 1 — 出入金/手续费、持仓账本、标记价与保证金计算（5 commits）
- `f85e33c` (2026-12-27) `feat(margin): implement F1.1 AccountCashLedger and FeeCalculator`
- `dc887e6` (2026-12-27) `feat(margin): implement F1.2 PositionLedger and symbol inverted index`
- `b2bd1a7` (2026-12-27) `feat(margin): implement F1.3 spike-resistant MarkPriceEngine`
- `a7112b9` (2026-12-27) `feat(margin): implement F1.4 RiskTierTable with strict validation`
- `9df7905` (2026-12-27) `feat(margin): implement F1.5 MarginCalculator with fixed-point tier iteration`

### Phase 2 — 资金费率、强平状态机与按需 ADL（3 commits）
- `13a3a55` (2026-12-27) `feat(margin): implement F2.1 FundingAndInterestSettler and dust_pool batch settlement`
- `f1e0549` (2026-12-27) `feat(margin): implement F2.2/F2.3 LiquidationEngine with reverse index and portfolio cross risk`
- `ea23d1d` (2026-12-27) `feat(margin): implement F2.4 InsuranceFund and on-demand bankruptcy-price ADL`

### Phase 3 — 双重审计、结算周期、快照持久化与短持锁热更新（4 commits，独立 `qoderclicn` + `Gemini Helium (High)` 双重审查）
- `8b14f75` (2026-12-27) `feat(margin): implement F3.1 ClearingAuditor with dual conservation checks`
- `da1cb1e` (2026-12-27) `feat(margin): implement F3.2 ISettlementCycle for T+0 MTM and T+1 equity`
- `5936229` (2026-12-27) `feat(margin): implement F3.3 ClearingSnapshot binary persistence and recovery`
- `f353498` (2026-12-27) `feat(margin): implement F3.4 MarginParamStore with short-hold DoubleBuffer`

### 公共基础库并发修复（独立提交，1 commit）
- `60af07b` (2026-12-27) `fix(common_ds): enforce seq_cst Dekker ordering in DoubleBuffer`

### Phase 4 — 极端压测、吞吐基准与全量 Sanitizer 验收（3 commits）
- `8b5f0a8` (2026-12-27) `test(margin): implement F4.1 -35% gap liquidation and cascading ADL chaos test`
- `f28d418` (2026-12-27) `bench(margin): implement F4.2 100k-account MTM throughput benchmark`
- `a2bf0eb` (2026-12-27) `chore(margin): mark F4.3 full Debug/ASan+UBSan/TSan verification complete`

### 验证与基准摘要（`margin_clearing_mtm_bench`，Release `-O3`）

- **全量单元测试**：`debug`（1.35s）、`asan-ubsan`（5.94s）、`tsan`（6.61s）三套预设均 **229/229 测试通过**（`-Wall -Wextra -Wpedantic -Werror` 零警告）；`common_ds` Debug/TSan **11/11 通过**。
- **10,000 账户 -35% 真实跳空混沌测试（F4.1）**：真实恶化成交触发 `kCancellingOrders -> kBankruptcyTakeover` 恶性跃迁，保险基金边界精确结算，ADL 严格按 `MarginCalculator::Calculate` 真实 `bankruptcy_price` 分组执行，结束后 `cash.delta == 0`、`dust_drift` 与 `pnl_sum` 均在 `±5,000` 个 `1e-8` 舍入残差界内、零负余额、零死锁中间态。
- **十万账户级 MTM 吞吐（F4.2，10 合约、20 轮计时）**：全量刷新 **52.410 ms/round（1.91M accounts/sec）**；热点合约倒排索引局部刷新（5k 账户，5% 子集）**1.262 ms/round（3.96M accounts/sec，41.55×）**；`VmRSS / VmHWM` **45.81 MiB**。

---

## Batch 25：`trade_engine/Surveillance` — 旁路异常交易监控与合规审计引擎（17 commits）

基于 **C++20**、仅单向链接 `trading_common::trading_common` 与 `common_ds::common_ds`（可选开关 `SURVEILLANCE_ENABLE_EVENT_BUS` 才引入 `event_bus`，核心库零 `MatchEngine` 传递依赖），严格遵守 **旁路零侵入、自研 `O(1)` 事件时间窗口（禁用 `common_ds::SlidingWindowCounter`）、全局内存硬上限 LRU、零依赖 SHA-256 链式摘要 + 独立防截断锚点** 约束，完成 Phase 0–4 全部 16 个特性及审查 P2 清理（详见 [surveillance_technical_design.md](trade_engine/Surveillance/surveillance_technical_design.md) 与 [surveillance_feature_record.md](trade_engine/Surveillance/surveillance_feature_record.md)）。

### Phase 0 — 工程脚手架、契约与缺口感知适配器（3 commits）
- `f5c13e8` (2026-12-27) `build(surveillance): initialize F0.1 CMake scaffold and smoke test`
- `c04ef28` (2026-12-27) `feat(surveillance): add F0.2 event/alert contracts and sink interfaces`
- `f1ec435` (2026-12-27) `feat(surveillance): implement F0.3 gap-aware EventFeedAdapter`

### Phase 1 — `O(1)` 事件时间窗口与核心操纵检测器（4 commits）
- `89855f6` (2026-12-27) `feat(surveillance): implement F1.1 EventTimeWindow and bounded LRU WindowStateIndex`
- `7e49773` (2026-12-27) `feat(surveillance): implement F1.2 SpoofingDetector`
- `48a8942` (2026-12-27) `feat(surveillance): implement F1.3 WashTradeDetector`
- `cfbcf4c` (2026-12-27) `feat(surveillance): implement F1.4 LayeringDetector`

### Phase 2 — 冲击监控、竞价异动与规则热更新（4 commits）
- `a1a734a` (2026-12-27) `feat(surveillance): implement F2.1 MomentumIgnitionDetector`
- `12da414` (2026-12-27) `feat(surveillance): implement F2.2 CancelRatioDetector`
- `afb0969` (2026-12-27) `feat(surveillance): implement F2.3 AuctionDetector`
- `eecafb3` (2026-12-27) `feat(surveillance): implement F2.4 DoubleBuffer dynamic config hot reload`

### Phase 3 — 告警治理、SHA-256 防篡改审计与离线重扫（3 commits，`qodercn` + `Gemini Helium (High)` 双重审查）
- `2b08dbd` (2026-12-27) `feat(surveillance): implement F3.1 AlertDispatcher with canonical cooldown and LRU cap`
- `3ab06f5` (2026-12-27) `feat(surveillance): implement F3.2 AuditLogWriter with zero-dependency SHA-256 and anchor`
- `1c4cd35` (2026-12-27) `feat(surveillance): implement F3.3 offline rescan CLI and deterministic pipeline`

### Phase 4 — 剧本准确率验收、吞吐基准与 P2 清理（3 commits，`qodercn` + `Gemini Helium (High)` 双重审查）
- `0744a9e` (2026-12-27) `test(surveillance): implement F4.1 6-scenario accuracy and 100k non-sterile noise test`
- `c807710` (2026-12-27) `bench(surveillance): implement F4.2 Release -O3 throughput benchmark`
- `08ee5c6` (2026-12-27) `refactor(surveillance): clean up Phase 3-4 P2 review items`

### 验证与基准摘要（`surveillance_bench`，Release `-O3 -DNDEBUG`）

- **全量单元测试**：`trade_engine/Surveillance/build/debug`（`-Wall -Wextra -Wpedantic -Werror` 零警告）**223/223 测试通过**。
- **6 类操纵剧本 + 100k 真实良性噪声准确率（F4.1）**：检出率 **100%（6/6，隔离与时间交错混合均命中）**，误报 **0 / 100,000（0.000%）**；噪声流实测覆盖全部 6 类检测器前置门槛（`orders_ge_1000=462`、`orders_ge_500=906`、`bidirectional_pairs=2,412`、`max_orders_per_10s=79`、`max_cancel_ratio_10s=0.73`、`max_mid_swing_bps=494.7`、`auction_events=2,598`）。
- **单核吞吐与零反压基准（F4.2，1,000,000 事件 + 50,000 预热）**：**953,623 events/sec**（≥ 300k 目标的 **3.18×**），单事件延迟 P50 **631 ns**、P95 **4,513 ns**、P99 **6,534 ns**、P99.9 **11,338 ns**，主动上下文切换 **0**；SPSC 环（容量 `65,536`）回绕测试 `0` 阻塞等待、平均发布 **11.88 ns**。

---

## Batch 26：`raft_storage/RaftKV` — 时序存储与压缩增强（`refine/20261225_raftkv_ts`）（22 commits）

严格限定在既有 `raft_storage/RaftKV`（**C++17**）内部演进，遵守 **零 C++20 污染、完整保留既有 `raftkv::Crc32()`（ISO-HDLC）不变、向后兼容 v1 SSTable/MANIFEST/Snapshot、防 TTL 幽灵复活** 约束，完成 Phase 0–4 全部 16 个特性并全量通过 Debug / ASan+UBSan / TSan 回归（详见 [raftkv_ts_technical_design.md](refine/20261225_raftkv_ts/raftkv_ts_technical_design.md) 与 [raftkv_ts_feature_record.md](refine/20261225_raftkv_ts/raftkv_ts_feature_record.md)）。

### Phase 0 — 基础编码、独立 `Crc32c` 与自包含 `MiniLz4`（4 commits）
- `56a7dec` (2026-12-29) `feat(raftkv_ts): implement F0.1 TsKeyCodec with big-endian order-preserving layout`
- `a485b83` (2026-12-29) `feat(raftkv_ts): implement F0.2 independent Crc32c and BlockCodec interface`
- `1cbcc8d` (2026-12-29) `feat(raftkv_ts): implement F0.3 self-contained MiniLz4 block compressor`
- `08dd23a` (2026-12-29) `docs(raftkv_ts): mark Phase 0 features F0.1-F0.3 completed`

### Phase 1 — 列式压缩编码与 SSTable v2 磁盘格式（5 commits）
- `e66d884` (2026-12-29) `feat(raftkv_ts): implement F1.1 BitWriter/BitReader and UB-free DeltaOfDelta codec`
- `46045ce` (2026-12-29) `feat(raftkv_ts): implement F1.2 Gorilla double/int64 bit-exact codecs`
- `42918e9` (2026-12-29) `feat(raftkv_ts): implement F1.3 columnar TsBlockBuilder and TsBlockReader`
- `2072136` (2026-12-29) `feat(raftkv_ts): implement F1.4 SSTable v2 with 72B footer, compression header, and v1 compat`
- `e95bc23` (2026-12-29) `docs(raftkv_ts): mark Phase 1 features F1.1-F1.4 completed`

### Phase 2 — MANIFEST v2、范围剪枝、防复活 TTL 与 `Scan` 快照减锁（6 commits，`qodercn` + `Gemini Helium (High)` 双重审查）
- `6f12436` (2026-12-29) `feat(raftkv_ts): implement F2.1 MANIFEST v2 with SSTableTimeMeta and v1 compat`
- `86e2f6a` (2026-12-29) `feat(raftkv_ts): implement F2.2 key-range and single-symbol time pruning`
- `63d34f9` (2026-12-29) `feat(raftkv_ts): implement F2.3 deterministic ghost-resurrection-proof TTL eviction`
- `91f3a43` (2026-12-29) `feat(raftkv_ts): implement F2.4 hot/cold tier marking and targeted compaction compression`
- `195f6ee` (2026-12-29) `feat(raftkv_ts): implement F2.5 lock-reduced Scan snapshot with max_sequence filtering`
- `7491de5` (2026-12-29) `docs(raftkv_ts): mark Phase 2 features F2.1-F2.5 completed`

### Phase 3 — 流式 Snapshot v2 与纯存储微基准（3 commits，`qodercn` + `Gemini Helium (High)` 双重审查）
- `16fcc96` (2026-12-29) `feat(raftkv_ts): implement F3.1 streaming snapshot_bundle v2 with MiniLz4 and v1 compat`
- `4c5c92b` (2026-12-29) `feat(raftkv_ts): implement F3.2 pure storage micro-benchmark ts_storage_bench`
- `9920e52` (2026-12-29) `docs(raftkv_ts): mark Phase 3 features F3.1-F3.2 completed`

### Phase 4 — 对比验收、损坏注入与全量 C++17 Sanitizer 回归（4 commits，`qodercn` + `Gemini Helium (High)` 双重审查）
- `38a9773` (2026-12-29) `test(raftkv_ts): implement F4.1 FeedHub compression and pruned-scan compare test`
- `02d9cdb` (2026-12-29) `test(raftkv_ts): implement F4.2 corruption injection and mixed upgrade test suite`
- `ae4570a` (2026-12-29) `fix(raftkv_ts): copy SSTableTimeMeta by value in ts_compare_test and enable TSan launcher for config_file_test`
- `69710c0` (2026-12-29) `docs(raftkv_ts): mark Phase 4 features F4.1-F4.2 completed`

### 验证与基准摘要（`ts_storage_bench` Release `-O3` & 全量回归）

- **全量 C++17 回归**：Debug（`build/raftkv-dev`）**397/397 通过**（40.21s）；ASan+UBSan（`build/raftkv-asan`）**0 警告**，修复 `ts_compare_test.cc` UAF 后全量通过；TSan（`build/raftkv-tsan`）**0 警告、397/397 通过**（67.59s，零 data race）。
- **压缩对比（50,000 Ticks，4KB Block，raw `2,750,000 B`）**：`v1_none` `3,319,582 B`（`66.39 B/tick`，`1,189,880 ticks/s`）→ `v2_lz4` `2,221,175 B`（`44.42 B/tick`，**1.495× vs v1**，`1,122,065 ticks/s`）→ `v2_columnar` `1,251,192 B`（`25.02 B/tick`，**2.653× vs v1** / **2.198× vs raw**，`636,404 ticks/s`）；模拟 `FeedHub` JSON 对比（8,000 Ticks，`ts_compare_test`）**`10.34× vs raw text`** / **`4.25× vs binary v1`**。
- **冷热分层 & 流式快照**：Compaction 热 L0 → 冷 L1 测试压缩比 **80,279 B → 9,323 B（节省 88.4%）**；256KB 重复快照 `snapshot_bundle` v2 压缩 **262,254 B → 1,242 B（~211×）**，固定 64KB 流式缓冲 + `.tmp` 原子 `rename`。
- **剪枝扫描（8 个 v2 SSTable，200 次查询）**：窄窗单标的 **`2,512.21 QPS`**（avg `391` 行，P50 `348 µs` / P99 `634 µs`，`scanned=200` / `key_pruned=800` / `time_pruned=600`，每次仅读 1 文件）vs 宽窗全量 **`19.99 QPS`**（avg `50,000` 行，P50 `47.5 ms` / P99 `52.9 ms`，`scanned=1,600`）。

---

## Batch 27：`raft_storage/RaftProxy` — 协议增强、管理面与 `te::net` 接入（`refine/20261225_raftproxy_ext`）（23 commits）

严格限定在既有 `raft_storage/RaftProxy`（**C++20**）内部演进，遵守 **零改动 `RaftKV`/`RaftPD`/`common/*`、默认 `OFF` 开关安全接入、完整保留既有 `SCAN` 契约** 约束，完成 Phase 0–4 全部 18 个特性并通过 `qodercn`（`DeepSeek-Flash`）+ `Gemini Helium (High)` 独立审查与 14 组全矩阵回归验收（详见 [raftproxy_ext_technical_design.md](refine/20261225_raftproxy_ext/raftproxy_ext_technical_design.md) 与 [raftproxy_ext_feature_record.md](refine/20261225_raftproxy_ext/raftproxy_ext_feature_record.md)）。

### Phase 0 — 解耦分帧、可选开关与管理面骨架（4 commits）
- `f0d8d75` (2026-12-29) `feat(raftproxy_ext): implement F0.1 decouple RespParser from raftkv::Buffer and tighten default limit`
- `afc6782` (2026-12-29) `feat(raftproxy_ext): implement F0.2 RAFTPROXY_USE_TE_NET switch and dual-loop TeNetProxyServer`
- `51d1c19` (2026-12-29) `feat(raftproxy_ext): implement F0.3 AdminHttpServer skeleton using te::net::HttpServer`
- `cbed793` (2026-12-29) `docs(raftproxy_ext): mark Phase 0 features F0.1-F0.3 completed`

### Phase 1 — RESP 协议扩展、顺序屏障 Pipeline 与安全治理（6 commits）
- `c50969d` (2026-12-29) `feat(raftproxy_ext): implement F1.1 RESP PING, INFO, CLIENT LIST diagnostics commands`
- `130bc7c` (2026-12-29) `feat(raftproxy_ext): implement F1.2 cursor-based RSCAN keeping SCAN compatible`
- `8fd158c` (2026-12-29) `feat(raftproxy_ext): implement F1.3 barrier-ordered concurrent PipelineDispatcher`
- `b3884ea` (2026-12-29) `feat(raftproxy_ext): implement F1.4 shared AuthGuard with MULTI rules`
- `52baea8` (2026-12-29) `feat(raftproxy_ext): implement F1.5 SlowLog ring buffer, max connections, and idle timeout`
- `962faa3` (2026-12-29) `docs(raftproxy_ext): mark Phase 1 features F1.1-F1.5 completed`

### Phase 2 — 核心只读快照导出、管理 API、`te::coro` 复测与滞回背压（5 commits）
- `88dbf57` (2026-12-29) `feat(raftproxy_ext): implement F2.1 thread-safe read-only snapshots and counters`
- `92964e7` (2026-12-29) `feat(raftproxy_ext): implement F2.2 pure read-only HTTP/JSON admin endpoints`
- `de5fa7d` (2026-12-29) `docs(raftproxy_ext): add F2.3 RAFTPROXY_USE_TE_CORO recheck benchmark report`
- `412ac76` (2026-12-29) `feat(raftproxy_ext): implement F2.4 per-connection hysteresis backpressure`
- `12c5973` (2026-12-29) `docs(raftproxy_ext): mark Phase 2 features F2.1-F2.4 completed`

### Phase 3 — 带 `value` 扫描的 `KVQL` 与双 Loop 故障注入（4 commits，`qodercn` + `Gemini Helium (High)` 双重审查）
- `f5ef745` (2026-12-29) `feat(raftproxy_ext): implement F3.1 ScatterGather::ExecuteScanEntries and non-recursive KVQL parser`
- `ab6f980` (2026-12-29) `feat(raftproxy_ext): implement F3.2 KvqlExecutor and hotspot route refresh stress test`
- `bbf6252` (2026-12-29) `feat(raftproxy_ext): implement F3.3 dual-loop fault injection end-to-end tests`
- `6b6f5e7` (2026-12-29) `docs(raftproxy_ext): mark Phase 3 features F3.1-F3.3 completed`

### Phase 4 — 单变量基准对比、管理面压测与全组合回归（4 commits，`qodercn` + `Gemini Helium (High)` 双重审查）
- `2eaf940` (2026-12-29) `docs(raftproxy_ext): add F4.1 single-variable te::net proxy benchmark report`
- `40855d2` (2026-12-29) `test(raftproxy_ext): implement F4.2 malformed HTTP and concurrent admin scrape tests`
- `2854854` (2026-12-29) `test(raftproxy_ext): complete F4.3 4-combo sanitizer regression and fix proxy_config_test TSan launcher`
- `9d85b20` (2026-12-29) `docs(raftproxy_ext): mark Phase 4 features F4.1-F4.3 completed`

### 验证与基准摘要（[te_net_proxy_report.md](raft_storage/RaftProxy/results/te_net_proxy_report.md) / [phase4_regression_report.md](raft_storage/RaftProxy/results/phase4_regression_report.md)）

- **全矩阵回归（14/14 全部通过，0 编译警告，0 Sanitizer 报告）**：`(RAFTPROXY_USE_TE_NET, RAFTPROXY_USE_TE_CORO)` 四种组合分别通过 Debug / ASan+UBSan / TSan（`(OFF,OFF)` 24/24、`(OFF,ON)` 25/25、`(ON,OFF)` 26/26、`(ON,ON)` 27/27），另有 `(ON,ON,ADMIN_HTTP=ON)` Debug / TSan 均 **30/30 通过**；回归中捕获并修复 `proxy_config_test` 遗漏 `RAFTPROXY_TSAN_TEST_LAUNCHER`（`setarch -R`）导致 Linux 6.8 ASLR 下 TSan 启动失败的问题。
- **单变量基准（Release `-O3 -DNDEBUG`，6 进程中位数）**：
  - `legacy_net` vs `te::net`（串行）：`d1_0us` QPS **-41.4%** / P50 **+72.1%**；`c16_500us` 高并发异步场景反超（QPS **+14.6%** / P50 **-11.7%** / P99 **-14.4%** / P99.9 **-16.4%**）；定位 `te::net::TcpConnection` 未开启 `TCP_NODELAY`（引发 `d16` 约 41 ms 延迟 ACK 尾延迟，`TCP_QUICKACK` 诊断已验证，并交叉标注 F2.3 开启 `TCP_NODELAY` 的小包 syscall 权衡）。
  - `PipelineDispatcher` 隔离微基准（500 µs 延迟，需 `RAFTPROXY_USE_TE_CORO=ON` 激活）：纯只读 `depth=16` **+1442.8%（15.4×）**、`depth=64` **+5466.0%（55.7×）**；混合读写 `depth=16` **+427.5%**；严格读写交替 **+0.3%**（安全回落串行）。
  - 默认开关建议：`RAFTPROXY_USE_TE_NET=OFF`、`RAFTPROXY_USE_TE_CORO=OFF`、`enable_concurrent_reads=true`（依赖 `RAFTPROXY_USE_TE_CORO=ON` 且需先接入生产 `Drain()` 路径）。
