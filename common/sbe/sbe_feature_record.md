# 零拷贝二进制编解码库（sbe）逐特性开发与验收清单（Rev 2）

本清单将 `common/sbe/` 拆分为 **5 个阶段（Phase 0–4）、16 个细粒度 Feature**，基于 **C++20、纯 header-only（`INTERFACE`）**，严格遵守 **零外部依赖、零堆分配、零异常热路径、零反向业务耦合** 约束。

> **状态说明**：已完成首轮 `Gemini Helium (High)` 审查并按全部 P1/P2 意见重构；当前全部特性仍为待开发（`[ ]`）。

---

## Phase 0：工程脚手架与编译期基座

### [x] F0.1 初始化 `common/sbe` 纯 header-only CMake 工程

- **目标**：定死 `te_sbe` 为纯 `INTERFACE` target（alias `te::sbe`），`target_compile_features(... INTERFACE cxx_std_20)`；测试目标开启 `-Wall -Wextra -Wpedantic -Werror` 及 ASan/UBSan 预设。
- **文件位置**：`common/sbe/CMakeLists.txt`、`include/te/sbe/`、`tests/`
- **核心约束**：零外部依赖，不依赖 Boost、构建期代码生成器或任何业务模块。
- **测试验收**：独立构建通过 `smoke_test`，C++20 `std::span`/`std::bit_cast`/`concepts` 探测正常。

### [x] F0.2 字节序、防 sNaN 未对齐访问与错误契约

- **目标**：定义 `Endianness`、`CodecStatus`（含 `kSchemaMismatch`/`kMaxDepthExceeded`/`kDivideByZero`）与 `LoadUnaligned`/`StoreUnaligned`；**浮点类型先在无符号整数上完成字节序交换**，仅在主机序两端 `std::bit_cast`（加 `is_iec559` 静态断言）。
- **文件位置**：`include/te/sbe/status.h`、`include/te/sbe/endian.h`
- **测试验收**：偏移 +1/+3/+7 未对齐读写全部标量与含 sNaN 位模式的 `float`/`double` 字节级无损，UBSan alignment 零告警。

---

## Phase 1：定长消息头、Flyweight 视图与基本字段类型

### [x] F1.1 `MessageHeader` 定长帧头编解码

- **目标**：实现 8B 标准头（`block_length`/`template_id`/`schema_id`/`version`）的 `noexcept` 编解码与 `schema_id`/`template_id` 校验。
- **文件位置**：`include/te/sbe/message_header.h`
- **测试验收**：覆盖小端/大端往返、0..7B 截断返回 `kTruncated`、错 `schema_id`/`template_id` 拦截。

### [x] F1.2 `DecoderCursor` / `EncoderCursor` 与 `FixedBlock` 视图

- **目标**：在 `EnterBlock(acting_block_len, acting_version)` 处一次性减法校验 `acting_block_len <= Remaining()`；所有内部偏移校验一律采用减法形式防整数溢出；`FinishBlock()` 严格按 `acting_block_length` 推进。
- **文件位置**：`include/te/sbe/fixed_block.h`
- **测试验收**：验证越界读写均返回 `kTruncated`/`kOverflow` 且不污染尾部哨兵字节；极端 `offset = SIZE_MAX` 不回绕。

### [x] F1.3 字段描述器、定长字符数组与 `ScaledDecimal<Scale>`

- **目标**：实现 `FieldDesc<Offset, T, SinceVersion, DefaultValue>`（含编译期默认值参数）；定长 ASCII 字符串仅裁剪**尾部** `\0`/空格；`ScaledDecimal<Scale>` 提供无异常转换/加减及返回 `Result` 的 `__extension__ __int128` 乘除（含除零/溢出检查与明确向零/四舍五入策略）。
- **文件位置**：`include/te/sbe/fields.h`
- **测试验收**：覆盖中间含空格字符数组保留、`ScaledDecimal` 乘除溢出与除零拦截。

### [x] F1.4 `BitSetView<Bits>` 零拷贝位域标志

- **目标**：支持 8/16/32/64 位编译期位域标志读写，直接映射字节序安全的整数槽位。
- **文件位置**：`include/te/sbe/bit_set.h`
- **测试验收**：跨字节标志读写、大/小端一致性、非法位下标编译期 `static_assert` 拦截。

---

## Phase 2：重复组、变长数据与 Schema 演化

### [ ] F2.1 `RepeatingGroupReader` / `Writer`（扁平 vs 嵌套游标）

- **目标**：实现 4B 组头（`block_length`, `num_in_group`）；**扁平定长组**拦截 `num_in_group > 0 && acting_block_length == 0`（`kInvalidLength`）并施加 `max_group_count` 上限（`kGroupCountOverflow`），支持 64 位防溢出预检与 `O(1)` 跳过；**嵌套/变长组**严格顺序推进游标并强制 `kMaxGroupDepth = 8` 上限；`GroupWriter::Finish()` 回填 `num_in_group` 并锁止跨级回写。
- **文件位置**：`include/te/sbe/repeating_group.h`
- **测试验收**：0/1/100 项往返、`num_in_group = 65535` 恶包拦截、嵌套 2 级与超深（>8 级）返回 `kMaxDepthExceeded`。

