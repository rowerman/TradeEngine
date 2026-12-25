# RaftProxy 协程框架迁移前后并发性能对比报告（`legacy_coro` vs `te::coro`）

对应 `refine/20261225` **Phase 3 / I3.3**：在相同硬件、编译器、协程调用代码与并发参数下，对比 `raft_storage/RaftProxy` 原自研协程（`RAFTPROXY_USE_TE_CORO=OFF`）与接入 `common/coro`（`RAFTPROXY_USE_TE_CORO=ON`）后的吞吐、P50/P99/P99.9 延迟、内存占用（`VmRSS` / `VmHWM` / `ru_maxrss`）及线程数差异。

## 1. 测试环境与编译参数

| 项目 | 参数 |
| :--- | :--- |
| CPU | Intel(R) Xeon(R) Gold 6330 CPU @ 2.00GHz（16 vCPU，4 socket × 4 core，1 thread/core） |
| 缓存 | L1d 512 KiB (×16) / L1i 512 KiB (×16) / L2 64 MiB (×16) / L3 64 MiB (×4) |
| 内存 | 15 GiB RAM（14 GiB 可用），单 NUMA 节点 |
| 操作系统 | Linux `6.8.0-155-generic` x86_64 |
| 编译器 | `g++ (Ubuntu 13.3.0-6ubuntu2~24.04.2) 13.3.0` |
| 构建工具 | `cmake 3.28.3`，C++20，`CXX_EXTENSIONS=OFF` |
| CMake 构建类型 | `Release`（`-O3 -DNDEBUG`，`-Wall -Wextra -Wpedantic`；`RAFTPROXY_ENABLE_FULL_CLUSTER_TEST=OFF`） |
| `te::coro` 调度模式 | `Release` 下未开启 ASan/TSan，`TE_CORO_USE_TRAMPOLINE=0`（纯 C++20 对称转移） |
| 基准程序 | [coro_migration_bench.cc](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/tests/bench/coro_migration_bench.cc)（独立可执行目标 `coro_migration_bench`，**未加入 `ctest`**） |

## 2. 基准场景与测量设计

`coro_migration_bench.cc` 仅 `#include` `raftproxy` 公开头文件（`task.h`、`when_all.h`、`executor.h`、`rpc_awaiter.h`），**同一套测量逻辑**在 `OFF` 与 `ON` 两种配置下编译运行：

1. **协程嵌套切换（`nested_d16` / `nested_d64`）**：
   - 递归调用 `Task<int64_t> NestedChain(depth)`，顶层统一通过 `DriveTask(...)` + `Resume()` + `Result()` 驱动。
   - `nested_d16`：预热 2,000 次，测量 50,000 次；`nested_d64`：预热 1,000 次，测量 20,000 次；校验总和防止死代码消除。
2. **`WhenAll` 扇出/扇入（`when_all_f16` / `when_all_f64`）**：
   - 每批构造 `fan_out` 个 `Task<int64_t> LeafTask(j)` 并通过 `WhenAll(std::move(tasks))` 汇总校验。
   - `when_all_f16`：预热 1,000 批，测量 20,000 批；`when_all_f64`：预热 500 批，测量 5,000 批。
3. **`AsyncEvent` 跨线程唤醒往返（`async_event_xthread`）**：
   - 独立 `LoopThread` 运行 `raftkv::EventLoop`，等待协程每次执行 `event.Reset()` → `loop->QueueInLoop([&]{ ready_seq.store(i); })` → `co_await event.Wait()`，确保主线程调用 `event.Notify()` 时等待协程**必定已挂起**在 `AsyncEvent` 内；恢复后断言仍在 `EventLoop` 线程执行。
   - 预热 2,000 次，测量 20,000 次端到端跨线程唤醒 RTT（ns）。
