# 核心交易系统 V2 演进逐特性开发与验收清单（Feature Record）

本清单将 `TradeEngine` 的 V2 架构演进拆分为 **7 个高度解耦的阶段（Phase 0 + 6 个独立实施批次）、29 个可独立编码与验收的 Feature**。每个批次内部严格控制修改边界：先通过 Phase 0 冻结公共契约，再由 Phase 1 建立尾延迟基准，随后在 Phase 2 集中消除现有四大模块的热路径瓶颈（并锁死内部接口），最后依次推进集合竞价、跨进程事件总线、对外网关与主备热切换，避免跨阶段返工。

## Phase 0：公共契约冻结与零开销传输抽象（防返工地基）

### \[x\] F0.1 `trading_common` 核心结构体扩展字段预留与二进制布局锁死

* **目标**：在 `OrderCommand`、`MatchEvent`、`MarketFeedFrame` 中一次性嵌入 `TraceAndOrderMeta`（含 `seq_no`、`term_epoch`、四阶段时间戳、`event_type`、`session_phase`、`flags`），保证缓存行对齐且满足 `std::is_trivially_copyable_v`。

* **文件位置**：`trading_common/include/trading_common/types.h`、`trading_common/include/trading_common/events.h`、`trading_common/tests/layout_test.cc`

* **核心数据结构**：`alignas(64) struct TraceAndOrderMeta`（64 字节固定大小，`static_assert` 校验所有核心结构体尺寸与对齐）。

* **测试验收**：编译期 `static_assert` 全部通过，现有 `MatchCore`、`RiskGate`、`OmsLedger`、`FeedHub`、`TradeBridge` 全部旧单测 100% 回归通过。

### \[x\] F0.2 零开销传输边界 C++20 Concept 与现有无锁队列适配

* **目标**：抽象出 `OrderInputChannel` 与 `EventOutputChannel` 两个 C++20 Concept，为现有进程内 SPSC/MPSC/SPMC 无锁队列提供零开销适配器，彻底解除核心业务逻辑与底层传输队列的硬耦合。

* **文件位置**：`trading_common/include/trading_common/channel_concepts.h`、`trading_common/include/trading_common/inproc_channel_adapter.h`

* **必写接口**：`OrderInputChannel<Ch, T>`（约束 `TryPop(T&)`）、`EventOutputChannel<Ch, T>`（约束 `TryPush(const T&)`）、`InProcQueueAdapter<Queue>`。

* **测试验收**：编写 Concept 静态约束测试（合法适配器通过、签名不匹配编译期报错），确认适配层在 `-O2/-O3` 下完全内联无额外开销。

### \[x\] F0.3 编译期双模部署拓扑开关与顶层 CMake 预设集成

* **目标**：在 `TradeBridge` 中引入 `TransportTag::InProc`（All-in-One 单进程极速模式）与 `TransportTag::ShmBus`（Bus-Driven 多进程模式占位）的模板分发机制，并在根目录新增可选模块 CMake 开关（`BUILD_TELEMETRY`、`BUILD_EVENT_BUS`、`BUILD_GATEWAY`）。

* **文件位置**：`CMakeLists.txt`、`bridge/include/trade_bridge/runtime_traits.h`

* **测试验收**：默认开关下全量工程一键构建通过，ASan/TSan 预设零新增警告。

## Phase 1（批次 1）：全链路纳秒级尾延迟剖析与性能基线

### \[x\] F1.1 低开销单调时钟与全链路分阶段打点器（`LatencyTracker`）

* **目标**：封装基于 vDSO `CLOCK_MONOTONIC_RAW`（及可选 x86 `RDTSC` 校准模式）的纳秒级时钟工具，在 `OmsLedger → RiskGate → MatchCore → Egress` 关键节点写入 `TraceAndOrderMeta` 时间戳。

* **文件位置**：`telemetry/include/telemetry/clock.h`、`telemetry/include/telemetry/latency_tracker.h`、`telemetry/tests/clock_test.cc`

