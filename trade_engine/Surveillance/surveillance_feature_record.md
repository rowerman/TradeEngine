# 旁路异常交易监控与合规审计（Surveillance）逐特性开发与验收清单（Rev 2）

本清单将 `trade_engine/Surveillance/` 拆分为 **5 个阶段（Phase 0–4）、16 个细粒度 Feature**，基于 **C++20**，严格遵守 **旁路零侵入、自研 O(1) 事件时间窗口（禁用 `common_ds::SlidingWindowCounter`）、全局内存硬上限、严格 SHA-256 + 防截断锚点** 约束。

> **状态说明**：已完成首轮 `Gemini Helium (High)` 审查并按全部 P0/P1/P2 意见重构；当前全部特性仍为待开发（`[ ]`）。

---

## Phase 0：工程脚手架、契约与缺口感知适配器

### [ ] F0.1 初始化 `trade_engine/Surveillance` CMake 工程

- **目标**：搭建 `surveillance_engine`（`STATIC`，alias `surveillance::engine`），`target_compile_features(... PUBLIC cxx_std_20)`，核心仅单向链接 **`trading_common::trading_common`** 与 **`common_ds::common_ds`**（可选开关 `SURVEILLANCE_ENABLE_EVENT_BUS` 才引入 `event_bus` 以避免无条件传递依赖 `MatchEngine`）。
- **文件位置**：`trade_engine/Surveillance/CMakeLists.txt`、`include/surveillance/`、`src/`、`tools/`、`tests/`
- **测试验收**：核心库不链接 `MatchEngine` 独立构建通过 `smoke_test`。

### [ ] F0.2 契约定义（含 `kSurveillanceGap` 与 `suppressed_count`）

- **目标**：冻结 `SurveillanceEvent`、`RuleKind`（含 `kSurveillanceGap`）、`Severity`、`AlertEvent`（含 `suppressed_count` 字段）与 `ISurveillanceSink`。
- **文件位置**：`include/surveillance/types.h`、`include/surveillance/event_adapter.h`
- **测试验收**：校验结构体布局紧凑、`summary` 安全截断拷贝。

### [ ] F0.3 `EventFeedAdapter`（`kOverrun` 缺口捕获与污染状态清理）

- **目标**：对接只读独立日志源及可选 `event_bus::ShmSubscriber`；入口先校验 `sub.valid()`，调用 `TryRead()` 前先缓存 **`prev_seq = sub.read_seq()`**，检测 `kOverrun` 且 `new_seq > prev_seq` 时发出 `[prev_seq+1, new_seq]` 的 `kSurveillanceGap` 并触发活跃单清空重预热。
- **文件位置**：`include/surveillance/event_feed_adapter.h`、`src/event_feed_adapter.cc`
- **测试验收**：模拟环覆盖验证精准上报丢失 seq 区间且清空污染单（无后续幽灵误报）。

---

## Phase 1：O(1) 事件时间窗口与核心操纵检测器

### [ ] F1.1 `EventTimeWindow` 与全局有界 `WindowStateIndex`（LRU）

- **目标**：**严禁复用 `common_ds::SlidingWindowCounter`**；自研基于 `event_ts_ns` 的 O(1) 滑动事件队列（保留 ns 精度）；对账户/标的/规范化无序账户对 **`{min(a,b), max(a,b)}`** 及 `order_id -> submit_ts_ns` 均施加**全局总条目硬上限 + LRU 淘汰**。
- **文件位置**：`include/surveillance/event_time_window.h`、`include/surveillance/window_state.h`、`src/window_state.cc`
- **测试验收**：喂入 1,000,000 事件（10,000 随机账户）验证内存严格封顶且 O(1) 均摊吞吐达标。

### [ ] F1.2 `SpoofingDetector`（幌骗检测，量化判据）

- **目标**：量化大单倍数（相对盘口均量）、顶档价格朝有利方向变动、反向成交与撤单时差阈值及重复频次，降低对正常做市避险撤单的误报。
- **文件位置**：`include/surveillance/detectors/spoofing_detector.h`、`src/detectors/spoofing_detector.cc`
- **测试验收**：精准命中典型幌骗剧本；正常小额做市报价撤单零误报。

### [ ] F1.3 `WashTradeDetector`（规范化无序账户对与关联组）

- **目标**：使用 `{min(a,b), max(a,b)}` 检测同账户自成交及关联账户组（Beneficial Owner Group）双向互倒成交占比。
- **文件位置**：`include/surveillance/detectors/wash_trade_detector.h`、`src/detectors/wash_trade_detector.cc`
- **测试验收**：精准检出 A→B 与 B→A 循环互倒，无关联随机撮合零误报。

### [ ] F1.4 `LayeringDetector`（分层虚假申报堆积）

- **目标**：识别同账户同侧连续 ≥3 档分层大单挂单并在反向成交或价偏离后快速批量撤销。
- **文件位置**：`include/surveillance/detectors/layering_detector.h`、`src/detectors/layering_detector.cc`
- **测试验收**：4 档同步挂撤精准告警；单档挂单不触发。

