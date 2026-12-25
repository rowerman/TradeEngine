# 旁路异常交易监控与合规审计（Surveillance）技术设计文档（Rev 2）

## 1. 项目概述与设计目标

本项目旨在构建一个 **完全旁路、只读无侵入、确定性事件时间驱动、SHA-256 防篡改审计** 的异常交易监控与合规审计模块（目录 `trade_engine/Surveillance/`，命名空间 `surveillance`，CMake target `surveillance::engine`）。

### 1.1 真实仓库依赖与接口核对（关键修订）

1. **`event_bus` 真实能力核对**：
   - `trade_engine/event_bus/include/event_bus/replayer.h` 实际类名为 **`event_bus::DeterministicReplayer`**（非 `Replayer`），且**只重放 `SequencedOrderCommand`（`ord_in` 新单/撤单指令）**，不包含成交双方账户、撤单/拒单回报、参考价或时段切换事件；
   - `trade_engine/event_bus/CMakeLists.txt` 会**无条件 `add_subdirectory(../MatchEngine)`**，直接链接 `event_bus` 会产生传递依赖。
   - **架构决策**：核心 `surveillance::engine` **仅依赖 `trading_common::trading_common` 与 `common_ds::common_ds`（`DoubleBuffer`）**；离线重扫工具与实时接入通过独立 `EventFeedAdapter` 可选开关支持：① 读取独立录制的 `SurveillanceEvent` 日志（零 `MatchEngine` 依赖）；② 可选接入 `event_bus::ShmSubscriber` / `DeterministicReplayer + BookReplayEngine`。
2. **禁止复用 `common_ds::SlidingWindowCounter`**：
   - 经核查 `common/common_ds/include/common_ds/sliding_window_counter.h`：其固定 **1ms 桶**（60s 窗口 ≈ 1.44 MB/实例，10,000 账户报撤双计数器 = **28.8 GB OOM**）、`Count()` 为 **`O(bucket_count)` 全表线性扫描**，且写死 **`std::chrono::steady_clock`**（违背确定性事件时间）。
   - **架构决策**：自研基于 `event_ts_ns` 的 **`O(1)` 均摊有界滑动队列/粗粒度环形桶**（保留纳秒级订单存活时长精度）。

---

## 2. 整体分层架构

```text
+-------------------------------------------------------------------+
| 输出与离线重扫 CLI                                                   |
| - AuditLogWriter（严格 SHA-256 链式摘要 + 尾部 checkpoint 防截断）   |
| - te_surveillance_scan（独立日志回放 / 可选 event_bus 重演适配器）   |
+-------------------------------------------------------------------+
                |
                v
+-------------------------------------------------------------------+
| [Layer 3] 告警治理与配置热更新                                       |
| - AlertDispatcher（按规则含 counterparty_id 冷却去重 + suppressed_count）|
| - SurveillanceConfig（白名单/阈值，DoubleBuffer 原子快照热更新）      |
+-------------------------------------------------------------------+
                |
                v
+-------------------------------------------------------------------+
| [Layer 2] 异常交易检测器集合                                         |
| - SpoofingDetector（量化倍数/撤成时差/顶档移动/重复频次）             |
| - WashTradeDetector（无序规范化账户对 {min,max} + 关联组互倒）        |
| - LayeringDetector（同侧连续 >=3 档堆积后同步撤单）                  |
| - MomentumIgnitionDetector（主动冲击 + 账户短期净持仓反转离场）       |
| - CancelRatioDetector（ns 级存活时长 + min_samples 下限保护）         |
| - AuctionDetector（自算虚拟参考价或外部注入参考价，覆盖竞价末段撤单）  |
+-------------------------------------------------------------------+
                |
                v
+-------------------------------------------------------------------+
| [Layer 1] 旁路接入与全局有界窗口索引                                  |
| - EventFeedAdapter（先存 prev_seq 抓 kOverrun + 污染清空重预热）     |
| - WindowStateIndex（全局硬上限 LRU，防 N^2 账户对与 order_id 爆炸）   |
| - EventTimeWindow（自研 O(1) 事件时间戳滑动窗口，禁 wall_clock）      |
+-------------------------------------------------------------------+
```

