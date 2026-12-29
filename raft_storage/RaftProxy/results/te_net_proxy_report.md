# RaftProxy 网络层 / 顺序屏障并发 Pipeline / `te::coro` 单变量基准对比报告（F4.1）

本报告对应 `refine/20261225_raftproxy_ext/raftproxy_ext_feature_record.md` 中的 F4.1 与 `raftproxy_ext_technical_design.md` §6。目标是在严格单变量对照下量化：

1. 网络层实现：`legacy_net`（`ProxyServer`，单 Loop） vs `te::net`（`TeNetProxyServer`，双 Loop 桥接）；
2. `PipelineDispatcher` 顺序屏障并发只读 Pipeline：`enable_concurrent_reads=false` vs `true`；
3. 协程库开关：固定 `te::net` 时 `RAFTPROXY_USE_TE_CORO=OFF` vs `ON`。

本轮严格遵守零生产改动约束：未修改 `raft_storage/RaftProxy/**` 下的源码/头文件/CMakeLists.txt，也未修改 `RaftKV`、`RaftPD`、`common/**` 任何文件，未执行 `git commit`。所有临时 Release 构建目录、基准源码与原始结果均位于 `/tmp/te_f41_*`（最终仅保留小体积基准与结果，清理大体积构建目录）。

---

## 1. 测试环境与编译参数

| 项目 | 实测值 |
| :--- | :--- |
| 主机/OS | `Linux zhanghanwen 6.8.0-155-generic #155-Ubuntu SMP PREEMPT_DYNAMIC x86_64` |
| CPU | `Intel(R) Xeon(R) Gold 6330 CPU @ 2.00GHz`，16 vCPU（4 socket × 4 core × 1 thread/core），单 NUMA 节点 `node0:0-15` |
| Cache | L1d/L1i 512 KiB × 16，L2 64 MiB × 16，L3 64 MiB × 4 |
| 内存 | 15 GiB（available 约 13 GiB），swap 4.0 GiB |
| 编译器 | `g++ (Ubuntu 13.3.0-6ubuntu2~24.04.2) 13.3.0` |
| 构建工具 | CMake 3.28.3，C++20，Release 编译标志 `-O3 -DNDEBUG -std=c++20 -Wall -Wextra -Wpedantic` |
| 网络路径 | 本机 loopback `127.0.0.1`，TCP RESP 客户端直接压测 |
| 负载模型 | 内存 Stub `SessionHandler`；0 μs 纯协议路径 / 固定 500 μs 模拟异步后端延迟路径 |

三套 Release 构建目录的 CMakeCache 关键项一致：

```text
CMAKE_BUILD_TYPE:STRING=Release
CMAKE_CXX_FLAGS:STRING=
CMAKE_CXX_FLAGS_RELEASE:STRING=-O3 -DNDEBUG
RAFTPROXY_ENABLE_ADMIN_HTTP:BOOL=OFF
RAFTPROXY_ENABLE_FULL_CLUSTER_TEST:BOOL=OFF
```

| 构建目录 | `RAFTPROXY_USE_TE_NET` | `RAFTPROXY_USE_TE_CORO` | 其他关键项 |
| :--- | :---: | :---: | :--- |
| `/tmp/te_f41_legacy` | OFF | OFF | `legacy_net` / `ProxyServer` 单 Loop 基线 |
| `/tmp/te_f41_tenet` | ON | OFF | `te::net` 双 Loop 串行基线 |
| `/tmp/te_f41_tenet_coro` | ON | ON | `TE_CORO_ENABLE_ASAN/TSAN/UBSAN=OFF`，`TE_CORO_HAS_COROUTINE=TRUE` |

宿主机负载（每个独立进程启动前读取 `/proc/loadavg` 并写入原始日志）：

| 分组 | 进程数 | 1 分钟 loadavg 范围 | 中位数 |
| :--- | ---: | :--- | ---: |
| 变量 1（`legacy` vs `tenet`） | 72 | 0.17 ~ 0.50 | 0.265 |
| 变量 3（`tenet` vs `tenet_coro`） | 72 | 0.09 ~ 0.68 | 0.280 |
| 变量 2（Pipeline 微基准） | 60 | 0.06 ~ 0.16 | 0.100 |
| 诊断 `diag_v1`（quickack） | 24 | 0.05 ~ 0.06 | 0.060 |
| 诊断 `diag_v3`（quickack） | 24 | 0.04 ~ 0.06 | 0.055 |
| 全部 | 252 | 0.04 ~ 0.68 | 0.195 |

说明：主机为共享环境，但整轮测试期间 loadavg 很低，无其他显著干扰进程；每组测试仍采用 3 个独立 ABBA 块（每个配置 6 个独立进程）以抑制漂移和顺序效应。

---

## 2. 源码核查：实际接线路径

### 2.1 `legacy_net`：`ProxyServer` 单 Loop 串行，不使用 `PipelineDispatcher`

- `ProxyServer::Impl::ConnectionState::Drain()` 位于 `raft_storage/RaftProxy/src/server/proxy_server.cc:506`，在循环内对每条命令直接顺序执行：

  ```cpp
  response = co_await handler_->Execute(command);
  ```

  （`raft_storage/RaftProxy/src/server/proxy_server.cc:541`）

- `ProxyServer` 的全部 socket I/O、协议解析、Session 回调与写回均运行在同一个 `raftkv::EventLoop` 线程上；没有第二个 Loop，也没有跨线程 hop。
- `raftkv::TcpConnection` 构造时显式开启 `TCP_NODELAY`：`raft_storage/RaftKV/src/net/tcp_connection.cc:25`。
- 全仓库生产代码中**没有引用 `PipelineDispatcher`**；`ProxyServer` 不会开启并发 Pipeline。

### 2.2 `te::net`：`TeNetProxyServer` 双 Loop 串行桥接，同样不使用 `PipelineDispatcher`

`TeNetProxyServer` 由前端 `te::net::EventLoop` 与后端 `raftkv::EventLoop` 组成，其串行执行路径如下：

1. **命令解析与跨线程投递（前端 → 后端）**
   - `TeNetProxyServer::Impl::HandleMessage`：`raft_storage/RaftProxy/src/server/te_net_proxy_server.cc:743`。
   - 在前端 `te::net::Buffer` 上通过 `TryParse(input->ToStringView())` 做零拷贝解析（`te_net_proxy_server.cc:779`）。
   - 对每条 RESP 命令单独一次 `backend_loop_->QueueInLoop(...)`：`te_net_proxy_server.cc:801`。即每条命令一次跨线程 hop，并伴随 lambda/回调对象的构造与投递。
2. **后端串行执行**
   - `RAFTPROXY_USE_TE_CORO=ON` 的 `BackendSession::Drain`：起始于 `te_net_proxy_server.cc:1100`，循环内串行 `co_await self->handler_->Execute(command)`：`te_net_proxy_server.cc:1152`；循环结束后直接 `RemoveInFlightTask`，非空时由 `StartDrain` 通过 `AsyncScope::Spawn` 继续（`te_net_proxy_server.cc:975-977`）。
   - `RAFTPROXY_USE_TE_CORO=OFF` 的 `BackendSession::Drain`：起始于 `te_net_proxy_server.cc:1236`，循环内串行 `co_await handler_->Execute(command)`：`te_net_proxy_server.cc:1274`；收尾 `co_await FinishDrainAwaiter`：`te_net_proxy_server.cc:1301`，其 `await_suspend` 每次都会 `QueueInLoop` 投递 `FinishDrain`（`te_net_proxy_server.cc:1197-1203`），比 ON 路径多一次后端 Loop 队列往返。
3. **响应写回（后端 → 前端）**
   - `BackendSession::SendResponse`：`te_net_proxy_server.cc:1057`。
   - 先 `Encode(response, &buffer)` 写入 `raftkv::Buffer`，随后 `std::string payload(buffer.Peek(), buffer.ReadableBytes())` 做一次响应体拷贝（`te_net_proxy_server.cc:1061`）。
   - 再通过 `alive->Post(...)` 投递回前端 Loop 发送（`te_net_proxy_server.cc:1069`），即每响应第二次跨线程 hop。
4. **默认 options 与 TCP 选项**
   - `TeNetProxyServerOptions::io_threads = 0`：`raft_storage/RaftProxy/include/raftproxy/server/te_net_proxy_server.h:33`。基准显式设置 `io_threads=0`，使前端所有连接由同一个 base/frontend Loop 服务，与 `legacy_net` 的单 Loop 形成公平对照，避免额外 io 线程池混淆变量。
   - `common/net/src/tcp_connection.cc:42` 的连接构造仅调用 `SetKeepAlive(true)`；`te::net::TcpConnection` 与 `TeNetProxyServer` 均未调用 `SetTcpNoDelay(true)`。这是本轮主表 `d16` 场景 40 ms 延迟的结构性根因（详见 §4.4 与 §5.3）。
- `TeNetProxyServer` 没有实例化或接线 `PipelineDispatcher`，因此**不存在**“`TeNetProxyServer` 固定使用 `enable_concurrent_reads` 默认值”的情况；两种后端目前都完全串行执行每条命令。

### 2.3 `PipelineDispatcher` 隔离微基准口径

`PipelineDispatcher` 当前只被 `pipeline_dispatcher.h/.cc` 及单元测试 `tests/unit/pipeline_dispatcher_test.cc` 使用，**没有接入生产 `ProxyServer` 或 `TeNetProxyServer`**。为量化顺序屏障并发本身的设计收益，变量 2 采用隔离微基准：

- 在单个 `raftkv::EventLoop` 线程中创建 `StubSession` 与 `PipelineDispatcher`，直接按轮提交 `depth` 条 RESP 命令，避免前端/网络栈与双 Loop hop 干扰。
- `PipelineDispatcherOptions` 默认值见 `raft_storage/RaftProxy/src/server/pipeline_dispatcher.h:30-34`：
  - `max_pipeline_depth = 64`
  - `max_pending_response_bytes = 16 MiB`
  - `enable_concurrent_reads = true`
- 只读白名单位于 `raft_storage/RaftProxy/src/server/pipeline_dispatcher.cc:143-155`（`GET`/`MGET`/`PING`/`INFO`），其余命令（如 `SET`）作为顺序屏障。
- `IsConcurrentModeActive()` 位于 `pipeline_dispatcher.cc:299-305`：`RAFTPROXY_USE_TE_CORO=ON` 时返回 options 中的 `enable_concurrent_reads`，`OFF` 时恒为 `false`。因此变量 2 仅在 `tenet_coro` 构建（`USE_TE_CORO=ON`）上运行，并由结果中的 `concurrent_active` 字段验证实际生效状态。
- 线程与调度关键点：`DispatchPending`（`pipeline_dispatcher.cc:345`）、`RunSlot`（`:492`）、`RunSerialSlot`（`:521`）、`FinishSlot`（`:538`）。每个命令完成后按槽位顺序输出响应，屏障命令之前的所有前置槽位排空后才会执行屏障命令，从而保证语义与响应顺序。
- 口径区分：变量 2 的数字是“`PipelineDispatcher` 隔离微基准”，衡量纯内存命令分发与顺序屏障在固定延迟下的上限收益；变量 1/3 是“端到端 `ProxyServer`/`TeNetProxyServer` TCP RESP 压测”，当前两者都未接线 `PipelineDispatcher`，不能将变量 2 的加速比直接套用到端到端 Server。

### 2.4 基准程序与延迟模型公平性

基准源码位于 `/tmp/te_f41_bench/`：

- `bench_common.h`：`DelayService`、`DelayAwaiter`、`StubSession`、延迟统计、TCP 客户端与线程/RSS 读取工具。
- `bench_server.cc`：端到端服务器基准（按构建宏选择 `LegacyRunner` 或 `TeNetRunner`），客户端按 `conns` 启动线程，每个连接按 `depth` 批量发送 22 字节 `*2\r\n$3\r\nGET\r\n$3\r\nkey\r\n`，Stub 返回 5 字节 `+OK\r\n`。
- `bench_pipeline.cc`：仅 `USE_TE_CORO=ON` 构建的 `PipelineDispatcher` 隔离微基准，Stub 回显 key 并逐条校验响应顺序与内容。

公平口径细节：

1. **同一延迟模型**：`raftkv::EventLoop::RunAfter` 只有毫秒粒度，无法表达 500 μs 后端延迟。三个变量组统一使用 `DelayService`：后台线程用 `condition_variable` + 最小堆按微秒精度到期，再通过 `ScheduleOnLoop(loop, handle)` 将协程恢复到所属 Loop 线程，语义等价 `AsyncSleep`。该服务在 500 μs 延迟上叠加约 60~100 μs 调度与唤醒开销（可由变量 2 并发只读 P50≈581 μs 看出），因此绝对延迟不等于裸 500 μs；所有对照使用完全相同的服务，结论仅做相对比较。`StubSession` 除固定延迟外不返回额外数据（端到端返回 `+OK`），排除了存储引擎与序列化差异。
2. **客户端行为**：所有组客户端均设置 `TCP_NODELAY`，连接与计时方式一致。主实验保留 Linux 默认 delayed ACK 行为，因为 `te::net` 服务端未设置 `TCP_NODELAY` 属于被测量的生产实现特性；补充诊断仅在客户端每次 `recv` 后设置 `TCP_QUICKACK`，不修改任何生产源码，用来分离 Nagle/delayed-ACK 伪影。
3. **采样口径**：端到端每个独立进程先完成指定命令数的 warmup，再参与计时；`depth=16` 时客户端在每轮发送 16 条命令前记录起点 `t0`，每条命令的延迟均相对同一 `t0` 计算，因此串行执行时 16 条命令的延迟呈约 0.5 ms..8 ms 分布（中位数约 4.5 ms），并发执行时全部集中在约 0.58 ms；这解释了串行/并发 P50 的对比方式。变量 2 的 Pipeline 微基准同样按轮提交 `depth` 条并以提交时刻为起点逐条记录。所有延迟均为客户端观测值（含客户端收发栈）。
4. **ABBA 与进程隔离**：每个场景按 `A B B A` 重复 3 个块执行（共 6 个独立进程/配置），每个进程重新启动服务、连接与 warmup；表内数值为 6 个进程的中位数，方括号为 `[min..max]`。全部 252 个进程均 `rc=0`、`verify=1`，样本数符合预期。