* **必写函数**：`NowNs()`、`CalibrateTsc()`、`RecordStage(TraceAndOrderMeta& meta, Stage stage)`。

* **测试验收**：单调递增性单测通过；微基准测试验证单次打点开销低于 25ns。

### \[x\] F1.2 轻量级 `HdrHistogram` 尾延迟统计器与报告导出

* **目标**：实现零堆分配（构造期预分配分桶数组）的对数刻度直方图，精确统计 `T_risk`、`T_match`、`T_e2e` 的 `P50 / P90 / P99 / P99.9 / P99.99 / Max`，支持导出 Markdown/CSV 对比报告。

* **文件位置**：`telemetry/include/telemetry/hdr_histogram.h`、`telemetry/src/hdr_histogram.cc`、`telemetry/tests/hdr_histogram_test.cc`

* **必写函数**：`RecordValue(uint64_t ns)`、`ValueAtPercentile(double p)`、`Merge(const HdrHistogram& other)`、`DumpReport(std::ostream& os)`。

* **测试验收**：喂入已知分布（均匀分布 + 1% 人工毛刺）的 100 万样本，校验各分位数误差在 1% 以内。

### \[x\] F1.3 CPU 亲和性绑核、内存锁页与优化前基线压测脚本

* **目标**：提供跨核心线程绑核（`pthread_setaffinity_np`）、进程内存锁页（`mlockall`）工具，并编写自动化压测脚本对比“默认调度 vs 绑核锁页”的尾延迟收敛效果，留存 Phase 2 调优前的 `Before` 基线。

* **文件位置**：`telemetry/include/telemetry/thread_affinity.h`、`bridge/scripts/run_latency_baseline.sh`

* **必写函数**：`PinCurrentThread(int core_id)`、`LockProcessMemory()`、`SetRealtimePriority(int prio)`（无权限时优雅降级并记录日志）。

* **测试验收**：在 50 万笔合成订单压测下，完整产出 Before/After 绑核对比及 Phase 2 优化前基线报告并留档。

### \[x\] F1.4 旁路低优先级 Prometheus 指标暴露（轻量可观测性）

* **目标**：通过无锁原子计数器收集各模块吞吐量、队列水位/背压次数、风控拒单率与滑动窗口 P99 延迟，由独立的低优先级 HTTP 线程按 `/metrics` 文本格式暴露，不干扰热路径线程。

* **文件位置**：`telemetry/include/telemetry/metrics_registry.h`、`telemetry/src/metrics_http_server.cc`

* **测试验收**：压测期间并发 `curl /metrics`，验证指标实时刷新且对核心撮合 P99.9 延迟无显著抖动。

## Phase 2（批次 2）：四大核心模块热路径微架构性能优化

### \[x\] F2.1 `RiskGate` 静态 `RiskPipeline` 原地修改 `RiskDecision&` 重构

* **目标**：消除 `RiskPipeline::Evaluate` 中每条规则按值返回 56B `RiskDecision` 导致的 4 次栈拷贝与寄存器溢出，将 `RiskRule` Concept 改造为“流水线开头构造 1 次 `RiskDecision`，各规则原地修改 `RiskDecision&` 并返回 `bool`”的短路折叠模式。

* **文件位置**：`PretradeRisk/include/riskgate/rules/concepts.h`、`PretradeRisk/include/riskgate/rules/pipeline.h`、`PretradeRisk/include/riskgate/rules/rate_limit_rule.h`、`price_limit_rule.h`、`stp_rule.h`、`balance_rule.h`

* **必写接口与函数**：`RiskRule<Rule, Context>`（`Check(..., trading::RiskDecision&)` 返回 `bool`）、`RejectInPlace(trading::RiskDecision&, trading::RejectReason) noexcept`。

* **测试验收**：全部风控语义单测 100% 回归通过；`pipeline_bench` 在 `-O3 -fno-devirtualize` 下静态 `RiskPipeline` 耗时从 ~39 ns/op 降至 ~1.6–2.0 ns/op，显著快于虚函数基线。

