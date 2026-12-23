# RiskGate 文档

## 模块文档

- [RiskGate 根模块](riskgate.md)
- [构建与测试](build_system.md)
- [RiskConfig 配置模型](common/risk_config.md)
- [OrderFeeTerms 订单费率契约](common/order_fee_terms.md)
- [DoubleBuffer 双缓冲](common/double_buffer.md)
- [SlidingWindowCounter 滑动时间窗](common/sliding_window.md)
- [ConfigKvStore 配置持久化](gateway/config_kv_store.md)
- [RiskGateway 多分片网关](gateway/risk_gateway.md)
- [MatchCoreEventAdapter Egress 回报适配器](integration/matchcore_event_adapter.md)
- [AccountContext 账户结算上下文](account/account_context.md)
- [RiskShard 账户分片](account/risk_shard.md)
- [RiskRule 与 RiskPipeline](rules/pipeline.md)
- [RiskPipeline 派发性能基准](rules/pipeline_benchmark.md)
- [PriceLimitRule 涨跌停价格边界](rules/price_limit_rule.md)
- [PriceCageRule 相对昨收价价格笼子](rules/price_cage_rule.md)
- [SelfTradePreventionRule 自成交防范](rules/stp_rule.md)
- [RateLimitRule 速率限制与撤单比](rules/rate_limit_rule.md)
- [CancelRatioRule 异常撤单比](rules/cancel_ratio_rule.md)
- [BalanceRule 资金与持仓预冻结](rules/balance_rule.md)

## 设计依据

- [技术设计](../pretrade_risk_technical_design.md)
- [逐特性开发与验收清单](../pretrade_risk_feature_record.md)

## 基准实验记录

- [2026-12-09 RiskPipeline 规则派发对比测试](benchmarks/20261209-pipeline-dispatch.md)
- [2026-12-15 RiskPipeline 原地修改基准](benchmarks/20261215-f21-pipeline-inplace.md)
