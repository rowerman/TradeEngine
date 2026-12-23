# FeedHub 文档

文档按代码模块组织，每个模块单独说明职责、上下游依赖和修改注意事项。

- [构建系统](build_system.md)
- [FeedHub 根模块](feedhub.md)
- [单写多读双缓冲](common/double_buffer.md)
- [MatchCore 行情入口适配器](integration/matchcore_feed_sink.md)
- [定长行情协议](protocol/wire_format.md)
- [定长行情批解码器](protocol/decoder.md)
- [行情序列号缺口检测器](protocol/gap_detector.md)
- [1 写多读无锁广播环形队列](bus/broadcast_ring_buffer.md)
- [精简 L2 盘口镜像](book/l2_order_book.md)
- [多周期 OHLCV 聚合器](aggregator/bar_aggregator.md)
- [F2.5 热路径优化基准](bench/20261215-f25-hot-path.md)
- [行情 KV 归档存储](storage/kv_market_store.md)
- [DuckDB A 股日线导入器](storage/daily_bar_importer.md)
- [旁路恢复协调器](recovery/recovery_manager.md)

随着 Phase 1 至 Phase 4 的模块实现，协议、总线、盘口、聚合、存储和恢复模块
分别补充到与 `include/feedhub/` 子目录对应的文档目录。