---

## 3. 核心契约修订（`namespace surveillance`）

```cpp
enum class RuleKind : std::uint8_t {
  kSpoofing = 0,
  kWashTrade,
  kLayering,
  kMomentumIgnition,
  kAbnormalCancelRatio,
  kAuctionManipulation,
  kSurveillanceGap,  // 环覆盖/缺口审计事件
};

enum class Severity : std::uint8_t { kInfo = 0, kLow, kMedium, kHigh, kCritical };

struct AlertEvent {
  std::uint64_t alert_id{0};
  std::uint64_t ts_ns{0};
  RuleKind rule{RuleKind::kSpoofing};
  Severity severity{Severity::kLow};
  trading::AccountId account_id{0};
  trading::AccountId counterparty_id{0};
  trading::SymbolId symbol_id{0};
  std::uint64_t evidence_seq_start{0};
  std::uint64_t evidence_seq_end{0};
  std::uint32_t suppressed_count{0};  // 冷却窗结束汇总或下次触发携带
  std::uint32_t reserved{0};
  double score{0.0};
  char summary[128]{};
};
```

---

## 4. 关键机制、内存上界与密码学防篡改规范

- **缺口会计与“幽灵活跃单”清理（`EventFeedAdapter`）**：
  - 经核查 `trade_engine/event_bus/include/event_bus/shm_channel.h`，`TryRead()` 在 `ReadStatus::kOverrun` 时直接覆盖 `read_seq_` 且不返回丢失量。
  - **强制协议**：入口先校验 **`sub.valid()`**，每次调用前先缓存 **`prev_seq = sub.read_seq()`**；检测到 `kOverrun` 且 **`new_seq > prev_seq`** 时才发出 `[prev_seq + 1, new_seq]` 的 **`RuleKind::kSurveillanceGap`** 审计事件（防非法实例产出 `start > end` 倒置区间），并**强制清空/标记污染受影响的活跃单状态，进入预热窗**，彻底杜绝丢失撤单事件后残留“幽灵挂单”误报。
- **全局内存硬上限与无序规范化账户对**：
  - `WashTradeDetector` 账户对键强制规范化为 **`{min(a, b), max(a, b)}`**（同时捕获 A→B 与 B→A 互倒）。
  - `WindowStateIndex`、`order_id -> submit_ts_ns`、`AlertDispatcher` 冷却表均设置**全局总条目硬上限 + LRU 淘汰**（绝不仅设单账户限额），杜绝 $10^4$ 账户造成 $10^8$ 对 OOM。
- **冷却去重键修复**：对于 `kWashTrade`，冷却键必须包含 **`counterparty_id`**（即 `(rule, min(a,b), max(a,b), symbol_id)`），防止 A↔B 与 A↔C 两组独立对倒相互吞并；明确约定 `suppressed_count` 在冷却窗口过期后的下一条告警或 `Flush()` 摘要事件中输出。
- **严格密码学 SHA-256 防篡改审计流水（禁止 FNV64）**：
  - 唯一锁定零依赖 **SHA-256**（RFC 6234 标准测试向量校验）。
  - 明确**文件头**（magic/version/genesis_digest 32B）、**逐条链式记录**（`record_seq || prev_digest(32B) || payload || sha256`）、**尾部 checkpoint 独立锚点文件（原子写 + `rename` 持久化 `(record_count, last_digest)`，防删除尾行或伪造同条数尾行）**，以及**重启续写恢复协议**（区分崩溃致日志领先锚点合法续写 vs 日志落后/摘要不符篡改告警）。
- **实时与离线一致性边界**：严格在**无 `kOverrun` 缺口**条件下承诺实时与离线重扫产生完全一致的告警集合。

---

## 5. 验证策略

- **6 类操纵剧本 + 噪声量化验收**：混合 6 类典型操纵剧本与 100,000 条正常交易/做市噪声，明确验收指标：**操纵剧本检出率 = 100%，正常背景噪声误报率 < 0.1%**。
- **吞吐基准**：Release `-O3` 单核吞吐目标 **≥ 300k events/sec**，且上游 `event_bus` 发布端零延迟反压。
