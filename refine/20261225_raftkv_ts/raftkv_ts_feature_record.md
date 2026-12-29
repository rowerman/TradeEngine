# RaftKV 时序存储与压缩增强（raftkv_ts）逐特性开发与验收清单（Rev 2）

本清单将 `refine/20261225_raftkv_ts` 拆分为 **5 个阶段（Phase 0–4）、16 个细粒度 Feature**，严格限定在既有 **`raft_storage/RaftKV`（C++17）** 内部演进，遵守 **零 C++20 污染、保留 `Crc32()` 不变、兼容 v1 SSTable/MANIFEST/Snapshot、防 TTL 幽灵复活** 约束。

> **状态说明**：已完成首轮 `Gemini Helium (High)` 审查并按全部 P0/P1/P2 意见重构；**Phase 0–4（F0.1–F4.2，共 16 个 Feature）已全部完成并通过审查与 C++17 Debug / ASan+UBSan / TSan 全量回归提交**。

---

## Phase 0：基础编码、独立 `Crc32c` 与自包含 `MiniLz4`（前移依赖）

### [x] F0.1 时序 Key 编码规范（`TsKeyCodec`）（commit `56a7dec`）

- **目标**：定义保序大端布局 `prefix + symbol_id(4B) + bucket_ts_ns(8B) + seq(8B)` 及安全前缀/边界解析函数（判定两个 Key 是否同 `symbol_id` 供时间剪枝使用）。
- **文件位置**：`raft_storage/RaftKV/include/raftkv/storage/ts_key_codec.h`、`src/storage/ts_key_codec.cc`
- **测试验收**：随机多标的多时间 Key 字典序严格等于数值序；同/跨 `symbol_id` 解析精确。

### [x] F0.2 新增独立 `Crc32c()` 与块压缩抽象（严禁修改既有 `Crc32()`）（commit `a485b83`）

- **目标**：完整保留既有 `raftkv::Crc32()`（ISO-HDLC，供 v1 格式与 `RaftProxy` 共用）不变，新增独立 **`Crc32c()` / `Crc32cExtend()`**（流式分段更新 + 可选 SSE4.2）；定义 `BlockCodec` 抽象（`kNone`/`kMiniLz4`/`kTsColumnar`）。
- **文件位置**：`raft_storage/RaftKV/include/raftkv/common/crc32.h`、`src/common/crc32.cc`、`include/raftkv/storage/block_codec.h`
- **测试验收**：既有 `Crc32()` 全量测试无变动；`Crc32c()` 匹配 RFC `"123456789" -> 0xE3069283` 且流式与整块结果一致。

### [x] F0.3 自包含轻量 `MiniLz4` 块压缩器（前移至 Phase 0 消除顺序倒置）（commit `1cbcc8d`）

- **目标**：零第三方依赖快速字节块压缩/解压，严格检查 `uncompressed_size <= kSSTableMaxBlockSize` 与输入/输出边界，不可压缩数据自动回退 `kNone`。
- **文件位置**：`raft_storage/RaftKV/include/raftkv/common/mini_lz4.h`、`src/common/mini_lz4.cc`
- **测试验收**：覆盖随机不可压缩、高重复文本、损坏流与解压炸弹头部（返回 `Status::Corruption`）。

---

## Phase 1：列式压缩编码与 SSTable v2 磁盘格式

### [x] F1.1 `DeltaOfDeltaEncoder` / `Decoder`（无 UB 模 $2^{64}$ 减法）（commit `e66d884`）

- **目标**：BitWriter/BitReader 严防 `shift >= 64` UB；差值采用 **`uint64_t` 无符号模 $2^{64}$ 减法**再 bit-preserving 转有符号/ZigZag 编码。
- **文件位置**：`raft_storage/RaftKV/include/raftkv/storage/ts_codecs.h`、`src/storage/ts_codecs.cc`
- **测试验收**：覆盖等间隔、毫秒抖动、倒序回退、`0 <-> UINT64_MAX` 大跨度跳变与单元素/空序列，100% 无损往返。

### [x] F1.2 `GorillaEncoder` / `Decoder`（位模式精确比较）（commit `46045ce`）

