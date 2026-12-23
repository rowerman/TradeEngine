# 公共基础库（net / tcmalloc_lite / coro）业务衔接与性能对比验收清单

本清单用于在三个独立基础库（`common/net`、`common/tcmalloc_lite`、`common/coro`）各自完成单元测试后，统一追踪它们与两大既有业务模块（**`trade_engine/`** 与 **`raft_storage/`**）的**组装适配、业务正确性回归与端到端性能对比**。

> **依赖与改动原则**：
> - 所有适配器与集成改动均发生在**调用方目录**（`trade_engine/*` 或 `raft_storage/*`）中，**严禁反向修改 `common/*` 引入业务头文件**。
> - 前置条件：`common/net`（Phase 0–5）、`common/tcmalloc_lite`（Phase 0–4）、`common/coro`（Phase 0–4）各自独立构建与单测全部通过。

---

## Phase 1：根构建与 CMake 开关统一接入

### [ ] I1.1 在根 `CMakeLists.txt` 注册三个基础库的可选开关

- **目标**：遵循现有 `BUILD_TELEMETRY` / `BUILD_EVENT_BUS` / `BUILD_GATEWAY` 模式，新增 `BUILD_NET`、`BUILD_TCMALLOC_LITE`、`BUILD_CORO`（默认 `OFF`），确保现有默认构建路径零回归。
- **文件位置**：`CMakeLists.txt`、`README.md`
- **测试验收**：`cmake --preset debug` 默认构建通过；分别开启各开关以及全开组合构建通过。

---

## Phase 2：`common/net` ↔ `trade_engine/gateway` 衔接与性能对比

### [ ] I2.1 用 `te::net` 替换 `order_gateway.cc` 裸 `epoll` 服务端

- **目标**：保留现有 `OrderEntryGateway` 会话 FSM、限流与二进制协议逻辑不变，用 `te::net::EventLoop` + `TcpServer`（启用 `SetTcpNoDelay(true)`、`SetThreadInitCallback` 可选绑核、`LocalAddress()` 支持 `port == 0`）替换手写 `epoll_create1`/`epoll_wait`/`eventfd`/`accept`。
- **文件位置**：`trade_engine/gateway/CMakeLists.txt`、`src/order/order_gateway.cc`
- **测试验收**：`trade_engine/gateway` 全部既有订单网关单测与集成测试 100% 通过，ASan/TSan 零告警。

### [ ] I2.2 用 `te::net` 替换 `md_gateway.cc` 裸 `epoll` + UDP 组播

- **目标**：使用 `te::net::EventLoop::LoopOnce(timeout_ms)` 承接原有“无锁环缓冲轮询 + epoll 等待”混合模式，用 `te::net::UdpSocket`（`IP_MULTICAST_LOOP`/`TTL`/`IF` + `MSG_DONTWAIT | MSG_NOSIGNAL`）替换手写 UDP/TCP socket 与 `epoll`。
- **文件位置**：`trade_engine/gateway/src/market/md_gateway.cc`
- **测试验收**：既有行情网关单测、组播回环与断线重连测试 100% 通过，ASan/TSan 零告警。

### [ ] I2.3 网关层迁移前后吞吐与延迟对比基准

- **目标**：在相同硬件/消息尺寸/并发连接数下，对比“原裸 `epoll` 实现”与“接入 `te::net` 后”的 QPS、P50/P99/P99.9 延迟及内存占用。
- **文件位置**：`trade_engine/gateway/tests/`（结果记录于本目录）
- **测试验收**：产出可复现的对比表格，分析性能变化来源（如 `Buffer` 预分配、`readv`、`TcpConnection` 生命周期保护开销）。

---

## Phase 3：`common/tcmalloc_lite` ↔ `trade_engine/MatchEngine` 衔接与性能对比

### [ ] I3.1 补齐 `OrderBook` 的节点析构回收与 `pmr::memory_resource*` 注入点

- **目标**：解决此前审计发现的调用方前提：
  1. 为 `OrderBook` 补齐析构释放活跃挂单节点（或通过显式 `ReleaseAll`），避免非内嵌池 `ObjectAllocator<OrderNode>` 在销毁时泄漏。
  2. 为 `OrderBook` 增加可选构造函数参数注入外部 `std::pmr::memory_resource*`（默认仍指向内部 `book_resource_` 保持兼容）。
