# 公共基础库（net / coro / tcmalloc_lite）接入主体模块总结报告与默认开关决策

本文汇总 `refine/20261225` 全部 4 个实施阶段（**I0.1、I1.1–I1.3、I2.1–I2.3、I3.1–I3.3、I4.1–I4.3**）的实测基准数据、全链路回归结果、关键审查拦截缺陷、已知限制及默认开关决策建议。

- **对应设计与清单**：
  - [common_infra_integration_technical_design.md](file:///home/hanwen/C++/TradeEngine/refine/20261225/common_infra_integration_technical_design.md)
  - [common_infra_integration_feature_record.md](file:///home/hanwen/C++/TradeEngine/refine/20261225/common_infra_integration_feature_record.md)
- **分项详细基准报告**：
  - 网关层（`common/net` ↔ `gateway`）：[te_net_comparison_report.md](file:///home/hanwen/C++/TradeEngine/trade_engine/gateway/results/te_net_comparison_report.md)
  - 撮合层（`common/tcmalloc_lite` ↔ `MatchEngine`）：[allocator_four_way_bench_report.md](file:///home/hanwen/C++/TradeEngine/trade_engine/MatchEngine/results/allocator_four_way_bench_report.md)
  - 代理层（`common/coro` ↔ `RaftProxy`）：[te_coro_comparison_report.md](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/results/te_coro_comparison_report.md)

---

## 1. 测试环境与公共约定

- **硬件 / OS**：Intel Xeon Gold 6330 @ 2.00GHz（16 vCPU KVM），Linux 6.8.0，g++ 13.3.0，C++20
- **构建规范**：性能基准统一在 `Release`（`-O3 -DNDEBUG -Wall -Wextra -Wpedantic -Werror`）下采集，采用多轮交替轮转取中位数；功能与并发校验覆盖 Debug、ASan+UBSan、TSan（`setarch x86_64 -R`）
- **依赖边界**：`common/net`、`common/coro`、`common/tcmalloc_lite` 与 `raft_storage/RaftKV` 均**零改动**，`common/net` 与 `common/coro` **零相互 `#include`**

---

## 2. 全批次核心提交索引

| 阶段 / Feature | Commit | 核心交付 |
| :--- | :--- | :--- |
| Phase 0 / `I0.1` | `fd2c7b9` | 根 `CMakeLists.txt` 新增 `BUILD_NET` / `BUILD_CORO` / `BUILD_TCMALLOC_LITE`（默认 `OFF`） |
| Phase 1 / `I1.1` | `1f6e4a6` | `GATEWAY_USE_TE_NET` + `order_gateway_te_net.cc` |
| Phase 1 / `I1.2` | `7204d41` | `md_gateway_te_net.cc`（`UdpSocket` 组播 + `LoopOnce` + `TcpServer`） |
| Phase 1 / `I1.3` | `b65f7ae` | `gateway_bench.cc` 与 `te_net_comparison_report.md` |
| Phase 2 / `I2.1` | `7e3e72c` | `OrderBook::ReleaseAll()` / `~OrderBook()` 与外部 `std::pmr::memory_resource*` 注入 |
| Phase 2 / `I2.2` | `3a17332` | `MATCHCORE_ENABLE_TCMALLOC_LITE` + `nothrow` `TcMallocOrderNodeAllocator` |
| Phase 2 / `I2.3` | `4d1f01b` | `allocator_four_way_bench.cc` 与 `allocator_four_way_bench_report.md` |
| Phase 3 / `I3.1` | `469e6da` | `RAFTPROXY_USE_TE_CORO` + `EventLoopExecutor` + `te_rpc_awaiter.h` |
| Phase 3 / `I3.2` | `fd79eb6` | `Task`/`WhenAll`/`AsyncEvent`/`rpc_awaiter` 迁移至 `te::coro` + `AsyncScope` 替换 `drain_task_` |
| Phase 3 / `I3.3` | `c8c85e6` | `coro_migration_bench.cc` 与 `te_coro_comparison_report.md` |
| Phase 4 / `I4.1` | `ea0fe54` | `net_coro_integration_test.cc`（真实 `te::net::EventLoop` ↔ `te::coro` 联调） |

---

## 3. 三大模块实测性能对比总览（Release `-O3`）

### 3.1 `common/net` ↔ `trade_engine/gateway`（3 轮 ABBAAB 中位数）

| 场景 | `raw_epoll` (OFF) | `te::net` (ON) | 变化 | 备注 |
| :--- | ---: | ---: | ---: | :--- |
| `order_rtt` (1s, d=1) | 27,538 QPS (P50 34.71µs) | 23,305 QPS (P50 42.03µs) | **-15.4%** (+7.32µs) | 单连接纯 ping-pong 抽象开销略高 |
| `order_rtt` (4s, d=1) | 88,664 QPS (P50 44.35µs) | 92,240 QPS (P50 43.08µs) | **+4.0%** (-1.27µs) | 多会话反超 |
| `order_pipeline` (1s, d=64) | 142,778 QPS (P50 451.74µs) | 171,321 QPS (P50 370.08µs) | **+20.0%** (-18.1%) | 消除冗余 `epoll_ctl` / `vector::erase` / 逐笔 `wake_fd` |
| `order_pipeline` (4s, d=64) | 143,611 QPS (P50 1776.27µs) | 171,167 QPS (P50 1494.91µs) | **+19.2%** (-15.8%) | P99/P99.9 降 16.4% / 14.3% |
| `md_publish` (no rx / with rx) | 349,940 / 290,127 fps | 350,910 / 290,567 fps | **+0.28% / +0.15%** | 瓶颈在 `std::map` 历史与内核 UDP `sendto` |

### 3.2 `common/tcmalloc_lite` ↔ `trade_engine/MatchEngine`（5 轮轮转中位数，500k cmds/shard，`kSparseOrdered`）

| 分配器 | 1T (相对) | 4T (相对) | 8T (相对) | 8T Peak RSS | `sizeof(Book)` |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `FixedObjectPool+book_pmr` | 7.75M (100.0%) | 31.25M (100.0%) | 59.34M (100.0%) | 189,440 KiB | `2,363,888 B` |
| `te::mem (TcMallocLite)` | 7.17M (92.5%) | 27.10M (86.7%) | 49.13M (82.8%) | **184,964 KiB** | **`320 B`** |
| `glibc malloc/free` | 7.02M (90.6%) | 27.76M (88.8%) | 52.54M (88.5%) | 185,472 KiB | — |
| `pmr::unsync_pool` | 4.79M (61.8%) | 19.01M (60.8%) | 36.41M (61.4%) | 191,620 KiB | — |

> 全部 4 路 × 1/4/8T × 5 轮输出校验和完全一致：`hash=0x4b00343e66fb2090`。

### 3.3 `common/coro` ↔ `raft_storage/RaftProxy`（3 轮 ABBAAB 独立进程中位数）

| 场景 | `legacy_coro` (OFF) | `te::coro` (ON) | 变化 | 关键原因 |
| :--- | ---: | ---: | ---: | :--- |
| `nested_d16` / `nested_d64` | 1.40M / 386.9k ops/s | 1.60M / 458.5k ops/s | **+14.4% / +18.5%** | Release 下纯对称转移（零 `thread_local` / `vector`） |
| `when_all_f16` / `when_all_f64` | 426.5k / 115.1k ops/s | 779.0k / 219.6k ops/s | **+82.6% / +90.8%** | 零 `shared_ptr` / 零 `mutex`，P50 降 **45.1% / 47.9%** |
| `async_event_xthread` | 110.8k ops/s | 124.5k ops/s | **+12.3%** | 无锁侵入式等待链表，单次 CAS `Reset()` |
| `rpc_c1` / `rpc_c16` / `rpc_c64` | 66.6k / 139.8k / 165.9k | 65.7k / 140.1k / 162.4k | -1.3% / +0.2% / -2.1% | `c1`/`c16` P99/P99.9 降 6.4%~17.1%；微小差距源于 `rpc_cb` 40B 超 libstdc++ 16B SBO |

---

## 4. 全链路回归验证结果（I4.2）

| 回归组合 | 结果 | 关键覆盖 |
| :--- | :--- | :--- |
| 根全开 Debug（`BUILD_NET/CORO/TCMALLOC_LITE/TELEMETRY/EVENT_BUS/GATEWAY=ON`、`GATEWAY_USE_TE_NET=ON`、`MATCHCORE_ENABLE_TCMALLOC_LITE=ON`） | **97/97 已构建测试通过**（0 运行时失败） | `event_bus` 18/18、`telemetry` 35/35、`net_coro_integration_test` 1/1、`gateway` 34/34、`bridge` 9/9（含不变量审计、恢复、混沌、HA 切换） |
| 独立 `MatchEngine`（`MATCHCORE_ENABLE_TCMALLOC_LITE=ON`） | **107/107 Passed**（2.42s） | 含全部 4 条 `TcMalloc*` 用例与 200k 笔高并发不变量校验 |
| 独立 `RaftProxy`（`RAFTPROXY_USE_TE_CORO=ON`） | **22/22 Passed**（1.31s） | 含 `te_coro_adapter_test`、MVCC 2PC、优雅停机排空 |
| 根默认 `OFF` 快检 | **配置通过，零新目标注册** | `te_net`/`te_coro`/`te_tcmalloc_lite`/`net_coro_integration_test`/`tcmalloc_order_book_test`/`gateway_*` 均未注册 |

**发现但未越界修改的预存问题**：
1. `trade_engine/bridge/include/tradebridge/runtime/trading_runtime.h:68` 的 `FastJournalRuntimeOptions fast_journal;` 缺少 `{}` 默认初始化器，导致 2 个既有测试（`ashare_replay_driver_test.cc`、`session_auction_integration_test.cc`）在 GCC 13 + `-Werror=missing-field-initializers` 下无法编译（默认 `OFF` 下完全一致）。
2. `raft_storage/RaftKV/src/net/` 未设置 `TCP_NODELAY`，导致 `rpc_c64` 双方共现 ~40.5ms Linux delayed-ACK 尾延迟尖刺。

---

## 5. 独立审查拦截的关键真实 Bug 汇总

本轮每个 Feature 均由独立 Implementer 与 Reviewer 双子 Agent 执行，审查精准拦截并闭环了 **3 个真实阻塞 Bug**：
1. **I1.1 B1**：`te::net::Buffer::ReadFd()` 首次 `readv` 可读入 `66,560 B > 64 KiB` 默认 `max_input_buffer_bytes`，解码前拒断会误杀健康 pipelining 客户端 → 改为尽量消费完整帧后仅对 `kNeedMoreData` 残余字节判超限。
2. **I1.2 B1**：`conn->Shutdown()` 仅执行 `SHUT_WR`，只读不关的异常客户端会永久泄漏 `max_connections` 槽位（DoS）且尾字节空转 → 改为 `Shutdown()` + `ForceCloseWithDelay(1.0)` + 尾字节直接 `CloseConnection`。
3. **I3.1 B1**：`te_rpc_awaiter.h` 中 `std::move(cb)` 移空 `state_` 后，若 `executor.Post()` 抛异常，`catch (...)` 内 `cb.SetException(...)` 变成静默 no-op 导致协程永久挂起 → 改为拷贝 `cb`。

---

## 6. 默认开关决策建议

| 开关 | 当前默认 | 决策建议 | 理由 |
| :--- | :---: | :--- | :--- |
| `BUILD_NET` / `BUILD_CORO` / `BUILD_TCMALLOC_LITE` | `OFF` | **维持 `OFF`（按需开启）** | 避免给无需求构建增加编译时间与目标污染 |
| `GATEWAY_USE_TE_NET` | `OFF` | **推荐吞吐/多会话场景开启；暂缓切全局默认** | 流水线吞吐 **+19–20%**、4s RTT **+4.0%**，但单连接 ping-pong 慢 7.3µs 且新增 1 个内部 `io_thread_`（影响外部对 `Run()` 线程绑核预期） |
| `MATCHCORE_ENABLE_TCMALLOC_LITE` | `OFF` | **维持 `OFF`（海量稀疏标的可选开启）** | `FixedObjectPool+book_pmr` 热路径最快（100% 基线）；`te::mem` 胜在 `sizeof(Book)=320 B`（小 7,387×）与最低 8T Peak RSS，适合按场景选配 |
| `RAFTPROXY_USE_TE_CORO` | `OFF` | **强烈推荐，待消除 `te_rpc_awaiter.h` 冗余分配后可切默认 `ON`** | 纯协程路径全面领先（`WhenAll` **+82.6%~90.8%**、P50 **-45%~48%**）；消除 `rpc_cb` 40B 捕获后即可与自研版在 RPC 路径持平乃至反超 |
