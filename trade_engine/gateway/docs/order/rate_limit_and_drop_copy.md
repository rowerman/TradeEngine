# 会话令牌桶与 Drop Copy 旁路抄送

## 职责

- `rate_limiter.h`：提供单线程 `TokenBucketRateLimiter`，在整数纳令牌空间
  计算突发容量和连续补充，不依赖浮点误差。
- `SessionFSM`：为每个逻辑会话持有一个令牌桶，只在合法新单和撤单提交核心前
  扣令牌；限流状态跨 TCP 断线保留。
- `drop_copy_tap.h` / `drop_copy_tap.cc`：独立消费回报通道，将完整
  `trading::MatchEvent` 和单调抄送序号交给合规/审计接收端。

## 令牌桶

`SessionConfig::rate_limit` 配置两个参数：

- `burst_tokens`：会话允许立即消费的最大突发订单数；
- `refill_tokens_per_second`：每秒连续补充的订单令牌数。

补充量为 `refill_tokens_per_second * elapsed_ns` 个纳令牌，每个请求消耗
`1,000,000,000` 个纳令牌。不足一个完整令牌时只保留小数余额，不提前放行。
令牌余额受突发容量封顶，时钟回退不会倒灌令牌。

处理顺序如下：

1. 鉴权、客户端输入序号和消息字段检查；
2. 对合法新单或撤单扣减一个令牌；
3. 扣减失败时生成 `Reject(kRateLimited)`，写入会话输出缓存并返回；
4. 扣减成功时才生成 `OrderCommand` 并调用网关的 SHM 提交回调。

因此限流拒单不会进入 `ord_in`，但会占用客户端输入序号且保留服务端输出
序号，客户端可通过 `ResendRequest` 补回缺失拒单。心跳、测试请求、
`ResendRequest`、重复请求和字段非法请求不消耗订单令牌。各逻辑会话拥有
独立令牌桶，一个会话的洪峰不会阻塞其他连接。

## Drop Copy

`DropCopyTap` 不持有后台线程，由一个独立消费线程驱动：

```cpp
event_bus::ShmSubscriber<trading::MatchEvent> subscriber(journal);
gateway::order::DropCopyTap tap(
    subscriber,
    [&audit_channel](const gateway::order::DropCopyRecord& record) {
      return audit_channel.TryPush(record);
    });
tap.Drain();
```

生产环境必须在回报总线上为 Drop Copy 创建独立订阅游标，不能直接消费
`ReportDispatcher` 的单一入口队列，否则会抢走 OMS 回报。Phase 4
`ShmSubscriber<MatchEvent>` 天然为每个实例维护独立游标，可直接接入。

每条 `DropCopyRecord` 保存：

- 从 1 开始、只在接收端确认后递增的 `sequence`；
- 完整的 `trading::MatchEvent`，保留 Ack、Trade、Canceled、Rejected 的全部
  业务字段和 `TraceAndOrderMeta`。

审计接收端返回 `false` 表示背压。此时当前记录及其序号保留在
`DropCopyTap` 内，后续来源消息不会被继续消费；接收端恢复后从同一记录重试。
回调接收的引用只在调用期间有效，需要异步保存时必须自行复制。

对同时提供 `TryRead(MatchEvent&)` 的通道，适配器优先保留来源状态。共享内存
游标被覆盖时 `PollOne()` 返回 `kSourceOverrun`，不会把覆盖伪装成空来源；
调用方可据此记录审计缺口，后续轮询从仍保留的最旧消息继续。只有纯
`TryPop()` 通道才退化为有记录/空来源二态。

## 与 OmsLedger 成交记录对齐

Drop Copy 保留撮合层原始回报，因此与 `oms::TradeRecord` 的共享经济字段
一一对应：

- `trade_id`、`symbol_id`；
- `maker_order_id`、`maker_account_id`；
- `taker_order_id`、`taker_account_id`；
- 由主动方方向推导的买卖账户；
- `exec_price`、`exec_qty`、`timestamp_ns`。

`maker_fee`、`taker_fee` 和后续清结算状态由 OmsLedger 根据接单费率计算，
不属于撮合回报字段。审计端以 `trade_id` 关联 Drop Copy 原始流水与
OmsLedger 权威账本记录。

## 调用关系与修改注意

- 被哪些模块调用：`SessionFSM::OnClientFrame()` 调用令牌桶；独立审计线程
  调用 `DropCopyTap::Drain()` 或 `PollOne()`。
- 调用了哪些模块：`DropCopyTap` 只通过通道 `TryRead` / `TryPop` 和审计回调
  工作，不依赖 OMS 或撮合模块。
- 修改令牌计算时必须保持整数时间单位和不透支语义，并覆盖部分补充累计。
- 修改 Drop Copy 时不得丢字段、重排事件或把背压错误当作空来源。
- 当前范围不包含 F5.4 行情发布网关。
