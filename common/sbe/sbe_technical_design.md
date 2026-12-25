# 零拷贝二进制编解码库（sbe）技术设计文档（Rev 2）

## 1. 项目概述与设计目标

本项目旨在构建一个 **C++20、零外部依赖、纯 header-only（`INTERFACE`）、零堆分配、零拷贝** 的定长二进制协议编解码库（目录 `common/sbe/`，命名空间 `te::sbe`，CMake target `te::sbe`），参考 Simple Binary Encoding（SBE）设计理念。

> **与既有 `gateway` 协议的边界说明**：经核对 `trade_engine/gateway/include/gateway/protocol/wire_frame.h` 与 `md_wire.h`，既有 `gateway` 采用 24B 大端头、硬限制 `kMaxWireFrameBytes = 128`、**IEEE CRC32（`0xEDB88320U`）**，并将 L2 快照拆分为 3 条扁平独立消息（`SnapshotBeginMessage` / `SnapshotLevelMessage` / `SnapshotEndMessage`）。`common/sbe/` **不修改**既有 `gateway` 代码；Phase 4 对照测试仅做**字段级语义映射等价性验证**（而非字节级或 CRC 类型混同比较）。

### 1.1 C++ 标准与构建兼容性决策

- 采用 **纯 header-only `INTERFACE` target `te_sbe`（alias `te::sbe`）**，使用 `target_compile_features(te_sbe INTERFACE cxx_std_20)`（`inline constexpr` 查表，无独立 `.cc` 链接负担）。
- 测试目标开启 `-Wall -Wextra -Wpedantic -Werror` 及 ASan/UBSan。

### 1.2 核心设计目标

- **热路径零拷贝、零堆分配、零异常**：全部读写接口 `noexcept`，直接操作 `std::span<std::byte>` / `std::span<const std::byte>`，以 `CodecStatus` 返回错误。
- **严格别名与未对齐安全**：所有标量读写经 `std::memcpy` 到局部无符号整数 → 字节序交换 → 仅在主机序两端 `std::bit_cast` 到目标浮点/有符号类型（避免 sNaN 在交换前触发静默篡改或平台异常）。
- **Schema 版本演化与嵌套游标安全**：显式传递 `acting_block_length` 与 `acting_version`；区分扁平定长重复组与含嵌套/变长重复组的顺序游标模型。

---

## 2. 整体分层架构

```text
+-------------------------------------------------------------------+
| 调用方协议层（如 gateway 字段级语义对照测试 / 自定义业务 Schema）     |
+-------------------------------------------------------------------+
                |  EncoderCursor / DecoderCursor / BatchFrameCodec
                v
+-------------------------------------------------------------------+
| [Layer 3] 批量帧、信封与静态 Schema 校验                            |
| - EnvelopeCodec（冻结 24B 布局 + CRC32C 置零校验覆盖 header+payload）|
| - BatchFrameCodec（多消息合并打包 + 逐帧边界隔离）                  |
| - Crc32c（独立 header-only，target("sse4.2") 隔离 + 64位架构守卫）  |
| - SchemaTraits & TemplateDispatcher（校验 schema_id + template_id） |
+-------------------------------------------------------------------+
                |  MessageHeader / RepeatingGroup / VarData
                v
+-------------------------------------------------------------------+
| [Layer 2] SBE 消息视图原语                                          |
| - MessageHeader（block_length, template_id, schema_id, version）  |
| - FixedBlockReader / Writer（一次性校验 acting_block_len <= remain）|
| - RepeatingGroupReader / Writer（扁平 O(1) vs 嵌套顺序游标 + 深度 cap）|
| - VarDataReader / Writer（单调游标 + 减法防溢出）                    |
+-------------------------------------------------------------------+
                |  EndianOps / LoadUnaligned / StoreUnaligned
                v
+-------------------------------------------------------------------+
| [Layer 1] 字节序、原语编解码与无异常状态契约                         |
| - CodecStatus                                                      |
| - FieldDesc<Offset, T, SinceVersion, DefaultValue>                 |
| - ScaledDecimal<Scale>（无异常转换/加减，显式 Result 乘除）          |
| - BitSetView<Bits>                                                 |
+-------------------------------------------------------------------+
```

---

## 3. 对外暴露接口与冻结布局

### 3.1 最小核心 API 轮廓（`namespace te::sbe`）

```cpp
enum class Endianness : std::uint8_t { kLittle, kBig };

enum class CodecStatus : std::uint8_t {
  kOk = 0,
  kNeedMoreData,
  kTruncated,
  kOverflow,
  kInvalidLength,
  kInvalidMagic,
  kVersionMismatch,
  kSchemaMismatch,
  kTemplateMismatch,
  kChecksumMismatch,
  kGroupCountOverflow,
  kMaxDepthExceeded,
  kDivideByZero,
};

struct MessageHeader {
  std::uint16_t block_length{0};
  std::uint16_t template_id{0};
  std::uint16_t schema_id{0};
  std::uint16_t version{0};
  static constexpr std::size_t kEncodedBytes = 8;
};

template <Endianness Order = Endianness::kLittle>
class DecoderCursor {
 public:
  explicit DecoderCursor(std::span<const std::byte> buffer) noexcept;
  // ReadHeader 后调用 EnterBlock(header.block_length, header.version) 一次性校验剩余长度
  [[nodiscard]] CodecStatus ReadHeader(MessageHeader* out) noexcept;
  [[nodiscard]] CodecStatus EnterBlock(std::size_t acting_block_len,
                                       std::uint16_t acting_version) noexcept;

  // 严格先判 acting_version < since_version 再判 offset > block_len || sizeof(T) > block_len - offset
  template <typename T>
  [[nodiscard]] CodecStatus ReadScalar(std::size_t offset, std::uint16_t since_version,
                                       T default_value, T* out) const noexcept;
  [[nodiscard]] CodecStatus FinishBlock() noexcept;  // 精确推进 acting_block_length
  [[nodiscard]] std::size_t Remaining() const noexcept;
};
```