---

## Phase 2：冲击监控、竞价异动与规则热更新

### [ ] F2.1 `MomentumIgnitionDetector`（冲击 + 净持仓反转离场）

- **目标**：跟踪账户短期净持仓变化，识别主动扫单冲击超 bps 阈值并随后反向大额平仓离场。
- **文件位置**：`include/surveillance/detectors/momentum_detector.h`、`src/detectors/momentum_detector.cc`
- **测试验收**：拉升 3% 后反手全平精准检出；缓慢单边机构建仓（无反转）零误报。

### [ ] F2.2 `CancelRatioDetector`（ns 精度 + `min_samples` 保护）

- **目标**：基于 `EventTimeWindow` 统计报撤比、下单脉冲速率与纳秒级撤单存活时长（如 < 10ms 闪电撤单），配置 **`min_samples` 下限保护**防止新账户 1 挂 1 撤误报。
- **文件位置**：`include/surveillance/detectors/cancel_ratio_detector.h`、`src/detectors/cancel_ratio_detector.cc`
- **测试验收**：新账户 1 挂 1 撤不报警；高频脉冲闪电撤单精准命中。

### [ ] F2.3 `AuctionDetector`（明确虚拟参考价来源）

- **目标**：针对开/收盘集合竞价阶段检测涨跌停诱导挂单与末段恶意撤单；因既有 `MarketFeedFrame` 无虚拟参考价帧，显式支持外部注入参考价或内置轻量虚拟撮合参考价估算器。
- **文件位置**：`include/surveillance/detectors/auction_detector.h`、`src/detectors/auction_detector.cc`
- **测试验收**：精准检出收盘竞价末段大单撤单导致参考价跳水剧本。

### [ ] F2.4 动态规则配置与 `DoubleBuffer` 热更新

- **目标**：白名单豁免与各规则阈值打包进单一配置快照，复用 `common_ds::DoubleBuffer` 零停机切换（短持锁）。
- **文件位置**：`include/surveillance/config.h`、`src/config.cc`
- **测试验收**：多线程并发读与热更新 10,000 次，TSan 零告警。

---

## Phase 3：告警治理、SHA-256 防篡改审计与离线重扫

### [ ] F3.1 `AlertDispatcher`（完整冷却键 + `suppressed_count` 输出 + 全局上限）

- **目标**：冷却键严格区分 `(rule, account_id, counterparty_id, symbol_id)`（对倒按规范化账户对隔离）；冷却表设全局上限；明确冷却期满/触发 `Flush()` 时输出准确 `suppressed_count`。
- **文件位置**：`include/surveillance/alert_dispatcher.h`、`src/alert_dispatcher.cc`
- **测试验收**：A↔B 与 A↔C 对倒不互相吞并；1 秒 500 次违规输出准确 `suppressed_count == 499`（或精确汇总值）。

### [ ] F3.2 `AuditLogWriter`（唯一锁定零依赖 SHA-256 + 尾部防截断锚点）

- **目标**：严禁使用 FNV64；内置零依赖 **SHA-256**（过 FIPS/RFC 标准测试向量），实现文件头 Genesis digest、链式记录、**原子写独立锚点文件持久化 `(record_count, last_digest)`（防删尾行或伪造同条数尾行）** 与重启续写恢复（区分崩溃领先 vs 篡改落后/摘要错）。
- **文件位置**：`include/surveillance/sha256.h`、`include/surveillance/audit_log.h`、`src/audit_log.cc`
- **测试验收**：标准 SHA-256 向量 100% 一致；翻转任意 1 字节、删中间行、**删末尾行**均精准报错；模拟半截尾行重启安全续写。

### [ ] F3.3 离线全量重扫 CLI（独立日志源 + 可选 `DeterministicReplayer` 适配）

- **目标**：默认读取独立录制的 `SurveillanceEvent` 二进制流进行全量重扫；在开启 `SURVEILLANCE_ENABLE_EVENT_BUS` 时注明对接实际类名 **`event_bus::DeterministicReplayer`**（结合 `BookReplayEngine` 重演补齐成交事件）。
- **文件位置**：`tools/surveillance_scan_main.cc`
- **测试验收**：**无 `kOverrun` 条件下**实时与离线回放产出完全一致的告警集合与 `evidence_seq` 区间。

---

## Phase 4：剧本验收与旁路性能压测

### [ ] F4.1 6 类合成操纵剧本与噪声量化准确率测试

- **目标**：6 类操纵剧本 + 100,000 条正常做市/散户噪声流。
- **文件位置**：`trade_engine/Surveillance/tests/scenario_accuracy_test.cc`
- **测试验收**：**6 类操纵剧本检出率 = 100%，正常背景噪声误报率 < 0.1%**。

### [ ] F4.2 旁路高吞吐基准测试

- **目标**：Release `-O3` 单核吞吐基准与上游无反压验证。
- **文件位置**：`trade_engine/Surveillance/tests/bench/surveillance_bench.cc`
- **测试验收**：单核吞吐 **≥ 300k events/sec**，P99 单事件处理延迟符合预期。
