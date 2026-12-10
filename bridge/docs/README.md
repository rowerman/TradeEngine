# TradeBridge 模块文档

- [TradingRuntime](runtime/trading_runtime.md)：四业务模块的进程内接线、线程启停和
  回报闭环。
- [FeedBridge](runtime/feed_bridge.md)：把 Egress 行情帧送入 FeedHub，支持
  进程内、本地回环 TCP 和 UDP 回放。

联调执行结果保存在 `results/`，每次结果包含机器可读指标和逐笔指令结果，
便于后续回归对照。