---

## 3. 可复现构建与运行命令

### 3.1 构建三套 Release 静态库

```bash
cd /home/hanwen/C++/TradeEngine

cmake -S raft_storage/RaftProxy -B /tmp/te_f41_legacy \
  -DCMAKE_BUILD_TYPE=Release \
  -DRAFTPROXY_USE_TE_NET=OFF -DRAFTPROXY_USE_TE_CORO=OFF \
  -DRAFTPROXY_ENABLE_ADMIN_HTTP=OFF \
  -DRAFTPROXY_ENABLE_FULL_CLUSTER_TEST=OFF
cmake --build /tmp/te_f41_legacy -j"$(nproc)"

cmake -S raft_storage/RaftProxy -B /tmp/te_f41_tenet \
  -DCMAKE_BUILD_TYPE=Release \
  -DRAFTPROXY_USE_TE_NET=ON -DRAFTPROXY_USE_TE_CORO=OFF \
  -DRAFTPROXY_ENABLE_ADMIN_HTTP=OFF \
  -DRAFTPROXY_ENABLE_FULL_CLUSTER_TEST=OFF
cmake --build /tmp/te_f41_tenet -j"$(nproc)"

cmake -S raft_storage/RaftProxy -B /tmp/te_f41_tenet_coro \
  -DCMAKE_BUILD_TYPE=Release \
  -DRAFTPROXY_USE_TE_NET=ON -DRAFTPROXY_USE_TE_CORO=ON \
  -DRAFTPROXY_ENABLE_ADMIN_HTTP=OFF \
  -DRAFTPROXY_ENABLE_FULL_CLUSTER_TEST=OFF
cmake --build /tmp/te_f41_tenet_coro -j"$(nproc)"
```

### 3.2 编译基准程序

基准编译脚本使用与对应构建目录 `CMakeFiles/proxy_server_test.dir/flags.make` 相同的编译定义/包含路径，并从 `link.txt` 复用 Release 静态库链接顺序（剥除 gtest 相关库）：

```bash
bash /tmp/te_f41_bench/build_bench.sh
```

产出 4 个 Release（`-O3 -DNDEBUG -std=c++20 -Wall -Wextra -Wpedantic`）二进制：

```text
/tmp/te_f41_bench/bench_server_legacy
/tmp/te_f41_bench/bench_server_tenet
/tmp/te_f41_bench/bench_server_tenet_coro
/tmp/te_f41_bench/bench_pipeline_tenet_coro
```

### 3.3 运行全部对照实验与汇总

```bash
python3 -u /tmp/te_f41_bench/run_all.py
python3 /tmp/te_f41_bench/analyze.py
python3 /tmp/te_f41_bench/make_tables.py
```

`run_all.py` 会：

- 对变量 1（`legacy` vs `tenet`）、变量 3（`tenet` vs `tenet_coro`）运行 6 个端到端场景，每个场景执行 `A B B A` × 3 块独立进程；每次启动前把 `/proc/loadavg` 与完整 argv 写入 `/tmp/te_f41_bench/results_raw.log`；
- 对变量 2（`bench_pipeline_tenet_coro --concurrent 0/1`）运行 5 个 Pipeline 模式；
- 附加 `--quickack 1` 的 `d16` 诊断对照（客户端仅修改 ACK 行为，不改服务端）。

端到端基准可直接复跑单进程，例如：

```bash
/tmp/te_f41_bench/bench_server_tenet \
  --cfg tenet --scenario c16 --delay-us 500 --conns 16 --depth 1 \
  --total 16000 --warmup 1600

/tmp/te_f41_bench/bench_pipeline_tenet_coro \
  --cfg tenet_coro --pattern readonly --depth 64 --delay-us 500 \
  --commands 4096 --warmup-rounds 8 --concurrent 1
```

原始输出保留在 `/tmp/te_f41_bench/results_raw.log`（252 次 `RUN` + 252 次 `RESULT` 全字段）；`summary.json` 为按 `(变量,场景,配置)` 聚合后的中位数/min/max。

---

## 4. 完整实测数据

> 读表说明：每行配置均来自 3 个独立 ABBA 块共 **6 个独立进程**；单元格为中位数 `[min..max]`。端到端场景的 `samples` 为每进程计入统计的命令数（不含 warmup），`depth=1` 时等于单进程发送命令总数，`depth=16` 时每条命令均计入延迟样本。QPS 变化与延迟变化均以 `legacy_net` 或串行/`Coro=OFF` 基线为参照。所有场景 `verify=1`。

### 4.1 变量 1：网络层对照（固定 `USE_TE_CORO=OFF`，`legacy_net` vs `te::net`）

| 场景 | 后端 | QPS 中位数 `[min..max]` | P50 (µs) | P99 (µs) | P99.9 (µs) | QPS 变化 | P50 变化 | P99 变化 | P99.9 变化 | 中位 VmRSS (KiB) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `d1_0us`<br>c1/d1, total=20,000, warmup=2,000 | legacy_net | 28,725.6 [28,402.6..29,696.1] | 32.90 | 49.07 | 59.10 | 基线 | - | - | - | 4,658 |
| `d1_0us`<br>c1/d1, total=20,000, warmup=2,000 | te::net | 16,842.1 [16,668.2..17,025.7] | 56.62 | 81.68 | 99.99 | **-41.4%** | **+72.1%** | **+66.5%** | **+69.2%** | 4,810 |
| `c16_0us`<br>c16/d1, total=64,000, warmup=6,400 | legacy_net | 92,507.2 [88,302.9..97,856.0] | 165.12 | 241.31 | 280.00 | 基线 | - | - | - | 5,478 |
| `c16_0us`<br>c16/d1, total=64,000, warmup=6,400 | te::net | 81,620.5 [78,069.1..85,766.3] | 190.36 | 332.24 | 374.94 | **-11.8%** | **+15.3%** | **+37.7%** | **+33.9%** | 5,678 |
| `d16_0us`<br>c1/d16, total=1,600, warmup=160 | legacy_net | 137,038.9 [86,078.1..148,233.8] | 69.46 | 160.57 | 178.17 | 基线 | - | - | - | 4,360 |
| `d16_0us`<br>c1/d16, total=1,600, warmup=160 | te::net | 390.2 [390.2..390.2] | 40,989.95 | 41,050.74 | 41,080.02 | **-99.7%** | **约 590.1×** | **约 255.6×** | **约 230.6×** | 4,528 |
| `d1_500us`<br>c1/d1, total=1,600, warmup=160 | legacy_net | 1,631.5 [1,613.5..1,642.1] | 610.47 | 661.03 | 681.68 | 基线 | - | - | - | 4,348 |
| `d1_500us`<br>c1/d1, total=1,600, warmup=160 | te::net | 1,554.4 [1,540.4..1,570.2] | 637.83 | 692.86 | 720.60 | **-4.7%** | **+4.5%** | **+4.8%** | **+5.7%** | 4,504 |
| `c16_500us`<br>c16/d1, total=16,000, warmup=1,600 | legacy_net | 21,253.5 [21,051.5..21,632.4] | 738.02 | 866.00 | 945.12 | 基线 | - | - | - | 4,730 |
| `c16_500us`<br>c16/d1, total=16,000, warmup=1,600 | te::net | 24,346.0 [24,329.2..24,482.9] | 651.81 | 741.18 | 790.15 | **+14.6%** | **-11.7%** | **-14.4%** | **-16.4%** | 4,920 |
| `d16_500us`<br>c1/d16, total=1,600, warmup=160 | legacy_net | 1,705.4 [1,696.9..1,714.6] | 4,843.22 | 9,437.09 | 9,521.56 | 基线 | - | - | - | 4,364 |
| `d16_500us`<br>c1/d16, total=1,600, warmup=160 | te::net | 390.2 [390.1..390.2] | 40,991.06 | 41,051.79 | 41,073.16 | **-77.1%** | **+746.4%** | **+335.0%** | **+331.4%** | 4,514 |

场景明细：

| 场景 | 连接数 × depth | 每进程计时命令数 `total` | 每连接 warmup 命令数 | 服务端后端延迟 |
| :--- | :---: | ---: | ---: | ---: |
| `d1_0us` | 1 × 1 | 20,000 | 2,000 | 0 μs |
| `c16_0us` | 16 × 1 | 64,000（每连接 4,000） | 400（每连接） | 0 μs |
| `d16_0us` | 1 × 16 | 1,600 | 160 | 0 μs |
| `d1_500us` | 1 × 1 | 1,600 | 160 | 500 μs |
| `c16_500us` | 16 × 1 | 16,000（每连接 1,000） | 100（每连接） | 500 μs |
| `d16_500us` | 1 × 16 | 1,600 | 160 | 500 μs |

要点：

- 单连接 `d1_0us`：`te::net` QPS **-41.4%**，P50 由 32.90 μs 增至 56.62 μs（**+72.1%**），P99/P99.9 分别 **+66.5% / +69.2%**；多连接 `c16_0us`：QPS **-11.8%**，P50 **+15.3%**，P99/P99.9 **+37.7% / +33.9%**。
- 单连接 `d1_500us`：QPS **-4.7%**，P50 **+4.5%**（500 μs 延迟摊薄了固定开销）；多连接 `c16_500us`：`te::net` QPS **+14.6%**，P50/P99/P99.9 分别 **-11.7% / -14.4% / -16.4%**，是唯一端到端吞吐正收益场景。
- `d16_0us`、`d16_500us` 的 `te::net` 结果被约 41 ms 的固定尾延迟主导（QPS 390.2，P50≈40,990 μs），与 `USE_TE_CORO` 无关，结构性根因是 `te::net::TcpConnection` 未开启 `TCP_NODELAY` 引起的 Nagle/delayed-ACK 交互；使用客户端 quickack 诊断后恢复为亚毫秒/微秒级（见 §4.4）。

### 4.2 变量 2：`PipelineDispatcher` 顺序屏障并发对照（固定 `USE_TE_CORO=ON`，隔离微基准）

所有场景后端延迟固定 500 μs，`StubSession` 回显 key 并逐条校验响应值；`serial` 对应 `--concurrent 0`（`concurrent_active=0`），`concurrent` 对应 `--concurrent 1`（`concurrent_active=1`）。

| 场景 | 后端 | QPS 中位数 `[min..max]` | P50 (µs) | P99 (µs) | P99.9 (µs) | QPS 变化 | P50 变化 | P99 变化 | P99.9 变化 | 中位 VmRSS (KiB) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `readonly_d16`<br>每轮 GET×16, 共 4,000 条, warmup=8 轮 | serial (flag=0) | 1,743.4 [1,742.9..1,747.8] | 4,718.73 | 9,214.12 | 9,290.25 | 基线 | - | - | - | 5,306 |
| `readonly_d16`<br>每轮 GET×16, 共 4,000 条, warmup=8 轮 | concurrent (flag=1) | 26,896.3 [26,773.0..27,114.3] | 580.83 | 621.28 | 636.90 | **+1442.8%** | **-87.7%** | **-93.3%** | **-93.1%** | 5,336 |
| `readonly_d64`<br>每轮 GET×64, 共 4,096 条, warmup=8 轮 | serial (flag=0) | 1,739.5 [1,730.9..1,748.0] | 18,564.08 | 36,747.22 | 36,958.78 | 基线 | - | - | - | 5,456 |
| `readonly_d64`<br>每轮 GET×64, 共 4,096 条, warmup=8 轮 | concurrent (flag=1) | 96,823.7 [95,820.2..97,237.8] | 618.62 | 640.17 | 648.90 | **+5466.0%** | **-96.7%** | **-98.3%** | **-98.2%** | 5,528 |
| `mixed_once_d16`<br>每 16 条: 7 GET+1 SET+8 GET, depth=16, 1,600 条, warmup=8 轮 | serial (flag=0) | 1,743.1 [1,733.9..1,749.8] | 4,703.65 | 9,212.67 | 9,316.23 | 基线 | - | - | - | 4,680 |
| `mixed_once_d16`<br>每 16 条: 7 GET+1 SET+8 GET, depth=16, 1,600 条, warmup=8 轮 | concurrent (flag=1) | 9,194.2 [9,142.7..9,225.8] | 1,206.86 | 1,767.96 | 1,804.51 | **+427.5%** | **-74.3%** | **-80.8%** | **-80.6%** | 4,704 |
| `mixed_once_d64`<br>每 16 条: 7 GET+1 SET+8 GET, depth=64, 2,048 条, warmup=4 轮 | serial (flag=0) | 1,746.7 [1,736.0..1,749.2] | 18,470.00 | 36,569.06 | 36,788.63 | 基线 | - | - | - | 4,858 |
| `mixed_once_d64`<br>每 16 条: 7 GET+1 SET+8 GET, depth=64, 2,048 条, warmup=4 轮 | concurrent (flag=1) | 12,254.0 [12,190.9..12,290.1] | 2,895.14 | 5,243.09 | 5,281.32 | **+601.6%** | **-84.3%** | **-85.7%** | **-85.6%** | 4,886 |
| `mixed_alt_d16`<br>GET/SET 交替, depth=16, 1,600 条, warmup=8 轮 | serial (flag=0) | 1,738.4 [1,730.2..1,744.7] | 4,704.44 | 9,248.92 | 9,333.16 | 基线 | - | - | - | 4,768 |
| `mixed_alt_d16`<br>GET/SET 交替, depth=16, 1,600 条, warmup=8 轮 | concurrent (flag=1) | 1,744.2 [1,734.7..1,749.4] | 4,697.77 | 9,213.53 | 9,277.57 | **+0.3%** | **-0.1%** | **-0.4%** | **-0.6%** | 4,752 |

场景明细与命令模式：