- **文件位置**：`trade_engine/MatchEngine/include/matchcore/book/order_book.h`
- **测试验收**：`MatchEngine` 既有单测全部通过，ASan 下无析构泄漏。

### [ ] I3.2 接入 `te::mem::ObjectAllocator<OrderNode>` 与 `te::mem::TcMallocResource`

- **目标**：在 `MatchEngine` 集成测试/基准测试中，通过 `using` 别名将 `te::mem::ObjectAllocator<OrderNode>` 接入 `OrderNodeAllocatorPolicy`，并将 `TcMallocResource` 注入 `OrderBook` 的价位映射。
- **文件位置**：`trade_engine/MatchEngine/CMakeLists.txt`、`tests/bench/match_bench.cc`
- **测试验收**：百万笔订单撮合不变量校验 100% 一致，ASan/UBSan 零告警。

### [ ] I3.3 撮合引擎四路分配器横向基准对比

- **目标**：在同一回放/随机订单流下，横向对比 4 种配置在单线程与多分片多线程下的吞吐（orders/s）与 P50/P99/P99.9 延迟：
  1. `common_ds::FixedObjectPool`（现网默认基线）
  2. `std::pmr::unsynchronized_pool_resource`
  3. `te::mem::ObjectAllocator` / `TcMallocResource`
  4. `glibc malloc` / `std::allocator`
- **测试验收**：产出可复现的对比数据表格，并总结各自适用场景（面试核心素材）。

---

## Phase 4：`common/coro` ↔ `raft_storage/RaftProxy` 衔接与性能对比

### [ ] I4.1 编写 `EventLoopExecutor` 适配器（薄桥接层）

- **目标**：在 `RaftProxy` 侧实现 `EventLoopExecutor : public te::coro::Executor`（转发 `Post` 至 `raftkv::EventLoop::QueueInLoop`），并基于 `te::coro::FromCallback` 适配 `RpcAwaiter<RespMsg>`。
- **文件位置**：`raft_storage/RaftProxy/include/raftproxy/coro/`
- **核心约束**：`common/coro` 源码保持零修改、零 `raftkv` 依赖。
- **测试验收**：`RaftProxy` 编译通过且单个异步 RPC 调用往返正确。

### [ ] I4.2 用 `te::coro::AsyncScope` 替换 `proxy_server.cc` 手动 `drain_task_` 机制

- **目标**：将 `RaftProxy` 中现有的 `raftproxy::Task`、`WhenAll`、`AsyncEvent` 逐步迁移至 `te::coro`，并用 `AsyncScope::Spawn` + `Join` 替代手工 `drain_task_.reset()` 回调。
- **文件位置**：`raft_storage/RaftProxy/src/server/proxy_server.cc` 等
- **测试验收**：`RaftProxy` 全部单测与集成测试（含 MVCC 2PC、优雅停机排空）100% 通过，ASan/TSan（含 `setarch x86_64 -R`）零告警。

### [ ] I4.3 协程框架迁移前后并发性能对比

- **目标**：对比迁移前后 `RaftProxy` 在并发 KV 读写 / 2PC 事务场景下的吞吐（QPS）、P50/P99 延迟与内存占用。
- **测试验收**：产出可复现对比数据表格。

---

## Phase 5：三模块联合回归与面试汇报材料汇总

### [ ] I5.1 `common/net` ↔ `common/coro` 真实 `EventLoop` 联调示例

- **目标**：在测试工程中将 `te::net::EventLoop` 包装为 `te::coro::Executor`（补齐 `coro` F4.2 此前使用 Mock 的部分），跑通 `co_await` 版异步 TCP Echo / 定时任务示例。
- **测试验收**：ASan/TSan 零告警，无任何 `common/net` ↔ `common/coro` 相互 `#include`。

### [ ] I5.2 全链路 TradeEngine 端到端回归测试

- **目标**：在 `bridge` 集成测试中启用新接入的 `net` 网关、`tcmalloc_lite` 基准选项与 `coro` 版 `RaftProxy`，运行全系统不变量审计。
- **测试验收**：全链路订单、成交、行情、清算对账、快照恢复不变量 100% 通过。

### [ ] I5.3 汇总压测报告与架构取舍文档

- **目标**：在 `refine/20261224/` 下整理一份最终基准报告（含硬件环境、编译参数、前后对比表、踩坑记录与面试问答提纲）。
- **测试验收**：所有数据均附可复现命令。
