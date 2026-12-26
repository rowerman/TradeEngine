# RpcServer

`RpcServer` 在 `Start()` 前收集请求处理方法，并在启动时生成不可变方法表。
已冻结方法表只由对应线程初始化阶段创建的 `EventLoopExecutor` 和连接处理器读取，
消息热路径查找不需要加锁。

每个 TCP 连接关联一个 `RpcChannel`。连接上下文直接持有通道，普通请求由通道转交
`RpcServer`；心跳与响应帧在前一层处理。未知方法直接返回
`RpcStatus::kMethodNotFound`。已知方法会先复制载荷，再作为协程提交到
`AsyncScope`，处理器及协程运行时的异常统一转为 `RpcStatus::kInternalError`。

`Start()` 在绑定或监听失败时返回 `false` 并保留系统错误码，同时解除方法表冻结，
允许修改注册并重试。`Stop()` 仅为析构清理提供的最小同步路径，不是完整的优雅停机
协议；调用方应在调用它前停止发送新请求。完整排空、准入门控等行为由后续
`StopAndDrain()` 实现。

线程约束：

- `Start()` 可跨线程调用，但所属 `EventLoop` 必须正在运行。
- `Stop()` 可跨线程调度，但所属 `EventLoop` 必须仍在运行；在所属循环线程调用时直接
  销毁监听器。
- 方法处理器运行在连接所属 IO 线程；当前阶段不自动切换到业务线程池。

依赖 `te::net::TcpServer`、`TcpConnection`、`EventLoop` 和 `te::coro::AsyncScope`。
后续业务卸载应接入协程执行位置，心跳、回收和背压应保持在连接生命周期一侧。