| 场景 | 命令模式（每轮 depth 条） | depth | 每进程计时命令数 | warmup 轮数 | 后端延迟 |
| :--- | :--- | ---: | ---: | ---: | ---: |
| `readonly_d16` | 全部 `GET`（只读白名单） | 16 | 4,000 | 8 | 500 μs |
| `readonly_d64` | 全部 `GET`（只读白名单） | 64 | 4,096 | 8 | 500 μs |
| `mixed_once_d16` | 每 16 条：7 `GET` + 1 `SET` + 8 `GET` | 16 | 1,600 | 8 | 500 μs |
| `mixed_once_d64` | 每 16 条：7 `GET` + 1 `SET` + 8 `GET` | 64 | 2,048 | 4 | 500 μs |
| `mixed_alt_d16` | `GET`/`SET` 严格交替（偶数 GET，奇数 SET） | 16 | 1,600 | 8 | 500 μs |

要点：

- 纯只读：`depth=16` QPS **+1442.8%（约 15.4×）**，P50 从 4,718.73 μs 降至 580.83 μs（**-87.7%**）；`depth=64` QPS **+5466.0%（约 55.7×）**，P50 从 18,564.08 μs 降至 618.62 μs（**-96.7%**）。并发下每条命令观测延迟接近 500 μs 延迟 + 约 80~120 μs 调度/边界开销。
- 混合读写下，`SET` 作为顺序屏障把流水切段：
  - `mixed_once_d16` QPS **+427.5%（约 5.27×）**，P50 1,206.86 μs（**-74.3%**）。一轮 16 条被 1 个 `SET` 切成 3 个并发阶段（7 GET 并发约 0.58 ms + SET 单独屏障约 0.58 ms + 8 GET 并发约 0.58 ms ≈ 1.74 ms/16 条，对应约 9.2k QPS）。
  - `mixed_once_d64` QPS **+601.6%（约 7.02×）**，P50 2,895.14 μs（**-84.3%**）。一轮 64 条中 4 个 `SET` 切成 9 个并发阶段（约 5.2 ms/64 条）。
- `mixed_alt_d16` 每个 `GET` 后紧跟 `SET` 屏障，并发完全回落串行：QPS **+0.3%**，P50 **-0.1%**，P99/P99.9 变化均在 0.6% 内，既证明顺序屏障必要且正确，也说明全交替读写无法获得并发收益。

### 4.3 变量 3：`RAFTPROXY_USE_TE_CORO` 对照（固定 `te::net`，`Coro=OFF` vs `Coro=ON`）

| 场景 | 后端 | QPS 中位数 `[min..max]` | P50 (µs) | P99 (µs) | P99.9 (µs) | QPS 变化 | P50 变化 | P99 变化 | P99.9 变化 | 中位 VmRSS (KiB) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `d1_0us`<br>c1/d1, total=20,000, warmup=2,000 | te::net (Coro=OFF) | 16,818.8 [16,701.6..17,108.3] | 56.34 | 79.79 | 94.22 | 基线 | - | - | - | 4,814 |
| `d1_0us`<br>c1/d1, total=20,000, warmup=2,000 | te::net (Coro=ON) | 16,943.0 [16,829.3..17,033.5] | 56.77 | 77.41 | 95.52 | **+0.7%** | **+0.8%** | **-3.0%** | **+1.4%** | 4,818 |
| `c16_0us`<br>c16/d1, total=64,000, warmup=6,400 | te::net (Coro=OFF) | 82,529.6 [78,303.8..84,447.8] | 193.83 | 343.30 | 416.42 | 基线 | - | - | - | 5,692 |
| `c16_0us`<br>c16/d1, total=64,000, warmup=6,400 | te::net (Coro=ON) | 84,521.2 [81,214.6..85,674.7] | 154.65 | 333.48 | 377.32 | **+2.4%** | **-20.2%** | **-2.9%** | **-9.4%** | 5,680 |
| `d16_0us`<br>c1/d16, total=1,600, warmup=160 | te::net (Coro=OFF) | 390.2 [390.1..390.2] | 40,991.54 | 41,047.85 | 41,069.95 | 基线 | - | - | - | 4,522 |
| `d16_0us`<br>c1/d16, total=1,600, warmup=160 | te::net (Coro=ON) | 390.2 [390.1..390.2] | 40,991.59 | 41,046.19 | 41,063.65 | **-0.0%** | **+0.0%** | **-0.0%** | **-0.0%** | 4,542 |
| `d1_500us`<br>c1/d1, total=1,600, warmup=160 | te::net (Coro=OFF) | 1,559.5 [1,548.0..1,566.3] | 637.57 | 685.61 | 721.57 | 基线 | - | - | - | 4,492 |
| `d1_500us`<br>c1/d1, total=1,600, warmup=160 | te::net (Coro=ON) | 1,557.3 [1,541.4..1,561.3] | 640.33 | 680.96 | 715.20 | **-0.1%** | **+0.4%** | **-0.7%** | **-0.9%** | 4,498 |
| `c16_500us`<br>c16/d1, total=16,000, warmup=1,600 | te::net (Coro=OFF) | 24,250.9 [23,971.5..24,572.8] | 657.11 | 722.05 | 746.06 | 基线 | - | - | - | 4,930 |
| `c16_500us`<br>c16/d1, total=16,000, warmup=1,600 | te::net (Coro=ON) | 24,148.8 [23,714.5..24,476.3] | 659.07 | 721.89 | 762.38 | **-0.4%** | **+0.3%** | **-0.0%** | **+2.2%** | 4,920 |
| `d16_500us`<br>c1/d16, total=1,600, warmup=160 | te::net (Coro=OFF) | 390.2 [390.2..390.2] | 40,990.49 | 41,046.18 | 41,066.24 | 基线 | - | - | - | 4,520 |
| `d16_500us`<br>c1/d16, total=1,600, warmup=160 | te::net (Coro=ON) | 390.2 [390.1..390.2] | 40,990.73 | 41,038.21 | 41,064.96 | **-0.0%** | **+0.0%** | **-0.0%** | **-0.0%** | 4,538 |

说明：

- `d1_0us`：QPS **+0.7%**，P50 **+0.8%**，P99 **-3.0%**，P99.9 **+1.4%**；`d1_500us`：QPS **-0.1%**，P50 **+0.4%**；`c16_500us`：QPS **-0.4%**，P50 **+0.3%**。这些均在测量波动范围内，说明在轻量 Stub 端到端路径上协程库切换没有带来可感知的吞吐/延迟差异。
- `c16_0us`：`Coro=ON` 的 QPS **+2.4%**，P50 从 193.83 μs 降至 154.65 μs（**-20.2%**），P99/P99.9 **-2.9% / -9.4%**；6 个独立进程中 ON 的 P50 全部低于 OFF。该现象与两条 `Drain` 收尾调度路径不同一致（`Coro=OFF` 的 `FinishDrainAwaiter` 每次收尾额外 `QueueInLoop` 投递 `FinishDrain`，`te_net_proxy_server.cc:1197-1203,1301`；`Coro=ON` 通过 `AsyncScope` 收尾，`te_net_proxy_server.cc:975-977`），但本轮未做函数级 profiler，归因保守。
- `d16_0us` / `d16_500us`：两种协程配置均被 Nagle 40 ms 毛刺完全主导（QPS 均 390.2，P50 均约 40,991 μs），无法区分协程差异；需结合 §4.4 quickack 诊断。

### 4.4 补充诊断：客户端 `TCP_QUICKACK` 消除 Nagle/delayed-ACK 毛刺

为验证 `te::net` 的 40 ms 尾延迟来源，在完全不改生产源码的前提下，仅客户端在每次 `recv` 后设置 `TCP_QUICKACK`（`--quickack 1`），重跑 `d16_0us` 与 `d16_500us`：

| 场景 | 后端 | QPS 中位数 `[min..max]` | P50 (µs) | P99 (µs) | P99.9 (µs) | QPS 变化 | P50 变化 | P99 变化 | P99.9 变化 | 中位 VmRSS (KiB) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `d16_0us + client quickack`<br>c1/d16, total=1,600, warmup=160 | legacy_net | 146,585.8 [103,450.3..148,592.4] | 68.73 | 119.36 | 158.65 | 基线 | - | - | - | 4,364 |
| `d16_0us + client quickack`<br>c1/d16, total=1,600, warmup=160 | te::net | 164,143.2 [136,369.4..171,768.8] | 79.04 | 118.19 | 143.25 | **+12.0%** | **+15.0%** | **-1.0%** | **-9.7%** | 4,520 |
| `d16_500us + client quickack`<br>c1/d16, total=1,600, warmup=160 | legacy_net | 1,704.1 [1,692.8..1,712.1] | 4,862.47 | 9,431.00 | 9,549.65 | 基线 | - | - | - | 4,354 |
| `d16_500us + client quickack`<br>c1/d16, total=1,600, warmup=160 | te::net | 1,717.7 [1,714.0..1,723.2] | 4,826.01 | 9,353.59 | 9,441.25 | **+0.8%** | **-0.7%** | **-0.8%** | **-1.1%** | 4,540 |
| `d16_0us + client quickack`<br>c1/d16, total=1,600, warmup=160 | te::net (Coro=OFF) | 170,750.5 [127,594.8..173,337.4] | 76.03 | 111.95 | 125.27 | 基线 | - | - | - | 4,534 |
| `d16_0us + client quickack`<br>c1/d16, total=1,600, warmup=160 | te::net (Coro=ON) | 160,136.9 [157,662.1..166,140.1] | 79.10 | 124.79 | 146.06 | **-6.2%** | **+4.0%** | **+11.5%** | **+16.6%** | 4,538 |
| `d16_500us + client quickack`<br>c1/d16, total=1,600, warmup=160 | te::net (Coro=OFF) | 1,721.6 [1,708.6..1,724.6] | 4,761.28 | 9,322.82 | 9,407.64 | 基线 | - | - | - | 4,536 |
| `d16_500us + client quickack`<br>c1/d16, total=1,600, warmup=160 | te::net (Coro=ON) | 1,717.7 [1,710.8..1,722.1] | 4,788.89 | 9,360.93 | 9,430.55 | **-0.2%** | **+0.6%** | **+0.4%** | **+0.2%** | 4,544 |

诊断结论：

- `d16_500us`：`te::net` 的 40 ms P50 完全消失，P50 降至 4,826.01 μs，与 `legacy_net` 的 4,862.47 μs 基本一致（**-0.7%**），QPS **+0.8%**；`Coro=OFF` 与 `Coro=ON` 差异也可忽略（QPS **-0.2%**，P50 **+0.6%**）。这直接证明主表中 `te::net -- d16` 的约 41 ms 延迟、390 QPS 与双 Loop、Parser、`te::coro` 均无关，而是 `te::net` 服务端未开启 `TCP_NODELAY` 与客户端 delayed ACK 的交互。
- `d16_0us`：`te::net` 延迟回到 79.04 μs（`legacy` 68.73 μs），QPS 164,143.2 vs 146,585.8（**+12.0%**）；注意该场景 1,600 条命令总时长仅约 10 ms，短运行下 QPS 波动很大（legacy 范围 103,450~148,592，te::net 136,369~171,768），故应更看重延迟中位数与量级，而非小幅 QPS 差。`Coro=ON` 在 quickack 下 P50 79.10 μs（**+4.0%**），P99 **+11.5%**，P99.9 **+16.6%**，QPS **-6.2%**（OFF 中位 170,750.5，其中一次低值 127,594.8，其余约 166k~173k；ON 中位 160,136.9），显示纯协议高频路径上 ON 可能略慢数微秒，但幅度远小于网络栈调度噪声。

---

## 5. 公平口径归因分析

### 5.1 双 Loop 跨线程 hop 与适配层拷贝

`te::net` 相比 `legacy_net` 的结构性代价非常明确：

- 前端每解析出一条命令就 `backend_loop_->QueueInLoop` 投递一次 lambda（`te_net_proxy_server.cc:801`），每条响应再经 `Encode→raftkv::Buffer→std::string` 拷贝（`te_net_proxy_server.cc:1061`）后 `Post` 回前端 Loop（`te_net_proxy_server.cc:1069`）。每条命令产生两次跨线程投递、一次响应体拷贝及若干回调对象分配。
- `legacy_net` 在同一 Loop 内直接串行调用 `handler_->Execute`（`proxy_server.cc:541`），无跨线程投递和响应拷贝。
- 数据吻合：`d1_0us` 端到端 `te::net` P50 比 `legacy` 多 23.72 μs（32.90→56.62），QPS -41.4%；`d1_500us` P50 多 27.36 μs（610.47→637.83），QPS -4.7%。按单连接每往返固定多约 24~27 μs 解释，正好对应两次跨线程投递 + 一次响应体拷贝，且与延迟里是否插入 500 μs 无关，符合加性固定开销特征。
- 多连接无延迟 `c16_0us` 同样显示双 Loop 适配成本：QPS -11.8%，P99 +37.7%。这是因为 16 个连接由同一个前端 Loop 服务，`te::net` 在解析与桥接上额外开销被竞争放大；同时 `legacy` 也没有 `te::net` 每命令的 `QueueInLoop` 和响应拷贝。
- 但在 `c16_500us`（高并发 + 异步后端）下，`te::net` QPS +14.6%，P50/P99/P99.9 分别 -11.7%/-14.4%/-16.4%：500 μs 延迟实际由独立第 3 线程 `DelayService` 定时唤醒，`backend_loop_` 并不负责“等待”延迟，只负责协程恢复、调度与响应编码；前端 Loop 负责 16 个 socket 的解析/写回，两者可并行推进，而 `legacy` 的解析/桥接/完成回调/编码均与事件循环在同一线程串行。进一步对比 `d1_500us → c16_500us`：`legacy_net` 的每命令 P50 跳升 **+127.55 μs**（610.47→738.02），`te::net` 仅增 **+13.98 μs**（637.83→651.81），说明差距不能简单归结为“双 Loop 并行”，更可能来自 16 连接下 `legacy` 单 Loop 在事件回调、定时恢复与 socket I/O 上的串行竞争，而 `te::net` 将前端 I/O 与后端恢复/编码分离后对该竞争不敏感；但这仍不能抵消低延迟/单连接下的 hop 成本。

### 5.2 `te::net` Buffer / Parser 与缓冲拷贝

