# Gateway

Gateway 负责 TradeEngine 的对外二进制接入协议和后续异步网络网关。

- [定长线协议与编解码器](protocol/wire_codec.md)
- [epoll 报盘网关与会话状态机](order/order_gateway.md)
- [会话令牌桶与 Drop Copy 旁路抄送](order/rate_limit_and_drop_copy.md)
- [行情发布网关](market/market_data_gateway.md)