- **目标**：支持 IEEE-754 `double`（`std::memcpy` 位模式 XOR，**重复值按 `uint64_t` 位模式相等判断**）与 `int64_t` 定点值（ZigZag + Delta/XOR）。
- **文件位置**：`raft_storage/RaftKV/include/raftkv/storage/ts_codecs.h`、`src/storage/ts_codecs.cc`
- **测试验收**：含 `-0.0` vs `+0.0`、`NaN`、极值与重复价序列，逐比特 100% 无损往返。

### [x] F1.3 `TsBlockBuilder` / `TsBlockReader`（含 `SSTableBuilder` 透明还原契约）（commit `42918e9`）

- **目标**：通过 `SSTableBuilderOptions::enable_ts_columnar` **仅当块内全部条目为 `ValueType::kValue` 且符合 `TsKeyCodec` + 定长 Tick 值格式时**拆列压缩（含 `kDeletion` 墓碑或非 Tick 条目整块回退 `kMiniLz4`/`kNone`）；**独立编码 `InternalKey::sequence` 与 Key 列**，`SSTableReader::Get`/`Iterator` 透明无损还原完整 `BlockEntry{InternalKey, value}`。
- **文件位置**：`raft_storage/RaftKV/include/raftkv/storage/ts_block.h`、`src/storage/ts_block.cc`
- **测试验收**：单块 1,000 条 Tick 往返字节级完全一致，混入非 Tick 值安全回退。

### [x] F1.4 `SSTable` v2（72B Footer + 压缩头 + 8B Trailer）与 v1 兼容（commit `2072136`）

- **目标**：按 §2.1/§2.2 精确布局实现 `kSSTableMagicV2` 72B Footer（含 `meta_offset`/`meta_size`/`footer_crc32c`）与 5B 压缩头 + 8B Trailer（保留 `stored_payload_size` + `crc32c`）；`Open()` 按尾部 8B magic 无缝兼容 v1 48B Footer。
- **文件位置**：`raft_storage/RaftKV/include/raftkv/storage/sstable.h`、`src/storage/sstable.cc`
- **测试验收**：读取旧格式 v1 文件完整通过；v2 启用 `MiniLz4`/`TsColumnar` 往返无损且支持混合 Compaction 升级。

---

## Phase 2：MANIFEST v2、范围剪枝、防复活 TTL 与 `Scan` 增强

### [x] F2.1 `MANIFEST` v2 与 `SSTableTimeMeta` 持久化（兼容 v1）（commit `6f12436`）

- **目标**：升级 `kManifestFormatVersion = 2` 持久化 `has_time_meta`/`min_ts_ns`/`max_ts_ns`/`min_symbol`/`max_symbol`/`tier` 及 `ttl_watermark_ns`；**解码器向后兼容 v1 MANIFEST**（自动填默认值）。
- **文件位置**：`raft_storage/RaftKV/include/raftkv/storage/version_set.h`、`src/storage/version_set.cc`
- **测试验收**：旧 v1 MANIFEST 恢复升级至 v2 后重启读取一致，无 trailing bytes 误报。

### [x] F2.2 基础 `[smallest_key, largest_key]` 与单 symbol 时间剪枝（commit `86e2f6a`）

- **目标**：先补齐既有 `LSMTree::GetLocked`/`ScanLocked` 缺失的文件 `[smallest_key, largest_key]` 范围剪枝；**仅当 `start_key` 与 `end_key` 属同一 `symbol_id` 且 `has_time_meta == true` 时**启用 `[min_ts_ns, max_ts_ns]` 剪枝。
- **文件位置**：`raft_storage/RaftKV/src/storage/lsm_tree.cc`
- **测试验收**：验证跨 symbol 查询不误剪枝、单 symbol 窄时间窗跳过全部无关 SSTable 文件。

### [x] F2.3 防“幽灵复活”的确定性 TTL 整表淘汰（commit `63d34f9`）

- **目标**：严禁使用本地 `wall_clock`；仅当 `has_time_meta == true && ttl_watermark_ns > max_ts_ns && (ttl_watermark_ns - max_ts_ns) > ttl_ns`（防无符号加法溢出）**且更老/更底层中不存在任何与本文件 `[smallest_key, largest_key]` 重叠的残留文件**（除非已过期的重叠文件在**同一次原子 `VersionEdit`** 中一并删除；`has_time_meta == false` 的 v1 文件一律视为不可删除的活跃重叠文件）（多副本 watermark 命令驱动留待后续批次）。
- **文件位置**：`raft_storage/RaftKV/src/storage/compaction.cc`、`src/storage/version_set.cc`、`src/storage/lsm_tree.cc`
- **测试验收**：构造 L0 过期 Tombstone + L2 含同 symbol 旧值/他 symbol 新值的场景，断言**不触发误删、旧数据绝不复活**；无底层重叠过期文件则成功零 Tombstone 淘汰。