### [ ] F2.2 `VarDataReader` / `Writer` 变长字节槽

- **目标**：支持 2B/4B 长度前缀零拷贝视图，严格用减法校验 `len <= Remaining()` 防 32 位游标溢出。
- **文件位置**：`include/te/sbe/var_data.h`
- **测试验收**：空载荷、最大长度边界、`len = UINT32_MAX` 恶包拦截且零堆分配。

### [ ] F2.3 Schema 前向/后向版本演化（`acting_version` + `acting_block_length`）

- **目标**：严格先判 `acting_version < field.since_version`（返回 `kOk` + `DefaultValue`，防止误读旧版 padding 复用字节）；若 `acting_version >= field.since_version` 且越出 `acting_block_length` 则**一律返回 `kTruncated`**（不豁免 `since_version > 0`）；旧解码器按 `acting_block_length` 跳过未知尾部字段。
- **文件位置**：`include/te/sbe/fields.h`、`include/te/sbe/repeating_group.h`
- **测试验收**：构造旧版尾部含非零垃圾 padding 字节的 v1 消息由 v2 解码，断言新增字段严格返回 `DefaultValue` 而非垃圾值。

### [ ] F2.4 编译期 `SchemaBounds` 与 `TemplateDispatcher`

- **目标**：静态校验字段不重叠、不超 `kBlockLength`；`TemplateDispatcher` 同时校验 `schema_id` 与 `template_id` 并附编译期 `(schema_id, template_id)` 唯一性 `static_assert`。
- **文件位置**：`include/te/sbe/schema_dsl.h`、`include/te/sbe/dispatcher.h`
- **测试验收**：多 Schema 同 `template_id` 精确隔离路由、未知模板安全回落。

---

## Phase 3：完整性校验与批量帧编解码

### [ ] F3.1 独立 CRC32C（`__x86_64__` + `target("sse4.2")` 隔离）

- **目标**：内置独立 Castagnoli CRC32C（有意不依赖其他未合入 Batch），硬件函数隔离在 `#if defined(__x86_64__)` 与 `__attribute__((target("sse4.2")))` 内防 32 位构建错误与老 CPU `SIGILL`；未对齐块走 `std::memcpy`。
- **文件位置**：`include/te/sbe/crc32c.h`
- **测试验收**：`"123456789"` → `0xE3069283`；未对齐偏移 +1/+3/+5 及长度 0..64 逐字节比对软硬结果 100% 一致。

### [ ] F3.2 冻结 24B `EnvelopeCodec`（CRC32C 置零覆盖 header+payload）

- **目标**：实现 §3.2 冻结布局（2B magic + 1B version + 1B flags + 4B `payload_size` + 8B seq + 4B `crc32c` + 4B reserved，默认上限 16 MiB），`crc32c` 字段置 0 后覆盖 `header || payload`；支持粘包/半包 `kNeedMoreData`。
- **文件位置**：`include/te/sbe/envelope.h`
- **测试验收**：逐字节喂入、粘包多帧、超限长度拒断、单比特翻转校验拦截。

### [ ] F3.3 零拷贝批量帧打包/拆包（`BatchFrameCodec`）

- **目标**：在单个预分配缓冲区连续打包多条异构 SBE 消息，支持只读单遍迭代；空间不足返回 `kOverflow` 且不写半帧。
- **文件位置**：`include/te/sbe/batch_frame.h`
- **测试验收**：混合打包 128 条含空 VarData 与嵌套组的消息单遍解码无损。

---

## Phase 4：协议对照、Fuzz 边界与性能基准

### [ ] F4.1 `gateway` 订单/行情协议语义等价对照测试

- **目标**：不修改 `trade_engine/gateway` 源码，在测试中映射订单消息及 `md_wire.h` 三帧聚合 L2 快照（`SnapshotBegin`/`SnapshotLevel`/`SnapshotEnd`）与 SBE 单帧重复组的**字段级语义等价性**（不混淆 IEEE CRC32 与 CRC32C）。
- **文件位置**：`common/sbe/tests/gateway_wire_compare_test.cc`
- **测试验收**：随机 10,000 组订单与多档 L2 快照语义字段 100% 一致。

### [ ] F4.2 确定性 Fuzz 与畸形包边界测试

- **目标**：固定种子生成 1,000,000 次截断、长度篡改、嵌套超深、版本错乱、sNaN 位模式输入。
- **文件位置**：`common/sbe/tests/fuzz_decode_test.cc`
- **测试验收**：ASan+UBSan 下零崩溃、零越界、零未对齐访问、零泄漏。

### [ ] F4.3 `te::sbe` vs `gateway::wire` 性能基准报告（含无校验对照）

- **目标**：Release `-O3` 分别测定“含各自校验”与“无校验纯编解码”两组场景的单帧延迟（ns/msg）与吞吐（M msg/s），验证热路径零堆分配。
- **文件位置**：`common/sbe/tests/bench/sbe_bench.cc`
- **测试验收**：产出公平口径对比表并验证零堆分配计数。