- 解析侧：`HandleMessage` 直接对 `te::net::Buffer` 的 `ToStringView()` 调用 `TryParse`（`te_net_proxy_server.cc:779`），属于零拷贝 `string_view` 解析，没有额外的入站整包字符串拷贝。
- 写回侧：`SendResponse` 先编码到 `raftkv::Buffer`，再构造 `std::string payload(...)`（`te_net_proxy_server.cc:1061`），存在一次响应拷贝与 Buffer 类型转换；而 `legacy` 直接使用 `raftkv` 自身连接缓冲。
- 归因边界：黑盒端到端数据无法将“Parser 成本”与“跨线程 hop + 响应拷贝”精确拆分，本轮也未单独构建仅替换 Parser 的对照。可以确定的是：`d1_0us` 的约 24 μs 加性开销同时包含两次 `QueueInLoop/Post`、回调分配与响应拷贝，单靠 Parser 预计只在数微秒量级；`quickack` 诊断中 `d16_0us` P50 79.04 μs vs legacy 68.73 μs（且短运行噪声大）以及 `d16_500us` 基本持平，也说明 Parser/Buffer 不是主要瓶颈。若要定量拆分，后续需要对 `HandleMessage`/`SendResponse` 做函数级采样或增加“无跨线程的单 Loop + te::net Parser” 对照。

### 5.3 缺失 `TCP_NODELAY`：`d16` 主表异常的根因

- `raftkv::TcpConnection` 开启 `TCP_NODELAY`（`raft_storage/RaftKV/src/net/tcp_connection.cc:25`），而 `te::net::TcpConnection` 只设置 `SetKeepAlive(true)`（`common/net/src/tcp_connection.cc:42`），`TeNetProxyServer` 接收连接后也未补设。
- 在 `d16` 场景中客户端一次批量发送 16 条命令，服务端连续写出 16 个 5 字节 `+OK\r\n` 响应。缺少 `TCP_NODELAY` 时 Nagle 会合并小包并等待前一个未确认小包的 ACK，与客户端 delayed ACK 交互导致约 40 ms 的等待窗口，形成主表 `te::net -- d16` 约 41 ms P50 与 390.2 QPS 的平坦毛刺；`d16_500us` 因每轮批量发送与串行延迟恰好使小响应分段触发同一问题。
- 客户端 `TCP_QUICKACK` 诊断（§4.4）在不动服务端的前提下完全消除该毛刺：`d16_500us` 的 `te::net` 与 `legacy` 持平（QPS +0.8%，P50 -0.7%），`d16_0us` 延迟回到 79 μs 量级。由此可排除双 Loop、Buffer/Parser 与 `te::coro` 对 40 ms 毛刺的贡献。
- 该问题属于 `te::net` 接入层的真实生产缺陷；本轮按严格零源码改动约束未修复，后续应在 `TeNetProxyServer` 接受连接后评估调用 `SetTcpNoDelay(true)`（需同时计入 F2.3 观测到的并发 loopback syscall 吞吐权衡，见 §6.1）。

### 5.4 顺序屏障并发 Pipeline 的收益与回落机制

- 纯只读白名单命令可同时发射，理论加速比受 `depth` 与后端延迟上限约束：`d16` 实测 15.4×、`d64` 实测 55.7×，接近 depth 上限；剩余差距来自每轮 `PipelineDispatcher` 调度、槽位完成回调、响应写回以及固定每命令开销（并发 P50≈581~619 μs，比裸 500 μs 多约 81~119 μs）。P50 在 d16 与 d64 间基本不随 depth 增长，说明并发路径的延迟主要由单条命令链而非排队主导。
- 屏障命令（`SET`）必须等待之前所有槽位完成，且屏障本身串行执行；`mixed_once` 的 1 个 SET 将 depth=16 拆成 3 段并发、4 个 SET 将 depth=64 拆成 9 段并发，实测吞吐/延迟模型与分段计算吻合（d16 约 5.27×、d64 约 7.02×）。`mixed_alt` 每个 GET 后紧跟 SET，所有并发机会被屏障完全截断，实测回落串行（+0.3% QPS，P50 -0.1%），验证屏障语义严格且无乱序。
- 该收益是隔离微基准的理论上限：当前生产 `ProxyServer` 与 `TeNetProxyServer` 都未实例化 `PipelineDispatcher`，且 `TeNetProxyServer` 响应还要跨线程回前端并按序写出；因此端到端收益会小于上表，需要先接线后再测。

### 5.5 `te::coro` 的影响与与 F2.3 交叉印证

- 本轮端到端 Stub 路径（`bench_server`）不经过 RPC 适配层 `te_rpc_awaiter.h`，仅切换 `Task<T>` 实现和 `drain` 完成回调/作用域调度方式。整体结果：
  - 多数场景（`d1_0us`、`d1_500us`、`c16_500us`）QPS/P50 差异在 ±1% 内，属于噪声；
  - `c16_0us` 并发短连接场景 `Coro=ON` P50 -20.2%、QPS +2.4%（6/6 个进程 P50 一致更低），与 OFF 路径 `FinishDrainAwaiter` 额外 `QueueInLoop` 收尾、ON 路径 `AsyncScope` 直接收尾的调度差异方向一致，但未做函数级 profile，作为待验证线索而非定论；
  - quickack 下 `d16_0us` 高频纯协议场景 `Coro=ON` P50 +4.0%、P99 +11.5%、P99.9 +16.6%、QPS -6.2%，提示每条命令的协程包装/恢复在无延迟路径上可能引入少量开销；`d16_500us` 被逐条串行 500 μs 延迟主导，差异回到 ±0.6% 内。
- 与 F2.3 报告 `raft_storage/RaftProxy/results/te_coro_recheck_report.md` 交叉印证：
  - F2.3 在真实 RPC 路径（`RpcServer + RpcClient` loopback，`rpc_c1/c16/c64`）测得 `Coro=ON` P50 上升约 **+3.5% ~ +4.6%**、QPS 下降约 **-2.1% ~ -4.5%**；适配层每请求堆分配 `ON=3 次` vs `OFF=2 次`（`std::function` 的 lambda 捕获 `[state = std::move(state)]`（16B `std::shared_ptr` 非 `is_trivially_copyable`）未命中 libstdc++ SBO），跨线程场景 ON 可达 5 次。
  - 本轮 Stub 端到端路径不经历 `te_rpc_awaiter` 的适配分配与跨线程控制块，因此未复现 F2.3 的明显回退；`d16_0us` quickack 的小幅 P99/QPS 变差与之方向一致但幅度更小，而 `c16_0us` 的 P50 改善来自 `Drain` 收尾调度差异，不能外推到 RPC 后端。
  - 结论上以 F2.3 的真实 RPC 数据为权威依据：在 RPC 适配层分配问题消除前，`te::coro` 没有足够理由替换默认 OFF。

### 5.6 噪声、边界与结论适用范围

- 所有 252 个进程都完成校验（`verify=1`），RSS 处于 4.3~5.7 MiB，退出前残留线程数 2（主线程 + `DelayService` 线程），无泄漏或异常膨胀。
- 端到端 `d16_0us` 每进程仅执行 1,600 条命令（约 10 ms 量级），QPS 对调度抖动敏感：legacy 6 次范围 86,078~148,234，quickack 诊断范围更宽；因此报告同时给出 `[min..max]` 并优先以 P50/P99 和方向性变化解读，未将短运行的 QPS 小差异当作确定结论。
- 本报告衡量的是 Stub 延迟模型下的协议/调度/并发行为，不包含真实存储引擎、RPC 序列化、Admin/Telemetry、集群复制开销；绝对 QPS/延迟只在本基准环境内可比。真实 RPC 与跨线程分配归因继续以 F2.3 报告为准。

---

## 6. 默认开关建议与后续优化方向

### 6.1 `RAFTPROXY_USE_TE_NET`：建议默认保持 **OFF**

- 串行端到端无吞吐优势：`d1_0us` QPS **-41.4%**、P50 **+72.1%**；`c16_0us` QPS **-11.8%**、P99 **+37.7%**；`d1_500us` QPS **-4.7%**、P50 **+4.5%**。
- 仅高并发 + 异步后端 `c16_500us` 有正收益（QPS **+14.6%**，P99/P99.9 **-14.4%/-16.4%**）。
- 当前 `te::net` 接入层未开启 `TCP_NODELAY`，在批量/流水小响应下会产生约 40 ms 尾延迟（`d16_0us` 主表 QPS -99.7%，`d16_500us` 为 -77.1%），风险显著。
- 修复 `TCP_NODELAY` 存在权衡：F2.3 报告（`te_coro_recheck_report.md`）已观测到开启后虽然消除了 40 ms 毛刺，但小包独立成段会抬高并发 loopback 的 syscall/事件开销（F2.3 中 `OFF` `rpc_c16` 吞吐从 131.7k 降至 86.6k、`rpc_c64` 从 159.4k 降至 92.3k），应作为独立网络选项评估而非无条件默认修复。
- 适用场景：接入层先按上述权衡评估 `SetTcpNoDelay(true)`，且在“多连接并发 + 后端存在明显异步等待”的场景再评估开启；单连接/低延迟路径下双 Loop hop + 响应拷贝是净开销。

### 6.2 `RAFTPROXY_USE_TE_CORO`：建议默认保持 **OFF**

- 本轮 Stub 网络路径多数场景差异在 ±1% 噪声内，未体现整体收益；`c16_0us` 的 P50 改善疑似来自 OFF/ON `Drain` 收尾调度差异，不代表真实 RPC 收益。
- F2.3 真实 RPC 路径显示 `Coro=ON` 存在稳定小幅回退：QPS **-2.1% ~ -4.5%**，P50 **+3.5% ~ +4.6%**，且适配层堆分配 ON 3 次 vs OFF 2 次（跨线程最多 5 次）。
- 适用场景：只有在需要协程嵌套、`WhenAll` 等复杂异步组合或代码简洁性的路径有收益；若未来要默认开启，应先消除 `te_rpc_awaiter` 的 `std::function` 捕获额外分配与 SBO 未命中问题，并重跑真实 RPC 基准。

### 6.3 `enable_concurrent_reads`：建议**开启（`true`）**，但需先完成端到端接线

- 当前 `PipelineDispatcherOptions::enable_concurrent_reads` 默认已经是 `true`（`pipeline_dispatcher.h:33`），保持该默认值即可。
- **生效条件**：`enable_concurrent_reads = true` 仅当 `RAFTPROXY_USE_TE_CORO=ON` 时才实际激活并发只读模式；`pipeline_dispatcher.cc:299-305` 的 `IsConcurrentModeActive()` 在 `RAFTPROXY_USE_TE_CORO=OFF` 时恒返回 `false`，此时选项虽为 `true` 也会自动回落 `RunSerialSlot` 串行执行。
- 隔离微基准证明该机制收益显著且语义安全：
  - 纯只读 `depth=16`：QPS **+1442.8%（15.4×）**，P50 **-87.7%**；`depth=64`：QPS **+5466.0%（55.7×）**，P50 **-96.7%**；
  - 混合 1 个 SET 屏障：QPS **+427.5% / +601.6%**（5.27× / 7.02×）；
  - GET/SET 交替：QPS **+0.3%**，P50 **-0.1%**，自动安全回落串行，无回退。
- 重要前提：当前生产 `ProxyServer` 与 `TeNetProxyServer` 均**未接线 `PipelineDispatcher`**，因此该默认值目前不会改变任何端到端 Server 行为；只有在后端 `Drain` 接入 `PipelineDispatcher` 后才生效。接线时需保留 `max_pipeline_depth`（默认 64）与 `max_pending_response_bytes`（默认 16 MiB）作为边界，并配合连接输出缓冲背压暂停/恢复，避免无界排队；白名单外的命令及未知命令必须继续走顺序屏障。

### 6.4 后续优化方向

1. **评估 `te::net` 连接 TCP 选项**：在 `TeNetProxyServer` 接受连接路径评估调用 `SetTcpNoDelay(true)`（或在 `te::net::TcpConnection` 提供配置），以消除约 40 ms 的 Nagle/delayed-ACK 尾延迟；但需结合 F2.3 报告观测到的副作用——小包独立成段抬高高并发 loopback syscall 开销（`OFF` `rpc_c16` 131.7k→86.6k、`rpc_c64` 159.4k→92.3k）——作为独立网络选项权衡后再决定，不宜视为无代价的前置修复。
2. **降低双 Loop 每命令开销**：前端解析出多条连续命令后合并为一次 `backend_loop_->QueueInLoop` 批量投递，减少逐命令 lambda/`std::function` 分配；响应侧避免 `Encode→raftkv::Buffer→std::string` 二次拷贝，批量回写或转移所有权；目标把 `d1_0us` 的约 24 μs 固定 hop 开销压到个位数微秒。
3. **生产接线 `PipelineDispatcher` 并端到端复测**：在 `TeNetProxyServer::BackendSession::Drain`（及 `ProxyServer::ConnectionState::Drain`）接入顺序屏障并发 Pipeline，保留现有默认边界与背压；端到端需重点观测前端单 Loop 解析/写回是否成为新瓶颈（尤其 `TeNetProxyServer` 每响应 Post 回前端）。
4. **若考虑开启 `te::coro`**：消除 RPC 适配层额外堆分配/SBO 未命中（让 Batch 16 的 `std::function` 捕获真正命中 libstdc++ SBO），并定位 `c16_0us` P50 改善是否可迁移到真实 RPC 路径；之后同时用本 Stub 基准与真实 RPC 基准复核。
5. **真实后端复测**：用真实 `SessionHandler`（RPC/存储后端）替换 Stub 延迟，复核双 Loop、`te::coro` 与并发 Pipeline 在真实序列化、复制与写屏障下的收益后再调整任何默认值。

---

## 7. 结论摘要

