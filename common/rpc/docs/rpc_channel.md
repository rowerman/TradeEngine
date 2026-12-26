# RpcChannel

`RpcChannel` wraps one established `te::net::TcpConnection` and provides
connection-local request multiplexing, response routing, heartbeat handling,
and connection-loss cleanup.

## 职责

- 通过 `RpcCodec` 编解码帧，并为每个通道分配从 1 开始的请求 ID。
- 将普通请求交给本地请求处理器，将响应按请求 ID 交给 `PendingCallTable`。
- 在建连后启用 `TCP_NODELAY`。
- 在进入请求表和请求处理器前处理心跳帧。
- 在协议错误、CRC 错误或连接关闭时完成全部在途调用。

## 依赖关系

- 依赖 `te::net::TcpConnection` 进行线程安全发送和状态查询。
- 依赖 `RpcCodec` 完成分帧与校验。
- 依赖 `PendingCallTable` 处理响应、超时、取消和断线竞态。
- 依赖 `EventLoopExecutor` 的存活令牌把异步结果恢复到发起事件循环。
- 后续由 `RpcServer` 设置请求处理器并转发连接消息与关闭事件；客户端层负责
  建连和选择要包装的连接。

## 修改注意

- `OnMessage` 和 `OnClose` 应由所属连接的 I/O 循环调用，发送接口和
  `Call` 可从其他线程调用。
- 心跳必须在普通响应和请求路由之前分流。
- 请求处理器必须在锁外调用；修改处理器时不能持有该锁执行用户代码。
- `OnClose` 会先以 `kConnectionClosed` 完成在途调用，再释放通道持有的连接。
  连接对象只有释放最后一个引用后才会关闭 TCP 文件描述符。
- 不要在 `Call` 中增加重试；每次重试必须由上层分配新请求 ID。
- 解码错误必须保留 `ToRpcStatus` 给出的具体状态，不能统一改成连接关闭。
