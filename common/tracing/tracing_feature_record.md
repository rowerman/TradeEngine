# 纳秒级无锁 Flight Recorder 与链路追踪（tracing）逐特性开发与验收清单（Rev 2）

本清单将 `common/tracing/` 拆分为 **5 个阶段（Phase 0–4）、16 个细粒度 Feature**，采用 **C++17 核心（`te::tracing_core`）+ C++20 扩展（`te::tracing`）** 分层，严格遵守 **热路径零锁零堆分配、drop-newest、零反向业务耦合** 约束。

> **状态说明**：已完成首轮 `Gemini Helium (High)` 审查并按全部 P0/P1 意见重构；当前全部特性仍为待开发（`[ ]`）。

---

## Phase 0：工程脚手架与核心契约

### [x] F0.1 初始化 `common/tracing` CMake 工程

- **目标**：搭建 `te_tracing_core`（C++17 `STATIC`，alias `te::tracing_core`）与 `te::tracing`（C++20 `INTERFACE`），仅依赖 `common_ds::common_ds`；配置 ASan/UBSan/TSan（`setarch x86_64 -R` 及 GCC 13 `PRIVATE -Wno-tsan`）与 `TE_TRACING_ENABLED` 开关。
- **文件位置**：`common/tracing/CMakeLists.txt`、`include/te/tracing/`、`src/`、`tools/`、`tests/`
- **核心约束**：不反向依赖 `trade_engine/*`、`raft_storage/*`、`common/net/*`、`common/coro/*`；不假设 `telemetry::NowNs()` 为 `CLOCK_MONOTONIC`。
- **测试验收**：独立构建通过 C++17 与 C++20 `smoke_test`。

### [x] F0.2 `TraceId`/`SpanId` 位分配生成器与 `TraceRecord`/`RingSlot` 契约

- **目标**：冻结 64B `TraceRecord` 与 128B `RingSlot`（`slot_gen` + `checksum`）；实现 `TraceIdGenerator`（`[node/pid 16b | thread_epoch 16b | seq 32b]` + `InitNodeId`）与独立 `NextSpanId()`。
- **文件位置**：`include/te/tracing/types.h`、`include/te/tracing/id_generator.h`
- **测试验收**：布局 `static_assert` 通过；模拟双进程不同 `node_id` 与短线程启停 500 次并发生成 100 万 ID 零碰撞。

---

## Phase 1：低开销时钟与无锁多生产者采集

### [x] F1.1 `TraceClock`（`invariant_tsc` + `clocksource` 探测与 `CLOCK_MONOTONIC_RAW`）

- **目标**：探测 `CPUID 0x80000007 EDX[8]` 与 Linux `current_clocksource == "tsc"`；`tsc -> ns` 使用 `__extension__ unsigned __int128` 定点乘法防溢出；不可靠时回退 `CLOCK_MONOTONIC_RAW`。
- **文件位置**：`include/te/tracing/clock.h`、`src/clock.cc`
- **测试验收**：校验连续采样单调不回退、与 `CLOCK_MONOTONIC_RAW` 对齐误差在预期阈值内。

### [x] F1.2 `ThreadTraceBuffer` 堆分配槽位与 `shared_ptr`/`epoch` 安全注销

- **目标**：堆分配 `common_ds::SpscRingBuffer<TraceRecord, 4096>`（默认 256 KiB/线程，禁放栈上），仅采用 **drop-newest**（满时累加原子 `dropped_count`）；TLS 经 `weak_ptr` 置 `retired = true`，携带全局 `epoch` 防止重启串槽。
- **文件位置**：`src/thread_buffer.h`、`src/thread_buffer.cc`
- **测试验收**：写爆验证 `dropped_count` 精确；线程创建→写入→退出循环 200 次及多次启停零 UAF/泄漏（ASan/TSan）。

### [x] F1.3 `RecorderAggregator` 归并排序与 Watermark 重排窗口

