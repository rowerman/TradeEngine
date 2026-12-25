# MatchEngine 四路分配器横向基准报告（I2.3）

> 对应任务：`refine/20261225` Phase 2 / I2.3  
> 基准程序：[allocator_four_way_bench.cc](file:///home/hanwen/C++/TradeEngine/trade_engine/MatchEngine/tests/bench/allocator_four_way_bench.cc)  
> 价位布局：`PriceLevelLayout::kSparseOrdered`（同时覆盖 `OrderNodeAllocatorPolicy` 与 `std::pmr::memory_resource*`）

---

## 1. 测试环境与编译参数

| 项目 | 配置 |
| :--- | :--- |
| 操作系统 | `Linux zhanghanwen 6.8.0-155-generic #155-Ubuntu SMP PREEMPT_DYNAMIC x86_64` |
| CPU | `Intel(R) Xeon(R) Gold 6330 CPU @ 2.00GHz`（16 vCPU，4 sockets × 4 cores × 1 thread/core） |
| 缓存 | L1d 512 KiB (×16) / L1i 512 KiB (×16) / L2 64 MiB (×16) / L3 64 MiB (×4) |
| 内存 | 15 GiB RAM（测试时约 14 GiB available），4.0 GiB Swap |
| 编译器 | `g++ (Ubuntu 13.3.0-6ubuntu2~24.04.2) 13.3.0` |
| 构建工具 | `CMake 3.28.3` |
| CMake 参数 | `-DCMAKE_BUILD_TYPE=Release -DMATCHCORE_ENABLE_TCMALLOC_LITE=ON`（`CMAKE_CXX_FLAGS_RELEASE="-O3 -DNDEBUG"`） |
| 告警选项 | `-Wall -Wextra -Wpedantic -Werror`（零新增告警） |
| CTest 状态 | `107/107` 全部通过（`allocator_four_way_bench` 未加入 `ctest`） |

---

## 2. 被测四路配置说明

所有配置均使用完全相同的 `OrderBook<32768, NodeAlloc, PriceLevelLayout::kSparseOrdered>`、`FlatOrderIndex<32768>` 与 `SparsePriceLevelTable`（底层 `std::map`），仅替换节点分配器与价位表 `std::pmr::memory_resource*`：

| 简称 | `OrderNode` 分配器（72 B/节点） | `SparsePriceLevelTable` PMR 资源 | `sizeof(OrderBook)` |
| :--- | :--- | :--- | ---: |
| `FixedObjectPool+book_pmr` | `matchcore::OrderPool<OrderNode, 32768>`（实为 `common_ds::FixedObjectPool`：对象内联预分配 buffer + `monotonic_buffer_resource` + 侵入式空闲链表） | 默认内置 `OrderBook::book_resource_`（`std::pmr::unsynchronized_pool_resource`） | 2,363,888 B (~2.25 MiB) |
| `pmr::unsync_pool` | `PmrUnsyncPoolNodeAllocator`（每簿独占 `std::pmr::unsynchronized_pool_resource`，`nothrow` 包装） | 每分片独立 `std::pmr::unsynchronized_pool_resource` | 未单独打印（内联含 `unsynchronized_pool_resource`） |
| `te::mem (TcMallocLite)` | `matchcore::TcMallocOrderNodeAllocator`（包装 `te::mem::AllocateAligned` / `DeallocateAligned`，`nothrow`） | 每分片 `te::mem::TcMallocResource` | 320 B |
| `glibc malloc/free` | `MallocOrderNodeAllocator`（包装 `std::malloc` / `std::free`，`nothrow`） | `std::pmr::new_delete_resource()` | 320 B |

> \* `FlatOrderIndex` 的桶数组与槽位数组在 4 路配置中均通过堆上 `std::unique_ptr` 分配，`sizeof(OrderBook)` 仅反映内联对象大小。  
> \* `common/tcmalloc_lite` 的 `te::mem::ObjectAllocator<T>` 在 OOM 时抛 `std::bad_alloc`，不符合 `OrderBook` 空指针拒绝契约，因此第 3 路直接复用 `MatchEngine` 侧已接入的 `nothrow` 版 `TcMallocOrderNodeAllocator`。

---

## 3. 工作负载与测量方法

- **确定性订单流**：固定种子 `0x20261225ULL` + 参考簿预生成，包含限价被动挂单（价格围绕随机游走中间价 ±350 ticks）、主动跨价限价单（扫档连续撮合）与随机撤单（活跃上限 `24,000` / 容量 `32,768`，峰值占用约 73%，触发上限控流后实际撤单命令占比约 33.2%）。
  - `commands_per_shard = 500,000`（`new_orders = 333,940`，`cancel_cmds = 166,060`）
  - `warmup = 50,000`（每次测量前预热线程缓存与分支预测）
  - 结束时盘口深度：`end_bid_levels = 842`，`end_ask_levels = 526`，`active = 23,999`
- **双阶段无干扰采样**：
  1. **纯吞吐阶段**：多线程经 `std::barrier` 同步起跑，热循环**不调用** `Clock::now()`，以 `total_orders / max_thread_elapsed_s` 计算聚合吞吐（orders/s）。
  2. **逐笔延迟 + 校验和阶段**：记录每笔 `book.Process()` 的 `steady_clock::now()` 耗时（汇总全部线程样本后排序计算 P50 / P99 / P99.9）。本机校准单次 `steady_clock::now()` 平均耗时约 `32.6 ns`，因此延迟列包含计时器调用开销（四路开销一致，不影响相对比较）。
- **抗偏差措施**：每组线程数执行 `rounds = 5` 轮，每轮**轮转** 4 路配置的执行顺序 `(r + offset) % 4`，汇总取 5 轮中位数并同时给出最小/最大吞吐范围。
- **一致性校验和（4 路 × 1/4/8 线程 × 5 轮全部一致通过）**：

```text
acks=333940 trades=140292 cancels=166060 rejects=0 deltas=568810 exec_qty=1475973 active=23999 best_bid=100113 best_ask=100117 hash=0x4b00343e66fb2090
```

---

## 4. 可复现命令

```bash
# 构建（Release + MATCHCORE_ENABLE_TCMALLOC_LITE=ON）
cmake -S trade_engine/MatchEngine -B /tmp/te_i23_rel \
  -DCMAKE_BUILD_TYPE=Release \
  -DMATCHCORE_ENABLE_TCMALLOC_LITE=ON
cmake --build /tmp/te_i23_rel -j$(nproc)

# 验证单测（107/107）且 allocator_four_way_bench 未加入 ctest
ctest --test-dir /tmp/te_i23_rel -N | grep -i allocator_four_way_bench || echo "OK: not in ctest"
ctest --test-dir /tmp/te_i23_rel --output-on-failure -j4

# 运行四路横向基准（1 / 4 / 8 线程，各 5 轮）
/tmp/te_i23_rel/allocator_four_way_bench --commands 500000 --rounds 5

# 单独进程测量各配置 Peak RSS（1 线程与 8 线程）
for t in 1 8; do
  for c in fixed_pool pmr_pool tcmalloc_lite glibc_malloc; do
    /tmp/te_i23_rel/allocator_four_way_bench --commands 500000 --rounds 1 --threads "$t" --config "$c"
  done
done

# 清理临时构建目录
rm -rf /tmp/te_i23_rel
```

---

## 5. 实测对比结果（5 轮中位数）

### 5.1 单线程（1 分片）

| Allocator | med orders/s | min orders/s | max orders/s | 相对基线 | P50 ns | P99 ns | P99.9 ns | Checksum |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| `FixedObjectPool+book_pmr` | 7,747,350 | 7,645,655 | 7,832,488 | 100.0% | 154 | 477 | 743 | OK |
| `te::mem (TcMallocLite)` | 7,166,631 | 7,051,834 | 7,224,737 | 92.5% | 163 | 497 | 786 | OK |
| `glibc malloc/free` | 7,018,530 | 6,879,666 | 7,054,997 | 90.6% | 168 | 512 | 783 | OK |
| `pmr::unsync_pool` | 4,791,372 | 4,769,181 | 4,846,146 | 61.8% | 218 | 661 | 1,006 | OK |

### 5.2 多分片 4 线程（每线程 1 个独立 `OrderBook`）

| Allocator | med orders/s | min orders/s | max orders/s | 扩展倍数 (vs 1T) | 相对基线 | P50 ns | P99 ns | P99.9 ns | Checksum |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| `FixedObjectPool+book_pmr` | 31,248,107 | 30,907,564 | 31,663,377 | 4.03× | 100.0% | 155 | 469 | 725 | OK |
| `glibc malloc/free` | 27,762,071 | 27,437,011 | 28,109,252 | 3.96× | 88.8% | 168 | 512 | 787 | OK |
| `te::mem (TcMallocLite)` | 27,100,723 | 26,590,347 | 27,365,670 | 3.78× | 86.7% | 168 | 507 | 801 | OK |
| `pmr::unsync_pool` | 19,006,721 | 18,887,212 | 19,189,816 | 3.97× | 60.8% | 220 | 665 | 1,009 | OK |

### 5.3 多分片 8 线程（每线程 1 个独立 `OrderBook`）

| Allocator | med orders/s | min orders/s | max orders/s | 扩展倍数 (vs 1T) | 相对基线 | P50 ns | P99 ns | P99.9 ns | Checksum |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| `FixedObjectPool+book_pmr` | 59,344,847 | 59,036,386 | 60,294,945 | 7.66× | 100.0% | 158 | 510 | 793 | OK |
| `glibc malloc/free` | 52,539,925 | 52,509,230 | 53,797,749 | 7.49× | 88.5% | 173 | 570 | 896 | OK |
| `te::mem (TcMallocLite)` | 49,129,071 | 48,121,875 | 49,535,177 | 6.86× | 82.8% | 174 | 552 | 883 | OK |
| `pmr::unsync_pool` | 36,411,198 | 23,788,588 | 37,167,628 | 7.60× | 61.4% | 228 | 714 | 1,129 | OK |

> 注：`pmr::unsync_pool` 在 8 线程中出现一轮低谷（23.79M ops/s），属宿主机多核调度抖动；中位数与单轮隔离复测（36.92M ops/s）高度吻合。

### 5.4 独立进程 Peak RSS 与 `te::mem` 页统计

单轮独立进程 `--config` 运行测得 `ru_maxrss`（含所有配置共享的约 61.04 MiB 命令向量与汇总阶段每线程约 7.63 MiB 延迟采样缓冲峰值基线）：

| Allocator | 1 线程 Peak RSS (KiB) | 8 线程 Peak RSS (KiB) | 备注 |
| :--- | ---: | ---: | :--- |
| `te::mem (TcMallocLite)` | 83,072 | 184,964 | 8 线程下四路最低 |
| `glibc malloc/free` | 83,076 | 185,472 | 与 `te::mem` 基本持平 |
| `FixedObjectPool+book_pmr` | 83,712 | 189,440 | 内联预分配约 2.25 MiB/分片 |
| `pmr::unsync_pool` | 83,968 | 191,620 | 8 线程下四路最高 |

全量基准结束时 `te::mem::GetStats()`：
- `os_allocated_bytes = 16,154,624`（~15.41 MiB）
- `os_freed_bytes = 0`
- `active_spans = 0`（所有分片析构后零活跃 Span 泄漏）
- `free_pages = 3,840`（全部空闲页保留在 `PageCache` 中供跨分片复用）

---

## 6. 结果分析与架构取舍建议

1. **`FixedObjectPool+book_pmr`（现网默认）仍是纯热路径最优解**
   - 单线程吞吐 `7.75M ops/s`，8 线程扩展 `7.66×` 达 `59.34M ops/s`，P50/P99/P99.9 全面领先（8T 下 `158 / 510 / 793 ns`）。
   - 原因：`OrderNode` 分配/回收走侵入式单链表 O(1) 指针弹出/压入，无锁、无虚函数、无中央缓存交互，且预分配连续数组具备最佳空间局部性。
   - 代价：每张订单簿静态预留 `~2.25 MiB`（`OrderCapacity = 32,768`）；在“大量冷门标的、单标的实际挂单很少、但每标的必须配置大上限”的场景下会造成明显内存浪费。

2. **`te::mem (TcMallocLite)` 是极具竞争力的按需分配替代方案，暂不建议替换默认 `FixedObjectPool`**
   - 单线程达到现网基线的 **92.5%**（`7.17M ops/s`），**优于 `glibc malloc` +2.1%**，P50 仅比 `FixedObjectPool` 慢 `9 ns`（`163` vs `154 ns`）。
   - 8 线程下吞吐达 `49.13M ops/s`（基线的 82.8%、`glibc malloc` 的 93.5%），**P99/P99.9 尾延迟反而优于 `glibc malloc`**（`552 / 883 ns` vs `570 / 896 ns`），且 8 线程 Peak RSS 四路最低（`184,964 KiB`），`sizeof(TcMallocBook)` 仅 `320 B`。
   - **多线程吞吐略低于 `glibc malloc`（-2.4% @ 4T，-6.5% @ 8T）的已知原因**：8 个同构分片同步建簿/清簿时，全部线程竞争 `CentralCache` 中相同两个 size-class 桶锁（72 B `OrderNode` 与 `std::map` 节点）以及全局 `PageCache` 锁；而 `glibc malloc` 具备独立 per-thread arena。若后续 `common/tcmalloc_lite` 引入更大的 `ThreadCache` 批次或更细粒度的 `CentralCache` 分片，可扩展性有望进一步逼近 `FixedObjectPool`。

3. **`glibc malloc/free` 表现稳健但尾延迟与内存略逊于 `te::mem`**
   - 在 GCC 13.3 + glibc 环境下，得益于 per-thread arena 与 tcache，8 线程扩展性达 `7.49×`（`52.54M ops/s`），但 1T 吞吐与 8T P99/P99.9 均略逊于 `te::mem (TcMallocLite)`，且无内部统计/页池可观测性。

4. **`std::pmr::unsynchronized_pool_resource` 不适合作为高频 `OrderNode` 分配器**
   - 吞吐仅现网基线的 **60.8%–61.8%**，P50/P99/P99.9 均显著偏高（1T: `218 / 661 / 1,006 ns`），8 线程 Peak RSS 亦最高。
   - 主要开销来自 libstdc++ `unsynchronized_pool_resource` 对每次 `allocate`/`deallocate` 的虚函数分发、池查找与 chunk 跟踪开销，叠加 `OrderNode` 高频随机生命周期下的分配/回收成本。

### 适用场景矩阵

| 分配器 | 推荐场景 | 结论 |
| :--- | :--- | :--- |
| `FixedObjectPool+book_pmr` | 固定/有界标的数、极致吞吐与尾延迟优先（现网核心主干标的） | **保持默认** |
| `te::mem (TcMallocLite)` | 海量稀疏标的 / 动态扩容、内存占用与可观测性敏感、且需保持接近基线吞吐与优秀尾延迟 | **推荐保留为可选开关（`MATCHCORE_ENABLE_TCMALLOC_LITE`）** |
| `glibc malloc/free` | 临时对照基线或无额外依赖的通用原型 | 仅作基准对照 |
| `pmr::unsync_pool` | 低频价位表等辅助结构；不建议用于高频 `OrderNode` 热路径 | 不推荐替换节点池 |
