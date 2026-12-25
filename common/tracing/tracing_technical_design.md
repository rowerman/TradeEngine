# 纳秒级无锁 Flight Recorder 与链路追踪（tracing）技术设计文档（Rev 2）

## 1. 项目概述与设计目标

本项目旨在构建一个 **超低开销、无锁、`mmap` 环形落盘的 Flight Recorder 与轻量级分布式链路追踪库**（目录 `common/tracing/`，命名空间 `te::tracing`，CMake target `te::tracing_core` / `te::tracing`）。

> **与 `common/telemetry/` 的真实边界核对**：
> - `common/telemetry/include/telemetry/clock.h`（target `telemetry::core`，命名空间 `telemetry`）的 `NowNs()` 使用的是 **`CLOCK_MONOTONIC_RAW`**（非 `CLOCK_MONOTONIC`），且 `CalibrateTsc()` 仅探测 `RDTSC`（未探测 `invariant_tsc`）。
> - `common/tracing` 默认内置独立时钟（明确探测 `invariant_tsc` + Linux `clocksource == "tsc"`，与 `CLOCK_MONOTONIC_RAW` 对齐校准），避免隐式依赖与时钟源混用偏移。

### 1.1 C++ 标准与构建兼容性决策

- 双层 CMake target：`te::tracing_core`（C++17 `STATIC`，仅依赖 `common_ds::common_ds`）与 `te::tracing`（C++20 便捷扩展）。
- 编译期开关 `TE_TRACING_ENABLED=0` 将全部宏展开为 `((void)0)`（**不求值参数、零副作用、零 `-Wunused-variable` 告警**）。

### 1.2 核心设计目标

- **热路径零堆分配、零锁、零系统调用**：写入采用 **drop-newest** 策略（满时直接原子累加 `dropped_count`，**绝不使用覆盖写**以匹配 `common_ds::SpscRingBuffer` 真实契约）。
- **跨进程/崩溃后现场保留**：`mmap` 环形文件采用 **单一 64 位原子 `write_index`** + 槽位版本/校验头，真正拦截 `SIGKILL` 与并发读撕裂记录。
- **全生命周期无 UAF / 无 SIOF**：堆分配 `ThreadTraceBuffer` + `shared_ptr` 注册表 + 全局 `epoch` 代次防多次启停串槽。

---

## 2. 整体分层架构

```text
+-------------------------------------------------------------------+
| 业务埋点与可选示例适配器                                             |
| - bridge（映射 trading::TraceAndOrderMeta::seq_no -> trace_id）     |
| - RaftProxy -> RaftKV 跨进程 TraceContext 透传示例                  |
+-------------------------------------------------------------------+
                |  ScopedSpan（支持显式 parent_span_id）/ TE_TRACE_*
                v
+-------------------------------------------------------------------+
| [Layer 3] 离线分析工具与导出器                                       |
| - TraceDecoder（撕裂检测 + 单调 write_index 解码）                   |
| - PerfettoExporter（uint64 转字符串防 JS 精度丢失 + JSON 转义）      |
| - SegmentAttribution（孤儿 Begin/End 过滤 + 分段 P50/P99/Top-N）    |
+-------------------------------------------------------------------+
                |
                v
+-------------------------------------------------------------------+
| [Layer 2] Flight Recorder 运行时                                   |
| - ThreadTraceBuffer（堆分配 SpscRingBuffer + shared_ptr + epoch）   |
| - RecorderAggregator（watermark 重排窗口 + join 先于最终排空）       |
| - MmapRingFile（单一原子 write_index + 槽位 seq/校验防撕裂）         |
+-------------------------------------------------------------------+
                |
                v
+-------------------------------------------------------------------+
| [Layer 1] 基础契约与低开销时钟                                       |
| - TraceIdGenerator（node_id/pid + thread_epoch + seq）+ SpanIdGen  |
| - TraceRecord（64B）与带 slot_seq 保护的 RingSlot（72B/128B 或双 64B）|
| - TraceClock（invariant_tsc + clocksource 探测 + __uint128_t 校准） |
+-------------------------------------------------------------------+
```

---

## 3. 核心布局与 API 轮廓（`namespace te::tracing`）