### \[x\] F2.2 热路径 `std::this_thread::yield()` 替换为分级自旋退避策略（`SpinWaitPolicy`）

* **目标**：封装跨平台分级退避工具（x86 `_mm_pause()` / ARM64 `yield`），替换 `MatchCore`（`Sequencer`、`MatchingShard`）与 `RiskGate`（`RiskShard`）热路径中直接触发内核上下文切换的 `std::this_thread::yield()`，支持绑核纯忙等与非绑核分级退避切换。

* **文件位置**：`trading_common/include/trading_common/spin_wait.h`、`MatchEngine/include/matchcore/engine/sequencer.h`、`matching_shard.h`、`PretradeRisk/include/riskgate/account/risk_shard.h`

* **必写函数**：`CpuRelax() noexcept`、`SpinWait::Wait()`、`SpinWait::Reset()`。

* **测试验收**：绑核压测下验证上下文切换次数（`perf stat -e context-switches`）大幅下降，P99.9 尾延迟毛刺明显收敛，TSan 零告警。

### \[x\] F2.3 `OmsLedger` 协程 `PendingRiskTable` 与 `RiskAwaiter` 去锁、去 `shared_ptr` 改造

* **目标**：消除 `OmsLedger` 协程风控等待链路中每笔订单的 `std::make_shared<PendingEntry>` 堆分配、`std::function` 类型擦除以及全局 `std::mutex + std::unordered_map` 锁竞争。

* **文件位置**：`OmsLedger/include/omsledger/coro/risk_awaiter.h`、`OmsLedger/src/coro/risk_awaiter.cc`

* **核心数据结构**：固定容量预分配槽位表（按 `req_id` 低位索引或开放寻址槽位池），协程帧持有轻量槽位句柄，`Submit` 回调改用模板/函数指针，回调唤醒交由单线程无锁完成队列执行。

* **测试验收**：高并发协程下单压测下 ASan/TSan 零内存泄漏与竞态，单笔协程风控往返开销与堆分配次数（`malloc` 计数）显著下降。

### \[x\] F2.4 `OmsLedger::ReportDispatcher` 阻塞条件变量队列替换为无锁环形队列

* **目标**：将 `ReportDispatcher` 内部基于 `std::mutex + std::condition_variable` 的阻塞队列替换为无锁 SPSC/MPSC 环形队列（支持对接 Phase 0 `OrderInputChannel` Concept），消除回报分发链路的锁与 futex 系统调用抖动。

* **文件位置**：`OmsLedger/include/omsledger/coro/report_dispatcher.h`、`OmsLedger/src/coro/report_dispatcher.cc`

* **测试验收**：全部回报状态机与清算单测 100% 通过，百万笔回报分发压测下吞吐量提升且无 futex 阻塞毛刺。

### \[x\] F2.5 `FeedHub` 模板内联解码与 `L2OrderBook` / `BarAggregator` 去锁及零堆分配改造

* **目标**：(1) 将 `DecodeBatch` 的 `std::function` 回调重构为模板形参 `std::invocable<const RawTickWire&>` 实现 100% 内联；(2) 为 `L2OrderBook` 引入 `DoubleBuffer<L2Snapshot>` 替换 `std::shared_mutex` 读锁，并仅在变动价位落入 Top-10 区间时增量刷新快照；(3) 将 `BarAggregator` 热路径的 `std::vector<OhlcvBar>` 替换为栈上定长 `std::array` 并用 `DoubleBuffer` 管理观察者以移除 `OnTrade` 互斥锁。

* **文件位置**：`FeedHub/include/feedhub/protocol/decoder.h`、`FeedHub/include/feedhub/book/l2_order_book.h`、`FeedHub/src/book/l2_order_book.cc`、`FeedHub/include/feedhub/aggregator/bar_aggregator.h`、`FeedHub/src/aggregator/bar_aggregator.cc`

