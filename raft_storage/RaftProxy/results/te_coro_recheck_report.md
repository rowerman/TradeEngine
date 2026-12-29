# RaftProxy `RAFTPROXY_USE_TE_CORO` 优化后复测报告（F2.3）

对应 Batch 16（提交 `a59c0bf`：`te_rpc_awaiter.h` 单控制块捕获 + `RaftKV` 开启 `TCP_NODELAY`）之后的复测报告，对比基线报告 [te_coro_comparison_report.md](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/results/te_coro_comparison_report.md)。本轮仅采集测量与源码核查，**未修改任何生产 C++ 源码或头文件**。

## 1. 测试环境与编译参数

| 项目 | 参数 |
| :--- | :--- |
| CPU | Intel(R) Xeon(R) Gold 6330 CPU @ 2.00GHz（16 vCPU，4 socket × 4 core，1 thread/core） |
| 缓存 | L1d 512 KiB (×16) / L1i 512 KiB (×16) / L2 64 MiB (×16) / L3 64 MiB (×4) |
| 内存 | 15 GiB RAM，单 NUMA 节点（node0: 0-15） |
| 操作系统 | Linux `6.8.0-155-generic` x86_64（`uname -a` 实测） |
| 编译器 | `g++ (Ubuntu 13.3.0-6ubuntu2~24.04.2) 13.3.0` |
| 构建工具 | `cmake version 3.28.3`，C++20，`CXX_EXTENSIONS=OFF` |
| CMake 构建类型 | `Release`（`CMAKE_CXX_FLAGS_RELEASE=-O3 -DNDEBUG`，`RAFTPROXY_ENABLE_FULL_CLUSTER_TEST=OFF`） |
| `te::coro` 调度模式 | `TE_CORO_USE_TRAMPOLINE=0`（Release 默认，纯 C++20 对称转移） |
| 基准程序 | [coro_migration_bench.cc](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/tests/bench/coro_migration_bench.cc)（独立目标 `coro_migration_bench`，**未加入 `ctest`**） |
| 测量时宿主机负载 | 正式测量块 `loadavg 0.63/1.25/0.86`（1m/5m/15m 瞬时快照；第 3 块期间 1m 区间为 `0.63~0.69`；此前第 1/2 个确认块分别为 `2.84`、`1.05`，用于核对噪声） |

实测 CMakeCache 关键项：

```text
/tmp/te_f23_off/CMakeCache.txt:CMAKE_BUILD_TYPE:STRING=Release
/tmp/te_f23_off/CMakeCache.txt:CMAKE_CXX_FLAGS_RELEASE:STRING=-O3 -DNDEBUG
/tmp/te_f23_off/CMakeCache.txt:RAFTPROXY_USE_TE_CORO:BOOL=OFF
/tmp/te_f23_on/CMakeCache.txt:CMAKE_BUILD_TYPE:STRING=Release
/tmp/te_f23_on/CMakeCache.txt:CMAKE_CXX_FLAGS_RELEASE:STRING=-O3 -DNDEBUG
/tmp/te_f23_on/CMakeCache.txt:RAFTPROXY_USE_TE_CORO:BOOL=ON
```

自基线报告提交 `c8c85e6` 以来，基准涉及代码只有两处变更（`git diff --stat c8c85e6..HEAD` 核查）：

```text
 raft_storage/RaftKV/src/net/tcp_connection.cc      |  8 ++++-
 .../include/raftproxy/coro/te_rpc_awaiter.h        | 35 ++++++++++++++++++--------
```

## 2. 源码核查：控制块、SBO 与实际分配路径

### 2.1 `te_rpc_awaiter.h` 单控制块与 libstdc++ SBO 核查

