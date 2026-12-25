# RaftKV 时序存储与压缩增强（raftkv_ts）技术设计文档（Rev 2）

## 1. 项目概述与设计目标

本演进方案面向已有分布式存储核心 `raft_storage/RaftKV`（**C++17**），在不破坏任何既有 v1 持久化数据格式与 `RaftPD`/`RaftProxy` 契约的前提下，为其 LSM-Tree 引擎增加 **Key 范围剪枝、独立 `Crc32c()`、自包含 `MiniLz4`、SSTable v2（扩展 Footer + 压缩块头 + 时间/符号元数据）、MANIFEST v2（向后兼容 v1）、防复活 TTL 淘汰与流式压缩 Snapshot v2**。

### 1.1 C++ 标准与绝对兼容性红线

- 严格保持 **`RaftKV` 既有 C++17 标准**，不引入任何 C++20 特性。
- **严禁原地修改 `raftkv::Crc32()` 语义**：经核对 `raft_storage/RaftKV/include/raftkv/common/crc32.h`、`src/common/crc32.cc`，既有 `Crc32()` 使用 ISO-HDLC（`0xEDB88320U`）并被 `raft_log.cc`、`version_set.cc`、`sstable.cc` 与 `RaftProxy`（经 `ExternalProject_Add`）共用。本演进**完整保留 `Crc32()` 不变**，另行新增独立函数 **`Crc32c()` / `Crc32cExtend()`**（Castagnoli），仅应用于 v2 新格式（`RaftLog` 已自带 CRC32 校验，本批次**不**修改 `RaftLog` 磁盘格式）。
- **零第三方强制依赖**：自包含轻量 `MiniLz4` 块压缩（前移至 Phase 0/1，位于 SSTable v2 之前）。

---

## 2. SSTable v2 与 MANIFEST v2 精确磁盘布局（修复 v1 已满冲突）

### 2.1 SSTable v2 Footer 布局（按末尾 8B `magic` 区分 v1 48B vs v2 72B）

既有 `sstable.h`/`sstable.cc` 中 v1 Footer（`kSSTableFooterSize = 48`）已被 `filter_offset(8)+filter_size(8)+index_offset(8)+index_size(8)+entry_count(8)+magic(8)` 完全占满。v2 **保留 v1 48B 读取路径完全兼容**，新增 **v2 72B Footer**：

| 偏移 | 长度 | 字段 |
|---:|---:|---|
| 0 | 8 | `filter_offset` |
| 8 | 8 | `filter_size` |
| 16 | 8 | `index_offset` |
| 24 | 8 | `index_size` |
| 32 | 8 | `entry_count` |
| 40 | 8 | `meta_offset`（指向 `SSTableTimeMeta` 扩展块：含 `has_time_meta`/`min_ts_ns`/`max_ts_ns`/`min_symbol`/`max_symbol`/`tier`） |
| 48 | 8 | `meta_size`（无 meta 时为 0） |
| 56 | 8 | `footer_crc32c`（覆盖 0..55） |
| 64 | 8 | `magic = kSSTableMagicV2 (0x3254535353564B52ULL)` |

`SSTableReader::Open()` 先读文件末尾 8B `magic`：若为 `kSSTableMagicV1` 走旧 48B Footer（`has_time_meta = false`）；若为 `kSSTableMagicV2` 走新 72B Footer，并同步满足 `expected_offset == filter_offset` 与 `meta_offset + meta_size == footer_offset`。

### 2.2 v2 Block 磁盘布局与 Trailer（保留 8B Trailer + 显式 `uncompressed_size`）

既有 v1 8B Trailer 为 `payload_size(4B) + crc32(4B)`。v2 **不丢弃 `payload_size`**：
- 当 `compression_type == kNone`：保留 `raw_payload + [compressed_flag=0 | payload_size(31b)](4B) + crc32c(4B)`。
- 当 `compression_type != kNone`：在压缩数据前写入 **5B 压缩头**（`compression_type(1B) + uncompressed_size(4B)`），后接 `compressed_bytes`，末尾 8B Trailer 为 `[compressed_flag=1 | stored_payload_size(31b)](4B) + crc32c(4B)`。
- **CRC32C 覆盖整个 `stored_payload`（含 5B 压缩头）**；解压前强校验 CRC32C 通过且 `uncompressed_size <= kSSTableMaxBlockSize`，彻底防解压炸弹 OOM。

### 2.3 MANIFEST v2 格式版本（向后兼容 v1）

经核对 `src/storage/version_set.cc`：`kManifestFormatVersion = 1` 且解码器强校验无 trailing bytes。本演进升级至 **`kManifestFormatVersion = 2`**，在 `FileMetaData` 中新增持久化 `has_time_meta`、`min_ts_ns`、`max_ts_ns`、`min_symbol`、`max_symbol`、`tier`；**读取器显式兼容 `format_version == 1`**（自动填充默认值 `has_time_meta = false, tier = 0`）。

---

## 3. 核心算法、范围剪枝与一致性不变量

