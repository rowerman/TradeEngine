# ConfigKvStore 配置持久化

## 负责功能

通过可注入的同步 `RiskConfigKvClient` 在 `rg/cfg/risk_rules` 键读写
`RiskConfig`，并在持久化成功后发布到内存双缓冲。

## 调用关系

- 被哪些模块调用：后续 RiskGateway 配置加载与热更新控制面。
- 调用了哪些模块：`RiskConfig`、`DoubleBuffer<RiskConfig>`；生产 KV 能力由
  外部适配器注入，单测使用内存实现。

## 修改注意事项

- KV 端口为同步单 Key 接口，不在风控热路径调用。
- `Update()` 先递增版本并写 KV，成功后才切换内存配置；失败必须保持旧配置。
- 编码不得直接复制结构体；字段必须显式小端编码并保留 magic、格式版本、
  长度和 CRC32 校验。
- `unordered_map` 编码前必须按 `SymbolId` 升序排序，保持载荷确定性。
- 新格式必须提升格式版本，旧版本载荷应明确拒绝或提供迁移。
- 当前格式版本为 2，已移除旧版的全局预估费率字段。