- **网络层**：串行端到端 `te::net` 在单连接/无延迟场景比 `legacy_net` 慢（`d1_0us` QPS -41.4%，P50 +72.1%），仅高并发异步后端 `c16_500us` 有 +14.6% 吞吐收益；且缺少 `TCP_NODELAY` 导致 `d16` 出现约 41 ms 尾延迟（quickack 诊断已证实）。建议 `RAFTPROXY_USE_TE_NET` 默认保持 OFF，先评估 TCP_NODELAY 权衡并降低 hop 成本。
- **顺序屏障并发 Pipeline**：只读并发吞吐提升约 15.4×（d16）与 55.7×（d64），P50 下降 87.7%/96.7%；混合读写按屏障分段获得 5.27×/7.02×，读写严格交替安全回落串行（+0.3%）。建议 `enable_concurrent_reads` 保持默认 `true`，但该并发只读模式仅在 `RAFTPROXY_USE_TE_CORO=ON` 时实际激活（`USE_TE_CORO=OFF` 时 `IsConcurrentModeActive()` 恒返回 `false`，自动回落 `RunSerialSlot` 串行）；且生产后端尚未接线，需接线后做端到端复测。
- **协程库**：轻量 Stub 端到端路径多数场景差异在 ±1% 内，无整体收益；与 F2.3 真实 RPC 路径的稳定小幅回退（QPS -2.1%~-4.5%，P50 +3.5%~+4.6%）及适配层更多分配交叉印证，建议 `RAFTPROXY_USE_TE_CORO` 默认保持 OFF。

---

## 附录 A：全量原始结果（252 个独立进程）

以下为 `/tmp/te_f41_bench/results_raw.log` 的压缩汇总（每行对应一个独立进程；`loadavg1m` 为该进程启动前读数；`warmup` 为单进程总 warmup 命令数或轮数；所有进程 `rc=0`、`verify=1`）。完整 `RESULT` 行（含 `elapsed_ms`/`mean_us`/`min_us`/`max_us`/`rss_kib`/`threads` 等全字段）保存在 `/tmp/te_f41_bench/results_raw.log`。