- **基础 Key 范围剪枝优先**：经核对 `src/storage/lsm_tree.cc`，既有 `GetLocked` / `ScanLocked` **尚未做 `[smallest_key, largest_key]` 剪枝**（全遍历每层所有文件）且全程持有 `shared_lock<shared_mutex> lifecycle_mutex`。F2.2 先补齐 `[smallest_key, largest_key]` 剪枝，再增加时间剪枝（**仅当 `start_key` 与 `end_key` 属于同一 `symbol_id` 且 `has_time_meta == true` 时**才启用 `[min_ts_ns, max_ts_ns]` 剪枝！跨多个 `symbol_id` 退化为 Key 范围剪枝）。
- **增强既有 `StorageEngine::Scan()`（不新建重复 `RangeScan`，防 `Restore` UAF 与快照撕裂）**：在持有 `shared_lock(lifecycle_mutex)` 期间**完成 `{active_memtable, immutables, version, snapshot_seq = last_sequence}` 快照并提前获取全部目标 `shared_ptr<SSTableReader>` 后再释放锁**（防并发 `RestoreFromCheckpoint` 重置 `versions` 导致 UAF）；同时为 `MergingIterator` 增加 `max_sequence = snapshot_seq` 过滤（防止并发 `Put()` 污染扫描快照）。
- **防“幽灵复活”的 TTL 整表淘汰铁律**：
  - 按 `TsKeyCodec` 布局 `symbol_id(4B) + bucket_ts_ns(8B) + seq(8B)`，跨 symbol 的高层 SSTable `[min_ts_ns, max_ts_ns]` 极大；若 L0 过期 Tombstone 被丢弃而高层旧值留存（含同样已过期但延迟删除的文件，或未知时间的 v1 文件），**旧数据会复活**！
  - **强制淘汰前置条件**：目标文件必须满足 `has_time_meta == true && ttl_watermark_ns > max_ts_ns && (ttl_watermark_ns - max_ts_ns) > ttl_ns`（防 `uint64_t` 加法溢出），**且所有更老/更底层中不存在任何与本文件 `[smallest_key, largest_key]` 重叠的残留文件**（除非这些同样已过期的重叠文件在**同一次原子 `VersionEdit`** 中一并删除；且所有 **`has_time_meta == false` 的 v1 文件一律视为不可删除的活跃重叠文件**）。
  - **Raft 多副本一致性边界**：本批次在存储层提供**确定性外部输入 `ttl_watermark_ns` 接口**（严禁节点本地 `wall_clock` 驱动淘汰！）；`ttl_watermark_ns` 持久化至 MANIFEST v2，并明确注明“由 Raft 状态机命令/PD 统一推进 watermark 留待后续控制面集成批次”。
- **`TsBlock` 与 `SSTableBuilder` 无损 MVCC 集成契约**：经核对 `sstable.cc`，`SSTableReader::Get`/`Iterator` 解码完整 `BlockEntry{InternalKey{user_key, sequence, type}, value}` 并以 `CompareInternalKeys` 二分查找。因此 `kTsColumnar` **仅当块内全部条目均为 `ValueType::kValue` 且符合 `TsKeyCodec` + 定长 Tick 值格式时启用**（含 `kDeletion` 墓碑或非 Tick 条目整块回退 `kMiniLz4`/`kNone`），并在块内独立编码 `InternalKey::sequence` 与 Key 列，保证逐字段无损还原完整 `BlockEntry`。
- **无 UB 位编码**：
  - `DeltaOfDelta` 对 `uint64_t` 时间戳采用**无符号模 $2^{64}$ 减法**再 bit-preserving 转有符号/ZigZag（彻底消除大跨度/倒序有符号减法 UB），保护 `shift >= 64`；
  - `Gorilla` 使用 `std::memcpy` 转换为 `uint64_t` 位模式，**重复值比较按位模式相等**（正确区分 `-0.0` vs `+0.0` 与 `NaN` bit-exact 还原）。
- **流式 `snapshot_bundle` v2**：核对 `src/raft/snapshot_bundle.cc`，现有 `RFTSNP01` v1 通过 `ComputeFileCrcInMemory` 把**整个 SSTable 读入单个 `std::string`** 算 CRC 且重复读取。v2（`kBundleVersion = 2`，兼容读取 v1）改用固定 64KB 缓冲区**流式 `Crc32cExtend`** + 可选分块 `MiniLz4` 压缩，消除 OOM 风险。

---

## 4. 验证策略

- **向后兼容性**：加载旧版 v1 SSTable、v1 MANIFEST、v1 `RFTSNP01` 快照以及与 `Crc32()` 共存回归。
- **一致性与损坏测试**：测试 TTL 墓碑下旧数据**不复活**、跨 symbol `Scan` 不误剪枝、损坏压缩头/超大 `uncompressed_size` 解压炸弹拦截、单比特翻转快照/SSTable 返回 `Status::Corruption`。
- **性能基准**：拆分纯存储基准（`ts_storage_bench.cc`：压缩比、写入、窄/宽 `Scan` QPS）与可选 RPC/Compaction 并发抖动基准。
