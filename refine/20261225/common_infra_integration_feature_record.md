# 公共基础库（net / coro / tcmalloc_lite）接入主体模块进度与验收清单（Feature Record）

本清单与同目录 [common_infra_integration_technical_design.md](file:///home/hanwen/C++/TradeEngine/refine/20261225/common_infra_integration_technical_design.md) 配套，将 `common/net`、`common/coro`、`common/tcmalloc_lite` 接入主体模块（`trade_engine/` 与 `raft_storage/`）的工作拆分为 **5 个阶段（Phase 0–4）、14 个可独立编码与验收的 Feature**。

> **状态说明**：`[ ]` 待开始 / `[/]` 进行中 / `[x]` 已完成 / `[-]` 本期暂缓（非目标）。
> **依赖硬约束**：所有适配与集成改动均收敛在调用方目录（`trade_engine/*`、`raft_storage/*`、根 `CMakeLists.txt`），严禁反向修改 `common/*` 引入业务头文件。

---

## Phase 0：根构建开关统一接入

### \[x\] I0.1 在根 `CMakeLists.txt` 注册三个基础库的可选开关

* **目标**：遵循既有 `BUILD_TELEMETRY` / `BUILD_EVENT_BUS` / `BUILD_GATEWAY` 模式，新增 `BUILD_NET`、`BUILD_CORO`、`BUILD_TCMALLOC_LITE`（默认均为 `OFF`），确保现有默认构建路径零回归。
* **文件位置**：[CMakeLists.txt](file:///home/hanwen/C++/TradeEngine/CMakeLists.txt)、`README.md`
* **注意事项**：统一 sanitizer 构建参数传递，避免子模块 `PUBLIC`/`INTERFACE` sanitizer 选项冲突。
* **测试验收**：默认配置构建通过；三个开关分别单独开启以及全开组合均编译通过。

---

## Phase 1：`common/net` ↔ `trade_engine/gateway` 衔接与性能对比

### \[x\] I1.1 用 `te::net` 替换 `order_gateway.cc` 裸 `epoll` 服务端

* **目标**：保留 [order_gateway.h](file:///home/hanwen/C++/TradeEngine/trade_engine/gateway/include/gateway/order/order_gateway.h) 外部接口与会话 FSM / 限流 / 二进制协议逻辑不变，新增 `GATEWAY_USE_TE_NET` 开关，在 `Impl` 内部用 `te::net::EventLoop` + `TcpServer`（`SetTcpNoDelay(true)`、`LocalAddress()` 支持 `port == 0`、`QueueInLoop` 替代手写 `eventfd`）替换裸 `epoll`。
* **文件位置**：`trade_engine/gateway/CMakeLists.txt`、`trade_engine/gateway/src/order/order_gateway.cc`
* **注意事项**：满足 `909bb61` 在 `TcpServer::~TcpServer` 新增的所属 loop 线程断言，确保 `Stop()` 与对象销毁路径安全。
* **测试验收**：`trade_engine/gateway` 全部既有订单网关单测与集成测试 100% 通过，ASan/TSan 零告警。

### \[x\] I1.2 用 `te::net` 替换 `md_gateway.cc` 裸 `epoll` + UDP 组播

* **目标**：使用 `te::net::EventLoop::LoopOnce(poll_interval_ms)` 承接原有“无锁环缓冲轮询 + 事件等待”混合模式，用 `te::net::UdpSocket`（`IP_MULTICAST_LOOP`/`TTL`/`IF` + `MSG_DONTWAIT | MSG_NOSIGNAL`）替换手写组播 socket，TCP 控制面复用 `te::net::TcpServer`。
* **文件位置**：`trade_engine/gateway/src/market/md_gateway.cc`
* **测试验收**：既有行情网关单测、组播回环与断线重连测试 100% 通过，ASan/TSan 零告警。

### \[x\] I1.3 网关层迁移前后吞吐与延迟对比基准

* **目标**：在相同硬件、消息尺寸与并发连接数下，对比“原裸 `epoll` 实现”与“接入 `te::net` 后”的 QPS、P50/P99/P99.9 延迟及内存占用。
* **文件位置**：`trade_engine/gateway/tests/`（结论汇总于本目录或 `results/`）
* **测试验收**：产出可复现的对比表格与耗时差异分析（`Buffer` 预分配、`readv`、`TcpConnection` 生命周期保护开销）。

### \[-\] I1.4 （本期暂缓）`raft_storage/RaftKV` 与 `RaftPD` 网络层替换

* **暂缓原因**：仓库内有 68 个文件引用 `raftkv/net/*`，`raftkv::EventLoop` 深度耦合 RPC/Raft/PD/Proxy，不在本期引入高风险全栈替换。

---

## Phase 2：`common/tcmalloc_lite` ↔ `trade_engine/MatchEngine` 衔接与性能对比

### \[x\] I2.1 补齐 `OrderBook` 析构回收与外部 `pmr::memory_resource*` 注入点

* **目标**：解决源码核查确认的两个前提问题：
  1. 为 `OrderBook` 补齐 `ReleaseAll()` 并在 `~OrderBook()` 中释放全部活跃挂单节点，防止全局/TLS 分配器销毁时泄漏。
  2. 为 `OrderBook` 构造增加可选参数 `std::pmr::memory_resource* resource = nullptr`（默认指向内部 `&book_resource_`，保持 100% 兼容）。
* **文件位置**：[order_book.h](file:///home/hanwen/C++/TradeEngine/trade_engine/MatchEngine/include/matchcore/book/order_book.h)
* **测试验收**：`MatchEngine` 既有单测 100% 通过，ASan 下无析构泄漏。

### \[x\] I2.2 接入 `nothrow` 版 `TcMallocOrderNodeAllocator` 与 `TcMallocResource`

* **目标**：新增 `MATCHCORE_ENABLE_TCMALLOC_LITE` 开关；在 `MatchEngine` 侧包装 `te::mem::AllocateAligned` / `DeallocateAligned` 实现符合 `OrderNodeAllocatorPolicy` 且 OOM 返回 `nullptr` 的适配器（对齐 `OrderBook::StageCallAuctionOrder` 空指针契约），并将 `te::mem::TcMallocResource` 注入价位映射。
* **文件位置**：`trade_engine/MatchEngine/CMakeLists.txt`、`trade_engine/MatchEngine/include/matchcore/book/`、`trade_engine/MatchEngine/tests/bench/`
* **测试验收**：百万笔订单撮合不变量校验 100% 一致，ASan/UBSan 零告警。

### \[x\] I2.3 撮合引擎四路分配器横向基准对比

* **目标**：在同一回放/随机订单流下，横向对比单线程与多分片多线程吞吐（orders/s）及 P50/P99/P99.9 延迟：
  1. `common_ds::FixedObjectPool`（现网默认基线）
  2. `std::pmr::unsynchronized_pool_resource`
  3. `te::mem::ObjectAllocator` / `TcMallocResource`
  4. `glibc malloc` / `std::allocator`
* **测试验收**：产出可复现的对比数据表格及各自适用场景分析。

### \[-\] I2.4 （本期暂缓）`raft_storage/` 全局内存分配器替换

* **暂缓原因**：存储层主要瓶颈在 WAL 落盘、Compaction 与 RPC，非小对象分配；全局替换 `operator new` 风险大于收益。

---

## Phase 3：`common/coro` ↔ `raft_storage/RaftProxy` 衔接与性能对比

### \[x\] I3.1 编写 `EventLoopExecutor` 与 `FromCallback` 版 `RpcAwaiter`

* **目标**：新增 `RAFTPROXY_USE_TE_CORO` 开关；在 `RaftProxy` 侧实现 `EventLoopExecutor : public te::coro::Executor`（将 `Post` 转发至 `raftkv::EventLoop::QueueInLoop`），并基于 `te::coro::FromCallback` 适配异步 RPC 调用。
* **文件位置**：`raft_storage/RaftProxy/CMakeLists.txt`、`raft_storage/RaftProxy/include/raftproxy/coro/`
* **核心约束**：`common/coro` 源码保持零修改、零 `raftkv` 依赖。
* **测试验收**：`RaftProxy` 编译通过且单个异步 RPC 往返与错误处理正确。

### \[x\] I3.2 迁移 `Task`/`WhenAll`/`AsyncEvent` 并用 `AsyncScope` 替换 `drain_task_`

* **目标**：将 `RaftProxy` 现有极简协程原语切换至 `te::coro`，并用 `AsyncScope::Spawn` + `Join` 替代 `proxy_server.cc` 中的手工 `drain_task_` 排空逻辑。
* **文件位置**：`raft_storage/RaftProxy/src/server/proxy_server.cc` 及相关协程调用文件
* **测试验收**：`RaftProxy` 全部单测与集成测试（含 MVCC 2PC、优雅停机排空）100% 通过，ASan/TSan（`setarch x86_64 -R`）零告警。

### \[ \] I3.3 `RaftProxy` 迁移前后并发性能对比

* **目标**：对比迁移前后在并发 KV 读写 / 2PC 事务场景下的吞吐（QPS）、P50/P99 延迟与内存占用。
* **测试验收**：产出可复现的对比数据表格。

### \[-\] I3.4 （本期暂缓）`trade_engine/OmsLedger` 热路径协程替换

* **暂缓原因**：V2 已将 `OmsLedger` 优化为无锁环队列与极简状态机，引入通用无栈协程会带来不必要的帧分配与调度开销。

---

## Phase 4：联合示例、全链路回归与压测报告汇总

### \[ \] I4.1 `common/net` ↔ `common/coro` 真实 `EventLoop` 联调示例

* **目标**：在测试工程中将 `te::net::EventLoop` 包装为 `te::coro::Executor`（补齐 `coro` F4.2 的 `MockEventLoop`），跑通 `co_await` 版异步 TCP Echo 与定时任务示例。
* **测试验收**：ASan/TSan 零告警，确保 `common/net` 与 `common/coro` 无任何相互 `#include`。

### \[ \] I4.2 全链路 TradeEngine 端到端回归测试

* **目标**：在 `bridge` 集成测试中启用 `GATEWAY_USE_TE_NET`、`MATCHCORE_ENABLE_TCMALLOC_LITE` 与 `RAFTPROXY_USE_TE_CORO`，运行全系统不变量审计。
* **测试验收**：订单、成交、行情、清算对账、快照恢复不变量 100% 通过。

### \[ \] I4.3 汇总压测报告与默认开关决策

* **目标**：在 `refine/20261225/` 下留档最终基准报告（硬件环境、编译参数、前后对比表、踩坑记录），并基于实测数据决策各开关是否具备切换默认 `ON` 的条件。
* **测试验收**：所有性能数据均附可复现命令。