```text
[v1_delay0_d1_0_legacy] loadavg1m=0.19 rc=0 qps=28917.527 p50_us=32.749 p99_us=48.638 p999_us=59.877 samples=20000 warmup=2000 verify=1
[v1_delay0_d1_1_tenet] loadavg1m=0.19 rc=0 qps=17025.671 p50_us=56.715 p99_us=74.998 p999_us=92.439 samples=20000 warmup=2000 verify=1
[v1_delay0_d1_2_tenet] loadavg1m=0.19 rc=0 qps=16835.568 p50_us=55.732 p99_us=85.588 p999_us=102.922 samples=20000 warmup=2000 verify=1
[v1_delay0_d1_3_legacy] loadavg1m=0.26 rc=0 qps=29348.208 p50_us=33.025 p99_us=44.964 p999_us=51.014 samples=20000 warmup=2000 verify=1
[v1_delay0_d1_4_legacy] loadavg1m=0.26 rc=0 qps=28455.897 p50_us=32.718 p99_us=53.362 p999_us=64.051 samples=20000 warmup=2000 verify=1
[v1_delay0_d1_5_tenet] loadavg1m=0.26 rc=0 qps=16705.731 p50_us=56.024 p99_us=87.203 p999_us=102.928 samples=20000 warmup=2000 verify=1
[v1_delay0_d1_6_tenet] loadavg1m=0.26 rc=0 qps=16911.738 p50_us=56.611 p99_us=78.478 p999_us=95.966 samples=20000 warmup=2000 verify=1
[v1_delay0_d1_7_legacy] loadavg1m=0.26 rc=0 qps=28402.647 p50_us=32.915 p99_us=49.500 p999_us=58.321 samples=20000 warmup=2000 verify=1
[v1_delay0_d1_8_legacy] loadavg1m=0.32 rc=0 qps=29696.137 p50_us=32.889 p99_us=43.077 p999_us=49.158 samples=20000 warmup=2000 verify=1
[v1_delay0_d1_9_tenet] loadavg1m=0.32 rc=0 qps=16848.626 p50_us=56.624 p99_us=81.260 p999_us=102.403 samples=20000 warmup=2000 verify=1
[v1_delay0_d1_10_tenet] loadavg1m=0.32 rc=0 qps=16668.200 p50_us=57.315 p99_us=82.101 p999_us=97.581 samples=20000 warmup=2000 verify=1
[v1_delay0_d1_11_legacy] loadavg1m=0.32 rc=0 qps=28533.743 p50_us=32.974 p99_us=51.005 p999_us=61.344 samples=20000 warmup=2000 verify=1
[v1_delay0_c16_0_legacy] loadavg1m=0.32 rc=0 qps=90750.999 p50_us=168.201 p99_us=228.919 p999_us=258.014 samples=64000 warmup=6400 verify=1
[v1_delay0_c16_1_tenet] loadavg1m=0.45 rc=0 qps=81810.739 p50_us=164.073 p99_us=331.581 p999_us=377.396 samples=64000 warmup=6400 verify=1
[v1_delay0_c16_2_tenet] loadavg1m=0.45 rc=0 qps=85766.337 p50_us=189.259 p99_us=295.887 p999_us=370.210 samples=64000 warmup=6400 verify=1
[v1_delay0_c16_3_legacy] loadavg1m=0.45 rc=0 qps=88302.850 p50_us=167.090 p99_us=261.836 p999_us=350.718 samples=64000 warmup=6400 verify=1
[v1_delay0_c16_4_legacy] loadavg1m=0.45 rc=0 qps=91146.923 p50_us=165.068 p99_us=254.678 p999_us=301.984 samples=64000 warmup=6400 verify=1
[v1_delay0_c16_5_tenet] loadavg1m=0.45 rc=0 qps=78069.051 p50_us=196.191 p99_us=332.897 p999_us=372.488 samples=64000 warmup=6400 verify=1
[v1_delay0_c16_6_tenet] loadavg1m=0.45 rc=0 qps=81430.333 p50_us=191.461 p99_us=342.387 p999_us=455.772 samples=64000 warmup=6400 verify=1
[v1_delay0_c16_7_legacy] loadavg1m=0.50 rc=0 qps=95138.992 p50_us=165.177 p99_us=194.545 p999_us=238.218 samples=64000 warmup=6400 verify=1
[v1_delay0_c16_8_legacy] loadavg1m=0.50 rc=0 qps=93867.385 p50_us=164.241 p99_us=253.698 p999_us=374.798 samples=64000 warmup=6400 verify=1
[v1_delay0_c16_9_tenet] loadavg1m=0.50 rc=0 qps=78775.753 p50_us=194.052 p99_us=345.675 p999_us=396.933 samples=64000 warmup=6400 verify=1
[v1_delay0_c16_10_tenet] loadavg1m=0.50 rc=0 qps=84999.572 p50_us=186.486 p99_us=315.813 p999_us=357.635 samples=64000 warmup=6400 verify=1
[v1_delay0_c16_11_legacy] loadavg1m=0.50 rc=0 qps=97856.013 p50_us=160.728 p99_us=180.919 p999_us=198.256 samples=64000 warmup=6400 verify=1
[v1_delay0_d16_0_legacy] loadavg1m=0.50 rc=0 qps=136602.271 p50_us=69.694 p99_us=158.466 p999_us=178.581 samples=1600 warmup=160 verify=1
[v1_delay0_d16_1_tenet] loadavg1m=0.50 rc=0 qps=390.238 p50_us=40988.677 p99_us=41049.032 p999_us=41059.200 samples=1600 warmup=160 verify=1
[v1_delay0_d16_2_tenet] loadavg1m=0.46 rc=0 qps=390.236 p50_us=40991.315 p99_us=41053.289 p999_us=41118.056 samples=1600 warmup=160 verify=1
[v1_delay0_d16_3_legacy] loadavg1m=0.42 rc=0 qps=137475.564 p50_us=69.231 p99_us=162.684 p999_us=184.599 samples=1600 warmup=160 verify=1
[v1_delay0_d16_4_legacy] loadavg1m=0.42 rc=0 qps=144611.382 p50_us=67.624 p99_us=147.856 p999_us=173.650 samples=1600 warmup=160 verify=1
[v1_delay0_d16_5_tenet] loadavg1m=0.42 rc=0 qps=390.239 p50_us=40990.379 p99_us=41057.304 p999_us=41079.608 samples=1600 warmup=160 verify=1
[v1_delay0_d16_6_tenet] loadavg1m=0.39 rc=0 qps=390.238 p50_us=40990.400 p99_us=41050.302 p999_us=41080.439 samples=1600 warmup=160 verify=1
[v1_delay0_d16_7_legacy] loadavg1m=0.35 rc=0 qps=134211.457 p50_us=70.992 p99_us=164.910 p999_us=177.759 samples=1600 warmup=160 verify=1
[v1_delay0_d16_8_legacy] loadavg1m=0.35 rc=0 qps=86078.123 p50_us=111.190 p99_us=195.460 p999_us=207.701 samples=1600 warmup=160 verify=1
[v1_delay0_d16_9_tenet] loadavg1m=0.35 rc=0 qps=390.241 p50_us=40989.524 p99_us=41044.108 p999_us=41051.982 samples=1600 warmup=160 verify=1
[v1_delay0_d16_10_tenet] loadavg1m=0.33 rc=0 qps=390.235 p50_us=40988.842 p99_us=41051.184 p999_us=41084.510 samples=1600 warmup=160 verify=1
[v1_delay0_d16_11_legacy] loadavg1m=0.30 rc=0 qps=148233.808 p50_us=66.496 p99_us=123.363 p999_us=142.427 samples=1600 warmup=160 verify=1
[v1_delay500_d1_0_legacy] loadavg1m=0.30 rc=0 qps=1637.924 p50_us=609.338 p99_us=650.871 p999_us=679.486 samples=1600 warmup=160 verify=1
[v1_delay500_d1_1_tenet] loadavg1m=0.30 rc=0 qps=1553.407 p50_us=642.412 p99_us=686.908 p999_us=709.138 samples=1600 warmup=160 verify=1
[v1_delay500_d1_2_tenet] loadavg1m=0.30 rc=0 qps=1569.835 p50_us=635.275 p99_us=671.470 p999_us=691.758 samples=1600 warmup=160 verify=1
[v1_delay500_d1_3_legacy] loadavg1m=0.30 rc=0 qps=1636.153 p50_us=610.579 p99_us=652.830 p999_us=672.370 samples=1600 warmup=160 verify=1
[v1_delay500_d1_4_legacy] loadavg1m=0.27 rc=0 qps=1621.588 p50_us=611.114 p99_us=681.093 p999_us=700.828 samples=1600 warmup=160 verify=1
[v1_delay500_d1_5_tenet] loadavg1m=0.27 rc=0 qps=1548.540 p50_us=639.188 p99_us=708.920 p999_us=745.752 samples=1600 warmup=160 verify=1
[v1_delay500_d1_6_tenet] loadavg1m=0.27 rc=0 qps=1555.469 p50_us=637.768 p99_us=698.818 p999_us=732.052 samples=1600 warmup=160 verify=1
[v1_delay500_d1_7_legacy] loadavg1m=0.27 rc=0 qps=1626.914 p50_us=610.357 p99_us=669.223 p999_us=683.882 samples=1600 warmup=160 verify=1
[v1_delay500_d1_8_legacy] loadavg1m=0.25 rc=0 qps=1613.474 p50_us=613.129 p99_us=684.490 p999_us=716.414 samples=1600 warmup=160 verify=1
[v1_delay500_d1_9_tenet] loadavg1m=0.25 rc=0 qps=1540.434 p50_us=637.890 p99_us=722.310 p999_us=752.045 samples=1600 warmup=160 verify=1
[v1_delay500_d1_10_tenet] loadavg1m=0.25 rc=0 qps=1570.227 p50_us=635.400 p99_us=673.448 p999_us=706.409 samples=1600 warmup=160 verify=1
[v1_delay500_d1_11_legacy] loadavg1m=0.25 rc=0 qps=1642.081 p50_us=609.843 p99_us=640.600 p999_us=658.334 samples=1600 warmup=160 verify=1
[v1_delay500_c16_0_legacy] loadavg1m=0.25 rc=0 qps=21242.161 p50_us=737.426 p99_us=861.065 p999_us=985.425 samples=16000 warmup=1600 verify=1
[v1_delay500_c16_1_tenet] loadavg1m=0.23 rc=0 qps=24329.228 p50_us=651.500 p99_us=759.464 p999_us=823.997 samples=16000 warmup=1600 verify=1
[v1_delay500_c16_2_tenet] loadavg1m=0.23 rc=0 qps=24482.880 p50_us=649.657 p99_us=739.119 p999_us=822.980 samples=16000 warmup=1600 verify=1
[v1_delay500_c16_3_legacy] loadavg1m=0.23 rc=0 qps=21632.407 p50_us=738.879 p99_us=771.700 p999_us=819.868 samples=16000 warmup=1600 verify=1
[v1_delay500_c16_4_legacy] loadavg1m=0.23 rc=0 qps=21051.468 p50_us=737.875 p99_us=874.693 p999_us=948.219 samples=16000 warmup=1600 verify=1
[v1_delay500_c16_5_tenet] loadavg1m=0.23 rc=0 qps=24344.394 p50_us=652.127 p99_us=743.819 p999_us=791.257 samples=16000 warmup=1600 verify=1
[v1_delay500_c16_6_tenet] loadavg1m=0.23 rc=0 qps=24333.059 p50_us=656.153 p99_us=719.624 p999_us=745.899 samples=16000 warmup=1600 verify=1
[v1_delay500_c16_7_legacy] loadavg1m=0.23 rc=0 qps=21264.819 p50_us=738.164 p99_us=876.416 p999_us=942.018 samples=16000 warmup=1600 verify=1
[v1_delay500_c16_8_legacy] loadavg1m=0.21 rc=0 qps=21225.368 p50_us=738.466 p99_us=854.381 p999_us=923.781 samples=16000 warmup=1600 verify=1
[v1_delay500_c16_9_tenet] loadavg1m=0.21 rc=0 qps=24407.001 p50_us=650.911 p99_us=743.241 p999_us=784.255 samples=16000 warmup=1600 verify=1
[v1_delay500_c16_10_tenet] loadavg1m=0.21 rc=0 qps=24347.683 p50_us=653.682 p99_us=736.737 p999_us=789.050 samples=16000 warmup=1600 verify=1
[v1_delay500_c16_11_legacy] loadavg1m=0.21 rc=0 qps=21332.943 p50_us=737.062 p99_us=870.932 p999_us=987.821 samples=16000 warmup=1600 verify=1
[v1_delay500_d16_0_legacy] loadavg1m=0.21 rc=0 qps=1696.888 p50_us=4988.707 p99_us=9520.299 p999_us=9664.441 samples=1600 warmup=160 verify=1
[v1_delay500_d16_1_tenet] loadavg1m=0.21 rc=0 qps=390.237 p50_us=40991.487 p99_us=41066.027 p999_us=41080.714 samples=1600 warmup=160 verify=1
[v1_delay500_d16_2_tenet] loadavg1m=0.20 rc=0 qps=390.239 p50_us=40992.564 p99_us=41029.957 p999_us=41036.549 samples=1600 warmup=160 verify=1
[v1_delay500_d16_3_legacy] loadavg1m=0.26 rc=0 qps=1714.625 p50_us=4739.042 p99_us=9356.405 p999_us=9383.291 samples=1600 warmup=160 verify=1
[v1_delay500_d16_4_legacy] loadavg1m=0.26 rc=0 qps=1710.976 p50_us=4783.612 p99_us=9378.162 p999_us=9426.592 samples=1600 warmup=160 verify=1
[v1_delay500_d16_5_tenet] loadavg1m=0.24 rc=0 qps=390.243 p50_us=40990.855 p99_us=41053.858 p999_us=41079.629 samples=1600 warmup=160 verify=1
[v1_delay500_d16_6_tenet] loadavg1m=0.22 rc=0 qps=390.237 p50_us=40989.485 p99_us=41049.720 p999_us=41066.683 samples=1600 warmup=160 verify=1
[v1_delay500_d16_7_legacy] loadavg1m=0.22 rc=0 qps=1704.118 p50_us=4841.814 p99_us=9447.795 p999_us=9534.110 samples=1600 warmup=160 verify=1
[v1_delay500_d16_8_legacy] loadavg1m=0.20 rc=0 qps=1706.606 p50_us=4844.625 p99_us=9426.389 p999_us=9509.000 samples=1600 warmup=160 verify=1
[v1_delay500_d16_9_tenet] loadavg1m=0.20 rc=0 qps=390.234 p50_us=40990.209 p99_us=41039.567 p999_us=41052.828 samples=1600 warmup=160 verify=1
[v1_delay500_d16_10_tenet] loadavg1m=0.18 rc=0 qps=390.143 p50_us=40991.274 p99_us=41093.411 p999_us=41962.937 samples=1600 warmup=160 verify=1
[v1_delay500_d16_11_legacy] loadavg1m=0.17 rc=0 qps=1700.067 p50_us=4851.207 p99_us=9467.028 p999_us=9558.833 samples=1600 warmup=160 verify=1
[v3_delay0_d1_0_tenet] loadavg1m=0.17 rc=0 qps=16701.627 p50_us=56.099 p99_us=88.484 p999_us=104.477 samples=20000 warmup=2000 verify=1
[v3_delay0_d1_1_tenet_coro] loadavg1m=0.17 rc=0 qps=16948.205 p50_us=55.924 p99_us=82.519 p999_us=95.582 samples=20000 warmup=2000 verify=1
[v3_delay0_d1_2_tenet_coro] loadavg1m=0.17 rc=0 qps=16874.298 p50_us=56.130 p99_us=85.355 p999_us=100.677 samples=20000 warmup=2000 verify=1
[v3_delay0_d1_3_tenet] loadavg1m=0.24 rc=0 qps=17108.271 p50_us=56.310 p99_us=76.522 p999_us=88.005 samples=20000 warmup=2000 verify=1
[v3_delay0_d1_4_tenet] loadavg1m=0.24 rc=0 qps=16729.277 p50_us=56.725 p99_us=82.562 p999_us=99.890 samples=20000 warmup=2000 verify=1
[v3_delay0_d1_5_tenet_coro] loadavg1m=0.24 rc=0 qps=16829.257 p50_us=56.863 p99_us=79.792 p999_us=95.476 samples=20000 warmup=2000 verify=1
[v3_delay0_d1_6_tenet_coro] loadavg1m=0.24 rc=0 qps=17020.574 p50_us=56.966 p99_us=72.877 p999_us=85.267 samples=20000 warmup=2000 verify=1
[v3_delay0_d1_7_tenet] loadavg1m=0.30 rc=0 qps=16758.172 p50_us=56.255 p99_us=83.816 p999_us=97.733 samples=20000 warmup=2000 verify=1
[v3_delay0_d1_8_tenet] loadavg1m=0.30 rc=0 qps=17107.571 p50_us=56.376 p99_us=74.992 p999_us=89.367 samples=20000 warmup=2000 verify=1
[v3_delay0_d1_9_tenet_coro] loadavg1m=0.30 rc=0 qps=17033.523 p50_us=56.686 p99_us=75.022 p999_us=95.557 samples=20000 warmup=2000 verify=1
[v3_delay0_d1_10_tenet_coro] loadavg1m=0.30 rc=0 qps=16937.865 p50_us=56.918 p99_us=74.635 p999_us=85.883 samples=20000 warmup=2000 verify=1
[v3_delay0_d1_11_tenet] loadavg1m=0.43 rc=0 qps=16879.416 p50_us=56.920 p99_us=77.023 p999_us=90.709 samples=20000 warmup=2000 verify=1
[v3_delay0_c16_0_tenet] loadavg1m=0.43 rc=0 qps=78303.801 p50_us=190.331 p99_us=339.672 p999_us=378.169 samples=64000 warmup=6400 verify=1
[v3_delay0_c16_1_tenet_coro] loadavg1m=0.43 rc=0 qps=85674.692 p50_us=151.585 p99_us=331.534 p999_us=368.404 samples=64000 warmup=6400 verify=1
[v3_delay0_c16_2_tenet_coro] loadavg1m=0.43 rc=0 qps=84613.575 p50_us=155.603 p99_us=335.416 p999_us=379.884 samples=64000 warmup=6400 verify=1
[v3_delay0_c16_3_tenet] loadavg1m=0.56 rc=0 qps=78409.175 p50_us=218.171 p99_us=301.695 p999_us=340.481 samples=64000 warmup=6400 verify=1
[v3_delay0_c16_4_tenet] loadavg1m=0.56 rc=0 qps=84447.846 p50_us=197.208 p99_us=393.893 p999_us=469.964 samples=64000 warmup=6400 verify=1
[v3_delay0_c16_5_tenet_coro] loadavg1m=0.56 rc=0 qps=84428.922 p50_us=164.850 p99_us=327.466 p999_us=374.755 samples=64000 warmup=6400 verify=1
[v3_delay0_c16_6_tenet_coro] loadavg1m=0.56 rc=0 qps=84695.256 p50_us=146.202 p99_us=312.994 p999_us=342.259 samples=64000 warmup=6400 verify=1
[v3_delay0_c16_7_tenet] loadavg1m=0.56 rc=0 qps=82015.981 p50_us=195.747 p99_us=423.445 p999_us=507.773 samples=64000 warmup=6400 verify=1
[v3_delay0_c16_8_tenet] loadavg1m=0.56 rc=0 qps=83043.265 p50_us=191.906 p99_us=316.656 p999_us=390.792 samples=64000 warmup=6400 verify=1
[v3_delay0_c16_9_tenet_coro] loadavg1m=0.68 rc=0 qps=81214.617 p50_us=167.391 p99_us=445.293 p999_us=540.085 samples=64000 warmup=6400 verify=1
[v3_delay0_c16_10_tenet_coro] loadavg1m=0.68 rc=0 qps=84141.188 p50_us=153.688 p99_us=409.037 p999_us=510.980 samples=64000 warmup=6400 verify=1
[v3_delay0_c16_11_tenet] loadavg1m=0.68 rc=0 qps=83417.911 p50_us=178.358 p99_us=346.936 p999_us=442.048 samples=64000 warmup=6400 verify=1
[v3_delay0_d16_0_tenet] loadavg1m=0.68 rc=0 qps=390.237 p50_us=40992.737 p99_us=41061.211 p999_us=41092.196 samples=1600 warmup=160 verify=1
[v3_delay0_d16_1_tenet_coro] loadavg1m=0.62 rc=0 qps=390.140 p50_us=40991.975 p99_us=41052.272 p999_us=41985.105 samples=1600 warmup=160 verify=1
[v3_delay0_d16_2_tenet_coro] loadavg1m=0.65 rc=0 qps=390.231 p50_us=40991.778 p99_us=41028.227 p999_us=41039.422 samples=1600 warmup=160 verify=1
[v3_delay0_d16_3_tenet] loadavg1m=0.60 rc=0 qps=390.234 p50_us=40989.288 p99_us=41047.743 p999_us=41063.595 samples=1600 warmup=160 verify=1
[v3_delay0_d16_4_tenet] loadavg1m=0.55 rc=0 qps=390.142 p50_us=40991.445 p99_us=41054.140 p999_us=41975.752 samples=1600 warmup=160 verify=1
[v3_delay0_d16_5_tenet_coro] loadavg1m=0.51 rc=0 qps=390.240 p50_us=40991.409 p99_us=41043.154 p999_us=41067.777 samples=1600 warmup=160 verify=1
[v3_delay0_d16_6_tenet_coro] loadavg1m=0.51 rc=0 qps=390.240 p50_us=40991.227 p99_us=41056.636 p999_us=41067.666 samples=1600 warmup=160 verify=1
[v3_delay0_d16_7_tenet] loadavg1m=0.47 rc=0 qps=390.241 p50_us=40991.631 p99_us=41046.230 p999_us=41072.078 samples=1600 warmup=160 verify=1
[v3_delay0_d16_8_tenet] loadavg1m=0.43 rc=0 qps=390.239 p50_us=40990.804 p99_us=41047.948 p999_us=41067.818 samples=1600 warmup=160 verify=1
[v3_delay0_d16_9_tenet_coro] loadavg1m=0.39 rc=0 qps=390.236 p50_us=40990.924 p99_us=41034.812 p999_us=41051.895 samples=1600 warmup=160 verify=1
[v3_delay0_d16_10_tenet_coro] loadavg1m=0.36 rc=0 qps=390.233 p50_us=40992.170 p99_us=41049.223 p999_us=41059.636 samples=1600 warmup=160 verify=1
[v3_delay0_d16_11_tenet] loadavg1m=0.33 rc=0 qps=390.235 p50_us=40991.798 p99_us=41036.459 p999_us=41043.913 samples=1600 warmup=160 verify=1
[v3_delay500_d1_0_tenet] loadavg1m=0.31 rc=0 qps=1566.312 p50_us=636.745 p99_us=674.024 p999_us=720.463 samples=1600 warmup=160 verify=1
[v3_delay500_d1_1_tenet_coro] loadavg1m=0.31 rc=0 qps=1555.623 p50_us=640.805 p99_us=681.301 p999_us=710.945 samples=1600 warmup=160 verify=1
[v3_delay500_d1_2_tenet_coro] loadavg1m=0.31 rc=0 qps=1541.419 p50_us=646.459 p99_us=700.825 p999_us=730.819 samples=1600 warmup=160 verify=1
[v3_delay500_d1_3_tenet] loadavg1m=0.31 rc=0 qps=1558.325 p50_us=639.777 p99_us=681.857 p999_us=704.841 samples=1600 warmup=160 verify=1
[v3_delay500_d1_4_tenet] loadavg1m=0.28 rc=0 qps=1561.307 p50_us=637.844 p99_us=692.636 p999_us=723.106 samples=1600 warmup=160 verify=1
[v3_delay500_d1_5_tenet_coro] loadavg1m=0.28 rc=0 qps=1557.660 p50_us=639.855 p99_us=684.958 p999_us=721.611 samples=1600 warmup=160 verify=1
[v3_delay500_d1_6_tenet_coro] loadavg1m=0.28 rc=0 qps=1556.970 p50_us=641.075 p99_us=667.688 p999_us=700.254 samples=1600 warmup=160 verify=1
[v3_delay500_d1_7_tenet] loadavg1m=0.28 rc=0 qps=1548.024 p50_us=644.478 p99_us=683.156 p999_us=722.673 samples=1600 warmup=160 verify=1
[v3_delay500_d1_8_tenet] loadavg1m=0.26 rc=0 qps=1558.556 p50_us=636.817 p99_us=694.730 p999_us=713.138 samples=1600 warmup=160 verify=1
[v3_delay500_d1_9_tenet_coro] loadavg1m=0.26 rc=0 qps=1557.954 p50_us=639.458 p99_us=680.609 p999_us=719.453 samples=1600 warmup=160 verify=1
[v3_delay500_d1_10_tenet_coro] loadavg1m=0.26 rc=0 qps=1561.324 p50_us=637.719 p99_us=673.917 p999_us=704.341 samples=1600 warmup=160 verify=1
[v3_delay500_d1_11_tenet] loadavg1m=0.26 rc=0 qps=1560.421 p50_us=637.287 p99_us=688.057 p999_us=730.352 samples=1600 warmup=160 verify=1
[v3_delay500_c16_0_tenet] loadavg1m=0.24 rc=0 qps=24340.852 p50_us=657.116 p99_us=708.234 p999_us=736.093 samples=16000 warmup=1600 verify=1
[v3_delay500_c16_1_tenet_coro] loadavg1m=0.24 rc=0 qps=24031.735 p50_us=662.373 p99_us=724.080 p999_us=790.535 samples=16000 warmup=1600 verify=1
[v3_delay500_c16_2_tenet_coro] loadavg1m=0.24 rc=0 qps=23714.460 p50_us=674.223 p99_us=734.486 p999_us=769.934 samples=16000 warmup=1600 verify=1
[v3_delay500_c16_3_tenet] loadavg1m=0.24 rc=0 qps=24113.951 p50_us=657.105 p99_us=759.358 p999_us=826.922 samples=16000 warmup=1600 verify=1
[v3_delay500_c16_4_tenet] loadavg1m=0.24 rc=0 qps=24572.831 p50_us=650.677 p99_us=706.050 p999_us=726.847 samples=16000 warmup=1600 verify=1
[v3_delay500_c16_5_tenet_coro] loadavg1m=0.24 rc=0 qps=24323.908 p50_us=655.478 p99_us=714.062 p999_us=731.172 samples=16000 warmup=1600 verify=1
[v3_delay500_c16_6_tenet_coro] loadavg1m=0.24 rc=0 qps=24011.444 p50_us=660.924 p99_us=756.246 p999_us=809.812 samples=16000 warmup=1600 verify=1
[v3_delay500_c16_7_tenet] loadavg1m=0.22 rc=0 qps=24162.250 p50_us=661.117 p99_us=719.961 p999_us=746.155 samples=16000 warmup=1600 verify=1
[v3_delay500_c16_8_tenet] loadavg1m=0.22 rc=0 qps=24339.523 p50_us=655.549 p99_us=726.466 p999_us=822.857 samples=16000 warmup=1600 verify=1
[v3_delay500_c16_9_tenet_coro] loadavg1m=0.22 rc=0 qps=24476.301 p50_us=649.469 p99_us=713.693 p999_us=751.005 samples=16000 warmup=1600 verify=1
[v3_delay500_c16_10_tenet_coro] loadavg1m=0.22 rc=0 qps=24265.920 p50_us=657.224 p99_us=719.702 p999_us=754.820 samples=16000 warmup=1600 verify=1
[v3_delay500_c16_11_tenet] loadavg1m=0.22 rc=0 qps=23971.480 p50_us=666.640 p99_us=724.138 p999_us=745.962 samples=16000 warmup=1600 verify=1
[v3_delay500_d16_0_tenet] loadavg1m=0.22 rc=0 qps=390.237 p50_us=40990.883 p99_us=41045.578 p999_us=41082.107 samples=1600 warmup=160 verify=1
[v3_delay500_d16_1_tenet_coro] loadavg1m=0.20 rc=0 qps=390.235 p50_us=40991.195 p99_us=41030.366 p999_us=41055.277 samples=1600 warmup=160 verify=1
[v3_delay500_d16_2_tenet_coro] loadavg1m=0.18 rc=0 qps=390.145 p50_us=40991.417 p99_us=41037.775 p999_us=41958.688 samples=1600 warmup=160 verify=1
[v3_delay500_d16_3_tenet] loadavg1m=0.17 rc=0 qps=390.239 p50_us=40990.544 p99_us=41044.503 p999_us=41065.203 samples=1600 warmup=160 verify=1
[v3_delay500_d16_4_tenet] loadavg1m=0.16 rc=0 qps=390.239 p50_us=40988.769 p99_us=41048.039 p999_us=41058.111 samples=1600 warmup=160 verify=1
[v3_delay500_d16_5_tenet_coro] loadavg1m=0.14 rc=0 qps=390.236 p50_us=40987.727 p99_us=41065.266 p999_us=41076.248 samples=1600 warmup=160 verify=1
[v3_delay500_d16_6_tenet_coro] loadavg1m=0.13 rc=0 qps=390.240 p50_us=40989.924 p99_us=41038.644 p999_us=41047.816 samples=1600 warmup=160 verify=1
[v3_delay500_d16_7_tenet] loadavg1m=0.12 rc=0 qps=390.236 p50_us=40991.217 p99_us=41044.975 p999_us=41067.271 samples=1600 warmup=160 verify=1
[v3_delay500_d16_8_tenet] loadavg1m=0.12 rc=0 qps=390.241 p50_us=40990.432 p99_us=41051.557 p999_us=41059.876 samples=1600 warmup=160 verify=1
[v3_delay500_d16_9_tenet_coro] loadavg1m=0.11 rc=0 qps=390.235 p50_us=40991.630 p99_us=41055.061 p999_us=41074.653 samples=1600 warmup=160 verify=1
[v3_delay500_d16_10_tenet_coro] loadavg1m=0.10 rc=0 qps=390.241 p50_us=40990.263 p99_us=41030.821 p999_us=41037.926 samples=1600 warmup=160 verify=1
[v3_delay500_d16_11_tenet] loadavg1m=0.09 rc=0 qps=390.243 p50_us=40989.235 p99_us=41046.776 p999_us=41090.444 samples=1600 warmup=160 verify=1
[v2_readonly_d16_0_serial] loadavg1m=0.09 rc=0 qps=1742.927 p50_us=4681.254 p99_us=9220.458 p999_us=9279.469 samples=4000 warmup=8 verify=1
[v2_readonly_d16_1_concat] loadavg1m=0.16 rc=0 qps=27048.790 p50_us=580.027 p99_us=600.351 p999_us=637.778 samples=4000 warmup=8 verify=1
[v2_readonly_d16_2_concat] loadavg1m=0.16 rc=0 qps=26899.501 p50_us=579.537 p99_us=623.174 p999_us=642.080 samples=4000 warmup=8 verify=1
[v2_readonly_d16_3_serial] loadavg1m=0.16 rc=0 qps=1743.195 p50_us=4721.614 p99_us=9211.620 p999_us=9292.898 samples=4000 warmup=8 verify=1
[v2_readonly_d16_4_serial] loadavg1m=0.16 rc=0 qps=1743.564 p50_us=4715.838 p99_us=9221.814 p999_us=9309.199 samples=4000 warmup=8 verify=1
[v2_readonly_d16_5_concat] loadavg1m=0.15 rc=0 qps=26773.020 p50_us=580.933 p99_us=622.009 p999_us=657.542 samples=4000 warmup=8 verify=1
[v2_readonly_d16_6_concat] loadavg1m=0.15 rc=0 qps=26893.145 p50_us=580.979 p99_us=621.015 p999_us=636.014 samples=4000 warmup=8 verify=1
[v2_readonly_d16_7_serial] loadavg1m=0.15 rc=0 qps=1744.543 p50_us=4778.621 p99_us=9206.927 p999_us=9287.599 samples=4000 warmup=8 verify=1
[v2_readonly_d16_8_serial] loadavg1m=0.15 rc=0 qps=1743.043 p50_us=4751.121 p99_us=9216.624 p999_us=9345.297 samples=4000 warmup=8 verify=1
[v2_readonly_d16_9_concat] loadavg1m=0.13 rc=0 qps=26860.078 p50_us=583.018 p99_us=621.555 p999_us=628.849 samples=4000 warmup=8 verify=1
[v2_readonly_d16_10_concat] loadavg1m=0.13 rc=0 qps=27114.282 p50_us=580.733 p99_us=600.318 p999_us=628.636 samples=4000 warmup=8 verify=1
[v2_readonly_d16_11_serial] loadavg1m=0.13 rc=0 qps=1747.829 p50_us=4708.002 p99_us=9159.659 p999_us=9253.063 samples=4000 warmup=8 verify=1
[v2_readonly_d64_0_serial] loadavg1m=0.13 rc=0 qps=1739.170 p50_us=18563.230 p99_us=36743.355 p999_us=36995.819 samples=4096 warmup=8 verify=1
[v2_readonly_d64_1_concat] loadavg1m=0.12 rc=0 qps=96792.437 p50_us=618.637 p99_us=639.842 p999_us=647.047 samples=4096 warmup=8 verify=1
[v2_readonly_d64_2_concat] loadavg1m=0.12 rc=0 qps=96854.991 p50_us=620.809 p99_us=639.330 p999_us=641.826 samples=4096 warmup=8 verify=1
[v2_readonly_d64_3_serial] loadavg1m=0.12 rc=0 qps=1739.917 p50_us=18564.938 p99_us=36751.093 p999_us=36921.746 samples=4096 warmup=8 verify=1
[v2_readonly_d64_4_serial] loadavg1m=0.12 rc=0 qps=1748.015 p50_us=18519.490 p99_us=36562.025 p999_us=36817.023 samples=4096 warmup=8 verify=1
[v2_readonly_d64_5_concat] loadavg1m=0.11 rc=0 qps=97189.213 p50_us=617.003 p99_us=640.506 p999_us=650.758 samples=4096 warmup=8 verify=1
[v2_readonly_d64_6_concat] loadavg1m=0.11 rc=0 qps=97237.775 p50_us=618.604 p99_us=636.549 p999_us=644.009 samples=4096 warmup=8 verify=1
[v2_readonly_d64_7_serial] loadavg1m=0.11 rc=0 qps=1730.941 p50_us=18667.027 p99_us=36926.903 p999_us=37218.308 samples=4096 warmup=8 verify=1
[v2_readonly_d64_8_serial] loadavg1m=0.11 rc=0 qps=1738.031 p50_us=18659.026 p99_us=36767.797 p999_us=37028.143 samples=4096 warmup=8 verify=1
[v2_readonly_d64_9_concat] loadavg1m=0.10 rc=0 qps=96654.624 p50_us=616.524 p99_us=652.370 p999_us=656.197 samples=4096 warmup=8 verify=1
[v2_readonly_d64_10_concat] loadavg1m=0.10 rc=0 qps=95820.231 p50_us=619.400 p99_us=688.619 p999_us=697.013 samples=4096 warmup=8 verify=1
[v2_readonly_d64_11_serial] loadavg1m=0.10 rc=0 qps=1744.389 p50_us=18472.882 p99_us=36633.055 p999_us=36818.224 samples=4096 warmup=8 verify=1
[v2_mixed_once_d16_0_serial] loadavg1m=0.10 rc=0 qps=1749.757 p50_us=4601.076 p99_us=9150.918 p999_us=9192.567 samples=1600 warmup=8 verify=1
[v2_mixed_once_d16_1_concat] loadavg1m=0.10 rc=0 qps=9225.750 p50_us=1183.110 p99_us=1764.998 p999_us=1800.388 samples=1600 warmup=8 verify=1
[v2_mixed_once_d16_2_concat] loadavg1m=0.10 rc=0 qps=9195.059 p50_us=1213.294 p99_us=1770.929 p999_us=1814.789 samples=1600 warmup=8 verify=1
[v2_mixed_once_d16_3_serial] loadavg1m=0.10 rc=0 qps=1741.312 p50_us=4659.940 p99_us=9224.269 p999_us=9306.000 samples=1600 warmup=8 verify=1
[v2_mixed_once_d16_4_serial] loadavg1m=0.10 rc=0 qps=1739.716 p50_us=4740.562 p99_us=9242.805 p999_us=9349.017 samples=1600 warmup=8 verify=1
[v2_mixed_once_d16_5_concat] loadavg1m=0.10 rc=0 qps=9142.684 p50_us=1200.423 p99_us=1754.732 p999_us=1800.683 samples=1600 warmup=8 verify=1
[v2_mixed_once_d16_6_concat] loadavg1m=0.10 rc=0 qps=9182.379 p50_us=1217.776 p99_us=1772.314 p999_us=1810.169 samples=1600 warmup=8 verify=1
[v2_mixed_once_d16_7_serial] loadavg1m=0.10 rc=0 qps=1733.907 p50_us=4714.504 p99_us=9278.905 p999_us=9399.711 samples=1600 warmup=8 verify=1
[v2_mixed_once_d16_8_serial] loadavg1m=0.10 rc=0 qps=1744.855 p50_us=4721.639 p99_us=9201.070 p999_us=9281.859 samples=1600 warmup=8 verify=1
[v2_mixed_once_d16_9_concat] loadavg1m=0.10 rc=0 qps=9193.247 p50_us=1221.072 p99_us=1773.856 p999_us=1808.333 samples=1600 warmup=8 verify=1
[v2_mixed_once_d16_10_concat] loadavg1m=0.09 rc=0 qps=9220.814 p50_us=1190.024 p99_us=1764.705 p999_us=1781.145 samples=1600 warmup=8 verify=1
[v2_mixed_once_d16_11_serial] loadavg1m=0.09 rc=0 qps=1744.885 p50_us=4692.796 p99_us=9199.495 p999_us=9326.469 samples=1600 warmup=8 verify=1
[v2_mixed_once_d64_0_serial] loadavg1m=0.09 rc=0 qps=1749.172 p50_us=18434.588 p99_us=36557.741 p999_us=36697.055 samples=2048 warmup=4 verify=1
[v2_mixed_once_d64_1_concat] loadavg1m=0.09 rc=0 qps=12252.340 p50_us=2888.665 p99_us=5264.799 p999_us=5282.813 samples=2048 warmup=4 verify=1
[v2_mixed_once_d64_2_concat] loadavg1m=0.09 rc=0 qps=12190.914 p50_us=2909.759 p99_us=5276.626 p999_us=5288.832 samples=2048 warmup=4 verify=1
[v2_mixed_once_d64_3_serial] loadavg1m=0.09 rc=0 qps=1747.862 p50_us=18461.310 p99_us=36561.489 p999_us=36722.716 samples=2048 warmup=4 verify=1
[v2_mixed_once_d64_4_serial] loadavg1m=0.09 rc=0 qps=1745.713 p50_us=18478.681 p99_us=36574.553 p999_us=36830.838 samples=2048 warmup=4 verify=1
[v2_mixed_once_d64_5_concat] loadavg1m=0.08 rc=0 qps=12255.658 p50_us=2896.236 p99_us=5238.673 p999_us=5279.830 samples=2048 warmup=4 verify=1
[v2_mixed_once_d64_6_concat] loadavg1m=0.08 rc=0 qps=12290.133 p50_us=2894.035 p99_us=5216.363 p999_us=5234.774 samples=2048 warmup=4 verify=1
[v2_mixed_once_d64_7_serial] loadavg1m=0.08 rc=0 qps=1747.672 p50_us=18419.927 p99_us=36563.570 p999_us=36746.426 samples=2048 warmup=4 verify=1
[v2_mixed_once_d64_8_serial] loadavg1m=0.08 rc=0 qps=1744.059 p50_us=18743.762 p99_us=36611.123 p999_us=36923.552 samples=2048 warmup=4 verify=1
[v2_mixed_once_d64_9_concat] loadavg1m=0.08 rc=0 qps=12282.954 p50_us=2891.150 p99_us=5217.786 p999_us=5289.602 samples=2048 warmup=4 verify=1
[v2_mixed_once_d64_10_concat] loadavg1m=0.08 rc=0 qps=12239.406 p50_us=2901.525 p99_us=5247.501 p999_us=5265.379 samples=2048 warmup=4 verify=1
[v2_mixed_once_d64_11_serial] loadavg1m=0.08 rc=0 qps=1735.959 p50_us=18656.283 p99_us=36808.745 p999_us=37046.263 samples=2048 warmup=4 verify=1
[v2_mixed_alt_d16_0_serial] loadavg1m=0.07 rc=0 qps=1744.703 p50_us=4704.207 p99_us=9207.858 p999_us=9303.923 samples=1600 warmup=8 verify=1
[v2_mixed_alt_d16_1_concat] loadavg1m=0.07 rc=0 qps=1737.038 p50_us=4737.279 p99_us=9268.581 p999_us=9363.754 samples=1600 warmup=8 verify=1
[v2_mixed_alt_d16_2_concat] loadavg1m=0.07 rc=0 qps=1742.628 p50_us=4697.909 p99_us=9232.514 p999_us=9276.576 samples=1600 warmup=8 verify=1
[v2_mixed_alt_d16_3_serial] loadavg1m=0.07 rc=0 qps=1741.934 p50_us=4705.502 p99_us=9233.326 p999_us=9327.754 samples=1600 warmup=8 verify=1
[v2_mixed_alt_d16_4_serial] loadavg1m=0.07 rc=0 qps=1731.910 p50_us=4717.127 p99_us=9279.296 p999_us=9335.104 samples=1600 warmup=8 verify=1
[v2_mixed_alt_d16_5_concat] loadavg1m=0.07 rc=0 qps=1747.281 p50_us=4630.693 p99_us=9179.622 p999_us=9248.556 samples=1600 warmup=8 verify=1
[v2_mixed_alt_d16_6_concat] loadavg1m=0.07 rc=0 qps=1749.387 p50_us=4638.464 p99_us=9145.128 p999_us=9198.785 samples=1600 warmup=8 verify=1
[v2_mixed_alt_d16_7_serial] loadavg1m=0.07 rc=0 qps=1744.021 p50_us=4693.664 p99_us=9197.224 p999_us=9359.929 samples=1600 warmup=8 verify=1
[v2_mixed_alt_d16_8_serial] loadavg1m=0.07 rc=0 qps=1734.779 p50_us=4688.752 p99_us=9264.513 p999_us=9331.221 samples=1600 warmup=8 verify=1
[v2_mixed_alt_d16_9_concat] loadavg1m=0.07 rc=0 qps=1734.735 p50_us=4704.044 p99_us=9278.597 p999_us=9333.062 samples=1600 warmup=8 verify=1
[v2_mixed_alt_d16_10_concat] loadavg1m=0.06 rc=0 qps=1745.868 p50_us=4697.623 p99_us=9194.548 p999_us=9278.555 samples=1600 warmup=8 verify=1
[v2_mixed_alt_d16_11_serial] loadavg1m=0.06 rc=0 qps=1730.171 p50_us=4704.666 p99_us=9289.132 p999_us=9364.438 samples=1600 warmup=8 verify=1
[diag_v1_delay0_d16_qack_0_legacy] loadavg1m=0.06 rc=0 qps=146868.205 p50_us=68.522 p99_us=112.675 p999_us=141.616 samples=1600 warmup=160 verify=1
[diag_v1_delay0_d16_qack_1_tenet] loadavg1m=0.06 rc=0 qps=171768.772 p50_us=75.565 p99_us=116.760 p999_us=135.469 samples=1600 warmup=160 verify=1
[diag_v1_delay0_d16_qack_2_tenet] loadavg1m=0.06 rc=0 qps=136369.417 p50_us=90.087 p99_us=139.492 p999_us=156.984 samples=1600 warmup=160 verify=1
[diag_v1_delay0_d16_qack_3_legacy] loadavg1m=0.06 rc=0 qps=146303.411 p50_us=68.171 p99_us=115.444 p999_us=122.778 samples=1600 warmup=160 verify=1
[diag_v1_delay0_d16_qack_4_legacy] loadavg1m=0.06 rc=0 qps=139945.734 p50_us=68.944 p99_us=150.704 p999_us=171.081 samples=1600 warmup=160 verify=1
[diag_v1_delay0_d16_qack_5_tenet] loadavg1m=0.06 rc=0 qps=155789.538 p50_us=80.178 p99_us=151.014 p999_us=195.590 samples=1600 warmup=160 verify=1
[diag_v1_delay0_d16_qack_6_tenet] loadavg1m=0.06 rc=0 qps=164633.901 p50_us=78.939 p99_us=113.596 p999_us=126.036 samples=1600 warmup=160 verify=1
[diag_v1_delay0_d16_qack_7_legacy] loadavg1m=0.06 rc=0 qps=147490.708 p50_us=69.006 p99_us=123.267 p999_us=174.659 samples=1600 warmup=160 verify=1
[diag_v1_delay0_d16_qack_8_legacy] loadavg1m=0.06 rc=0 qps=148592.440 p50_us=67.198 p99_us=115.311 p999_us=146.220 samples=1600 warmup=160 verify=1
[diag_v1_delay0_d16_qack_9_tenet] loadavg1m=0.06 rc=0 qps=170538.494 p50_us=74.747 p99_us=116.711 p999_us=150.179 samples=1600 warmup=160 verify=1
[diag_v1_delay0_d16_qack_10_tenet] loadavg1m=0.06 rc=0 qps=163652.595 p50_us=79.140 p99_us=119.620 p999_us=136.314 samples=1600 warmup=160 verify=1
[diag_v1_delay0_d16_qack_11_legacy] loadavg1m=0.06 rc=0 qps=103450.287 p50_us=98.205 p99_us=163.709 p999_us=178.153 samples=1600 warmup=160 verify=1
[diag_v3_delay0_d16_qack_0_tenet] loadavg1m=0.06 rc=0 qps=169948.370 p50_us=75.893 p99_us=116.028 p999_us=126.739 samples=1600 warmup=160 verify=1
[diag_v3_delay0_d16_qack_1_tenet_coro] loadavg1m=0.06 rc=0 qps=159402.400 p50_us=80.356 p99_us=134.579 p999_us=160.842 samples=1600 warmup=160 verify=1
[diag_v3_delay0_d16_qack_2_tenet_coro] loadavg1m=0.06 rc=0 qps=157662.076 p50_us=79.471 p99_us=152.326 p999_us=178.188 samples=1600 warmup=160 verify=1
[diag_v3_delay0_d16_qack_3_tenet] loadavg1m=0.06 rc=0 qps=173168.550 p50_us=74.290 p99_us=105.727 p999_us=125.394 samples=1600 warmup=160 verify=1
[diag_v3_delay0_d16_qack_4_tenet] loadavg1m=0.06 rc=0 qps=127594.759 p50_us=96.213 p99_us=135.790 p999_us=145.860 samples=1600 warmup=160 verify=1
[diag_v3_delay0_d16_qack_5_tenet_coro] loadavg1m=0.06 rc=0 qps=163867.956 p50_us=78.737 p99_us=115.966 p999_us=142.271 samples=1600 warmup=160 verify=1
[diag_v3_delay0_d16_qack_6_tenet_coro] loadavg1m=0.06 rc=0 qps=166140.141 p50_us=77.623 p99_us=112.684 p999_us=127.375 samples=1600 warmup=160 verify=1
[diag_v3_delay0_d16_qack_7_tenet] loadavg1m=0.06 rc=0 qps=173337.375 p50_us=74.884 p99_us=103.305 p999_us=113.009 samples=1600 warmup=160 verify=1
[diag_v3_delay0_d16_qack_8_tenet] loadavg1m=0.06 rc=0 qps=171552.702 p50_us=76.168 p99_us=113.523 p999_us=125.137 samples=1600 warmup=160 verify=1
[diag_v3_delay0_d16_qack_9_tenet_coro] loadavg1m=0.06 rc=0 qps=157846.002 p50_us=80.619 p99_us=120.263 p999_us=140.157 samples=1600 warmup=160 verify=1
[diag_v3_delay0_d16_qack_10_tenet_coro] loadavg1m=0.06 rc=0 qps=160871.441 p50_us=78.194 p99_us=129.315 p999_us=149.848 samples=1600 warmup=160 verify=1
[diag_v3_delay0_d16_qack_11_tenet] loadavg1m=0.06 rc=0 qps=165854.292 p50_us=78.184 p99_us=110.368 p999_us=115.723 samples=1600 warmup=160 verify=1
[diag_v1_delay500_d16_qack_0_legacy] loadavg1m=0.06 rc=0 qps=1703.738 p50_us=4864.414 p99_us=9434.435 p999_us=9510.971 samples=1600 warmup=160 verify=1
[diag_v1_delay500_d16_qack_1_tenet] loadavg1m=0.06 rc=0 qps=1718.269 p50_us=4790.872 p99_us=9355.576 p999_us=9415.139 samples=1600 warmup=160 verify=1
[diag_v1_delay500_d16_qack_2_tenet] loadavg1m=0.06 rc=0 qps=1723.227 p50_us=4836.205 p99_us=9317.348 p999_us=9394.141 samples=1600 warmup=160 verify=1
[diag_v1_delay500_d16_qack_3_legacy] loadavg1m=0.06 rc=0 qps=1704.489 p50_us=4780.400 p99_us=9427.556 p999_us=9463.639 samples=1600 warmup=160 verify=1
[diag_v1_delay500_d16_qack_4_legacy] loadavg1m=0.06 rc=0 qps=1699.734 p50_us=4860.524 p99_us=9479.346 p999_us=9617.318 samples=1600 warmup=160 verify=1
[diag_v1_delay500_d16_qack_5_tenet] loadavg1m=0.06 rc=0 qps=1720.030 p50_us=4823.461 p99_us=9342.773 p999_us=9413.415 samples=1600 warmup=160 verify=1
[diag_v1_delay500_d16_qack_6_tenet] loadavg1m=0.06 rc=0 qps=1717.181 p50_us=4875.116 p99_us=9351.596 p999_us=9601.312 samples=1600 warmup=160 verify=1
[diag_v1_delay500_d16_qack_7_legacy] loadavg1m=0.06 rc=0 qps=1706.130 p50_us=4880.075 p99_us=9413.221 p999_us=9603.479 samples=1600 warmup=160 verify=1
[diag_v1_delay500_d16_qack_8_legacy] loadavg1m=0.05 rc=0 qps=1692.825 p50_us=4876.980 p99_us=9522.994 p999_us=9588.327 samples=1600 warmup=160 verify=1
[diag_v1_delay500_d16_qack_9_tenet] loadavg1m=0.05 rc=0 qps=1714.006 p50_us=4826.639 p99_us=9402.507 p999_us=9516.919 samples=1600 warmup=160 verify=1
[diag_v1_delay500_d16_qack_10_tenet] loadavg1m=0.05 rc=0 qps=1714.013 p50_us=4825.377 p99_us=9378.411 p999_us=9467.371 samples=1600 warmup=160 verify=1
[diag_v1_delay500_d16_qack_11_legacy] loadavg1m=0.05 rc=0 qps=1712.118 p50_us=4764.726 p99_us=9360.458 p999_us=9467.205 samples=1600 warmup=160 verify=1
[diag_v3_delay500_d16_qack_0_tenet] loadavg1m=0.05 rc=0 qps=1721.026 p50_us=4769.743 p99_us=9329.087 p999_us=9425.628 samples=1600 warmup=160 verify=1
[diag_v3_delay500_d16_qack_1_tenet_coro] loadavg1m=0.05 rc=0 qps=1722.142 p50_us=4735.796 p99_us=9314.847 p999_us=9429.104 samples=1600 warmup=160 verify=1
[diag_v3_delay500_d16_qack_2_tenet_coro] loadavg1m=0.05 rc=0 qps=1718.338 p50_us=4743.523 p99_us=9344.227 p999_us=9381.611 samples=1600 warmup=160 verify=1
[diag_v3_delay500_d16_qack_3_tenet] loadavg1m=0.05 rc=0 qps=1708.634 p50_us=4834.499 p99_us=9426.722 p999_us=9529.260 samples=1600 warmup=160 verify=1
[diag_v3_delay500_d16_qack_4_tenet] loadavg1m=0.05 rc=0 qps=1724.642 p50_us=4747.387 p99_us=9304.053 p999_us=9349.177 samples=1600 warmup=160 verify=1
[diag_v3_delay500_d16_qack_5_tenet_coro] loadavg1m=0.04 rc=0 qps=1710.818 p50_us=4831.409 p99_us=9406.822 p999_us=9452.197 samples=1600 warmup=160 verify=1
[diag_v3_delay500_d16_qack_6_tenet_coro] loadavg1m=0.04 rc=0 qps=1717.094 p50_us=4806.833 p99_us=9371.054 p999_us=9431.999 samples=1600 warmup=160 verify=1
[diag_v3_delay500_d16_qack_7_tenet] loadavg1m=0.04 rc=0 qps=1722.133 p50_us=4752.823 p99_us=9316.561 p999_us=9389.657 samples=1600 warmup=160 verify=1
[diag_v3_delay500_d16_qack_8_tenet] loadavg1m=0.04 rc=0 qps=1711.949 p50_us=4849.767 p99_us=9403.165 p999_us=9501.468 samples=1600 warmup=160 verify=1
[diag_v3_delay500_d16_qack_9_tenet_coro] loadavg1m=0.04 rc=0 qps=1719.222 p50_us=4777.136 p99_us=9350.804 p999_us=9421.657 samples=1600 warmup=160 verify=1
[diag_v3_delay500_d16_qack_10_tenet_coro] loadavg1m=0.04 rc=0 qps=1710.863 p50_us=4800.638 p99_us=9407.437 p999_us=9501.506 samples=1600 warmup=160 verify=1
[diag_v3_delay500_d16_qack_11_tenet] loadavg1m=0.04 rc=0 qps=1724.539 p50_us=4733.808 p99_us=9302.255 p999_us=9344.261 samples=1600 warmup=160 verify=1
```