4. **真实 loopback `RpcServer` + `RpcClient` 并发 `CoCall` 往返（`rpc_c1` / `rpc_c16` / `rpc_c64`）**：
   - 单 `EventLoop` 上启动回环 `RpcServer`（`127.0.0.1:0`，同步返回 64B `KvGetResponse`）与 `RpcClient`，并发 `concurrency` 个 worker 协程持续通过 `CoCall` 发起点查 RPC。
   - `rpc_c1`：预热 2,000，测量 20,000；`rpc_c16`：预热 4,000，测量 50,000；`rpc_c64`：预热 6,000，测量 50,000。
   - 全部用例 `error_count == 0` 且校验响应状态与 64B 载荷一致。
5. **采样方式**：每个场景以**独立进程**按 **3 轮 ABBAAB 交替执行**（`OFF, ON, ON, OFF, OFF, ON`），报告中位数及 `[min..max]` 波动区间。

## 3. 可复现命令

```bash
# 1. 构建 Release OFF 与 ON
cmake -S raft_storage/RaftProxy -B /tmp/te_i33_off \
  -DCMAKE_BUILD_TYPE=Release \
  -DRAFTPROXY_USE_TE_CORO=OFF \
  -DRAFTPROXY_ENABLE_FULL_CLUSTER_TEST=OFF
cmake --build /tmp/te_i33_off -j$(nproc)

cmake -S raft_storage/RaftProxy -B /tmp/te_i33_on \
  -DCMAKE_BUILD_TYPE=Release \
  -DRAFTPROXY_USE_TE_CORO=ON \
  -DRAFTPROXY_ENABLE_FULL_CLUSTER_TEST=OFF
cmake --build /tmp/te_i33_on -j$(nproc)

# 2. 验证 ctest 全量通过且 coro_migration_bench 未纳入 ctest
! ctest --test-dir /tmp/te_i33_off -N | grep -q coro_migration_bench
! ctest --test-dir /tmp/te_i33_on  -N | grep -q coro_migration_bench
ctest --test-dir /tmp/te_i33_off --output-on-failure   # 21/21 Passed
ctest --test-dir /tmp/te_i33_on  --output-on-failure   # 22/22 Passed

# 3. 3 轮 ABBAAB 独立进程对比
python3 - <<'PY'
import subprocess, statistics, collections
bins = {"OFF": "/tmp/te_i33_off/coro_migration_bench",
        "ON":  "/tmp/te_i33_on/coro_migration_bench"}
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
rm -rf /tmp/te_i33_off /tmp/te_i33_on
```

## 4. 实测对比数据（3 轮 ABBAAB 中位数）

### 4.1 协程嵌套切换与 `WhenAll` 扇出/扇入（单位：ns）

| 场景 | 后端 | 吞吐 (ops/s) `[min..max]` | 子操作/s | 变化 | P50 (ns) | P99 (ns) | P99.9 (ns) | Mean (ns) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `nested_d16` | `legacy_coro` | 1,398,322 `[1388979..1401185]` | 22.37M | 基线 | 660.00 | 690.00 | 3,792.01 | 667.07 |
| `nested_d16` | `te::coro` | 1,600,087 `[1581651..1601578]` | 25.60M | **+14.4%** | 571.00 (**-13.5%**) | 624.00 (**-9.6%**) | 3,446.00 (**-9.1%**) | 576.33 |
| `nested_d64` | `legacy_coro` | 386,928 `[384772..389489]` | 24.76M | 基线 | 2,512.00 | 2,624.00 | 8,107.04 | 2,535.52 |
| `nested_d64` | `te::coro` | 458,451 `[447702..470622]` | 29.34M | **+18.5%** | 2,103.00 (**-16.3%**) | 2,281.00 (**-13.1%**) | 7,672.03 (**-5.4%**) | 2,132.26 |
| `when_all_f16` | `legacy_coro` | 426,522 `[424721..433299]` | 6.82M | 基线 | 2,202.00 | 2,345.00 | 7,852.01 | 2,253.82 |
| `when_all_f16` | `te::coro` | 778,969 `[765639..780882]` | 12.46M | **+82.6%** | 1,208.00 (**-45.1%**) | 1,291.01 (**-44.9%**) | 6,427.08 (**-18.1%**) | 1,225.28 |
| `when_all_f64` | `legacy_coro` | 115,118 `[113834..115982]` | 7.37M | 基线 | 8,460.00 | 13,382.07 | 15,997.06 | 8,550.17 |
| `when_all_f64` | `te::coro` | 219,588 `[214432..220725]` | 14.05M | **+90.8%** | 4,405.00 (**-47.9%**) | 7,354.20 (**-45.0%**) | 11,988.32 (**-25.1%**) | 4,478.68 |

