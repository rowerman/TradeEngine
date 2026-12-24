# 简化版 TCMalloc 分层内存分配器（tcmalloc_lite）逐特性开发与验收清单

本清单将 `common/tcmalloc_lite/` 拆分为 **5 个阶段、16 个细粒度 Feature**，严格遵守 **C++17 兼容 C++20、零业务耦合、Linux 4KB 页对齐（`kPageShift = 12`）、`noexcept` 释放契约** 约束。

---

## Phase 0：工程脚手架与内部零依赖基座

### [x] F0.1 初始化 `common/tcmalloc_lite` CMake 工程

- **目标**：搭建 `te_tcmalloc_lite` 静态库（alias `te::tcmalloc_lite`），使用 `target_compile_features(te_tcmalloc_lite PUBLIC cxx_std_17)`，`PRIVATE` 开启 `-Wall -Wextra -Wpedantic -Werror`，提供 ASan/UBSan/TSan 开关（TSan 附带 `setarch x86_64 -R`）。
- **文件位置**：`CMakeLists.txt`、`include/te/mem/`、`src/`、`tests/`
- **测试验收**：独立 `cmake -S common/tcmalloc_lite -B build/tcmalloc_lite` 构建通过；同步验证 C++20 消费兼容。

### [x] F0.2 封装 Linux 虚拟内存接口 `SystemAlloc` / `SystemAllocAligned` / `SystemFree`

- **目标**：基于 Linux `mmap(MAP_PRIVATE | MAP_ANONYMOUS)` / `munmap` 封装 4KB 页对齐大块内存申请、超额申请+首尾 `munmap` 修剪的过对齐申请（用于 `alignment > 4KB`）与释放；严格检查 **`MAP_FAILED`**（非 `nullptr`）；维护 `std::atomic<size_t>` 统计计数；`munmap` 前若启用 ASan 则先 `ASAN_UNPOISON_MEMORY_REGION`。
- **文件位置**：`src/internal/system_alloc.h`、`src/system_alloc.cc`
- **测试验收**：覆盖多页数与 16KB/64KB 过对齐申请/释放、地址严格对齐、`MAP_FAILED` 错误传播模拟、ASan 无误报。

### [x] F0.3 内部定长 `ObjectPool<T>`（供 `Span` 与 `ThreadCache` 元数据使用）

- **目标**：实现直接走 `SystemAlloc` 的定长对象池（placement new + `std::memcpy` 侵入式空闲链表），独立单测时支持追踪块并在析构时调用 `SystemFree`；彻底杜绝分配器内部递归 `new`/`malloc`。
- **文件位置**：`src/internal/object_pool.h`
- **测试验收**：申请并随机释放 10 万个测试节点，验证扩容复用率与构造/析构次数精确匹配，UBSan/ASan 零告警。

---

## Phase 1：大小类映射与核心数据结构

### [x] F1.1 分段对齐工具 `SizeClass`

- **目标**：实现 `RoundUp(size)`、`Index(size)`、`NumMoveSize(size)`（clamp `[2, 512]`，输入先归一化 `>= 1`）、`NumMovePage(size)`（`max(1, ...)`），覆盖 `[1, 256KB]` 共 208 个桶。
- **文件位置**：`src/internal/common.h`
- **测试验收**：穷举测试边界值（`1, 7, 8, 9, 128, 129, 1024, 1025, 8192, 65536, 262144`），验证 `Index` 单调无越界、`RoundUp(s) >= s`、无 `size == 0` 下溢或除零。

### [x] F1.2 侵入式自由链表 `FreeList`（UBSan 安全）

- **目标**：实现 `Push`/`Pop`/`PushRange`/`PopRange`/`Empty`/`Size`/`MaxSize`，`NextObj` 统一使用 **`std::memcpy`**（禁 `*static_cast<void**>`）。
- **文件位置**：`src/internal/common.h`
- **测试验收**：单测覆盖单节点、批量压入/弹出（含不足请求数量时的部分弹出边界）、链表长度一致性，UBSan 零告警。

### [x] F1.3 `Span` 与双向循环带头哨兵链表 `SpanList`

- **目标**：定义 `using PageId = std::uintptr_t;`、`Span`（`is_used`、`is_large`、`num_pages`、`obj_size`、`use_count`）与 `SpanList`（内置 `std::mutex`）。
- **文件位置**：`src/internal/common.h`
- **测试验收**：单测覆盖空链表插入、头插、中删、尾删、`PopFront` 不变式。

### [x] F1.4 `PageId -> Span*` 映射抽象 `PageMap`（Phase 1–2 过渡版）

- **目标**：定义统一接口 `Set`/`Get`/`Erase`，先提供受 `PageCache` 锁（严守锁序 `L_bucket -> L_page`）保护的 `HashPageMap` 作为过渡脚手架（标记与全局 `new/delete` 覆写不兼容）。
- **文件位置**：`src/internal/page_map.h`
- **测试验收**：单测覆盖页范围批量注册、首/中/尾页地址反查与删除。

---

## Phase 2：三层缓存核心实现（`PageCache` → `CentralCache` → `ThreadCache`）

### [x] F2.1 `PageCache::NewSpan(k)` 与非递归 `NewSpanLocked(k)`

- **目标**：实现永久单例 `PageCache`（`kPageShift = 12` / 4KB，`kNumPages = 129`）；内部采用**非递归** `NewSpanLocked(k)` 防自死锁；`is_used = true` 在持锁下设置；空闲 Span 登记**首尾页**，活跃小对象 Span 登记**全部页**，活跃 `33..128` 页 Span 至少登记**首尾页**。
- **文件位置**：`src/internal/page_cache.h`、`src/page_cache.cc`
- **测试验收**：覆盖精确命中、跨桶分裂、向 OS 补货 128 页、连续多页分配互不重叠、全页反查命中。

