# 定长行情协议

## 职责

`feedhub/protocol/wire_format.h` 定义 40 字节 `RawTickWire` 行情帧和主机序/
大端转换函数。协议帧按顺序包含：

| 字段 | 类型 | 字节数 | 说明 |
| :--- | :--- | ---: | :--- |
| `magic` | `uint16_t` | 2 | 固定为 `0x4648` |
| `msg_type` | `uint8_t` | 1 | Add、Modify、Cancel、Trade |
| `reserved` | `uint8_t` | 1 | 保留 |
| `symbol_id` | `uint32_t` | 4 | 标的编号 |
| `seq_num` | `uint64_t` | 8 | 行情序列号 |
| `timestamp_ns` | `uint64_t` | 8 | 时间戳，纳秒 |
| `price` | `int64_t` | 8 | 定点价格 |
| `qty` | `int64_t` | 8 | 数量 |

所有多字节整数在线路上使用大端序。结构体使用 1 字节打包，解码完成后字段
已转换为主机序，因此结构体大小仍为 40 字节。

## 调用关系

- 被 `feedhub/protocol/decoder.h` 用于批解码。
- 被协议单元测试直接用于构造和校验帧。
- 不依赖 MatchCore、广播总线或存储模块。

## 修改注意

- 字段顺序、类型和大小属于跨进程协议契约，修改时必须同步生产端和线格式。
- 不得通过 `reinterpret_cast` 从未对齐输入直接读取字段。
- 新增字段需重新评估 40 字节大小、偏移断言和其他模块缓冲区容量。

