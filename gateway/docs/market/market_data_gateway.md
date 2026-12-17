# 行情发布网关

## 职责

- `gateway/include/gateway/market/md_gateway.h`：提供行情网关配置、来源通道适配、
  TCP 快照/补包请求和服务统计。
- `gateway/src/market/md_gateway.cc`：消费 FeedHub 广播游标，维护本地 Top-10
  盘口与有界增量历史，通过 UDP 组播发布增量，并在 TCP 端生成快照或闭区间补包。
- 网关复用 F5.1 的 `SnapshotBegin`、`SnapshotLevel`、`SnapshotEnd`、
  `LevelDelta`、`Trade` 和 `Heartbeat` 行情帧，不修改现有线上帧格式。

## 调用关系

- 被哪些模块调用：独立行情网关进程把 `feedhub::BroadcastRingBuffer` 的
  `ConsumerCursor` 传入 `MarketDataGateway`，然后在线程中调用 `Run()`；外部策略
  和行情客户端通过 UDP 组播接收实时增量，通过 TCP 请求快照或补包。
- 调用了哪些模块：来源适配层调用游标的 `TryRead()`（或 `TryPop()`）；
  快照与补包复用 `gateway::wire` 行情编解码和 CRC32；不依赖撮合或 OMS。
- 一个来源游标只能交给一个网关事件循环消费。网关为外部增量分配独立的连续
  `feed_seq`，来源快照批次和快照档位不占用外部增量序号。

## 本地状态与恢复

网关按标的维护买卖方向的聚合价位和最近时间戳。普通 L2 更新会修改本地盘口并
发布为 `LevelDelta`；删除帧要求数量为零；成交只发布为 `Trade`，不修改盘口。

来源中的 `SnapshotBegin / SnapshotLevel / SnapshotEnd` 先进入暂存快照，完整
收到同一快照号、同一标的和结束边界后才替换对应标的盘口。来源序号重复时忽略；
断号或广播游标覆盖时清空不可信盘口，只在后续完整快照到达后恢复该标的快照
能力，实时增量仍按外部连续序号发布。

Top-10 快照按买价降序、卖价升序输出。`SnapshotBegin::last_incremental_sequence`
是快照生成时的外部增量水位；该快照已经包含这个水位及之前的盘口状态。

## UDP 组播

`MarketDataGatewayConfig` 指定组播组、目的端口、接口 IPv4 地址和 TTL。目的端口
配置为 0 时，`Start()` 分配一个本机可用 UDP 端口，调用方在启动接收端前通过
`multicast_port()` 读取。

每条增量先写入历史，再以非阻塞 `sendto()` 发送。临时发送失败只增加
`udp_send_failures`，不删除历史；该消息仍占用本次连续 `feed_seq`，客户端可凭
后续断点通过 TCP 补包，不会因重试而收到重复的不同序号副本。

## TCP 控制面

一次 TCP 连接只发送一个固定 32 字节大端请求，服务端完成响应后关闭连接：

| 偏移 | 长度 | 字段 |
| --- | ---: | --- |
| 0 | 4 | Magic `0x4D445131`（`MDQ1`） |
| 4 | 1 | 版本，当前为 1 |
| 5 | 1 | 请求类型：1 快照，2 区间补包 |
| 6 | 2 | 保留，必须为 0 |
| 8 | 4 | 快照标的号；补包请求忽略 |
| 12 | 4 | 保留，必须为 0 |
| 16 | 8 | 补包起始序号；快照请求必须为 0 |
| 24 | 8 | 补包结束序号；快照请求必须为 0 |

快照请求返回 `SnapshotBegin`、Top-10 `SnapshotLevel` 和 `SnapshotEnd`。
`ComputeSnapshotLevelsCrc32()` 按档位顺序拼接每条 `SnapshotLevel` 的 48 字节
网络负载后计算标准 CRC32，结果写入 `SnapshotEnd::levels_crc32`。

补包请求返回历史中落入 `[from_seq, to_seq]` 的原 `LevelDelta` 与 `Trade` 消息，
响应序号保持原 `feed_seq` 且严格升序。历史超出配置容量后只保留最近记录；范围
超出保留窗口时客户端仍可从返回序号判断缺失。单次响应必须完整放入
`max_output_buffer_bytes`，超过上限时整次拒绝，不返回截断区间。

非法请求、来源断号导致的不可用快照或超过响应上限都会关闭当前连接。网关不把
错误伪装成空快照或部分成功。

## 网络与线程

`MarketDataGateway` 不创建后台线程，由调用方在线程中执行 `Run()`。事件循环用
非阻塞 `epoll` 处理监听、连接读写和唤醒 `eventfd`；`Stop()` 可跨线程调用。
来源游标按 `poll_interval_ms` 周期轮询，每次最多消费
`source_batch_size` 帧，并在连续有数据时用零超时 `epoll_wait` 穿插处理网络事件。

TCP 写缓冲支持部分写，剩余字节继续等待 `EPOLLOUT`。响应完成后关闭连接；
输入半包跨多个读事件保留，只有凑满 32 字节才尝试解码。

## 测试与修改注意

```bash
cmake --build gateway/build --target gateway_market_data_test
./gateway/build/tests/gateway_market_data_test
```

- 测试通过真实 loopback UDP 组播、TCP 和 FeedHub `BroadcastRingBuffer` 游标，
  验证恢复快照、100 条连续增量、客户端丢弃 5% 包、逐段补包和快照重建。
- 快照在单线程事件循环的一次处理中生成，不能在响应生成过程中让其余线程修改
  本地盘口，否则水位和档位会不一致。
- 修改请求布局时同步更新本表、`DecodeMarketDataRequest()` 和外部客户端；
  修改快照档位语义时同步保留 CRC 的字节顺序契约。
- 来源快照帧不能占用外部 `feed_seq`，否则 UDP 增量序号会出现不可补的业务空洞。
