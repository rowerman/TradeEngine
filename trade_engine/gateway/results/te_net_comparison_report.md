# Gateway 层迁移前后性能对比报告（`raw_epoll` vs `te::net`）

对应 `refine/20261225` **Phase 1 / I1.3**：在相同硬件、编译器、协议负载与并发参数下，对比 `trade_engine/gateway` 原裸 `epoll` 实现（`GATEWAY_USE_TE_NET=OFF`）与接入 `common/net`（`GATEWAY_USE_TE_NET=ON`）后的吞吐、延迟、内存占用（RSS）及线程数差异。

## 1. 测试环境与编译参数

| 项目 | 参数 |
| :--- | :--- |
| CPU | Intel(R) Xeon(R) Gold 6330 @ 2.00GHz（KVM 虚拟机，16 vCPU，4 socket × 4 core，1 thread/core） |
| 缓存 | L1d 512 KiB (×16) / L1i 512 KiB (×16) / L2 64 MiB (×16) / L3 64 MiB (×4) |
| 内存 | 15 GiB RAM（14 GiB 可用），单 NUMA 节点 |
| 操作系统 | Linux `6.8.0-155-generic` x86_64（Ubuntu 24.04.2） |
| 编译器 | `g++ (Ubuntu 13.3.0-6ubuntu2~24.04.2) 13.3.0` |
| 构建工具 | `cmake 3.28.3`，C++20，`CXX_EXTENSIONS=OFF` |
| CMake 构建类型 | `Release`（`-O3 -DNDEBUG`），目标均开启 `-Wall -Wextra -Wpedantic -Werror` |
| 基准程序 | [gateway_bench.cc](file:///home/hanwen/C++/TradeEngine/trade_engine/gateway/tests/gateway_bench.cc)（独立可执行目标 `gateway_bench`，未加入 `ctest`） |

> **说明（Release 编译发现的小缺陷修复）**：在 `Release` 下开启 `_FORTIFY_SOURCE` 后，原裸实现 [md_gateway.cc](file:///home/hanwen/C++/TradeEngine/trade_engine/gateway/src/market/md_gateway.cc#L441-L445) 中 `Stop()` 的 `static_cast<void>(::write(...))` 触发 `-Werror=unused-result`（而 `order_gateway.cc:255` 已将返回值赋给局部变量 `ignored`）。本任务按同样写法修复该行，使 `OFF` 与 `ON` 均可在 `Release -O3 -Werror` 下无告警编译。

## 2. 基准场景与设计说明

1. **`OrderEntryGateway` TCP 下单 + 回报往返（`order_rtt` & `order_pipeline`）**：
   - 使用真实 TCP 回环连接（`127.0.0.1`，`TCP_NODELAY=1`），完成标准 `Logon` → `Heartbeat` 握手后发送 `NewOrder` 并等待 `ExecReport(kAck)`。
   - 网关 `submitter_` 运行在 IO 线程，将订单通过无锁 `SpscRing<PendingOrderEcho, 65536>` 交给独立 `responder_thread`；由 `responder_thread` **跨线程调用** `OrderEntryGateway::PublishReport()`（严格对齐真实 OMS/撮合引擎回推路径，避免在 `submitter_` 内原地调用导致的跨线程唤醒路径失真）。
   - 限流令牌桶设为 `burst=10,000,000 / refill=10,000,000 per sec`、`max_pending_reports=65536`，实测所有用例 `pub_retries=0`、`ring_spins=0`。
   - `order_rtt`：每会话保持 1 笔在途（同步往返 RTT），覆盖 1 会话（50,000 笔测量 + 5,000 预热）与 4 会话（每会话 20,000 笔测量 + 2,000 预热）。
   - `order_pipeline`：每会话保持 `depth=64` 笔在途（流水线批量突发），覆盖 1 会话（100,000 笔测量 + 10,000 预热）与 4 会话（每会话 50,000 笔测量 + 5,000 预热）。
2. **`MarketDataGateway` 行情组播发布（`md_publish`）**：
   - 通过内存 `MarketFramePoller` 零锁注入 200,000 帧预生成 `MarketFeedFrame`（含 L2 价位增量与成交，按 `source_batch_size=1024`、`history_capacity=65536` 发布至 `239.255.42.99` / `127.0.0.1` 自动分配端口）。
   - 同时覆盖无接收端（`receiver=0`）和绑定回环组播接收线程实时排空（`receiver=1`）两种情况；所有用例 `published=200000`、`broadcast=200000`、`udp_fail=0`（`receiver=1` 下 `rx_pkts=200000`）。
3. **采集方法**：采用 **3 轮 ABBAAB 交替执行**（`OFF, ON, ON, OFF, OFF, ON`），报告中位数及 `[min..max]` 波动区间，RSS 与活跃线程数取自运行期 `/proc/self/status`（`VmRSS`、`VmHWM`、`Threads`）。

## 3. 可复现命令

```bash
# 1. 构建 OFF（原裸 epoll）与 ON（te::net）Release 二进制
cmake -S trade_engine/gateway -B /tmp/te_i13_off \
  -DCMAKE_BUILD_TYPE=Release -DGATEWAY_USE_TE_NET=OFF -DBUILD_TESTING=ON
cmake --build /tmp/te_i13_off -j$(nproc) --target gateway_bench

cmake -S trade_engine/gateway -B /tmp/te_i13_on \
  -DCMAKE_BUILD_TYPE=Release -DGATEWAY_USE_TE_NET=ON -DBUILD_TESTING=ON
cmake --build /tmp/te_i13_on -j$(nproc) --target gateway_bench

# 2. 运行全部 6 组对比场景（将 BIN 替换为 /tmp/te_i13_off 或 /tmp/te_i13_on）
for BIN in /tmp/te_i13_off/tests/gateway_bench /tmp/te_i13_on/tests/gateway_bench; do
  "$BIN" --mode order-rtt      --sessions 1 --orders 50000  --warmup 5000
  "$BIN" --mode order-rtt      --sessions 4 --orders 20000  --warmup 2000
  "$BIN" --mode order-pipeline --sessions 1 --orders 100000 --warmup 10000 --pipeline-depth 64
  "$BIN" --mode order-pipeline --sessions 4 --orders 50000  --warmup 5000  --pipeline-depth 64
  "$BIN" --mode md --md-frames 200000 --md-batch 1024 --md-history 65536 --md-bind-receiver 0
  "$BIN" --mode md --md-frames 200000 --md-batch 1024 --md-history 65536 --md-bind-receiver 1
done

# 3. 全量构建并验证默认单测未受影响（两者均为 34/34 Passed）
cmake --build /tmp/te_i13_off -j$(nproc)
cmake --build /tmp/te_i13_on  -j$(nproc)
ctest --test-dir /tmp/te_i13_off --output-on-failure
ctest --test-dir /tmp/te_i13_on  --output-on-failure

# 4. 清理临时目录
rm -rf /tmp/te_i13_off /tmp/te_i13_on
```

## 4. 实测对比数据（3 轮 ABBAAB 中位数）

### 4.1 `OrderEntryGateway` 下单 + 回报往返

| 场景 | 后端 | QPS (orders/s) `[min..max]` | 变化 | P50 (µs) | P99 (µs) | P99.9 (µs) | Mean (µs) | RSS 增量 (KiB) | VmHWM (KiB) | 活跃线程数 |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `order_rtt` (1s, d=1) | `raw_epoll` | 27,538 `[27399..27592]` | 基线 | 34.71 | 47.07 | 53.49 | 36.20 | 584 | 8,184 | 3 |
| `order_rtt` (1s, d=1) | `te::net` | 23,305 `[23278..23441]` | **-15.4%** | 42.03 | 51.95 | 56.34 | 42.80 | 736 | 8,432 | 4 (+1) |
| `order_rtt` (4s, d=1) | `raw_epoll` | 88,664 `[88318..88743]` | 基线 | 44.35 | 57.90 | 73.40 | 44.90 | 592 | 9,856 | 3 |
| `order_rtt` (4s, d=1) | `te::net` | 92,240 `[90924..92582]` | **+4.0%** | 43.08 | 56.67 | 69.70 | 43.24 | 752 | 10,172 | 4 (+1) |
| `order_pipeline` (1s, d=64) | `raw_epoll` | 142,778 `[139701..143200]` | 基线 | 451.74 | 492.57 | 540.53 | 447.84 | 580 | 8,608 | 3 |
| `order_pipeline` (1s, d=64) | `te::net` | 171,321 `[171229..172631]` | **+20.0%** | 370.08 | 443.94 | 526.43 | 372.84 | 736 | 8,868 | 4 (+1) |
| `order_pipeline` (4s, d=64) | `raw_epoll` | 143,611 `[142338..143857]` | 基线 | 1,776.27 | 1,848.43 | 1,991.00 | 1,781.07 | 576 | 10,928 | 3 |
| `order_pipeline` (4s, d=64) | `te::net` | 171,167 `[170600..173546]` | **+19.2%** | 1,494.91 | 1,544.80 | 1,706.33 | 1,493.79 | 764 | 11,216 | 4 (+1) |

> 注：以上延迟均为客户端侧端到端往返耗时（含 TCP 内核栈 + 网关编解码/会话 FSM + `responder_thread` 跨线程 `PublishReport`）；完整 `min..max` 波动幅度：
> - `order_rtt_1s`：`OFF` P50 `34.66..34.74`，P99 `47.04..47.12`，P99.9 `53.40..54.12`；`ON` P50 `41.89..42.14`，P99 `51.93..56.90`，P99.9 `55.39..62.44`
> - `order_rtt_4s`：`OFF` P50 `44.17..44.49`，P99 `57.41..59.68`，P99.9 `67.31..78.65`；`ON` P50 `42.89..43.30`，P99 `55.44..57.14`，P99.9 `67.22..85.70`
> - `order_pipe_1s`：`OFF` P50 `448.49..457.71`，P99 `472.05..499.24`，P99.9 `501.49..540.62`；`ON` P50 `366.87..370.27`，P99 `441.61..445.39`，P99.9 `467.08..541.22`
> - `order_pipe_4s`：`OFF` P50 `1771.98..1781.46`，P99 `1823.65..1969.56`，P99.9 `1969.03..2707.59`；`ON` P50 `1471.09..1497.61`，P99 `1530.35..1577.44`，P99.9 `1585.32..1708.84`

### 4.2 `MarketDataGateway` 行情组播发布

| 场景 | 后端 | 吞吐 (frames/s) `[min..max]` | 变化 | 耗时 (ms) | RSS 增量 (KiB) | VmHWM (KiB) | 活跃线程数 | 发送/接收/失败 |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `md_publish` (no rx) | `raw_epoll` | 349,940 `[345170..352290]` | 基线 | 571.53 | 7,716 | 11,428 | 2 | 200,000 / 0 / 0 |
| `md_publish` (no rx) | `te::net` | 350,910 `[350715..351457]` | **+0.28%** | 569.95 | 7,804 | 11,644 | 3 (+1) | 200,000 / 0 / 0 |
| `md_publish` (with rx) | `raw_epoll` | 290,127 `[290004..293731]` | 基线 | 689.35 | 7,724 | 11,444 | 3 | 200,000 / 200,000 / 0 |
| `md_publish` (with rx) | `te::net` | 290,567 `[289371..296017]` | **+0.15%** | 688.31 | 7,812 | 11,616 | 4 (+1) | 200,000 / 200,000 / 0 |

### 4.3 `te::net` 默认 `LOG_INFO` 输出统计（单次运行）

| 场景 | `stdout` 出现 `" INFO "` 行数 | 说明 |
| :--- | ---: | :--- |
| `order_rtt_1s` / `order_pipe_1s` | 1 | 仅在 `TcpServer::NewConnection` 建连时打印 1 条 |
| `order_rtt_4s` / `order_pipe_4s` | 4 | 每连接建连 1 条（稳态热路径零日志） |
| `md_norx` / `md_rx` | 0 | 无 TCP 控制面连接，零日志 |

### 4.4 单元测试回归验证

| 构建配置 | `ctest` 结果 | 耗时 | 说明 |
| :--- | :--- | ---: | :--- |
| `Release` + `GATEWAY_USE_TE_NET=OFF` | `34/34 Passed` | 0.92 s | `gateway_bench` 未纳入 `ctest` |
| `Release` + `GATEWAY_USE_TE_NET=ON` | `34/34 Passed` | 1.91 s | `gateway_bench` 未纳入 `ctest` |

## 5. 性能差异来源分析（基于源码核查）

1. **为什么单连接同步往返（`order_rtt`, 1s, d=1）`te::net` 慢约 7.3 µs（-15.4% QPS）？**
   - 在无批量合批、无并发竞争的纯 ping-pong 路径上，`te::net` 每轮事件循环需经过更多抽象与保护开销：
     - `EventLoop::LoopOnce` → `Poller::Poll` 虚函数分发 → `Channel::HandleEvent`（`tie_.lock()` `weak_ptr` 生命周期保护）→ `Buffer::ReadFd`（构造 64 KiB 栈上 `extrabuf` 与双段 `iovec` 后调用 `readv`）→ `TcpConnection::Send`（状态原子读与 `IsInLoopThread()` 分派；同线程快路径直调 `SendInLoop`，无 `shared_from_this()`）→ `DoPendingFunctors`（加解锁 `mutex_` 并 `swap` `std::vector<Functor>`）。
     - 相比之下，`raw_epoll` 直接在 `Run()` 循环里 `epoll_wait` → `::recv` → `::send`，热路径更短。
2. **为什么多会话或流水线场景（`order_rtt` 4s / `order_pipeline` 1s & 4s）`te::net` 反超并高出 19–20% 吞吐？**
   - **消除冗余 `epoll_ctl(EPOLL_CTL_MOD)`**：[order_gateway.cc](file:///home/hanwen/C++/TradeEngine/trade_engine/gateway/src/order/order_gateway.cc#L592-L598) 的 `FlushOutput()` 在**每次**发送后都无条件执行 `epoll_ctl(EPOLL_CTL_MOD)`（即使输出缓冲已为空且未关注 `EPOLLOUT`）；而 `te::net::TcpConnection::SendInLoop` 在同步写完后完全跳过 `epoll_ctl`。
   - **消除每帧 `O(N)` `vector::erase` 搬移**：[order_gateway.cc](file:///home/hanwen/C++/TradeEngine/trade_engine/gateway/src/order/order_gateway.cc#L375-L378) 在解出一帧后调用 `connection.input.erase(begin, begin+consumed)`，在 `depth=64` 突发读入多帧时反复搬移剩余字节；`te::net::Buffer::Retrieve(consumed)` 仅为 `O(1)` 游标前移（`reader_index_ += consumed`），读空时直接重置回 `kCheapPrepend=8`。
   - **跨线程回报唤醒合批**：`order_gateway.cc` 每次 `PublishReport()` 都执行一次 `::write(wake_fd_)` 系统调用；[order_gateway_te_net.cc](file:///home/hanwen/C++/TradeEngine/trade_engine/gateway/src/order/order_gateway_te_net.cc#L177-L181) 通过 `report_drain_scheduled_` 标志位将突发回报合并为单次 `loop_->QueueInLoop(...)` 唤醒。
   - **单 IO 线程吞吐上限提升**：`raw_epoll` 在 1 会话和 4 会话流水线均卡在约 `143k–144k orders/s`；`te::net` 将该单 IO 线程天花板提升至约 `171k orders/s`（**+19.2%~20.0%**），且 4 会话 P50/P99/P99.9 分别降低 **15.8% / 16.4% / 14.3%**。
   - **心跳检查解耦**：`order_gateway.cc` 每次 `epoll_wait` 返回都执行 `SteadyNowNs()` 并遍历 `connections_`；`order_gateway_te_net.cc` 改为 `loop->RunEvery(0.05, ...)` 低频定时器触发。
3. **为什么 `MarketDataGateway` 两者几乎无差异（<0.3%）？**
   - `md_gateway.cc` 与 `md_gateway_te_net.cc` 均在 `PollSourceBatch()` 中走完全相同的热路径：`ProcessSourceFrame` → `LocalBook`（`std::map`）更新 → `history_`（65,536 项 `std::map`）插入/淘汰 → `EncodeMarketDataMessage` → 非阻塞 UDP `sendto` / `UdpSocket::SendTo`。耗时几乎全部集中在 `std::map` 节点分配与内核 UDP 发送，与 `epoll` 封装无关。
4. **内存（RSS）与 1→2 线程模型开销**：
   - `order_*`：`te::net` 运行期 RSS 增量增加约 **+150~190 KiB**（`VmHWM` 增加约 **+250~316 KiB**），主要来自 `te::net::Buffer` 预分配（默认 `1024 + 8` 字节起）、`TcpConnection` / `Channel` / `TimerQueue` 等对象以及新增内部线程栈；`md_publish` 的 65,536 条 `std::map` 历史占主导（约 7.7 MiB），`te::net` 仅增加约 **+88 KiB**（+1.1%）。
   - **线程数 +1（I1.1/I1.2 架构变化）**：由于 `te::net::TcpServer` 析构必须发生在所属 `EventLoop` 线程，`order_gateway_te_net.cc` 与 `md_gateway_te_net.cc` 在 `Start()` 中各自额外启动了内部 `io_thread_`，调用方的 `Run()` 线程仅阻塞等待 `done_cv_`，导致两种网关的活跃线程数均比 `raw_epoll` **多 1 个**（订单场景 3→4，行情场景 2→3 / 3→4）。
5. **`LOG_INFO` 开销说明**：
   - `te::net` 默认日志级别为 `Logger::kInfo`，`TcpServer::NewConnection` 在建连时向 `stdout` 打印 1 条 `INFO`。在长连接稳态测试中仅产生 1~4 条日志，**不构成稳态订单热路径开销**；但若生产压测存在高频短连接建连/断连，建议将 `te::net::SetLogLevel` 调至 `kWarn` 或重定向至异步日志。

## 6. 结论与建议

- **吞吐型 / 多会话报盘网关**：推荐启用 `GATEWAY_USE_TE_NET=ON`——单 IO 线程流水线吞吐提升 **19–20%**（`143k → 171k orders/s`），4 会话同步 RTT 吞吐提升 **4.0%**，且 P50/P99/P99.9 全面优于现网裸实现。
- **极致单连接延迟敏感场景**：`order_rtt`（1 会话、`depth=1`）下 `raw_epoll` 仍快 **~7.3 µs**（`34.7 µs` vs `42.0 µs`）；若后续需要进一步收敛单笔 RTT，可重点优化 `te::net::EventLoop::DoPendingFunctors` 空队列快速路径、`Buffer::ReadFd` 栈上 `extrabuf` 与 `raw_epoll` 基线中的冗余 `epoll_ctl` / `vector::erase` 对比。
- **行情发布网关**：`OFF` 与 `ON` 性能持平（±0.3%），瓶颈在 `history_` `std::map` 与 UDP `sendto`。
- **开关决策建议**：现阶段可保持 `GATEWAY_USE_TE_NET` 默认 `OFF`（待 Phase 4 `bridge` 全链路不变量回归完成后统一评估切换默认 `ON`），同时若未来切换默认 `ON`，需明确接受网关内部多 1 个 `io_thread_`（以及约 90–190 KiB 常驻 RSS 增量）。