- **目标**：后台线程周期排空所有活跃/已退役缓冲，维护 `reorder_window_ms` watermark 小顶堆归并输出，支持空闲线程 `idle_grace` 推进防止输出永久滞留。
- **文件位置**：`src/aggregator.h`、`src/aggregator.cc`
- **测试验收**：8 线程注入交错时间戳与 1 个空闲线程，验证输出全局单调有序且不卡顿。

### [x] F1.4 全局 `FlightRecorder` 生命周期（先 `join` 后排空，无 SIOF）

- **目标**：`StopAndFlush()` 严格先 `join` 聚合器线程再执行最终单消费者排空；处理主线程先于子线程退出边界，确保 ASan/LSan/TSan 零告警零泄漏。
- **文件位置**：`include/te/tracing/flight_recorder.h`、`src/flight_recorder.cc`
- **测试验收**：连续 10 轮 `Start→Write→StopAndFlush` 循环 + 未 join 退出边界测试，ASan/LSan/TSan 全零告警。

---

## Phase 2：`mmap` 环形存储、采样与 RAII 埋点

### [x] F2.1 `MmapRingFile` 单一原子 `write_index` 与 `RingSlot` 防撕裂写入

- **目标**：4KB 页对齐文件头使用单一原子 64 位 `write_index`；`RingSlot` 载荷区（`checksum` + `record`）**统一按 64 位字使用 `__atomic_load_n`/`__atomic_store_n(..., __ATOMIC_RELAXED)`**（参照 `event_bus/shm_channel.h`，消除非原子并发拷贝 UB），写端严格执行 `store_relaxed(slot_gen, 2*idx+1) → fence(release) → 原子写载荷 → store_release(slot_gen, 2*idx+2)`。
- **文件位置**：`src/mmap_ring_file.h`、`src/mmap_ring_file.cc`
- **测试验收**：写入 2.5 倍容量后重开精准读出最新完整记录；并发读者与高频写者同时运行零撕裂记录输出（TSan 零告警）。

### [x] F2.2 崩溃保留、损坏槽位拦截与可选 `msync` 策略

- **目标**：校验文件魔数/版本/长度及每槽位 `slot_gen`/`checksum`，跳过或报告半写撕裂槽位不崩溃；文档明确 `SIGKILL` 与掉电保护边界并支持周期性异步 `msync` 选项。
- **文件位置**：`src/mmap_ring_file.cc`
- **测试验收**：`fork()` 写入后 `SIGKILL` 重开验真；人为篡改某槽位字节验证精确识别并跳过损坏槽位。

### [x] F2.3 按大小/时间窗口滚动归档（可选落盘模式）

- **目标**：提供 `trace_0001.bin`…滚动段文件模式，硬限制磁盘文件总数与总配额并淘汰最旧文件。
- **文件位置**：`src/rolling_file_sink.h`、`src/rolling_file_sink.cc`
- **测试验收**：写入 5 倍段上限确认磁盘保留文件数严格受配额约束。

### [x] F2.4 协程安全 `ScopedSpan`、采样率与零副作用裁剪宏

- **目标**：提供显式接受 `parent_span_id` 的 `ScopedSpan` 重载（严禁协程跨线程依赖 TLS span 栈）；`TE_TRACING_ENABLED=0` 时宏展开为 `((void)0)`（不求值参数、不产生 `-Wunused-variable`）。
- **文件位置**：`include/te/tracing/span.h`、`include/te/tracing/macros.h`
- **测试验收**：同时编译启用/禁用两个目标，断言禁用目标中带副作用参数表达式绝不执行且 `-Werror` 零告警。

---

## Phase 3：上下文传播、离线解码与归因工具

### [x] F3.1 跨线程/跨进程 `TraceContext` 传播头