### 4.2 `AsyncEvent` 跨线程唤醒往返（单位：ns）

| 场景 | 后端 | 吞吐 (ops/s) `[min..max]` | 变化 | P50 (ns) | P99 (ns) | P99.9 (ns) | Mean (ns) | 活跃线程 |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `async_event_xthread` | `legacy_coro` | 110,790 `[110230..111867]` | 基线 | 7,374.00 | 10,313.05 | 12,647.01 | 7,339.71 | 2 |
| `async_event_xthread` | `te::coro` | 124,455 `[118659..129016]` | **+12.3%** | 7,167.00 (**-2.8%**) | 10,594.10 (**+2.7%**) | 13,571.26 (**+7.3%**) | 6,383.44 | 2 |

### 4.3 真实 loopback `RpcServer` + `RpcClient` 并发 `CoCall`（单位：µs）

| 场景 | 后端 | QPS (req/s) `[min..max]` | 变化 | P50 (µs) | P99 (µs) | P99.9 (µs) | Mean (µs) | 活跃线程 |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `rpc_c1` | `legacy_coro` | 66,550 `[66365..67081]` | 基线 | 14.51 | 22.68 | 27.49 | 14.92 | 1 |
| `rpc_c1` | `te::coro` | 65,657 `[65378..66396]` | **-1.3%** | 14.86 (**+2.4%**) | 21.23 (**-6.4%**) | 24.26 (**-11.7%**) | 15.11 | 1 |
| `rpc_c16` | `legacy_coro` | 139,788 `[138695..141027]` | 基线 | 99.91 | 117.81 | 133.98 | 112.74 | 1 |
| `rpc_c16` | `te::coro` | 140,088 `[138823..140347]` | **+0.2%** | 100.11 (**+0.2%**) | 107.93 (**-8.4%**) | 111.02 (**-17.1%**) | 112.49 | 1 |
| `rpc_c64` | `legacy_coro` | 165,886 `[165709..166835]` | 基线 | 333.44 | 359.18 | 40,501.49* | 383.79 | 1 |
| `rpc_c64` | `te::coro` | 162,374 `[162236..163744]` | **-2.1%** | 341.46 (**+2.4%**) | 365.18 (**+1.7%**) | 40,581.02* (**+0.2%**) | 392.14 | 1 |

> \* **`rpc_c64` 的 ~40.5 ms P99.9 毛刺**：经源码检索，`raft_storage/RaftKV/src/net/` 中未设置 `TCP_NODELAY`，该毛刺在 `OFF`（`40,501 µs`）与 `ON`（`40,581 µs`）下完全一致（`rpc_c16` 的 `max` 同样为 `~40.3 ms`），系 Linux TCP delayed-ACK（40 ms 定时器）所致，与协程后端无关。

### 4.4 内存占用对比（`VmRSS` / `VmHWM` / `ru_maxrss`）

