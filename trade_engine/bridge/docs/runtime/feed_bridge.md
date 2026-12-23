# FeedBridge

## 负责功能

`FeedBridge` 实现 MatchCore 的 `MarketFeedSink`，把 Egress 生成的
`MarketFeedFrame` 接入 FeedHub 广播总线。支持三种模式：

- `kInProcess`：直接使用 Egress 调用栈上的帧引用写入广播总线，不经过网络
  序列化或中间入口队列；
- `kLoopbackTcp`：通过 `127.0.0.1` 的 TCP 流传输定长行情帧，接收侧保留
  半包并调用 `feedhub::DecodeBatch` 解码；
- `kLoopbackUdp`：通过本机 UDP 数据报回放单帧行情，用于对照无粘包传输。

## 对外接口

- `Start()`：启动进程内桥接或建立本地回环传输。
- `PublishMarketFeed()`：接收 Egress 行情帧。
- `Close()`：停止发送，等待网络接收线程排空并退出。
- `Stats()`：读取发送、接收、解码和错误计数。
- `IsClosed()`：供 FeedHub 消费线程在总线排空后退出。

## 调用关系

- 被哪些模块调用：`TradingRuntime` 的 `EgressRouter` 同步调用。
- 调用了哪些模块：FeedHub 广播总线、定长解码器和交易公共契约。
- 被消费方式：`TradingRuntime` 使用独立游标读取广播总线并更新 L2、K 线。

## 协议约束

回环网络使用 FeedHub 现有的 40 字节 `RawTickWire`。它能完整承载 Egress
当前产生的 L2 更新、删除和成交字段；`MarketFeedFrame::snapshot_id` 不由
该协议承载，因此非零快照帧会记为 `unsupported_frames`，不能静默发送。
进程内模式直接传递完整 48 字节帧，不受该限制。

## 启停与容量

- TCP 接收线程使用 37 字节读取块，确保测试覆盖跨读取边界的半包重组。
- 网络接收线程是广播总线唯一生产者；总线满时慢消费者会产生 overrun，
  由运行时统计并通过 GapDetector 暴露。
- 停机顺序为停止 Egress、关闭 FeedBridge、排空广播总线、停止 FeedHub
  消费者。

## 联调结果

F1.2 分别通过进程内和本地回环 TCP 回放 5 万条 Egress 行情帧。两种模式的
序号缺口、重复和覆盖均为 0，FeedHub Top-10 盘口与 MatchCore 完全一致。
机器可读结果保存在 `results/20261210-2-*.json`。
