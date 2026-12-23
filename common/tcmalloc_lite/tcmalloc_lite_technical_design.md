# 简化版 TCMalloc 分层内存分配器（tcmalloc_lite）技术设计文档

## 1. 项目概述与设计目标

本项目旨在参考 [google/tcmalloc](https://github.com/google/tcmalloc) 的经典三层缓存架构，使用现代 C++（**C++17 核心，兼容 C++20 编译与链接**）实现一个结构清晰、可测试、完全与业务解耦的高并发内存分配器（下文简称 **`tcmalloc_lite`**，命名空间 `te::mem`）。

### 1.1 核心设计目标

- **还原核心三层架构**：完整实现 `ThreadCache`（无锁）→ `CentralCache`（分桶锁）→ `PageCache`（页管理 + 合并分裂），深入解决多线程锁竞争与内存碎片问题。
- **零业务耦合**：只提供标准化的 `Allocate` / `AllocateAligned` / `Deallocate`（`noexcept`）及可选的 `std::pmr::memory_resource` 与通用 `ObjectAllocator<T>` 适配层，**绝不引用**任何交易或 Raft 业务类型。
- **可独立验证与可插拔**：默认不劫持全局 `malloc`/`new`（避免污染 ASan/TSan 运行时与第三方库），同时提供独立的 Benchmark 对比工具。
- **明确的范围取舍**：专注学习与面试核心点——小对象分级对齐、侵入式空闲链表、批量申请/归还、Span 切分与前后页合并、3 层懒分配原子基数树（`RadixPageMap`）；**不做** NUMA 感知、Hugepage 大页调度与复杂的采样 Profiler。

### 1.2 核心技术选型总览（Linux x86-64）

| 层次 | 关键机制 | 锁粒度 | 设计考量 |
| :--- | :--- | :--- | :--- |
| `SizeClass` | 分段对齐映射（`<= 256KB`，208 桶） | 无锁（纯计算） | **`> 128B` 内部碎片率 ≤ 12.5%**（`[1, 128]` 为 `8B` 步长，最小 1B→8B，按需走 `AllocateAligned` 满足 16B 对齐） |
| `ThreadCache` | `thread_local` 自由链表数组 + 慢启动批量策略 | **完全无锁** | 热路径 O(1) 弹出/压入，消除核间同步 |
| `CentralCache` | `SpanList` 哈希桶数组（按 size class 分桶） | **桶级细粒度锁** | 仅在同一 size class 补货/回收时争用 |
| `PageCache` | 按页数（`1..128` 页）分桶的 `SpanList` + `PageMap` | 全局 `PageCache` 锁 | 管理 `kPageShift = 12`（**4KB，对齐 Linux 原生页大小**）→ `128` 页 = `512KB` |
| 大对象路径 | `(256KB, 512KB]` 走 `PageCache`；`> 512KB` 直通 OS | `PageCache` 锁 / 无锁 OS | 避免污染小对象缓存池，且绝不越界访问 `span_lists_[129]` |

> **关键对齐修正**：本机 Linux x86-64 `PAGESIZE = 4096`（4KB），`mmap` **只保证 4KB 对齐，不保证 8KB 对齐**。因此本项目统一选用 **`kPageShift = 12`（4KB 逻辑页）**，消除 `page_id = addr >> 13` 截断导致 4KB 偏移/崩溃的致命隐患。

---

## 2. 整体架构与三段式分配路径

```text
+-------------------------------------------------------------------+
| 调用方（Allocate / AllocateAligned / Deallocate / pmr / ObjectAlloc）|
+-------------------------------------------------------------------+
        |                   |                           |
   <= 256KB          (256KB, 512KB] (65..128页)    > 512KB (>128页)
        v                   v                           v
+---------------+   +-----------------------+   +-------------------+
| ThreadCache   |   | PageCache::NewSpan(k) |   | SystemAlloc / Free|
| (TLS 无锁快路) |   | (直接复用与前后页合并)  |   | (登记首尾页至      |
+---------------+   +-----------------------+   |  PageMap, 不进桶)  |
        | 批量 Fetch / Release                   +-------------------+
        v
+-------------------------------------------------------------------+
| CentralCache (永久单例, 按 208 size class 分桶加锁)                  |
+-------------------------------------------------------------------+
        | 无非空 Span / use_count == 0 归还整块 Span
        v
+-------------------------------------------------------------------+
| PageCache (永久单例, 全局锁, kPageShift = 12 / 4KB, 1..128 页桶)    |
| - 3 层懒分配原子 RadixPageMap (12 + 12 + 12 = 36 bits, LA57 断言)   |
+-------------------------------------------------------------------+
        | mmap / munmap (严格检查 MAP_FAILED)
        v
+-------------------------------------------------------------------+
| Linux 虚拟内存接口 (SystemAlloc / SystemFree / SystemAllocAligned)  |
+-------------------------------------------------------------------+
```

---

## 3. 对外暴露接口与解耦边界

### 3.1 禁止事项（严格解耦原则）

- **禁止**在 `common/tcmalloc_lite/` 中 `#include` 任何 `trade_engine/*`、`raft_storage/*`、`common/net/*` 或 `common/coro/*` 头文件。
- **禁止**暴露 `Span`、`FreeList`、`PageMap` 等内部实现细节给调用方（仅在内部头/单测友元中可见）。

### 3.2 最小核心 API 轮廓（`namespace te::mem`）

```cpp
// 1. 通用无类型分配接口（所有 Deallocate 均 noexcept，满足上层概念与析构契约）
//    - Allocate(0) 返回有效非空最小块（8B）
//    - Allocate(size) 保证 8B 对齐（<=128B）及相应桶对齐；16B/64B/4KB 请用 AllocateAligned
void* Allocate(size_t size) noexcept;
void* AllocateAligned(size_t size, size_t alignment) noexcept;
void Deallocate(void* ptr) noexcept;
void Deallocate(void* ptr, size_t size) noexcept;
void DeallocateAligned(void* ptr, size_t size, size_t alignment) noexcept;

// 2. 统计快照（内部使用 std::atomic<size_t> relaxed，仅作观测，不承诺跨字段原子一致）
struct AllocatorStats {
  size_t os_allocated_bytes{0};
  size_t os_freed_bytes{0};
  size_t large_alloc_count{0};
  size_t active_spans{0};
  size_t free_pages{0};
};
AllocatorStats GetStats() noexcept;

// 3. 标准 C++17 PMR 适配器（do_allocate 始终路由至 AllocateAligned，严格满足默认 max_align_t=16）
//    失败抛 std::bad_alloc；无状态实例 do_is_equal 通过 dynamic_cast 判等
class TcMallocResource : public std::pmr::memory_resource { ... };

// 4. 通用对象分配器（兼容 OrderNodeAllocatorPolicy：default-constructible + noexcept Release）
template <typename T>
class ObjectAllocator {
 public:
  ObjectAllocator() noexcept = default;
  template <typename... Args>
  [[nodiscard]] T* Acquire(Args&&... args);  // AllocateAligned(sizeof(T), alignof(T)) + placement new
  void Release(T* ptr) noexcept;             // 析构 ~T() + DeallocateAligned
};
```

### 3.3 后续与 TradeEngine 的组装方向（库本身不感知）

1. **接入 `MatchEngine::OrderBook`**：
   - `ObjectAllocator<T>::Release(T*) noexcept` 严格满足 `OrderNodeAllocatorPolicy`。
   - **已知调用方前提**：当前 [order_book.h](file:///home/hanwen/C++/TradeEngine/trade_engine/MatchEngine/include/matchcore/book/order_book.h) 没有析构释放活跃 `OrderNode` 的逻辑（依赖 `FixedObjectPool` 内嵌数组随对象销毁），且 `book_resource_` 为私有硬编码成员、尚未支持构造函数注入 `memory_resource*`。接入前需在 `MatchEngine` 侧补齐这两个小改动。
2. **接入 `common/net` / `OmsLedger`**：作为网络缓冲或冷热路径对象的可选后端分配器。
3. **范围说明**：可选全局 `operator new`/`delete` 覆写仅作为独立文档实验（与 ASan/TSan 互斥，且需用 `pthread_key_create` 替代 `__cxa_thread_atexit`），不纳入默认核心目标。

---

## 4. 关键数据结构与防坑不变量

### 4.1 大小类分段对齐表（`SizeClass`，208 桶）

| 字节区间 | 对齐步长 | 桶索引范围 | 桶数 | 说明 |
| :--- | :--- | :--- | :--- | :--- |
| `[1, 128]` | `8B` | `[0, 16)` | 16 | 8B 对齐；若需 16B（如 `std::pmr` 默认 `max_align_t`）由 `AllocateAligned` 自动提升到 16B 桶 |
| `(128, 1024]` | `16B` | `[16, 72)` | 56 | 最大 waste/alloc ≈ 10.4% |
| `(1024, 8KB]` | `128B` | `[72, 128)` | 56 | 最大 waste/alloc ≈ 11.0% |
| `(8KB, 64KB]` | `1KB` | `[128, 184)` | 56 | 最大 waste/alloc ≈ 11.1% |
| `(64KB, 256KB]` | `8KB` | `[184, 208)` | 24 | 最大 waste/alloc ≈ 11.1%（waste/req ≤ 12.5%） |

- **`AllocateAligned(size, alignment)` 数学不变量**：校验 `alignment` 为 2 的幂且 `align_up(size, alignment)` 不发生 `size_t` 溢出。
  - 若 `alignment <= kPageSize`（4KB）：先算 `effective = align_up(max(size, 1), alignment)`，再调用 `Allocate(effective)`（因各区间步长均为 2 的幂，`SizeClass::RoundUp(effective)` 必然仍是 `alignment` 的倍数）。
  - 若 `alignment > kPageSize`（如 16KB/64KB）：走 `SystemAllocAligned(size, alignment)`（`mmap` 超额申请并 `munmap` 修剪首尾多余页，**禁止使用前置 header 技巧**），直接登记为独立大 `Span`，确保无 `size` 的 `Deallocate(ptr)` 同样安全。
  - **配对契约**：`AllocateAligned` 返回的指针必须用 `Deallocate(ptr)` 或带相同 `(size, alignment)` 的 `DeallocateAligned` 释放，**禁止**传入未对齐的 `size` 调用 `Deallocate(ptr, size)`（否则会跨桶锁误操作）。

### 4.2 侵入式自由链表（`FreeList`）与慢启动

- **UBSan 安全**：`NextObj` 读写空闲节点首部指针必须使用 `std::memcpy`，**禁止** `*static_cast<void**>(obj)`（严格别名/对齐/生命周期 UB）。
- **生产者-消费者防抖动**：`ThreadCache` 不仅在 `FetchFromCentralCache` 慢启动增长 `max_size_`，在纯消费线程频繁触发 `ListTooLong` 时也适当增大批大小（上限 `NumMoveSize`），避免每次 `Deallocate` 都抢 `CentralCache` 锁。

### 4.3 `Span`、`PageMap`（3 层懒分配原子基数树）与锁序

- **`kPageShift = 12`（4KB 页）**，`kNumPages = 129`（桶管理 `1..128` 页，即 `4KB..512KB`）。
- **3 层懒分配原子基数树（48-bit VA → `48 - 12 = 36` bits → `12 + 12 + 12`）**：
  - L1 根数组（静态）：`2^12 * 8B = 32 KB`
  - L2 / L3 节点（按需通过内部 `ObjectPool`/`SystemAlloc` 分配，**永不释放**、**绝不走 `malloc`**）：各 `32 KB`
  - 所有子指针与叶子 `Span*` 均为 `std::atomic`（写端 `release`，无锁读端 `acquire`）；入口断言 `(addr >> 48) == 0` 防御 LA57 57-bit 虚拟地址。
- **`PageMap` 登记不变量**：
  - **空闲 Span（在 `PageCache` 中）**：登记**首页与尾页**，合并后清理旧内部边界页。
  - **活跃小对象 Span（`<= 256KB`）**：必须登记**全部页 `[page_id, page_id + num_pages)`**，确保 `Deallocate(ptr)` 可反查任意内部对象。
  - **活跃中大 Span（`(256KB, 512KB]`）**：至少登记**首页与尾页**（`is_used = true`），防止相邻页合并误判。
  - **超大 Span（`> 512KB`）**：归还时必须先检查 `num_pages > kNumPages - 1`（防 `span_lists_` 越界），并先 `Erase` `PageMap` 再 `SpanPool::Delete` + `SystemFree`（防相邻合并 UAF）。
- **严格锁序与并发不变量**：
  - `L_bucket[i] -> L_page`（**绝对禁止反向加锁**）。
  - `Span::is_used` **仅允许在持有 `L_page` 时读写**（消除与 `ReleaseSpanToPageCache` 合并探测的 TSan 竞争）。
  - `PageCache::NewSpan(k)` 内部拆分为不加锁的 `NewSpanLocked(k)`，防止递归加锁死锁。
  - `CentralCache::ReleaseListToSpans` 在 `use_count == 0` 时，必须先保存 `next = NextObj(cur)` 并从 `SpanList` 摘除 `span`，再解 `L_bucket[i]` 归还 `PageCache`。
  - Phase 1–2 的临时 `HashPageMap` 受 `L_page` 保护（仅作过渡脚手架，Phase 3 替换为无锁 `RadixPageMap`）。

### 4.4 永久单例、TLS 析构安全与 Sanitizer 约定

- **`CentralCache` / `PageCache` / `SpanPool` 永久单例**：使用 `alignas(T) static std::byte storage[sizeof(T)]` + placement new，进程退出时不调用析构函数，彻底规避 SIOF（静态析构顺序灾难）。
- **`thread_local` 析构安全**：使用独立的平凡类型 `thread_local bool tls_destroyed = false;`（**不放在 `ThreadCacheGuard` 内部**），在 `~ThreadCacheGuard()` 开头置位 `true`，同时保护 `Allocate` 与 `Deallocate`——若线程退出期间仍有其他析构调用分配/释放，直接旁路 `ThreadCache` 走 `CentralCache`/`PageCache`。
- **ASan / LSan 约定**：在 `FreeList` 压入/弹出处预留 `#if defined(__SANITIZE_ADDRESS__)` `ASAN_POISON_MEMORY_REGION` / `ASAN_UNPOISON_MEMORY_REGION` 钩子，且 **`SystemFree` 调用 `munmap` 前必须先 unpoison**，防止虚拟地址复用导致误报。

---

## 5. 目录结构规范

```text
common/tcmalloc_lite/
├── CMakeLists.txt
├── tcmalloc_lite_technical_design.md
├── tcmalloc_lite_feature_record.md
├── include/te/mem/
│   ├── tcmalloc_lite.h          # 唯一对外主入口 API
│   ├── pmr_resource.h           # std::pmr::memory_resource 适配器
│   └── object_allocator.h       # 通用 ObjectAllocator<T>（noexcept Release）
├── src/
│   ├── internal/
│   │   ├── common.h             # 常量(kPageShift=12)、SizeClass、FreeList、Span、SpanList
│   │   ├── system_alloc.h       # Linux mmap/munmap/SystemAllocAligned 封装
│   │   ├── object_pool.h        # 内部无依赖 Span/ThreadCache 对象池
│   │   ├── page_map.h           # HashPageMap(过渡) / 3层懒分配原子 RadixPageMap
│   │   ├── thread_cache.h
│   │   ├── central_cache.h
│   │   └── page_cache.h
│   ├── system_alloc.cc
│   ├── thread_cache.cc
│   ├── central_cache.cc
│   ├── page_cache.cc
│   ├── pmr_resource.cc
│   └── tcmalloc_lite.cc
└── tests/
    ├── unit/
    └── bench/
```