- **目标**：定义 24B `trivially_copyable` `TraceContext`（`trace_id`/`parent_span_id`/`flags`）与显式字节序序列化函数。
- **文件位置**：`include/te/tracing/context.h`
- **测试验收**：跨队列与字节流往返后子 Span 精确关联父 Span 与同一 `trace_id`。

### [x] F3.2 `TraceDecoder` 与 Perfetto JSON 导出 CLI

- **目标**：`te_trace_dump` 读取 `.trc` 并导出合法 Chrome Trace Event JSON：**64 位整数 ID/参数输出为 JSON 字符串**防 JS IEEE-754 double 丢精度，字符串字段严格 JSON 转义；支持按 `trace_id`/`module_id`/时间窗过滤。
- **文件位置**：`include/te/tracing/decoder.h`、`tools/trace_dump_main.cc`
- **测试验收**：包含 `UINT64_MAX` 级 `trace_id` 与特殊字符字段导出后 JSON 严格合法且数值零失真。

### [x] F3.3 端到端阶段耗时归因统计器（`SegmentAttribution`）

- **目标**：按 `trace_id` 重建调用树，显式剔除因丢包/回绕导致不成对的孤儿 `Begin`/`End` 事件并单独计数 `incomplete_traces`，避免误报假尖刺；计算相邻阶段 P50/P99/P99.9 与 Top-N 最慢请求。
- **文件位置**：`include/te/tracing/attribution.h`、`src/attribution.cc`
- **测试验收**：混合 3 条人为 5ms 尖刺与 10 条残缺孤儿事件，验证精确检出 Top-3 且 `incomplete_traces == 10`。

---

## Phase 4：示例集成与定量开销基准

### [x] F4.1 `trade_engine` 流水线可选埋点示例

- **目标**：模拟 `OMS → Risk → Match → Egress` 四阶段传播并演示映射 `trading::TraceAndOrderMeta::seq_no`（零侵入现有代码）。
- **文件位置**：`common/tracing/tests/integration/trading_pipeline_trace_test.cc`
- **测试验收**：10,000 笔模拟订单离线解码还原完整四阶段瀑布图。

### [x] F4.2 `RaftProxy → RaftKV` 跨进程 Trace 关联示例

- **目标**：模拟不同 `node_id` 双节点/双线程 RPC `TraceContext` 透传，校验 `trace_id` 零碰撞与父子 Span 链接。
- **文件位置**：`common/tracing/tests/integration/rpc_trace_test.cc`
- **测试验收**：服务端 Span `parent_span_id` 严格等于客户端发送前 Span。

### [x] F4.3 热路径开销定量基准测试

- **目标**：Release `-O3` 对比无埋点、`TE_TRACING_ENABLED=0`、运行期关闭、1/1000 采样、全量开启五种模式单次延迟。
- **文件位置**：`common/tracing/tests/bench/tracing_bench.cc`
- **测试验收**：全量开启 `Emit < 30 ns/event`（校准 TSC 或记录真实硬件基准数据），运行期关闭 `< 2 ns/event`，`TE_TRACING_ENABLED=0` 与基线一致。
- **实测（2026-12-26，Release `-O3`，Intel Xeon Gold 6330 KVM，131,072 events）**：baseline `0.751`、compile-disabled `0.883`（配对 baseline `0.747`）、runtime-disabled `3.251`、1/1000 sampling `4.916`（166 emitted）、full enabled `84.856` ns/event（median `85.769`，131,072 emitted，0 dropped）；未达到 full `< 30`、runtime-disabled `< 2 ns/event` 目标。
- **热路径成本（已核对）**：out-of-line `Emit`/`NowNs`/`GetOrCreateForCurrentThread`、每事件 `shared_ptr` 引用计数、`thread_local` 访问、`last_produce_ns_` store、`EmitterGuard` `fetch_sub`；本机 `invariant_tsc=0`、`clocksource_is_tsc=0`（`kvm-clock`），回退 `CLOCK_MONOTONIC_RAW`，非 drop-newest 主导。
