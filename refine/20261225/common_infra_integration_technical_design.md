# 公共基础库（net / coro / tcmalloc_lite）接入主体模块架构评估与技术设计文档

## 1. 评估结论与现状核查

基于仓库当前状态（`HEAD: 909bb61`，已完成上三个批次 `common/net`、`common/coro`、`common/tcmalloc_lite` 的实现、基准与审查修复），对三个基础库接入两大主体模块（`trade_engine/` 与 `raft_storage/`）的可行性结论如下：

> **总体结论：可以接入，但必须采取“按模块精准选型、可选开关驱动、调用方单向适配、严禁盲目全量替换”的分层策略。**

| 公共基础库 | 标准与依赖 | `trade_engine/` 接入评估 | `raft_storage/` 接入评估 | 推荐策略 |
| :--- | :--- | :--- | :--- | :--- |
| **`common/net`** (`te::net`) | C++17 核心（兼容 C++20），零业务依赖 | **推荐接入 `gateway`**（替换 `order_gateway.cc` 与 `md_gateway.cc` 裸 `epoll`/`eventfd`/组播 socket） | **暂缓全量替换**（`raft_storage/` 有 **68 个文件** 引用 `raftkv/net/*`，`raftkv::EventLoop` 深度耦合 RPC/Raft/PD/Proxy） | 本期仅接 `trade_engine/gateway`；`raftkv::net` 迁移列为独立远期课题 |
| **`common/coro`** (`te::coro`) | C++20，零业务依赖 | **不替换 `OmsLedger` 热路径**（V2 已优化为无锁环队列，通用协程帧开销无收益）；仅推荐新增 `te::net` ↔ `te::coro` 联合示例 | **推荐接入 `RaftProxy`**（已是 C++20，且自带极简 `Task`/`AsyncEvent`/`WhenAll` 与手工 `drain_task_`，迁移收益最高） | 本期接 `RaftProxy`（通过薄 `EventLoopExecutor` 适配器）；保持 `common/coro` 零修改 |
| **`common/tcmalloc_lite`** (`te::mem`) | C++17 核心（兼容 C++20），零业务依赖 | **推荐接入 `MatchEngine`**（作为可选 `OrderNodeAllocatorPolicy` 与 `pmr::memory_resource*` 注入，并做四路分配器横向基准） | **暂缓接入**（存储层瓶颈在 WAL/刷盘/网络 RPC，非小对象分配；全局替换 `operator new` 风险大于收益） | 本期接 `MatchEngine` 并补齐 `OrderBook` 析构回收与资源注入前提 |

### 1.1 已核查的关键源码前提与约束