### [x] F2.2 `PageCache::ReleaseSpanToPageCache` 前后页合并与超大 Span 安全释放

- **目标**：归还前先判断 `span->num_pages > kNumPages - 1`（超大 Span 先 `Erase` `PageMap` 再 `SpanPool::Delete` + `SystemFree`，防越界与 UAF）；常规 Span 在持锁下置 `is_used = false`，探测相邻页合并（总页数 `<= 128`）并清理旧内部边界页。
- **文件位置**：`src/page_cache.cc`
- **测试验收**：分配 4 个相邻小 Span 后打乱顺序释放验证合并回 128 页；释放超大 Span 后释放相邻常规 Span 无 UAF（ASan/TSan）。

### [x] F2.3 `CentralCache::GetOneSpan` 与安全切分

- **目标**：在桶锁下查找非空 `Span`；无则**先解桶锁**再向 `PageCache` 申请新 `Span`；严格按 `count = span_bytes / obj_size`（或 `while (cur + obj_size <= end)`）切分，防止尾对象越界。
- **文件位置**：`src/internal/central_cache.h`、`src/central_cache.cc`
- **测试验收**：覆盖不能整除的 `obj_size`（如 `24B`、`9216B`），校验尾对象不越界、多对象写入魔数无覆盖。

### [x] F2.4 `CentralCache::FetchRangeObj` 与 `ReleaseListToSpans`

- **目标**：实现批量取出（更新 `use_count += actual_num`）与批量归还（`use_count == 0` 时**先保存 `next = NextObj(cur)` 并从 `SpanList` 摘除 `span`**，再解桶锁归还 `PageCache`）。
- **文件位置**：`src/central_cache.cc`
- **测试验收**：多线程同桶并发取还压测，`use_count` 守恒、最终完整归还 `PageCache`，TSan 零告警。

### [x] F2.5 `ThreadCache`（TLS 无锁快路径 + 安全析构 + 消费端批回收）

- **目标**：使用 `ObjectPool<ThreadCache>` 分配 TLS 实例，配合**独立的平凡 `thread_local bool tls_destroyed`** 守卫 `Allocate` 与 `Deallocate`；慢启动增长 `max_size_`，并在纯消费线程频繁触发 `ListTooLong` 时同样适度增大批大小（防生产-消费场景每单抢锁）。
- **文件位置**：`src/internal/thread_cache.h`、`src/thread_cache.cc`
- **测试验收**：单线程/多线程随机大小分配测试、纯消费线程批量回收验证、线程退出时其他 `thread_local` 析构触发 `Allocate`/`Deallocate` 不崩溃无泄漏（TSan）。

---

## Phase 3：统一对外 API、大对象路径与 3 层原子基数树

### [x] F3.1 统一入口 `Allocate` / `AllocateAligned` / `noexcept Deallocate` / 三段式大对象

- **目标**：在 `te::mem` 暴露 `Allocate`、`AllocateAligned`（校验 2 的幂与溢出，区分 `<= 4KB` 与 `> 4KB` 路径）、`noexcept` 的 `Deallocate(ptr)` / `Deallocate(ptr, size)` / `DeallocateAligned` 及 `GetStats()`；`size == 0` 归一化为最小 8B 非空块。
- **文件位置**：`include/te/mem/tcmalloc_lite.h`、`src/tcmalloc_lite.cc`
- **测试验收**：覆盖 `size == 0`、1B～256KB、`(256KB, 512KB]`、`> 512KB`～16MB、`nullptr` 释放、16B/64B/4KB/64KB 过对齐及跨线程申请/释放。

### [x] F3.2 3 层懒分配原子基数树 `RadixPageMap`（`12 + 12 + 12`）

- **目标**：替代 `HashPageMap`，面向 48-bit VA（断言 `(addr >> 48) == 0` 防 LA57）实现 3 层懒分配基数树（L1 静态 32KB，L2/L3 按需从内部池/OS 分配且永不释放），所有子指针与叶子 `Span*` 使用 `std::atomic`（`release`/`acquire`），实现 `Deallocate(ptr)` 真正无锁 `noexcept` 反查。
- **文件位置**：`src/internal/page_map.h`
- **测试验收**：单测覆盖跨 L2/L3 节点边界地址；TSan 多线程高并发读写零竞态。

---

## Phase 4：标准适配器与多线程 Benchmark

### [ ] F4.1 `TcMallocResource`（PMR 适配器）与通用 `ObjectAllocator<T>`

- **目标**：`TcMallocResource::do_allocate` **始终**路由至 `AllocateAligned(bytes, alignment)`（保障默认 `alignof(std::max_align_t) == 16`），失败抛 `std::bad_alloc`，`do_is_equal` 用 `dynamic_cast`；`ObjectAllocator<T>` 提供 `Acquire(Args&&...)`（异常安全 placement new）与 **`Release(T*) noexcept`**。
- **文件位置**：`include/te/mem/pmr_resource.h`、`include/te/mem/object_allocator.h`、`src/pmr_resource.cc`
- **测试验收**：结合 `std::pmr::vector`/`map`/`unordered_map`（含 `alignas(16)`、`alignas(64)` 元素）及 `ObjectAllocator<T>` 进行压力与异常构造单测，UBSan 零告警。

### [ ] F4.2 多线程性能基准测试（对比 `glibc malloc` / `std::pmr`）

- **目标**：编写 1/2/4/8 线程下固定小对象、混合大小、跨线程生产-消费释放三种场景的 benchmark，输出吞吐量与 P50/P99 延迟对比。
- **文件位置**：`tests/bench/tcmalloc_lite_bench.cc`
- **测试验收**：产出可复现对比数据，验证多线程小对象与跨线程消费场景的批处理表现。