* **测试验收**：全部解码、L2 盘口、K 线聚合与恢复追平单测 100% 回归通过；微基准验证解码与 `ApplyDelta`（非 Top-10 档位更新）耗时显著下降，TSan 零竞态。

### \[x\] F2.6 `MatchCore` `OrderBook` 热区缓存局部性优化、快照毛刺缓解与全链路优化对比验收

* **目标**：针对 A 股涨跌停价格集中特性，为 `OrderBook` 提供扁平有序/热区直寻址档位选项与扁平哈希 `OrderIndex` 以降低红黑树指针跳跃 Cache Miss；优化 `MatchingShard::CaptureSnapshots()` 避免单次快照长时间阻塞主撮合循环；运行 Phase 1 压测脚本生成全链路 Before/After 优化对比报告。

* **文件位置**：`MatchEngine/include/matchcore/book/order_book.h`、`MatchEngine/include/matchcore/engine/matching_shard.h`、`bridge/results/phase2_optimization_report.md`

* **测试验收**：全量 `MatchCore` 与 `TradeBridge` 混沌不变量测试 100% 通过；留档完整的 Phase 1（Before）vs Phase 2（After）P50/P99/P99.9/P99.99 性能对比报告。

## Phase 3（批次 3）：交易时段状态机、集合竞价与风控增强

### \[x\] F3.1 交易时段状态机（`TradingSessionFSM`）与时段切换事件

* **目标**：在 `MatchCore` 引入交易时段状态机（`kPreOpen → kOpeningAuction → kContinuous → kBreak → kClosingAuction → kClosed`），按时段约束允许的订单操作（如盘前只挂不撮、不可撤单窗口拒绝撤单）并向外广播 `SessionTransitionEvent`。

* **文件位置**：`MatchEngine/include/matchcore/session/trading_session_fsm.h`、`MatchEngine/src/session/trading_session_fsm.cc`

* **必写函数**：`TransitionTo(SessionPhase next)`、`CanAcceptOrder(OrderType type)`、`CanCancelOrder()`。

* **测试验收**：覆盖所有合法/非法时段迁移与各时段撤单/市价单拦截规则，单测 100% 通过。

### \[x\] F3.2 集合竞价最大成交量定价与撮合算法（`CallAuctionEngine`）

* **目标**：实现交易所标准集合竞价算法，按“最大成交量 → 最小未成交量 → 最接近参考价”三原则计算唯一开盘/收盘平衡价，完成批量撮合并将剩余有效限价单无缝转入连续竞价订单簿。

* **文件位置**：`MatchEngine/include/matchcore/auction/call_auction.h`、`MatchEngine/src/auction/call_auction.cc`、`MatchEngine/tests/call_auction_test.cc`

* **必写函数**：`ComputeEquilibriumPrice(const OrderBook& book, FixedPrice ref_price)`、`ExecuteCallAuction(OrderBook& book, FixedPrice ref_price, EventSink& out)`。

* **测试验收**：构造单解、多价格等成交量、买卖全不交叉、零挂单、部分成交转连续竞价等 8 类边界用例，逐笔校验成交价、成交量与资金守恒。

### \[x\] F3.3 A 股价格笼子与异常撤单比风控规则

* **目标**：基于 Phase 2 定型的原地修改 `RiskRule` Concept，在 `RiskGate` 的编译期 `RiskPipeline` 中新增两个无虚函数规则：有效申报价格范围（价格笼子，如 ±2%）与账户级滑动窗口撤单比上限检查。

* **文件位置**：`PretradeRisk/include/riskgate/rules/price_cage_rule.h`、`PretradeRisk/include/riskgate/rules/cancel_ratio_rule.h`、`PretradeRisk/tests/extended_rules_test.cc`

* **核心逻辑**：`PriceCageRule` 读取 `DoubleBuffer<RiskConfig>` 中的基准价与笼子比例；`CancelRatioRule` 复用 `SlidingWindowCounter` 统计窗口内撤单数与申报总数，通过时零字段写入直接 `return true;`。