### 3.2 冻结 `EnvelopeCodec` 外层信封布局（24B，小端序）

| 偏移 | 长度 | 字段 | 说明 |
|---:|---:|---|---|
| 0 | 2 | `magic` | `0x5342`（`"SB"`） |
| 2 | 1 | `version` | `1` |
| 3 | 1 | `flags` | bit0: `kHasCrc32c` |
| 4 | 4 | `payload_size` | `uint32_t`，硬上限可配置（默认 16 MiB） |
| 8 | 8 | `sequence` | 单调消息序号 |
| 16 | 4 | `crc32c` | **将本字段置 0 后对 `header(24B) || payload` 计算 Castagnoli CRC32C** |
| 20 | 4 | `reserved` | 置 0 |

> 当 `flags` 的 bit0（`kHasCrc32c`）为 0 时，`Encode` 写出 `crc32c = 0`；`DecodeFrame` 对此时仍为非零的 `crc32c` 一律返回 `kChecksumMismatch`（防 CRC 剥离攻击：攻击者不能仅清除 flags 位来绕过校验）。

---

## 4. 关键机制与安全/演化不变量

- **浮点字节序交换防 sNaN**：读写 `float`/`double` 时（`static_assert(std::numeric_limits<T>::is_iec559)`），先以 `uint32_t`/`uint64_t` 通过 `std::memcpy` 读出并完成字节序转换，仅在**主机字节序**侧执行 `std::bit_cast` 转为浮点值。
- **减法边界校验（防整数回绕）**：全库严禁 `offset + len > total`，统一写成 `offset > total || len > total - offset`。
- **Schema 版本演化双判定**：
  1. 若 `acting_version < field.since_version` → 返回 `kOk` + 编译期 `DefaultValue`（**防止误读旧版同偏移 padding/复用字节**）；
  2. 否则（`acting_version >= field.since_version`）若 `offset > acting_block_len || sizeof(T) > acting_block_len - offset` → **一律返回 `kTruncated`**（删除 `since_version == 0` 豁免：发送方既已声明新版本，字段缺失必属协议截断/损坏！）。
- **扁平 vs 嵌套 `RepeatingGroup` 游标不变量**：
  - **扁平定长组**（条目内无嵌套组、无变长段）：若 `num_in_group > 0 && acting_block_length == 0` 直接返回 `kInvalidLength`（防零步长空转 DoS），并强制施加可配置 `max_group_count` 硬上限（超限返回 `kGroupCountOverflow`）；其余允许在 `EnterGroup` 时用 64 位乘法/除法预检 `num_in_group * acting_block_length <= Remaining()` 并支持 `O(1)` 随机索引跳过。
  - **嵌套/变长组**：**禁止**预乘跳过；必须逐项按顺序推进游标，每项内先读定长字段再依次读完嵌套组和 `VarData` 后才进入下一项；强制限制最大嵌套深度（默认 `kMaxGroupDepth = 8`）防恶包递归栈溢出。
  - **写入端约束**：`GroupWriter` 仅在开启下一组/VarData 或调用 `Finish()` 时回填头部 `num_in_group` 计数；严禁跨级回写破坏游标。
- **CRC32C 跨架构/header-only 安全**：仅在 `#if defined(__x86_64__)` 下启用 `_mm_crc32_u64`（32 位 x86 不存在该指令），且以 `__attribute__((target("sse4.2")))` 隔离硬件函数防在老 CPU 上 `SIGILL`；未对齐分块统一走 `std::memcpy` 到 `uint64_t` 并正确处理 `< 8B` 尾部。与 A4/C1 各自内联一份有意保持零跨 Batch 耦合。

---

## 5. 性能基准与验证策略

- **单元测试**：覆盖小端/大端往返、未对齐地址（+1/+3/+7）、浮点/sNaN 位模式、嵌套组顺序/超深拒绝/大计数溢出、VarData 截断、v1↔v2 双向演化（含 padding 字节干扰）、`TemplateDispatcher` `schema_id` 校验与 `EnvelopeCodec` 逐字节粘包测试。
- **Fuzz 边界测试**：1,000,000 次固定种子畸形输入注入（截断、翻转、嵌套炸弹、大长度回绕），ASan+UBSan 零崩溃零 UB。
- **基准测试**：Release `-O3` 对比 `te::sbe` 与 `gateway::wire` 订单/行情消息编码解码延迟（明确注记两者 CRC 算法差异，另设纯无校验组对齐测量）。