```cpp
using TraceId = std::uint64_t;
using SpanId = std::uint64_t;

struct alignas(64) TraceRecord {
  std::uint64_t timestamp_ns;    // 0..7
  TraceId trace_id;              // 8..15
  SpanId span_id;                // 16..23
  SpanId parent_span_id;         // 24..31
  std::uint64_t arg0;            // 32..39
  std::uint64_t arg1;            // 40..47
  std::uint32_t thread_id;       // 48..51
  std::uint16_t event_id;        // 52..53
  std::uint8_t phase;            // 54: kBegin / kEnd / kInstant
  std::uint8_t module_id;        // 55
  std::uint64_t sequence;        // 56..63 (线程内单调序号)
};
static_assert(sizeof(TraceRecord) == 64);

// Mmap 环形槽位包装（64B 对齐、128B 定长，参照 event_bus/shm_channel.h 无 UB 原子载荷协议）
struct alignas(64) RingSlot {
  std::uint64_t slot_gen;        // 单调 seqlock 代次：写前 store_relaxed(2*idx+1) + fence(release)，写载荷，写后 store_release(2*idx+2)
  std::uint32_t checksum;        // 覆盖 TraceRecord 64B 的 CRC32/校验值
  std::uint32_t reserved;
  std::uint8_t pad[48];
  TraceRecord record;            // 64..127
};
static_assert(sizeof(RingSlot) == 128);
// 无数据竞争读写协议（消除非原子载荷拷贝 UB 与 TSan 报错）：
// - 载荷区（checksum+reserved+record）统一按 64 位字使用 __atomic_store_n / __atomic_load_n(..., __ATOMIC_RELAXED) 读写；
// - 写端：store_relaxed(slot_gen, 2*idx+1) -> atomic_thread_fence(release/seq_cst) -> 原子写载荷 -> store_release(slot_gen, 2*idx+2)；
// - 读端：g1 = load_acquire(slot_gen)（跳过奇数）-> 原子读载荷 -> atomic_thread_fence(acquire) -> 校验 g1 == load_relaxed(slot_gen) && checksum；
// - TSan 目标（GCC 13 + -Werror）添加 PRIVATE -Wno-tsan。
```

> **为什么需要 `RingSlot`（128B）**：单纯把 `timestamp_ns`（0..7）和 `sequence`（56..63）放进 `TraceRecord` **无法**检测并发覆盖或 `SIGKILL` 时的中间字段撕裂（“新 ts + 旧 arg0/arg1”）。使用奇数/偶数 `slot_gen` + `checksum` 配合单一原子 64 位 `write_index` 才能严格证明槽位完整。

---

## 4. 关键机制与并发/生命期不变量

- **堆分配 TLS 缓冲 + `shared_ptr` + `epoch` 代次**：
  - `common_ds::SpscRingBuffer<TraceRecord, Capacity>` 按值内嵌 `Capacity * 64B` 数组，**严禁放栈上**；默认每线程容量设为 `4096`（256 KiB，堆分配），可通过配置调整。
  - `ThreadTraceBuffer` 由 `std::shared_ptr` 被 TLS 代理与全局注册表共同持有；线程退出时 TLS 析构器仅通过 `weak_ptr` 锁定后置 `retired = true`，**绝不**直接释放对象；全局 `epoch` 代次确保 `Start→Stop→Start` 时存活线程自动切换到新代次槽位，不写入已废弃缓冲。
  - 停机时 `StopAndFlush()` **必须先 `join` 聚合器线程**，再执行最终单消费者排空（严守 SPSC 单消费者契约）。
- **无 SIOF 与 LSan 干净退出**：全局注册表控制块采用受互斥保护的引用计数/显式 `Shutdown()`，在进程退出或测试夹具清理前先等待/标记未 join 线程安全退出，避免 ASan/LSan 报告静态泄漏或 TLS 反向析构 UAF。
- **`MmapRingFile` 原子推进与崩溃语义**：
  - 合并 `write_cursor` 与 `wrap_count` 为单一 64 位原子 **`write_index`**（`__atomic_load_n` / `__atomic_store_n(..., __ATOMIC_RELEASE)`），`slot = write_index % capacity`。
  - 明确区分边界：**进程崩溃/`SIGKILL`** 下页缓存保留在 RAM 中可完整解码；**掉电/内核崩溃**需配合可选定时 `msync`（默认异步避免热路径卡顿）。
- **时钟源与重排窗口**：
  - `TraceClock` 启动同时探测 `CPUID 0x80000007 EDX[8]`（`invariant_tsc`）与 `/sys/devices/system/clocksource/clocksource0/current_clocksource == "tsc"`；`tsc -> ns` 使用 `__extension__ unsigned __int128` 定点乘法防 64 位溢出；不可靠时回退 `CLOCK_MONOTONIC_RAW`。
  - `RecorderAggregator` 维护可配置重排窗口（如 2ms watermark）：仅输出时间戳 ≤ `watermark` 的记录；空闲线程超过 `idle_grace` 未产出时推进全局 watermark，避免永久卡住输出。
- **`TraceId` / `SpanId` 位分配**：`TraceId = [node_id/pid 16b | thread_epoch 16b | local_seq 32b]`（或显式 `InitNodeId(uint16_t)`），保证跨进程（如 `RaftProxy → RaftKV`）与短命线程频繁创建退出均不碰撞；同步提供独立 `NextSpanId()`。
- **协程安全 `ScopedSpan`**：提供显式接受 `parent_span_id` 的构造重载，严禁在 C++20 协程跨挂起点切换线程时依赖隐式 `thread_local` span 栈。

---

## 5. 性能基准与验证策略

- **单元测试**：覆盖 64B/128B 布局静态断言、`SpscRingBuffer` drop-newest 计数、8 线程并发启停/多代次 `epoch` 重启、未 join 线程退出、撕裂 `RingSlot` 检测、`fork()+SIGKILL` 重开验真、Perfetto JSON（大整数转字符串）与孤儿 Span 归因剔除。
- **定量性能验收**：Release `-O3` 下单次 `Emit` 热路径目标 **`< 30 ns/event`**（以 `CLOCK_MONOTONIC_RAW` 或校准后 TSC 分别测量），运行期关闭开关开销 `< 2 ns`，`TE_TRACING_ENABLED=0` 与无埋点基线一致。