* **测试验收**：验证超笼子限价单精准拒单、高频异常撤单触发阈值拦截，且 `pipeline_bench` 维持纳秒级极速水平。

### \[x\] F3.4 日线回放驱动器对接完整交易日生命周期联调

* **目标**：升级 `AShareReplayDriver`，按真实 A 股交易日节奏依次驱动“盘前申报 → 开盘集合竞价（对齐日线 Open）→ 连续竞价 → 收盘集合竞价（对齐日线 Close）→ 日终清算”。

* **文件位置**：`bridge/src/replay/ashare_replay_driver.cc`、`bridge/tests/session_auction_integration_test.cc`

* **测试验收**：端到端跑通完整交易日回放，`SystemInvariantAuditor` 资金守恒、盘口镜像、K 线一致性三项不变量 100% 通过。

## Phase 4（批次 4）：SHM `mmap` 低延迟定序事件总线与确定性回放

### \[x\] F4.1 SHM `mmap` 持久化环形日志内存布局与文件管理（`ShmJournal`）

* **目标**：设计并实现基于 POSIX `shm_open` / `open` + `mmap` 的固定大小持久化环形日志文件，包含 4KB 控制头与 2 的幂次缓存行对齐槽位数组，支持进程崩溃重启后恢复 `write_seq`。

* **文件位置**：`event_bus/include/event_bus/shm_layout.h`、`event_bus/include/event_bus/shm_journal.h`、`event_bus/src/shm_journal.cc`

* **核心数据结构**：

  * `ShmHeader`（4096B：`magic`、`version`、`slot_size`、`capacity`、`alignas(64) std::atomic<uint64_t> write_seq`、`active_epoch`）

  * `ShmSlot<Payload>`（`alignas(64) std::atomic<uint64_t> commit_seq` + `Payload data`）

* **测试验收**：单测验证文件创建、重连打开、魔数/版本校验以及异常退出后的 `write_seq` 恢复精确无误。

### \[x\] F4.2 单写多读 SHM 总线读写端与 Concept 适配器

* **目标**：实现 `ShmPublisher<T>`（单写者，写负载后 `release` 提交 `commit_seq`）与 `ShmSubscriber<T>`（多进程独立游标，`acquire` 读取并乐观二次校验检测 `kOverrun`），封装为满足 Phase 0 `OrderInputChannel` / `EventOutputChannel` 的零开销适配器。

* **文件位置**：`event_bus/include/event_bus/shm_channel.h`、`event_bus/tests/shm_ipc_test.cc`

* **必写函数**：`TryPush(const T&)`、`TryPop(T& out)`、`ReadStatus TryRead(T& out)`（返回 `kOk` / `kEmpty` / `kOverrun`）。

* **测试验收**：通过 `fork()` 启动 1 个写进程 + 3 个独立读进程并发传输 500 万条定长消息，验证零丢包、零撕裂，记录跨进程延迟并与进程内队列对比。

### \[x\] F4.3 主链路事件溯源模式与 `RaftProxy` 旁路异步落盘解耦

* **目标**：在 `OmsLedger` 与 `TradeBridge` 中增加可配置的 `Fast-Journal` 模式——主链路写入 SHM 定序日志后直接进入内存风控与撮合，`AsyncPersistenceWorker` 作为总线消费者异步批量提交 `RaftProxy` MVCC 事务落盘，同时保留原有强一致同步模式可切换。

* **文件位置**：`OmsLedger/include/omsledger/storage/async_persistence_worker.h`、`OmsLedger/src/storage/async_persistence_worker.cc`、`bridge/src/runtime/trading_runtime.cc`

* **测试验收**：对比 `Strong-Sync` 与 `Fast-Journal` 两种模式的 P99/P99.9 端到端延迟；验证 `Fast-Journal` 模式下批量落盘完成后 `KV-store` 账本与内存状态 100% 对齐。