| 场景 | `legacy_coro` `VmRSS` / `VmHWM` (KiB) | `te::coro` `VmRSS` / `VmHWM` (KiB) | 差异 (`ON - OFF`) | `delta` (KiB, OFF / ON) | `ru_maxrss` (KiB, OFF / ON) |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `nested_d16` | 5,644 / 5,644 | 5,684 / 5,684 | +40 | 524 / 524 | 12,928 / 12,928 |
| `nested_d64` | 5,392 / 5,392 | 5,412 / 5,412 | +20 | 292 / 292 | 12,928 / 12,928 |
| `when_all_f16` | 5,480 / 5,480 | 5,416 / 5,416 | -64 | 292 / 292 | 12,928 / 12,928 |
| `when_all_f64` | 5,328 / 5,328 | 5,328 / 5,328 | 0 | 168 / 168 | 12,928 / 12,928 |
| `async_event_xthread` | 5,916 / 5,916 | 5,960 / 5,960 | +44 | 760 / 800 | 12,928 / 12,928 |
| `rpc_c1` | 6,020 / 6,020 | 5,924 / 5,924 | -96 | 800 / 800 | 12,928 / 12,928 |
| `rpc_c16` | 6,256 / 6,256 | 6,176 / 6,176 | -80 | 1,048 / 1,052 | 12,928 / 12,928 |
| `rpc_c64` | 6,272 / 6,272 | 6,348 / 6,348 | +76 | 1,112 / 1,124 | 12,928 / 12,928 |

> 注：Linux 下 `getrusage(RUSAGE_SELF).ru_maxrss` 会继承 `fork()` 前父进程（此处为 Python 驱动脚本 `12,928 KiB`）的峰值水位，因此各场景均显示 `12,928 KiB`；进程自身真实内存水位以 `/proc/self/status` 的 `VmRSS` / `VmHWM` 为准。整体来看，`OFF` 与 `ON` 内存占用基本持平（差异在 `-96..+76 KiB` 噪音范围内），无内存膨胀或泄漏。

### 4.5 单元测试回归验证

| 构建配置 | `ctest` 结果 | 耗时 | 说明 |
| :--- | :--- | ---: | :--- |
| `Release` + `RAFTPROXY_USE_TE_CORO=OFF` | `21/21 Passed` | 1.65 s | `coro_migration_bench` 未纳入 `ctest` |
| `Release` + `RAFTPROXY_USE_TE_CORO=ON` | `22/22 Passed` | 1.77 s | 含新增 `te_coro_adapter_test`；`coro_migration_bench` 未纳入 `ctest` |

## 5. 性能差异来源分析（基于源码核查）