1. **构建标准完全兼容**
   - `common/net` 与 `common/tcmalloc_lite` 均以 `cxx_std_17` 构建且 `CXX_EXTENSIONS OFF`，可被 C++17 与 C++20 目标无缝链接。
   - `common/coro` 为 `cxx_std_20`，与 `RaftProxy`（`CMAKE_CXX_STANDARD 20`）和 `trade_engine/*`（`cxx_std_20`）一致。
   - 根 [CMakeLists.txt](file:///home/hanwen/C++/TradeEngine/CMakeLists.txt) 目前仅注册了 `BUILD_TELEMETRY`、`BUILD_EVENT_BUS`、`BUILD_GATEWAY`，尚未注册 `BUILD_NET`、`BUILD_CORO`、`BUILD_TCMALLOC_LITE`。

2. **`trade_engine/gateway` 具备极佳替换条件**
   - [order_gateway.cc](file:///home/hanwen/C++/TradeEngine/trade_engine/gateway/src/order/order_gateway.cc) 与 [md_gateway.cc](file:///home/hanwen/C++/TradeEngine/trade_engine/gateway/src/market/md_gateway.cc) 均直接手写 `::epoll_create1`、`::epoll_wait`、`::eventfd` 及非阻塞 socket/组播逻辑。
   - `te::net` 已提供 `EventLoop::LoopOnce(timeout_ms)`、`TcpServer`（支持 `SetTcpNoDelay`、`SetThreadInitCallback`、`LocalAddress()`）、`UdpSocket`（非阻塞与组播选项）、`Buffer`（`readv` 与端序辅助）以及 `HttpServer`，能力严格覆盖且封装更完整。
   - 需注意最新审查提交 `909bb61` 已在 `TcpServer::~TcpServer` 中加入所属 loop 线程断言，网关停机路径须保证销毁发生在 loop 线程或先停止 loop 后再安全释放。

3. **`trade_engine/MatchEngine` 存在两个必须在接入前修复的调用方前提**
   - 在 [order_book.h](file:///home/hanwen/C++/TradeEngine/trade_engine/MatchEngine/include/matchcore/book/order_book.h) 中：
     1. **`OrderBook` 缺少析构回收逻辑**：现有默认 `node_allocator_` 为内嵌对象池，随 `OrderBook` 析构一并释放；但若替换为基于全局/TLS 的 `te::mem::ObjectAllocator<OrderNode>`，`OrderBook` 销毁时尚未撤单/成交的活跃 `OrderNode*` 将发生内存泄漏。必须补充 `~OrderBook()`（或显式 `ReleaseAll()`）遍历并逐个调用 `node_allocator_.Release(node)`。
     2. **`OrderBook` 硬编码绑定内部 `book_resource_`**：构造时固定 `levels_(&book_resource_)`，无法注入外部 `std::pmr::memory_resource*`（如 `te::mem::TcMallocResource`）。需新增可选参数 `std::pmr::memory_resource* resource = nullptr`（默认指向 `&book_resource_`，保持 100% 向后兼容）。
   - **异常语义差异**：[object_allocator.h](file:///home/hanwen/C++/TradeEngine/common/tcmalloc_lite/include/te/mem/object_allocator.h) 的 `Acquire()` 在 OOM 时抛出 `std::bad_alloc`，而 `OrderBook::StageCallAuctionOrder()` 等调用点按 `node == nullptr` 判定拒绝。`MatchEngine` 侧适配器应提供 `nothrow` 包装（失败返回 `nullptr`）以严格匹配 `OrderBook` 契约。

4. **`raft_storage/RaftProxy` 适合渐进式迁移至 `te::coro`**
   - [executor.h](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/coro/executor.h)、`task.h`、`when_all.h` 均为项目早期自研极简实现（例如 `WhenAll` 不支持 `Task<void>` 且不支持异构任务，`AsyncEvent` 直接持 `std::mutex` + `std::vector`）。
   - 迁移只需在 `RaftProxy` 侧编写极薄的 `EventLoopExecutor : public te::coro::Executor`（将 `Post` 转发至 `raftkv::EventLoop::QueueInLoop`）与基于 `te::coro::FromCallback` 的 `RpcAwaiter<RespMsg>`，**无需修改 `common/coro` 任何一行源码**，也不触发 `raft_storage/RaftKV` 的网络层改动。

5. **关于 `refine/20261224/` 已有清单的关系**
   - 仓库中 [common_infra_integration_feature_record.md](file:///home/hanwen/C++/TradeEngine/refine/20261224/common_infra_integration_feature_record.md) 为此前拟定的初步验收清单（无配套设计文档）。本文档与同目录 [common_infra_integration_feature_record.md](file:///home/hanwen/C++/TradeEngine/refine/20261225/common_infra_integration_feature_record.md) 构成完整的可执行设计与进度基线，补齐了源码核查结论、架构边界、`OrderBook` OOM 契约差异、`raftkv::net` 68 文件耦合评估以及明确的非目标清单。

---

## 2. 设计原则与核心技术选型

### 2.1 三条硬性架构原则

1. **单向依赖，零反向污染**：所有适配器、CMake 胶水与开关均放在调用方目录（`trade_engine/*`、`raft_storage/*`、根 `CMakeLists.txt`），**严禁在 `common/*` 中 `#include` 任何业务头文件**。
2. **默认 `OFF`，零回归风险**：新增 `BUILD_NET`、`BUILD_CORO`、`BUILD_TCMALLOC_LITE` 顶层开关及子模块级 `*_ENABLE_*` 开关，默认均为 `OFF`，确保现有默认构建路径与生产基线零行为变化。
3. **数据驱动，对比留档**：每次接入必须配套迁移前/后可复现的基准测试（吞吐、P50/P99/P99.9、内存占用），杜绝“为了重构而重构”。

### 2.2 核心接入方案总览

| 接入链路 | 开关名称 | 关键适配器 / 改动点 | 验收核心指标 |
| :--- | :--- | :--- | :--- |
| 根构建统一注册 | `BUILD_NET` / `BUILD_CORO` / `BUILD_TCMALLOC_LITE` | 根 [CMakeLists.txt](file:///home/hanwen/C++/TradeEngine/CMakeLists.txt) | 默认 `OFF` 构建零回归；单开/全开构建通过 |
| `common/net` → `gateway` | `GATEWAY_USE_TE_NET` | `OrderEntryGateway` / `MarketDataGateway` 内部 `Impl` 替换为 `te::net::EventLoop`、`TcpServer`、`UdpSocket` | 既有单测/组播/重连 100% 通过；ASan/TSan 零告警；迁移前后 QPS/RTT 对比表 |
| `common/tcmalloc_lite` → `MatchEngine` | `MATCHCORE_ENABLE_TCMALLOC_LITE` | `OrderBook` 补析构回收 + 可选 `pmr::memory_resource*`；`TcMallocNodeAllocator`（`nothrow` 适配） | 百万笔撮合不变量 100% 一致；四路分配器横向基准对比表 |
| `common/coro` → `RaftProxy` | `RAFTPROXY_USE_TE_CORO` | `EventLoopExecutor`、`FromCallback` 版 `RpcAwaiter`、`AsyncScope` 替换 `drain_task_` | MVCC 2PC 与停机排空单测/集成测试 100% 通过；ASan/TSan 零告警；迁移前后 QPS/延迟对比表 |
| `common/net` ↔ `common/coro` | （独立测试目标） | `NetEventLoopExecutor` 包装 `te::net::EventLoop` | 跑通 `co_await` 异步 TCP Echo 与定时任务；无相互 `#include` |

---

## 3. 整体接入拓扑与边界设计

```mermaid
flowchart TB
    subgraph Common["common/ (零业务依赖，严禁反向修改)"]
        NET["common/net\nte::net (C++17)"]
        CORO["common/coro\nte::coro (C++20)"]
        MEM["common/tcmalloc_lite\nte::mem (C++17)"]
    end

    subgraph Trade["trade_engine/"]
        GW["gateway\nOrderEntryGateway / MarketDataGateway"]
        ME["MatchEngine\nOrderBook (Policy + PMR)"]
        OMS["OmsLedger\n(保留 V2 无锁管道，本期不替换)"]
        BR["bridge\n端到端联调与不变量审计"]
    end

    subgraph Raft["raft_storage/"]
        RP["RaftProxy\nEventLoopExecutor + AsyncScope"]
        RKV["RaftKV / RaftPD\n(68 文件引用 raftkv::net，本期暂缓)"]
    end

    NET -->|"替换裸 epoll / eventfd / UDP 组播"| GW
    MEM -->|"nothrow NodeAllocator + TcMallocResource"| ME
    CORO -->|"Thin Adapter (EventLoopExecutor)"| RP
    NET -.->|"仅联合示例: NetEventLoopExecutor"| CORO
    GW --> BR
    ME --> BR
    OMS --> BR
```

### 3.1 `common/net` → `trade_engine/gateway`

- **保持外部接口不变**：[order_gateway.h](file:///home/hanwen/C++/TradeEngine/trade_engine/gateway/include/gateway/order/order_gateway.h) 与 [md_gateway.h](file:///home/hanwen/C++/TradeEngine/trade_engine/gateway/include/gateway/market/md_gateway.h) 均采用 Pimpl（`class Impl`），替换严格收敛在 `.cc` 内部，上层调用方与二进制协议编码零改动。
- **`OrderEntryGateway` 适配要点**：
  - 使用 `te::net::EventLoop` + `te::net::TcpServer` 承载监听、接受连接与读写事件，开启 `SetTcpNoDelay(true)`。
  - `Start()` 调用 `TcpServer::Start()` 并通过 `LocalAddress()` 读取实际绑定端口（支持 `port == 0`）。
  - `PublishReport()` 跨线程投递回报时使用 `loop_->QueueInLoop(...)`，避免锁与手写 `eventfd` 维护。
  - `Stop()` 请求 `loop_->Quit()`，确保 `TcpServer` 在所属 loop 线程完成安全析构，满足 `909bb61` 新增的线程断言。
- **`MarketDataGateway` 适配要点**：
  - 使用 `te::net::EventLoop::LoopOnce(poll_interval_ms)` 保留原有“无锁环缓冲轮询 + 事件等待”混合调度模式。
  - 使用 `te::net::UdpSocket` 封装组播发送（`IP_MULTICAST_LOOP` / `TTL` / `IF` + `MSG_DONTWAIT | MSG_NOSIGNAL`），TCP 快照/补包控制面复用 `te::net::TcpServer`。
- **Sanitizer 传播提示**：`common/net/CMakeLists.txt` 在开启 `TE_NET_ENABLE_*` 时会将 sanitizer 选项挂为 `PUBLIC`/`INTERFACE`；集成构建应通过顶层 preset 统一控制 sanitizer，避免子模块选项冲突。

### 3.2 `common/tcmalloc_lite` → `trade_engine/MatchEngine`

- **`OrderBook` 前置改造（最小侵入）**：
  1. 增加 `~OrderBook()`（或先在 `ReleaseAll()` 实现后由析构调用），遍历活跃订单索引并调用 `node_allocator_.Release(node)`，确保任意外部/全局分配器无析构泄漏。
  2. 新增可选构造函数重载或默认参数：`std::pmr::memory_resource* resource = nullptr`；为 `nullptr` 时回退到内部 `&book_resource_`，现有调用点零改动。
- **`MatchEngine` 侧适配器设计**：
  - 在 `trade_engine/MatchEngine` 中定义 `TcMallocOrderNodeAllocator`（包装 `te::mem::AllocateAligned` / `DeallocateAligned` + placement new/显式析构，并在 `Acquire()` 失败时返回 `nullptr` 而非抛出异常），满足 `OrderNodeAllocatorPolicy` 概念与 `OrderBook` 空指针拒绝路径。
  - `SparsePriceLevelTable` 支持直接注入 `te::mem::TcMallocResource`（或 `GetDefaultTcMallocResource()`）。
- **四路横向基准矩阵**：同一订单流（单线程 + 多分片多线程）对比：
  1. `common_ds::FixedObjectPool`（现网默认基线）
  2. `std::pmr::unsynchronized_pool_resource`
  3. `te::mem::ObjectAllocator` / `TcMallocResource`
  4. `glibc malloc` / `std::allocator`

### 3.3 `common/coro` → `raft_storage/RaftProxy`

- **薄适配器 `EventLoopExecutor`**：
  - 位于 `raft_storage/RaftProxy/include/raftproxy/coro/`，继承 `te::coro::Executor`，`Post(task)` 直接转发至 `raftkv::EventLoop::QueueInLoop(...)`。
  - 使用 `te::coro::FromCallback` 包装异步 RPC 等待逻辑（`RpcAwaiter<RespMsg>`），利用 `common/coro` 已验证的单写者三态原子状态机消除竞态。
- **生命周期收口**：
  - 用 `te::coro::AsyncScope` 的 `Spawn` + `Join` 替换 `proxy_server.cc` 中的手工 `drain_task_` 排空逻辑，降低优雅停机悬空帧风险。
  - 将 `raftproxy::Task`、`WhenAll`、`AsyncEvent` 逐步切换为 `te::coro::Task`、`te::coro::WhenAll`、`te::coro::AsyncEvent`（通过 `RAFTPROXY_USE_TE_CORO` 开关控制，支持对照回归与压测）。

---

## 4. 明确非目标（Out of Scope）

1. **本期不迁移 `raft_storage/RaftKV` 与 `raft_storage/RaftPD` 的网络层至 `common/net`**：经代码库扫描，共有 68 个文件直接依赖 `raftkv/net/*`，强行替换涉及全栈 RPC 与状态机回归，风险高且与本期目标正交。
2. **本期不替换 `trade_engine/OmsLedger` 热路径协程**：V2 演进（`refine/20261215`）已将其优化为无锁环队列与极简状态机，不适合引入通用无栈协程调度层。
3. **本期不在 `raft_storage/` 全局替换 `operator new` / `malloc` 为 `tcmalloc_lite`**：存储底座性能瓶颈主要在 WAL fsync、LSM Compaction 与网络 RPC；如需评估，应在独立分支中针对 `MemTable`/`SkipList` 局部测试。
4. **本期不重写 `telemetry::MetricsHttpServer`**：`common/net/http/http_server.h` 已具备替代潜力，可作为后续清理重复代码的可选项，但不在本期主路径内。

---

## 5. 分阶段路线图与风险矩阵

| 阶段 | 里程碑 | 核心交付 | 硬前置 | 主要风险与缓解 |
| :--- | :--- | :--- | :--- | :--- |
| **Phase 0** | 根 CMake 开关统一接入 | `BUILD_NET` / `BUILD_CORO` / `BUILD_TCMALLOC_LITE`（默认 `OFF`） | 无 | Sanitizer 选项冲突 → 由顶层 preset 统一传递 |
| **Phase 1** | `common/net` → `gateway` | `order_gateway.cc` / `md_gateway.cc` 内部替换 + 吞吐延迟对比 | Phase 0 | `TcpServer::~TcpServer` 线程断言 → `Stop()` 确保 loop 线程销毁 |
| **Phase 2** | `common/tcmalloc_lite` → `MatchEngine` | `OrderBook` 析构回收与 PMR 注入 + 四路基准报告 | Phase 0 | 活跃节点泄漏与 OOM 抛异常 → 补 `ReleaseAll()` 与 `nothrow` 包装 |
| **Phase 3** | `common/coro` → `RaftProxy` | `EventLoopExecutor`、`FromCallback` 适配、`AsyncScope` + 压测对比 | Phase 0 | 停机析构竞态 → `AsyncScope::Join` 排空 + TSan（`setarch x86_64 -R`）验证 |
| **Phase 4** | 联合示例、全链路回归与报告汇总 | `net`↔`coro` Echo 示例、`bridge` 不变量审计、最终对比报告 | Phase 1–3 | 性能回退 → 严格保留默认旧路径开关，数据对比后再决定是否切换默认 |

> 说明：Phase 1、Phase 2、Phase 3 在 Phase 0 完成后**彼此完全正交，可并行推进**。
