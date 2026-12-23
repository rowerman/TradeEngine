# epoll 报盘网关与金融会话状态机

## 职责

- `gateway/include/gateway/order/session_fsm.h`：维护单个逻辑会话的鉴权账户、
  客户端输入序号、心跳活动时间、服务端输出序号和回报重传缓存。
- `gateway/include/gateway/order/order_gateway.h`：提供单线程 Linux `epoll`
  TCP 网关，处理连接、半包、粘包、非阻塞写缓冲、会话接管和回报注入。
- `gateway/src/order/order_gateway.cc`：把合法 `NewOrder`、`CancelOrder`
  转换为 `trading::OrderCommand`，再交给构造时注入的提交回调。

生产进程把提交回调绑定到现有的
`event_bus::ShmPublisher<trading::OrderCommand>::TryPush`，即可写入 Phase 4
的 `ord_in` SHM 日志，不增加额外传输层。

## 调用关系

- 被哪些模块调用：独立报盘网关进程启动 `OrderEntryGateway::Run()`；核心回报
  生产者从任意线程调用 `OrderEntryGateway::PublishReport()`。
- 调用了哪些模块：`gateway::wire` 完成定长帧编解码和 CRC32 校验；会话层把
  合法指令转成 `trading::OrderCommand`；部署入口通过回调调用 SHM publisher。
- 会话层不调用 OMS、风控或撮合，不分配内部订单号。

## 会话与序号

客户端输入序号从 1 开始。首条 `Logon` 使用 1，后续每个客户端请求严格使用
`next_input_sequence`：

- 小于下一序号的请求判定为重复请求，不再转换或提交核心指令；
- 大于下一序号的请求判定为序号缺口，并关闭当前 TCP 连接；
- 字段错误的新单或撤单仍占用输入序号，返回可缓存的 `Reject`，不提交核心；
- 断线重连使用下一输入序号重新 `Logon`，然后可通过 `ResendRequest` 请求
  输出序号闭区间内的缺失回报。

服务端输出序号由网关统一递增。登录确认、`TestRequest` 响应、核心回报和拒单
都写入会话的有界输出缓存；`ResendRequest` 返回原输出序号的数据。缓存区间
不完整时整次请求返回 `kResendUnavailable`，不会只补发一部分。

任何合法客户端帧都会刷新会话活动时间。`OnHeartbeatTimer()` 发现空闲超过
`SessionConfig::heartbeat_timeout_ns` 时返回 `kHeartbeatTimeout`，网关关闭
对应连接，但保留逻辑会话缓存供重连恢复。

## 网络与线程

监听套接字和连接套接字均为非阻塞。事件循环采用电平触发 `epoll`：

- 读事件持续读取到 `EAGAIN`，把新字节追加到连接的输入缓冲区，再循环调用
  `DecodeNextOrderFrame()`；
- 半包返回 `kNeedMoreData` 时保留输入；校验失败时立即关闭连接；
- 写缓冲只在有剩余字节时订阅 `EPOLLOUT`，部分写成功后继续发送剩余数据；
- 同一 `session_id` 的新连接鉴权成功后接管旧连接，但复用原会话对象。

`PublishReport()` 可在任意线程调用，先写入有界队列，再通过 `eventfd` 唤醒
网络线程。回报在进入网络线程后分配输出序号；断线时只更新会话缓存，不消费
连接写缓冲。

## 接线示例

```cpp
event_bus::ShmPublisher<trading::OrderCommand> publisher(journal);
gateway::order::OrderEntryGateway gateway(
    config, authenticator,
    [&publisher](const trading::OrderCommand& command) {
      return publisher.TryPush(command);
    });
```

`SessionAuthenticator` 根据 `session_id`、用户名和凭证返回唯一
`trading::AccountId`；网关要求新单携带的账户号与该返回值一致。

## 测试与修改注意

```bash
cmake -S gateway -B gateway/build -G Ninja -DBUILD_TESTING=ON
cmake --build gateway/build
ctest --test-dir gateway/build --output-on-failure
```

- 帧格式和消息字段属于 F5.1 协议契约，修改时同步编解码测试和所有端点。
- 输入序号必须在任何会产生核心副作用的动作前检查，重复请求不能再次写
  `ord_in`。
- 输出缓存属于逻辑会话而不是 socket；修改连接生命周期时不得随断线清空。
- `FlushOutput()` 必须保留未写完的数据并恢复 `EPOLLOUT`，不能在缓冲区内按
  帧边界重新拼接。
- 会话限流和 Drop Copy 的独立消费语义见
  [rate_limit_and_drop_copy.md](rate_limit_and_drop_copy.md)。