### \[x\] F4.4 确定性日志回放器与新老引擎影子比对工具（`DeterministicReplayer`）

* **目标**：实现离线回放工具，只读 `mmap` 历史 `ord_in` SHM 日志文件，按 `seq_no` 驱动 `MatchCore` 重放，并支持双实例影子运行（Shadow Diff）逐笔比对输出 `MatchEvent` 哈希与字段。

* **文件位置**：`event_bus/include/event_bus/replayer.h`、`event_bus/src/replayer_cli.cc`、`event_bus/tests/deterministic_replay_test.cc`

* **测试验收**：将在线压测录制的 100 万笔指令日志离线重放两次，校验所有成交回报、盘口最终快照 100% 比特级一致。

## Phase 5（批次 5）：对外二进制报盘网关、行情发布网关与 Drop Copy

### \[x\] F5.1 定长二进制报盘与行情线协议编解码器（Zero-Copy Wire Codec）

* **目标**：定义类 OUCH/SBE 风格的紧凑二进制报盘协议（Logon / Heartbeat / TestRequest / ResendRequest / NewOrder / CancelOrder / ExecReport / Reject）与行情发布协议，使用 `std::span<const std::byte>` + `std::bit_cast` 实现零拷贝编解码与字节序转换。

* **文件位置**：`gateway/include/gateway/protocol/order_wire.h`、`gateway/include/gateway/protocol/md_wire.h`、`gateway/tests/wire_codec_test.cc`

* **测试验收**：构造粘包、半包、错误 Magic/Checksum 帧随机切分喂入，验证编解码无 UB，ASan/UBSan 零告警。

### \[x\] F5.2 `epoll` 异步报盘网关与金融会话状态机（`OrderEntryGateway`）

* **目标**：实现独立进程运行的 `epoll` 异步报盘网关，为每条外部 TCP 连接维护 `SessionFSM`（鉴权、心跳超时断连、输入序号幂等校验与输出回报缓存重传 `ResendRequest`），并将合法委托写入 Phase 4 的 `ord_in` SHM 总线。

* **文件位置**：`gateway/include/gateway/order/session_fsm.h`、`gateway/include/gateway/order/order_gateway.h`、`gateway/src/order/order_gateway.cc`

* **必写函数**：`OnClientFrame(...)`、`OnHeartbeatTimer()`、`HandleResendRequest(uint64_t begin_seq, uint64_t end_seq)`。

* **测试验收**：模拟客户端发单中途断线重连并发起 `ResendRequest`，验证缺失的成交回报 100% 按序补齐且重复报单被幂等拦截。

### \[x\] F5.3 连接级令牌桶限流与 `DropCopyTap` 旁路抄送

* **目标**：在报盘网关入口为每个会话挂接无锁/单线程令牌桶限流器（超限立即返回 `kRateLimited` 拒单，不进入核心总线）；实现独立 `DropCopyTap` 消费者订阅回报总线，向合规/审计通道实时抄送全量委托与成交回报。

* **文件位置**：`gateway/include/gateway/order/rate_limiter.h`、`gateway/include/gateway/order/drop_copy_tap.h`、`gateway/src/order/drop_copy_tap.cc`

* **测试验收**：突发高频洪峰请求触发精确限流而不影响其他正常连接；校验 Drop Copy 抄送流水与 `OmsLedger` 成交记录 100% 吻合。

### \[x\] F5.4 行情发布网关（TCP Snapshot + UDP Multicast 增量与 Gap 补发）

* **目标**：订阅 `FeedHub` 产出的行情总线，通过 UDP 组播对外广播带连续 `feed_seq` 的增量行情帧，同时提供 TCP 端口响应客户端冷启动全量 L2 快照请求与丢包区间 `[from_seq, to_seq]` 精准补包。

* **文件位置**：`gateway/include/gateway/market/md_gateway.h`、`gateway/src/market/md_gateway.cc`、`gateway/tests/md_gateway_test.cc`