1. **嵌套 `co_await`（`te::coro` 快 +14.4% ~ +18.5%）**
   - `legacy_coro`（[task.h](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/coro/task.h)）：`ResumeCoroutine()` 每次在栈上创建 `std::vector<std::coroutine_handle<>> pending` 并改写 `thread_local current_task_dispatch_queue`，每次 `await_suspend` / `final_suspend` 都退化为 `push_back` + 返回 `noop_coroutine()` 的间接调度（超过初始容量还会触发堆分配）。
   - `te::coro`（[common/coro/include/te/coro/task.h](file:///home/hanwen/C++/TradeEngine/common/coro/include/te/coro/task.h)）：在 `Release -O3` 下 `TE_CORO_USE_TRAMPOLINE=0`，`Trampoline::Transfer` 直接退化为纯 C++20 对称转移（`return target`），零 `thread_local`、零 `std::vector` 队列开销。（注：`ON` 下 `DriveTask` 额外包了一层 `TaskDriver<T>` 协程帧，对该侧属于保守偏差，仍跑出显著领先。）
2. **`WhenAll` 扇出/扇入（`te::coro` 快 +82.6% ~ +90.8%，P50/P99 降幅 45%~48%）**
   - `legacy_coro`（[when_all.h](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/coro/when_all.h)）：每批额外分配 `std::shared_ptr<WhenAllState<T>>`（内含 `std::mutex`、`vector<optional<T>>`、`vector<exception_ptr>`），每个子任务通过 `RunOne` 协程加解锁 `mutex_` 多次，且 `runner.Resume()` 每次重建 `TaskDispatchQueue`。
   - `te::coro`（[common/coro/include/te/coro/when_all.h](file:///home/hanwen/C++/TradeEngine/common/coro/include/te/coro/when_all.h)）：`WhenAllVectorAwaiter` 内嵌于父协程帧中，**零 `shared_ptr`、零 `mutex`**，仅靠单个 `std::atomic<size_t> remaining(N+1)` 完成无锁同步，子协程 `WhenAllChildTask` 在 `FinalAwaiter` 自销毁。
3. **`AsyncEvent` 跨线程唤醒（`te::coro` 吞吐 +12.3%，Mean -13.0%，P50 -2.8%，P99/P99.9 +2.7%/+7.3%）**
   - `te::coro::AsyncEvent` 采用无锁侵入式单链表（`std::atomic<void*> state_`），消除了 `legacy_coro` 中 `Wait()` 两次加解锁 + `Notify()` 加锁换出 `vector` 的开销，且 `Reset()` 为单次原子 CAS。
   - 尾部略高（P99 +0.28 µs / P99.9 +0.92 µs）源于 `RaftProxy` 包装层 [executor.cc](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/src/coro/executor.cc#L68-L73) 的 `AsyncEvent::Wait()`：在 `Notify()` 线程内唤醒 `Wait()` 后检查 `!executor_.IsInExecutorThread()`，再 `co_await te::coro::SwitchTo(executor_)` 投递 `std::function<void()>` 回 `EventLoop`，相比 `legacy_coro` 直接 `QueueInLoop([handle]{...})` 多了一次线程间协程恢复与包装开销。
4. **真实 loopback `CoCall`（基本持平：-2.1% ~ +0.2%，`rpc_c16` P99/P99.9 反而下降 8.4%/17.1%）**
   - TCP + Protobuf 序列化占了 ~14 µs 单次 RTT 的绝大部分，协程层差异被网络栈摊薄至 0.35 µs 以内（`c1` P50: `14.51` vs `14.86 µs`）。
   - `te::coro` 侧 `rpc_c1` / `rpc_c64` 略慢 ~1.3%~2.1% 的直接原因位于 [te_rpc_awaiter.h](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/coro/te_rpc_awaiter.h#L93)：`MakeTeRpcAwaiter` 在 `te::coro::FromCallback` 内部已分配 `std::make_shared<CallbackState<T>>` 的基础上，又额外执行了一次 `std::make_shared<std::atomic<bool>>(false)`（`completed`）；同时 `rpc_cb` lambda 捕获 `[loop, cb, completed]` 共 **40B**（两个 `shared_ptr` + 一个指针），超出 libstdc++ `std::function` 16B SBO（`legacy_coro` 仅捕获 `[state]` 16B 命中 SBO），造成**每 RPC 多出 2 次堆分配与 1 次原子 `exchange`**（同线程快路径下 `Completion direct` 在栈上构造，不分配堆）。

## 6. 结论与优化建议

- **迁移收益明确**：在纯协程调度路径上，`te::coro` 全面领先 `legacy_coro`（嵌套切换 **+14.4%~18.5%**、`WhenAll` **+82.6%~90.8%**、`AsyncEvent` 平均吞吐 **+12.3%**），内存水位与线程数基本持平；在真实 RPC 往返路径上整体持平（`-2.1% ~ +0.2%`），`rpc_c16` 尾延迟更低。
- **建议保留默认 `OFF` 或修复以下两处小瓶颈后再评估切默认 `ON`**：
  1. **消除 `MakeTeRpcAwaiter` 的冗余堆分配**（[te_rpc_awaiter.h](file:///home/hanwen/C++/TradeEngine/raft_storage/RaftProxy/include/raftproxy/coro/te_rpc_awaiter.h#L93)）：若在 `common/coro` 中给 `Callback` 提供轻量 `TryClaim()` 或在 `RaftProxy` 侧使用单控制块分配（将 `completed` 与解析/跨线程投递合并），即可消除 `rpc_c1` / `rpc_c64` 的 1.3%~2.1% 微小差距。
  2. **（独立于协程迁移）`RaftKV/src/net` 开启 `TCP_NODELAY`**：可消除 `rpc_c16`/`rpc_c64` 下双方共现的 40 ms Linux delayed-ACK 尾延迟尖刺。
  3. **`AsyncEvent::Wait()` 直接绑 `EventLoop`**（可选微优化）：若跨线程事件唤醒成为热点，可直接利用 `EventLoopExecutor` 跳过一次在通知线程上的中间唤醒。
