# TransportTraits

## 负责功能

`TransportTraits` 在编译期选择交易链路的进程内实现或共享内存总线实现。

```cpp
using Transport = tradebridge::TransportFor<
    tradebridge::TransportTag::InProc,
    InProcTransport,
    ShmBusTransport>;
```

当前支持：

- `TransportTag::InProc`：All-in-One 单进程实现，状态为已实现；
- `TransportTag::ShmBus`：Bus-Driven 多进程实现占位，状态为未实现。

## 调用关系

- 位于 `TradeBridge` 公共头文件目录，供后续 `TradingRuntime` 模板分发使用。
- 只依赖 C++ 标准库，不链接具体队列、事件总线或业务模块。

## 修改注意

- `ShmBus` 在 F4.2 完成前不得标记为已实现。
- 增加拓扑时同步扩展 `TransportTag` 和 `TransportTraits` 特化。
- 选择逻辑必须保持纯编译期类型选择，不引入运行时分支或类型擦除。