### [x] F2.4 冷热分层标记与定向 Compaction 压缩（commit `91f3a43`）

- **目标**：基于 `tier` 标记对热层保留低延迟模式、对冷层在 Compaction 中自动重压缩为 `kMiniLz4`/`kTsColumnar`。
- **文件位置**：`raft_storage/RaftKV/src/storage/version_set.cc`、`src/storage/lsm_tree.cc`
- **测试验收**：热→冷流转压缩率明显提升且读写结果透明一致。

### [x] F2.5 增强既有 `StorageEngine::Scan()`（快照减锁）（commit `195f6ee`）

- **目标**：不新增重复 `RangeScan` API，直接增强既有 `Scan(start_key, end_key, limit, out)`：**在持有 `shared_lock(lifecycle_mutex)` 期间完成 `{active_memtable, immutables, version, snapshot_seq = last_sequence}` 快照并提前获取全部目标 `shared_ptr<SSTableReader>` 后再释放锁**（防并发 `RestoreFromCheckpoint` UAF）；同步为 `MergingIterator` 增加 `max_sequence = snapshot_seq` 过滤防止并发 `Put()` 撕裂快照。
- **文件位置**：`raft_storage/RaftKV/include/raftkv/storage/lsm_tree.h`、`src/storage/lsm_tree.cc`
- **测试验收**：覆盖跨 MemTable + 多层覆盖写/删除场景，结果严格一致且慢扫描期间写线程不卡死。

---

## Phase 3：流式 Snapshot v2 与纯存储基准

### [x] F3.1 流式 `snapshot_bundle` v2（消除整文件读入内存 OOM）（commit `16fcc96`）

- **目标**：保留读取 `RFTSNP01` v1 兼容；新增 `kBundleVersion = 2`，改用固定 64KB 缓冲**流式 `Crc32cExtend`**（替换 `ComputeFileCrcInMemory` 整文件读 `std::string`）+ 可选分块 `MiniLz4` 压缩，并避免解包二次全文件扫描（解包先落盘 `.tmp`，校验通过后再原子 `rename`）。
- **文件位置**：`raft_storage/RaftKV/include/raftkv/raft/snapshot_bundle.h`、`src/raft/snapshot_bundle.cc`
- **测试验收**：大快照打包/解包峰值内存保持 KB 级常量；损坏 1B 立即拦截不覆盖旧状态；兼容读取 v1 快照。

### [x] F3.2 纯存储微基准（`ts_storage_bench.cc`）（commit `4c5c92b`）

- **目标**：独立测试顺序/乱序 Tick 写入吞吐、字节/Tick 压缩比与窄/宽时间窗 `Scan` QPS（将 RPC/网络抖动拆出避免职责混杂）。
- **文件位置**：`raft_storage/RaftKV/tests/ts_storage_bench.cc`
- **测试验收**：Release `-O3` 下产出完整压缩率与吞吐/P99 表格。

---

## Phase 4：对比验收、故障注入与全量回归

### [x] F4.1 行情压缩率与剪枝扫描对比测试（commit `38a9773`, fix `ae4570a`）

- **目标**：对比模拟 `FeedHub` 原始 KV 与 `TsKeyCodec` + `TsColumnar` 存储占用与扫描延迟。
- **文件位置**：`raft_storage/RaftKV/tests/ts_compare_test.cc`
- **测试验收**：定量验证压缩比与剪枝后文件读取数下降。

### [x] F4.2 损坏注入、混合升级与全量 C++17 Sanitizer 回归（commit `02d9cdb`, fix `ae4570a`）

- **目标**：注入 v2 块/Footer/MANIFEST/压缩快照单比特翻转与截断 + 超大 `uncompressed_size` 解压炸弹；跑通全部既有 `RaftKV` 与新增测试。
- **文件位置**：`raft_storage/RaftKV/tests/ts_corruption_test.cc`
- **测试验收**：损坏用例全部返回 `Status::Corruption` 零崩溃；C++17 Debug/ASan+UBSan/TSan 零警告全通过。