- [te_rpc_awaiter.h](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/coro/te_rpc_awaiter.h#L90-L97) 新增 `RpcCallState { loop; cb; atomic<bool> completed; }`；[L105](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/coro/te_rpc_awaiter.h#L105) 用一次 `std::make_shared<RpcCallState>(loop, std::move(cb))` 将 `loop`、`cb`、`completed` 打包进同一个控制块，替代旧版单独的 `std::make_shared<std::atomic<bool>>`。
- `rpc_cb` lambda 捕获 [L106-L108](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/coro/te_rpc_awaiter.h#L106-L108) 仅为 `[state = std::move(state)]`。实测 `sizeof(capture) == 16`（x86_64 libstdc++ 下 `sizeof(std::shared_ptr) == 16`）。
- **但该捕获并未命中 libstdc++ 的 16B SBO**：`/usr/include/c++/13/bits/std_function.h` 的 `__stored_locally`（L124-L128）要求 `__is_location_invariant<_Functor>::value && sizeof(_Functor) <= _M_max_size(16) && ...`，而 `__is_location_invariant`（L69-L70）默认等于 `is_trivially_copyable<_Tp>`。捕获 `std::shared_ptr` 的 lambda 不是 trivially copyable。

宿主机 g++ 13.3 实测探针输出：

```text
sizeof(shared_ptr)=16 align=8 trivially_copyable=0
sizeof(function)=32 target_offset=-46380235719472 stored_inline=0   # shared_ptr 捕获：堆分配
trivial sizeof=4 offset=0 inline=1                                  # trivially copyable 捕获：命中 SBO

new capture sizeof=16 trivially_copyable=0
old capture sizeof=40 trivially_copyable=0
legacy capture sizeof=16 trivially_copyable=0
sizeof(RpcCallState)=32 sizeof(std::function)=32
legacy lambda [shared_ptr] sizeof=16 allocs=1
new te lambda [shared_ptr] sizeof=16 allocs=1
old te lambda [3 shared_ptr=40B] allocs=1
```

结论：

1. `RpcCallState` 确实是 `loop + cb + completed` 的**单一控制块**，但整个 RPC 适配层仍有 **2 个 shared 控制块**：`te::coro::CallbackState<T>`（[callback_awaiter.h L186](file:///home/hanwen/C++/TradeEngine/common/coro/include/te/coro/callback_awaiter.h#L186)）与 `RpcCallState`（[te_rpc_awaiter.h L105](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/coro/te_rpc_awaiter.h#L105)）。
2. 捕获虽为 16B，但因不满足 `is_trivially_copyable`，libstdc++ `std::function` 仍为 `rpc_cb` 做一次堆分配。[te_rpc_awaiter.h L102-L104](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/coro/te_rpc_awaiter.h#L102-L104) 注释中"fits in SBO"的结论在 libstdc++ 13.3 上不成立。
3. 同理，基线报告 §5.4 中"legacy_coro 仅捕获 `[state]` 16B 命中 SBO"也不准确：`[state]` 同样是 16B 的 `std::shared_ptr`（非 trivially copyable），同样触发一次 `std::function` 堆分配。Batch 16 前后 `std::function` 目标堆分配都各恰好 1 次（旧 40B / 新 16B）。

### 2.2 每次 RPC 的适配层堆分配（不含协程帧与 `RpcClient` 内部）

| 路径 | 状态/控制块分配 | 回调 `std::function` 目标 | 跨线程投递额外分配 | 合计 |
| :--- | :--- | :--- | :--- | ---: |
| `OFF` 同线程（legacy） | `std::make_shared<State>()`，[rpc_awaiter.h L54](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/storage_client/rpc_awaiter.h#L54)（1） | `[state]` 16B 非平凡，[rpc_awaiter.h L78-L84](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/storage_client/rpc_awaiter.h#L78-L84)（1） | 0 | **2** |
| `ON` Batch 16 前（同线程） | `CallbackState`（[callback_awaiter.h L186](file:///home/hanwen/C++/TradeEngine/common/coro/include/te/coro/callback_awaiter.h#L186)）+ `make_shared<atomic<bool>>`（2） | 旧 `[loop, cb, completed]` 40B 非平凡（1） | 0 | **3** |
| `ON` Batch 16 后（同线程，或 `loop == nullptr`） | `CallbackState + RpcCallState`（2） | `新 [state]` 16B 非平凡（1） | 0；`Completion direct` 在栈上构造（[L141-L142](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/coro/te_rpc_awaiter.h#L141-L142)） | **3** |
| `ON` Batch 16 后（跨线程，回调不在 `loop` 线程） | 同线程 3 项（3） | 同上 | `make_shared<Completion>`（[L125](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/coro/te_rpc_awaiter.h#L125)）（1）+ `EventLoopExecutor::Post(std::function<void()>)` 的 `[holder]` lambda `std::function` 目标（1，[event_loop_executor.h L32](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/coro/event_loop_executor.h#L32) / [event_loop_executor.cc L16-L20](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/src/coro/event_loop_executor.cc#L16-L20)） | **5** |

说明：

- 同线程或 `loop == nullptr` 时走 [te_rpc_awaiter.h L141-L142](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/coro/te_rpc_awaiter.h#L141-L142)，`Completion direct` 在栈上构造，不产生堆分配。
- 跨线程分支判定位于 [te_rpc_awaiter.h L121](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/coro/te_rpc_awaiter.h#L121)；成功投递后由 `EventLoopExecutor::Post` 经 `EventLoop::QueueInLoop`（[event_loop.cc L110-L118](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftKV/src/net/event_loop.cc#L110-L118)，`Functor = std::function<void()>`，移动入队不新增目标分配）回 loop 线程执行 `holder->Deliver()`；投递异常回退分支在 [L131-L137](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/coro/te_rpc_awaiter.h#L131-L137) 于回调线程直接恢复。
- `PendingRpcCompletion`（`Completion`）定义于 [te_rpc_awaiter.h L47-L66](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/coro/te_rpc_awaiter.h#L47-L66)；`RpcResponseCallback` 为 `std::function<void(Status, const RpcFrame&)>`（[rpc_client.h L24-L25](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftKV/include/raftkv/rpc/rpc_client.h#L24-L25)）。
- **净效果**：Batch 16 去掉了独立的 `atomic<bool>` 控制块，但新增了 `RpcCallState` 控制块；适配层堆分配次数保持 **3 次不变**（legacy 始终为 2 次，`te::coro` 仍多 1 次），仅 lambda 目标从 40B 缩到 16B，并多了一次 `state->` 成员间接寻址。
- 以上均不含公共开销：Task 协程帧、`RpcClientImpl::Call` 的序列化/`RpcFrame`/`RunInLoop` 队列 lambda/`pending_calls_` 哈希节点、定时器等，两端行为一致，未计入协程适配层归因。

### 2.3 基准场景实际覆盖的完成路径

- `rpc_c1` / `rpc_c16` / `rpc_c64`：[coro_migration_bench.cc L522-L566](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/tests/bench/coro_migration_bench.cc#L522-L566) 在**单 `EventLoop` 线程**上同时运行 `RpcServer` 与 `RpcClient`；`CoCall` 调用（[L481-L483](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/tests/bench/coro_migration_bench.cc#L481-L483)）在 `ON` 下走 [rpc_awaiter.h L15-L22](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/storage_client/rpc_awaiter.h#L15-L22) → `TeCoCall` 未传 `loop` → [te_rpc_awaiter.h L159](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/coro/te_rpc_awaiter.h#L159) 默认 `loop = nullptr`；[rpc_client.h L47-L49](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftKV/include/raftkv/rpc/rpc_client.h#L47-L49) 保证回调始终在 EventLoop 线程执行。因此三个 RPC 场景**仅覆盖同线程直通路径**（[te_rpc_awaiter.h L141-L142](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/coro/te_rpc_awaiter.h#L141-L142) / legacy [rpc_awaiter.h L78-L92](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/storage_client/rpc_awaiter.h#L78-L92) / [Complete() L109-L143](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/storage_client/rpc_awaiter.h#L109-L143)），**不触发** `state->loop != nullptr && !IsInLoopThread()` 分支，也**不会执行** `std::make_shared<Completion>`（L125）与 `EventLoopExecutor::Post`。
- `async_event_xthread`：[coro_migration_bench.cc L339-L431](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/tests/bench/coro_migration_bench.cc#L339-L431) 覆盖跨线程唤醒，但走的是 `AsyncEvent`（[executor.cc L69-L74](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/src/coro/executor.cc#L69-L74) 的 `te::coro::AsyncEvent` + `SwitchTo(executor_)`），与 `te_rpc_awaiter.h` 无关。
- 跨线程 RPC 回调路径仅由单元测试 [te_coro_adapter_test.cc L277](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/tests/unit/te_coro_adapter_test.cc#L277)（`CrossThreadCallbackResumesOnLoopThread`）覆盖；本轮实测数据中**没有**该路径的采样，对它的开销判断仅来自上面的源码级分配分析。

## 3. 可复现命令

```bash
# 1. 构建 Release OFF 与 ON
cmake -S raft_storage/RaftProxy -B /tmp/te_f23_off \
  -DCMAKE_BUILD_TYPE=Release \
  -DRAFTPROXY_USE_TE_CORO=OFF \
  -DRAFTPROXY_ENABLE_FULL_CLUSTER_TEST=OFF
cmake --build /tmp/te_f23_off -j$(nproc)

cmake -S raft_storage/RaftProxy -B /tmp/te_f23_on \
  -DCMAKE_BUILD_TYPE=Release \
  -DRAFTPROXY_USE_TE_CORO=ON \
  -DRAFTPROXY_ENABLE_FULL_CLUSTER_TEST=OFF
cmake --build /tmp/te_f23_on -j$(nproc)

# 2. 验证 ctest 全量通过且 coro_migration_bench 未纳入 ctest
! ctest --test-dir /tmp/te_f23_off -N | grep -q coro_migration_bench
! ctest --test-dir /tmp/te_f23_on  -N | grep -q coro_migration_bench
ctest --test-dir /tmp/te_f23_off --output-on-failure   # 22/22 Passed
ctest --test-dir /tmp/te_f23_on  --output-on-failure   # 23/23 Passed

# 3. 3 轮 ABBAAB 独立进程对比
python3 - <<'PY'
import subprocess, statistics, json
bins = {"OFF": "/tmp/te_f23_off/coro_migration_bench",
        "ON":  "/tmp/te_f23_on/coro_migration_bench"}
order = ["OFF", "ON", "ON", "OFF", "OFF", "ON"]
scenarios = [
    ["--mode", "nested",      "--nested-depth", "16", "--nested-iters", "50000", "--nested-warmup", "2000"],
    ["--mode", "nested",      "--nested-depth", "64", "--nested-iters", "20000", "--nested-warmup", "1000"],
    ["--mode", "when_all",    "--fan-out", "16", "--when-all-iters", "20000", "--when-all-warmup", "1000"],
    ["--mode", "when_all",    "--fan-out", "64", "--when-all-iters", "5000",  "--when-all-warmup", "500"],
    ["--mode", "async_event", "--event-iters", "20000", "--event-warmup", "2000"],
    ["--mode", "rpc",         "--rpc-concurrency", "1",  "--rpc-reqs", "20000", "--rpc-warmup", "2000"],
    ["--mode", "rpc",         "--rpc-concurrency", "16", "--rpc-reqs", "50000", "--rpc-warmup", "4000"],
    ["--mode", "rpc",         "--rpc-concurrency", "64", "--rpc-reqs", "50000", "--rpc-warmup", "6000"],
]
for cfg in order:
    for args in scenarios:
        print(cfg, subprocess.check_output([bins[cfg]] + args, text=True).strip())
PY

# 4. 清理临时目录
rm -rf /tmp/te_f23_off /tmp/te_f23_on
```

## 4. 实测对比数据（3 轮 ABBAAB 中位数）

> 说明：共执行 3 个独立 ABBAAB 块用于消除残留编译负载与宿主噪声影响；下表采用第 3 块（第 3 块期间 1m `loadavg 0.63~0.69`）的中位数与 `[min..max]`（3 次独立进程波动区间）。其余两块用于一致性核对，关键结论见 §5、§6。

### 4.1 协程嵌套切换与 `WhenAll` 扇出/扇入（单位：ns）

| 场景 | 后端 | 吞吐 (ops/s) `[min..max]` | 子操作/s | 变化 | P50 (ns) | P99 (ns) | P99.9 (ns) | Mean (ns) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `nested_d16` | `legacy_coro` | 1,388,165 `[1262360..1392303]` | 22.21M | 基线 | 658.00 | 693.00 | 4,035.04 | 672.21 |
| `nested_d16` | `te::coro` | 1,491,274 `[1437373..1569274]` | 23.86M | **+7.4%** | 612.00 (**-7.0%**) | 793.00 (**+14.4%**) | 4,055.00 (**+0.5%**) | 621.53 |
| `nested_d64` | `legacy_coro` | 353,486 `[345348..387809]` | 22.62M | 基线 | 2,523.00 | 5,778.02 | 12,738.03 | 2,772.63 |
| `nested_d64` | `te::coro` | 464,017 `[453021..473534]` | 29.70M | **+31.3%** | 2,078.00 (**-17.6%**) | 2,270.00 (**-60.7%**) | 7,802.04 (**-38.8%**) | 2,103.68 |
| `when_all_f16` | `legacy_coro` | 418,477 `[408405..419194]` | 6.70M | 基线 | 2,265.00 | 2,414.00 | 8,566.00 | 2,293.02 |
| `when_all_f16` | `te::coro` | 798,429 `[793745..800325]` | 12.77M | **+90.8%** | 1,176.00 (**-48.1%**) | 1,253.00 (**-48.1%**) | 6,488.00 (**-24.3%**) | 1,192.62 |
| `when_all_f64` | `legacy_coro` | 112,511 `[101750..113537]` | 7.20M | 基线 | 8,543.50 | 14,337.08 | 20,119.77 | 8,741.89 |
| `when_all_f64` | `te::coro` | 219,803 `[217981..222373]` | 14.07M | **+95.4%** | 4,354.00 (**-49.0%**) | 9,514.80 (**-33.6%**) | 13,242.16 (**-34.2%**) | 4,475.61 |

### 4.2 `AsyncEvent` 跨线程唤醒往返（单位：ns）

| 场景 | 后端 | 吞吐 (ops/s) `[min..max]` | 变化 | P50 (ns) | P99 (ns) | P99.9 (ns) | Mean (ns) | 活跃线程 |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `async_event_xthread` | `legacy_coro` | 108,306 `[102654..109293]` | 基线 | 7,465.00 | 14,572.03 | 17,515.03 | 7,446.61 | 2 |
| `async_event_xthread` | `te::coro` | 118,754 `[114223..119440]` | **+9.6%** | 7,310.00 (**-2.1%**) | 10,964.13 (**-24.8%**) | 14,246.03 (**-18.7%**) | 6,770.63 | 2 |

### 4.3 真实 loopback `RpcServer` + `RpcClient` 并发 `CoCall`（单位：µs）

| 场景 | 后端 | QPS (req/s) `[min..max]` | 变化 | P50 (µs) | P99 (µs) | P99.9 (µs) | Mean (µs) | 活跃线程 |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `rpc_c1` | `legacy_coro` | 68,585 `[67686..68701]` | 基线 | 14.27 | 20.60 | 23.52 | 14.48 | 1 |
| `rpc_c1` | `te::coro` | 65,515 `[64951..66245]` | **-4.5%** | 14.93 (**+4.6%**) | 21.72 (**+5.4%**) | 24.86 (**+5.7%**) | 15.17 | 1 |
| `rpc_c16` | `legacy_coro` | 86,589 `[86455..87707]` | 基线 | 180.67 | 205.51 | 225.63 | 184.66 | 1 |
| `rpc_c16` | `te::coro` | 84,747 `[84733..84781]` | **-2.1%** | 186.93 (**+3.5%**) | 195.91 (**-4.7%**) | 205.80 (**-8.8%**) | 188.67 | 1 |
| `rpc_c64` | `legacy_coro` | 92,252 `[90862..92763]` | 基线 | 692.70 | 712.86 | 804.01 | 693.05 | 1 |
| `rpc_c64` | `te::coro` | 88,381 `[80516..90350]` | **-4.2%** | 721.01 (**+4.1%**) | 798.92 (**+12.1%**) | 844.37 (**+5.0%**) | 723.41 | 1 |

### 4.4 内存占用对比（`VmRSS` / `VmHWM` / `ru_maxrss`）

| 场景 | `legacy_coro` `VmRSS` / `VmHWM` (KiB) | `te::coro` `VmRSS` / `VmHWM` (KiB) | 差异 (`ON - OFF`) | `delta` (KiB, OFF / ON) | `ru_maxrss` (KiB, OFF / ON) |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `nested_d16` | 5,628 / 5,628 | 5,688 / 5,688 | +60 | 524 / 524 | 13,184 / 13,184 |
| `nested_d64` | 5,452 / 5,452 | 5,452 / 5,452 | 0 | 292 / 292 | 13,184 / 13,184 |
| `when_all_f16` | 5,448 / 5,448 | 5,480 / 5,480 | +32 | 292 / 292 | 13,184 / 13,184 |
| `when_all_f64` | 5,324 / 5,324 | 5,264 / 5,264 | -60 | 168 / 168 | 13,184 / 13,184 |
| `async_event_xthread` | 5,976 / 5,976 | 5,924 / 5,924 | -52 | 824 / 760 | 13,184 / 13,184 |
| `rpc_c1` | 6,024 / 6,024 | 5,928 / 5,928 | -96 | 864 / 800 | 13,184 / 13,184 |
| `rpc_c16` | 6,180 / 6,180 | 6,272 / 6,272 | +92 | 1,048 / 1,052 | 13,184 / 13,184 |
| `rpc_c64` | 6,244 / 6,244 | 6,284 / 6,284 | +40 | 1,112 / 1,124 | 13,184 / 13,184 |

> 注：`ru_maxrss` 继续继承 `fork()` 前 Python 驱动进程的峰值水位（本块为 `13,184 KiB`），不反映子进程真实内存；以 `VmRSS` / `VmHWM` 为准，两端仍在 ±96 KiB 噪声范围内，无内存膨胀。

### 4.5 单元测试回归验证

| 构建配置 | `ctest` 结果 | 耗时 | 说明 |
| :--- | :--- | ---: | :--- |
| `Release` + `RAFTPROXY_USE_TE_CORO=OFF` | `22/22 Passed` | 1.83 s | `coro_migration_bench` 未纳入 `ctest`（`ctest -N` 匹配数为 0） |
| `Release` + `RAFTPROXY_USE_TE_CORO=ON` | `23/23 Passed` | 1.90 s | 含 `te_coro_adapter_test`；`coro_migration_bench` 未纳入 `ctest`（匹配数为 0） |

## 5. 与基线报告并排对比（Batch 16 是否缩小差距）

| 场景 | 基线吞吐 OFF / ON (ops/s) | 复测吞吐 OFF / ON (ops/s) | 基线 ON/OFF 吞吐差 | 复测 ON/OFF 吞吐差 | 基线 ON/OFF P50 差 | 复测 ON/OFF P50 差 |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `nested_d16` | 1,398,322 / 1,600,087 | 1,388,165 / 1,491,274 | +14.4% | +7.4% | -13.5% | -7.0% |
| `nested_d64` | 386,928 / 458,451 | 353,486 / 464,017 | +18.5% | +31.3% | -16.3% | -17.6% |
| `when_all_f16` | 426,522 / 778,969 | 418,477 / 798,429 | +82.6% | +90.8% | -45.1% | -48.1% |
| `when_all_f64` | 115,118 / 219,588 | 112,511 / 219,803 | +90.8% | +95.4% | -47.9% | -49.0% |
| `async_event_xthread` | 110,790 / 124,455 | 108,306 / 118,754 | +12.3% | +9.6% | -2.8% | -2.1% |
| `rpc_c1` | 66,550 / 65,657 | 68,585 / 65,515 | -1.3% | -4.5% | +2.4% | +4.6% |
| `rpc_c16` | 139,788 / 140,088 | 86,589 / 84,747 | +0.2% | -2.1% | +0.2% | +3.5% |
| `rpc_c64` | 165,886 / 162,374 | 92,252 / 88,381 | -2.1% | -4.2% | +2.4% | +4.1% |

结论：

- **Batch 16 未缩小 RPC 差距，SBO 优化未兑现**。源码核查表明 `[state]` 16B 捕获因非 trivially copyable 仍走 `std::function` 堆分配；适配层分配次数维持 `te::coro` 3 次 vs legacy 2 次（Batch 16 前也是 3 次）。复测中 `rpc_c1/c16/c64` 的 `te::coro` P50 仍高出 `+3.5%~+4.6%`，吞吐低 `-2.1%~-4.5%`（其余两个确认块中 P50 差也为 `+2.8%~+4.6%`，方向一致）。
- 纯协程路径收益保持：`nested_d64` +31.3%、`when_all_f16/f64` +90.8%/+95.4%、`async_event_xthread` +9.6%；`nested_d16` 本块 +7.4%（另两块为 +21.7%/+26.4%，受宿主噪声影响波动较大，但方向始终为 `te::coro` 更快）。
- **注意绝对 RPC 数值与基线不可直接横向比较**：基线之后 `a59c0bf` 在 [tcp_connection.cc L23-L25](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftKV/src/net/tcp_connection.cc#L23-L25) 全局开启了 `TCP_NODELAY`，显著改变了 loopback 并发 RPC 的吞吐/时延特性（见 §6）。但同一构建内 `OFF` 与 `ON` 的对比仍有效，且结论一致：`te::coro` 在 RPC 路径仍略慢。

## 6. 异常点、环境差异与归因边界

1. **40 ms TCP delayed-ACK 毛刺已消失**：基线报告中 `rpc_c16/c64` 的 `~40.5 ms` P99.9/max 毛刺在本轮全部场景中均未复现（本块 `rpc_c16` 最大单次时延 `335.19 µs`（`OFF` Run 3），P99.9 中位数 `OFF` `225.63 µs` / `ON` `205.80 µs`（最差单次 `328.99 µs`）；`rpc_c64` 最大单次时延 `1,549.19 µs`（`ON` Run 2），P99.9 中位数 `OFF` `804.01 µs` / `ON` `844.37 µs`（最差单次 `1,511.15 µs`））。原因即 `a59c0bf` 在 [tcp_connection.cc L23-L25](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftKV/src/net/tcp_connection.cc#L23-L25) 增加了 `TCP_NODELAY`。
2. **`TCP_NODELAY` 同时抬高并发 loopback 的每请求开销**：用仅存在于 `/tmp` 的 `LD_PRELOAD` 诊断库强制把 `setsockopt(TCP_NODELAY)` 置 0（**未修改任何源码**），对当前 `OFF` 二进制单次复测得到：`rpc_c16` QPS `131,725`、`rpc_c64` QPS `159,371`，同时 `max`/P99.9 重新出现 `~40.7~41.1 ms` 延迟尖刺。对比当前默认（`TCP_NODELAY=1`）的 `OFF` `rpc_c16` ~86.6k、`rpc_c64` ~92.3k，可见：开启 `TCP_NODELAY` 消除了 40 ms 尖刺，但每个小包独立成段使单 loop 线程的 syscall/事件开销增加，导致并发吞吐下降、P50 上升。该变化同时作用于 `OFF`/`ON`，属于基线后独立的网络配置变更，不应归因于协程后端。
3. **宿主噪声与尾延迟**：正式测量块仍有偶发调度抖动（如 `nested_d16` 某次 `max=76.87 µs`、`async_event_xthread` 某次 `max=113.05 µs`，`rpc_c1` 某次 `max=67.10 µs`），但均远小于 40 ms，且中位数/P99 稳定。三个 ABBAAB 块间 `async_event_xthread` 吞吐差在 `-3.5% / +7.0% / +9.6%` 间波动、`rpc_c64` 吞吐差在 `-4.6% / +3.1% / -4.2%` 间波动；因此对其小幅吞吐变化不宜过度解读，但 `rpc_*` 的 P50 方向在 3 个块中一致为 `te::coro` 更慢。
4. **归因边界**：实测的 `rpc_c1/c16/c64` 只覆盖同线程完成路径（[te_rpc_awaiter.h L141-L142](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/coro/te_rpc_awaiter.h#L141-L142)），`async_event_xthread` 走 `AsyncEvent` 而非 `te_rpc_awaiter.h`；跨线程 RPC 回调的 `std::make_shared<Completion>`（[L125](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/coro/te_rpc_awaiter.h#L125)）+ `Post` 的 `std::function` 目标分配（合计每次 RPC 5 次适配层堆分配，对比同线程 3 次、legacy 2 次）**仅来自源码级分析**，本基准未测到该路径，不能把其开销混入上表测量差值。

## 7. 结论与默认开关建议

- **复测结论**：`RAFTPROXY_USE_TE_CORO=ON` 在纯协程路径仍保持明显收益（`nested_d64` +31.3%、`when_all_f16/f64` +90.8%/+95.4%、`async_event_xthread` +9.6%），内存水位与线程数基本持平，单元测试全通过（OFF 22/22、ON 23/23）。但 `te_rpc_awaiter.h` 的 Batch 16 优化未实现预期的 libstdc++ SBO（16B 捕获因非 trivially copyable 仍堆分配，适配层分配 `ON` 3 次 vs `OFF` 2 次），且真实 RPC 路径实测 `te::coro` 仍慢于 legacy（`rpc_c1/c16/c64` P50 `+3.5%~+4.6%`、吞吐 `-2.1%~-4.5%`）。
- **默认开关建议：保持 `RAFTPROXY_USE_TE_CORO=OFF`**。理由严格基于实测：RPC 是代理对外核心链路，当前 `ON` 在同线程 RPC 上仍有可重复的 ~3.5-4.6% P50 回退与 2-4.5% 吞吐回退，且跨线程 RPC 路径（未在基准中覆盖）按源码分析还会额外增加 `make_shared<Completion>` 与 `Post` 的两次堆分配；在纯协程路径的收益未能抵消真实 RPC 链路回退且 SBO 前提不成立之前，不建议切换默认值。
- **若未来重启切换评估**：需要真正消除每 RPC 的 `std::function` 堆分配（例如为 `RpcResponseCallback` 提供 trivially-copyable 捕获/SBO 友好封装，或将 `CallbackState` 与 `RpcCallState` 合并为单一控制块，使 `ON` 适配层分配不超过 legacy 的 2 次），并针对跨线程 RPC 路径补充可测量的基准后再复测；`TCP_NODELAY` 的吞吐/尾延迟权衡应作为独立网络选项单独评估。

## 附录 A：第 3 块 ABBAAB 原始输出（48 个独立进程）

```text
[OFF] RESULT backend=legacy_coro scenario=nested_d16 iters=50000 elapsed_ms=39.61 ops_per_s=1262359.54 sub_ops_per_s=20197752.66 unit=ns mean=738.40 p50=648.00 p99=1535.01 p999=6295.05 min=602.00 max=76870.00 rss_kib=5736 rss_delta_kib=524 hwm_kib=5736 maxrss_kib=13056 threads=1
[OFF] RESULT backend=legacy_coro scenario=nested_d64 iters=20000 elapsed_ms=57.91 ops_per_s=345348.03 sub_ops_per_s=22102273.64 unit=ns mean=2835.95 p50=2523.00 p99=6107.00 p999=13042.01 min=2342.00 max=27003.00 rss_kib=5448 rss_delta_kib=292 hwm_kib=5448 maxrss_kib=13184 threads=1
[OFF] RESULT backend=legacy_coro scenario=when_all_f16 iters=20000 elapsed_ms=48.97 ops_per_s=408404.71 sub_ops_per_s=6534475.32 unit=ns mean=2347.14 p50=2286.00 p99=4329.09 p999=9401.05 min=2170.00 max=29314.00 rss_kib=5448 rss_delta_kib=292 hwm_kib=5448 maxrss_kib=13184 threads=1
[OFF] RESULT backend=legacy_coro scenario=when_all_f64 iters=5000 elapsed_ms=44.04 ops_per_s=113536.72 sub_ops_per_s=7266350.22 unit=ns mean=8659.96 p50=8543.50 p99=13583.07 p999=20119.77 min=8279.00 max=39808.00 rss_kib=5388 rss_delta_kib=168 hwm_kib=5388 maxrss_kib=13184 threads=1
[OFF] RESULT backend=legacy_coro scenario=async_event_xthread iters=20000 elapsed_ms=182.99 ops_per_s=109292.76 sub_ops_per_s=109292.76 unit=ns mean=7374.31 p50=7465.00 p99=11119.02 p999=14171.04 min=2084.00 max=113045.00 rss_kib=5984 rss_delta_kib=824 hwm_kib=5984 maxrss_kib=13184 threads=2
[OFF] RESULT backend=legacy_coro scenario=rpc_c1 iters=20000 elapsed_ms=291.12 ops_per_s=68700.82 sub_ops_per_s=68700.82 unit=us mean=14.45 p50=14.26 p99=20.53 p999=22.39 min=14.02 max=34.68 rss_kib=6024 rss_delta_kib=864 hwm_kib=6024 maxrss_kib=13184 threads=1
[OFF] RESULT backend=legacy_coro scenario=rpc_c16 iters=50000 elapsed_ms=570.08 ops_per_s=87706.92 sub_ops_per_s=87706.92 unit=us mean=182.31 p50=179.99 p99=205.51 p999=225.63 min=136.93 max=255.10 rss_kib=6184 rss_delta_kib=1048 hwm_kib=6184 maxrss_kib=13184 threads=1
[OFF] RESULT backend=legacy_coro scenario=rpc_c64 iters=50000 elapsed_ms=541.99 ops_per_s=92252.07 sub_ops_per_s=92252.07 unit=us mean=693.05 p50=692.70 p99=703.26 p999=804.01 min=403.26 max=902.67 rss_kib=6244 rss_delta_kib=1112 hwm_kib=6244 maxrss_kib=13184 threads=1
[ON] RESULT backend=te::coro scenario=nested_d16 iters=50000 elapsed_ms=34.79 ops_per_s=1437373.33 sub_ops_per_s=22997973.25 unit=ns mean=647.62 p50=640.00 p99=738.00 p999=3737.04 min=549.00 max=19086.00 rss_kib=5688 rss_delta_kib=524 hwm_kib=5688 maxrss_kib=13184 threads=1
[ON] RESULT backend=te::coro scenario=nested_d64 iters=20000 elapsed_ms=44.15 ops_per_s=453021.26 sub_ops_per_s=28993360.93 unit=ns mean=2155.72 p50=2138.00 p99=2271.00 p999=7865.09 min=2008.00 max=21727.00 rss_kib=5436 rss_delta_kib=292 hwm_kib=5436 maxrss_kib=13184 threads=1
[ON] RESULT backend=te::coro scenario=when_all_f16 iters=20000 elapsed_ms=24.99 ops_per_s=800324.93 sub_ops_per_s=12805198.91 unit=ns mean=1189.69 p50=1174.00 p99=1253.00 p999=6411.02 min=1122.00 max=22469.00 rss_kib=5504 rss_delta_kib=292 hwm_kib=5504 maxrss_kib=13184 threads=1
[ON] RESULT backend=te::coro scenario=when_all_f64 iters=5000 elapsed_ms=22.48 ops_per_s=222373.14 sub_ops_per_s=14231880.93 unit=ns mean=4426.15 p50=4354.00 p99=7825.61 p999=15220.23 min=4133.00 max=23178.00 rss_kib=5380 rss_delta_kib=168 hwm_kib=5380 maxrss_kib=13184 threads=1
[ON] RESULT backend=te::coro scenario=async_event_xthread iters=20000 elapsed_ms=167.45 ops_per_s=119439.73 sub_ops_per_s=119439.73 unit=ns mean=6717.53 p50=7373.00 p99=10964.13 p999=14246.03 min=4095.00 max=23394.00 rss_kib=5924 rss_delta_kib=824 hwm_kib=5924 maxrss_kib=13184 threads=2
[ON] RESULT backend=te::coro scenario=rpc_c1 iters=20000 elapsed_ms=307.92 ops_per_s=64951.23 sub_ops_per_s=64951.23 unit=us mean=15.29 p50=14.97 p99=24.12 p999=31.58 min=14.65 max=40.35 rss_kib=5992 rss_delta_kib=800 hwm_kib=5992 maxrss_kib=13184 threads=1
[ON] RESULT backend=te::coro scenario=rpc_c16 iters=50000 elapsed_ms=590.09 ops_per_s=84733.00 sub_ops_per_s=84733.00 unit=us mean=188.71 p50=186.41 p99=207.59 p999=238.42 min=118.24 max=304.48 rss_kib=6272 rss_delta_kib=1052 hwm_kib=6272 maxrss_kib=13184 threads=1
[ON] RESULT backend=te::coro scenario=rpc_c64 iters=50000 elapsed_ms=553.40 ops_per_s=90349.78 sub_ops_per_s=90349.78 unit=us mean=707.64 p50=707.48 p99=718.53 p999=772.59 min=423.64 max=787.81 rss_kib=6284 rss_delta_kib=1188 hwm_kib=6284 maxrss_kib=13184 threads=1
[ON] RESULT backend=te::coro scenario=nested_d16 iters=50000 elapsed_ms=33.53 ops_per_s=1491274.40 sub_ops_per_s=23860390.47 unit=ns mean=621.53 p50=612.00 p99=793.00 p999=4055.00 min=538.00 max=25021.00 rss_kib=5716 rss_delta_kib=524 hwm_kib=5716 maxrss_kib=13184 threads=1
[ON] RESULT backend=te::coro scenario=nested_d64 iters=20000 elapsed_ms=43.10 ops_per_s=464017.38 sub_ops_per_s=29697112.19 unit=ns mean=2103.68 p50=2078.00 p99=2270.00 p999=7802.04 min=1965.00 max=25504.00 rss_kib=5452 rss_delta_kib=292 hwm_kib=5452 maxrss_kib=13184 threads=1
[ON] RESULT backend=te::coro scenario=when_all_f16 iters=20000 elapsed_ms=25.05 ops_per_s=798429.23 sub_ops_per_s=12774867.75 unit=ns mean=1192.62 p50=1176.00 p99=1249.00 p999=6488.00 min=1123.00 max=31738.00 rss_kib=5324 rss_delta_kib=292 hwm_kib=5324 maxrss_kib=13184 threads=1
[ON] RESULT backend=te::coro scenario=when_all_f64 iters=5000 elapsed_ms=22.94 ops_per_s=217980.66 sub_ops_per_s=13950762.09 unit=ns mean=4516.14 p50=4392.00 p99=9514.80 p999=13242.16 min=4152.00 max=28328.00 rss_kib=5264 rss_delta_kib=168 hwm_kib=5264 maxrss_kib=13184 threads=1
[ON] RESULT backend=te::coro scenario=async_event_xthread iters=20000 elapsed_ms=175.10 ops_per_s=114223.48 sub_ops_per_s=114223.48 unit=ns mean=7067.66 p50=7310.00 p99=14729.01 p999=17820.19 min=2340.00 max=24649.00 rss_kib=5952 rss_delta_kib=760 hwm_kib=5952 maxrss_kib=13184 threads=2
[ON] RESULT backend=te::coro scenario=rpc_c1 iters=20000 elapsed_ms=301.91 ops_per_s=66245.15 sub_ops_per_s=66245.15 unit=us mean=14.97 p50=14.78 p99=21.23 p999=23.53 min=14.51 max=33.20 rss_kib=5928 rss_delta_kib=800 hwm_kib=5928 maxrss_kib=13184 threads=1
[ON] RESULT backend=te::coro scenario=rpc_c16 iters=50000 elapsed_ms=589.76 ops_per_s=84780.60 sub_ops_per_s=84780.60 unit=us mean=188.61 p50=186.93 p99=195.91 p999=204.96 min=116.04 max=238.75 rss_kib=6216 rss_delta_kib=1052 hwm_kib=6216 maxrss_kib=13184 threads=1
[ON] RESULT backend=te::coro scenario=rpc_c64 iters=50000 elapsed_ms=621.00 ops_per_s=80515.61 sub_ops_per_s=80515.61 unit=us mean=794.14 p50=732.38 p99=1256.12 p999=1511.15 min=419.55 max=1549.19 rss_kib=6304 rss_delta_kib=1124 hwm_kib=6304 maxrss_kib=13184 threads=1
[OFF] RESULT backend=legacy_coro scenario=nested_d16 iters=50000 elapsed_ms=36.02 ops_per_s=1388164.69 sub_ops_per_s=22210635.06 unit=ns mean=672.21 p50=658.00 p99=693.00 p999=3934.01 min=608.00 max=24245.00 rss_kib=5624 rss_delta_kib=524 hwm_kib=5624 maxrss_kib=13184 threads=1
[OFF] RESULT backend=legacy_coro scenario=nested_d64 iters=20000 elapsed_ms=51.57 ops_per_s=387808.68 sub_ops_per_s=24819755.25 unit=ns mean=2527.01 p50=2506.00 p99=2618.01 p999=8686.01 min=2332.00 max=28583.00 rss_kib=5504 rss_delta_kib=292 hwm_kib=5504 maxrss_kib=13184 threads=1
[OFF] RESULT backend=legacy_coro scenario=when_all_f16 iters=20000 elapsed_ms=47.71 ops_per_s=419193.78 sub_ops_per_s=6707100.42 unit=ns mean=2288.71 p50=2261.00 p99=2403.00 p999=8115.09 min=2149.00 max=24266.00 rss_kib=5508 rss_delta_kib=356 hwm_kib=5508 maxrss_kib=13184 threads=1
[OFF] RESULT backend=legacy_coro scenario=when_all_f64 iters=5000 elapsed_ms=44.44 ops_per_s=112511.12 sub_ops_per_s=7200711.65 unit=ns mean=8741.89 p50=8594.00 p99=14337.08 p999=18003.26 min=8305.00 max=33030.00 rss_kib=5252 rss_delta_kib=168 hwm_kib=5252 maxrss_kib=13184 threads=1
[OFF] RESULT backend=legacy_coro scenario=async_event_xthread iters=20000 elapsed_ms=184.66 ops_per_s=108305.69 sub_ops_per_s=108305.69 unit=ns mean=7446.61 p50=7299.00 p99=14572.03 p999=17515.03 min=4002.00 max=21738.00 rss_kib=5976 rss_delta_kib=824 hwm_kib=5976 maxrss_kib=13184 threads=2
[OFF] RESULT backend=legacy_coro scenario=rpc_c1 iters=20000 elapsed_ms=295.48 ops_per_s=67685.73 sub_ops_per_s=67685.73 unit=us mean=14.67 p50=14.47 p99=20.60 p999=23.52 min=14.15 max=48.84 rss_kib=6024 rss_delta_kib=864 hwm_kib=6024 maxrss_kib=13184 threads=1
[OFF] RESULT backend=legacy_coro scenario=rpc_c16 iters=50000 elapsed_ms=577.44 ops_per_s=86588.76 sub_ops_per_s=86588.76 unit=us mean=184.66 p50=182.88 p99=193.49 p999=214.42 min=113.48 max=268.89 rss_kib=6168 rss_delta_kib=1048 hwm_kib=6168 maxrss_kib=13184 threads=1
[OFF] RESULT backend=legacy_coro scenario=rpc_c64 iters=50000 elapsed_ms=550.28 ops_per_s=90862.28 sub_ops_per_s=90862.28 unit=us mean=703.67 p50=700.95 p99=796.21 p999=847.90 min=397.85 max=856.01 rss_kib=6272 rss_delta_kib=1112 hwm_kib=6272 maxrss_kib=13184 threads=1
[OFF] RESULT backend=legacy_coro scenario=nested_d16 iters=50000 elapsed_ms=35.91 ops_per_s=1392302.62 sub_ops_per_s=22276841.94 unit=ns mean=670.49 p50=658.00 p99=692.00 p999=4035.04 min=612.00 max=26224.00 rss_kib=5628 rss_delta_kib=524 hwm_kib=5628 maxrss_kib=13184 threads=1
[OFF] RESULT backend=legacy_coro scenario=nested_d64 iters=20000 elapsed_ms=56.58 ops_per_s=353486.29 sub_ops_per_s=22623122.81 unit=ns mean=2772.63 p50=2543.00 p99=5778.02 p999=12738.03 min=2361.00 max=30844.00 rss_kib=5452 rss_delta_kib=292 hwm_kib=5452 maxrss_kib=13184 threads=1
[OFF] RESULT backend=legacy_coro scenario=when_all_f16 iters=20000 elapsed_ms=47.79 ops_per_s=418477.49 sub_ops_per_s=6695639.82 unit=ns mean=2293.02 p50=2265.00 p99=2414.00 p999=8566.00 min=2154.00 max=30665.00 rss_kib=5444 rss_delta_kib=292 hwm_kib=5444 maxrss_kib=13184 threads=1
[OFF] RESULT backend=legacy_coro scenario=when_all_f64 iters=5000 elapsed_ms=49.14 ops_per_s=101750.26 sub_ops_per_s=6512016.72 unit=ns mean=9666.74 p50=8520.00 p99=19640.44 p999=28796.26 min=8212.00 max=35145.00 rss_kib=5324 rss_delta_kib=168 hwm_kib=5324 maxrss_kib=13184 threads=1
[OFF] RESULT backend=legacy_coro scenario=async_event_xthread iters=20000 elapsed_ms=194.83 ops_per_s=102653.91 sub_ops_per_s=102653.91 unit=ns mean=7953.77 p50=7471.00 p99=14806.00 p999=18358.14 min=4112.00 max=24670.00 rss_kib=5924 rss_delta_kib=824 hwm_kib=5924 maxrss_kib=13184 threads=2
[OFF] RESULT backend=legacy_coro scenario=rpc_c1 iters=20000 elapsed_ms=291.61 ops_per_s=68584.60 sub_ops_per_s=68584.60 unit=us mean=14.48 p50=14.27 p99=20.65 p999=23.87 min=14.03 max=67.10 rss_kib=5956 rss_delta_kib=800 hwm_kib=5956 maxrss_kib=13184 threads=1
[OFF] RESULT backend=legacy_coro scenario=rpc_c16 iters=50000 elapsed_ms=578.34 ops_per_s=86455.01 sub_ops_per_s=86455.01 unit=us mean=184.95 p50=180.67 p99=275.78 p999=328.99 min=118.35 max=335.19 rss_kib=6180 rss_delta_kib=1052 hwm_kib=6180 maxrss_kib=13184 threads=1
[OFF] RESULT backend=legacy_coro scenario=rpc_c64 iters=50000 elapsed_ms=539.01 ops_per_s=92763.18 sub_ops_per_s=92763.18 unit=us mean=689.24 p50=688.50 p99=712.86 p999=760.13 min=404.72 max=825.22 rss_kib=6220 rss_delta_kib=1112 hwm_kib=6220 maxrss_kib=13184 threads=1
[ON] RESULT backend=te::coro scenario=nested_d16 iters=50000 elapsed_ms=31.86 ops_per_s=1569273.87 sub_ops_per_s=25108381.90 unit=ns mean=587.37 p50=568.00 p99=1041.00 p999=5808.03 min=538.00 max=25660.00 rss_kib=5648 rss_delta_kib=524 hwm_kib=5648 maxrss_kib=13184 threads=1
[ON] RESULT backend=te::coro scenario=nested_d64 iters=20000 elapsed_ms=42.24 ops_per_s=473533.77 sub_ops_per_s=30306161.37 unit=ns mean=2060.45 p50=2028.00 p99=2199.00 p999=7467.02 min=1961.00 max=25793.00 rss_kib=5512 rss_delta_kib=292 hwm_kib=5512 maxrss_kib=13184 threads=1
[ON] RESULT backend=te::coro scenario=when_all_f16 iters=20000 elapsed_ms=25.20 ops_per_s=793745.35 sub_ops_per_s=12699925.60 unit=ns mean=1198.95 p50=1184.00 p99=1259.00 p999=6867.10 min=1129.00 max=23950.00 rss_kib=5480 rss_delta_kib=292 hwm_kib=5480 maxrss_kib=13184 threads=1
[ON] RESULT backend=te::coro scenario=when_all_f64 iters=5000 elapsed_ms=22.75 ops_per_s=219803.45 sub_ops_per_s=14067420.57 unit=ns mean=4475.61 p50=4328.00 p99=9775.26 p999=12297.73 min=4115.00 max=33260.00 rss_kib=5164 rss_delta_kib=168 hwm_kib=5164 maxrss_kib=13184 threads=1
[ON] RESULT backend=te::coro scenario=async_event_xthread iters=20000 elapsed_ms=168.41 ops_per_s=118754.50 sub_ops_per_s=118754.50 unit=ns mean=6770.63 p50=7248.00 p99=10695.05 p999=13193.01 min=4007.00 max=21284.00 rss_kib=5872 rss_delta_kib=760 hwm_kib=5872 maxrss_kib=13184 threads=2
[ON] RESULT backend=te::coro scenario=rpc_c1 iters=20000 elapsed_ms=305.27 ops_per_s=65515.09 sub_ops_per_s=65515.09 unit=us mean=15.17 p50=14.93 p99=21.72 p999=24.86 min=14.63 max=40.08 rss_kib=5908 rss_delta_kib=800 hwm_kib=5908 maxrss_kib=13184 threads=1
[ON] RESULT backend=te::coro scenario=rpc_c16 iters=50000 elapsed_ms=589.99 ops_per_s=84746.63 sub_ops_per_s=84746.63 unit=us mean=188.67 p50=187.28 p99=195.82 p999=205.80 min=122.36 max=227.51 rss_kib=6272 rss_delta_kib=1052 hwm_kib=6272 maxrss_kib=13184 threads=1
[ON] RESULT backend=te::coro scenario=rpc_c64 iters=50000 elapsed_ms=565.73 ops_per_s=88381.45 sub_ops_per_s=88381.45 unit=us mean=723.41 p50=721.01 p99=798.92 p999=844.37 min=423.62 max=855.37 rss_kib=6272 rss_delta_kib=1124 hwm_kib=6272 maxrss_kib=13184 threads=1
```