* **测试验收**：模拟外部行情客户端中途随机丢弃 5% UDP 增量包，触发 TCP 补包后校验其本地 L2 盘口与 `FeedHub` 权威盘口 100% 一致。

### \[x\] F5.5 外部模拟客户端与外挂式条件单引擎 Demo（端到端验证）

* **目标**：编写轻量级外部 Python/C++ 测试客户端，同时实现一个独立进程运行的**外挂条件单服务（`stop_order_bot`）**——订阅行情网关，价格触及止损线后经报盘网关发出限价/市价单，验证系统的外部可扩展性。

* **文件位置**：`gateway/scripts/mock_client.py`、`gateway/scripts/stop_order_bot.py`、`gateway/tests/e2e_gateway_test.cc`

* **测试验收**：完整拉起多进程交易集群（网关 + 总线 + 核心引擎 + 外部客户端），验证条件单自动触发、成交回报经网关与 Drop Copy 闭环送达。

## Phase 6（批次 6）：撮合主备热切换与 `RaftPD` 防脑裂仲裁

### \[x\] F6.1 `RaftPD` 租约客户端封装与单调 Fencing Token（`LeaderLeaseClient`）

* **目标**：对接现有 `RaftPD` 的 `LeaseManager` RPC 接口，为撮合分片组封装主备选主、后台自动续约、租约过期回调，并获取全局严格单调递增的 `term_epoch`（Fencing Token）。

* **文件位置**：`MatchEngine/include/matchcore/ha/leader_lease_client.h`、`MatchEngine/src/ha/leader_lease_client.cc`

* **必写函数**：`TryAcquireLeadership(group_id)`、`RenewLease()`、`CurrentEpoch()`、`IsLeader()`。

* **测试验收**：对接真实 3 节点 `RaftPD` 集群，模拟主节点网络分区或进程停止，验证备节点在租约到期后立即抢主成功且 `term_epoch` 严格递增。

### \[ \] F6.2 Standby 热备撮合运行器（`StandbyRunner`）与快照卸载

* **目标**：实现 `MatchCore` 的热备运行模式——与 Active 节点并行消费 `ord_in` 定序事件总线并实时维护内存订单簿，但在 `IsLeader() == false` 时关闭出盘闸门（Silent Egress）并可承接全量周期快照；一旦获选新主，立即给输出事件打上新 `term_epoch` 并从 `last_applied_seq + 1` 无缝接管对外出盘。

* **文件位置**：`MatchEngine/include/matchcore/ha/standby_runner.h`、`MatchEngine/src/ha/standby_runner.cc`

* **核心逻辑**：保证 Active 与 Standby 仅依赖定序总线中的确定性字段（不使用本地 `system_clock` 参与撮合排序），确保任意 `seq_no` 下双机盘口完全同构。

* **测试验收**：运行 Active + Standby 双实例处理 20 万笔指令后对比两机盘口快照，验证 100% 比特级一致。

### \[ \] F6.3 下游 `EpochFence` 防脑裂拦截与亚秒级切换混沌验收

* **目标**：在 `OmsLedger` 与 `FeedHub` 入口增加 `EpochFence` 过滤器（丢弃所有 `term_epoch < max_seen_epoch` 的陈旧主节点报文），并编写自动化混沌测试脚本在高压报单期间 `kill -9` 主撮合进程或注入 `SIGSTOP` 模拟假死脑裂。

* **文件位置**：`OmsLedger/include/omsledger/coro/epoch_fence.h`、`bridge/tests/ha_failover_chaos_test.cc`、`bridge/scripts/run_ha_chaos.sh`

* **测试验收**：高压交易期间强杀主撮合节点，实测备机接管 RTO 在亚秒级；模拟旧主 `SIGSTOP` 后再 `SIGCONT` 恢复发出滞后回报，验证 `EpochFence` 100% 拦截且最终 `SystemInvariantAuditor` 对账零差错。
