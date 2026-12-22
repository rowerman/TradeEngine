# 项目介绍
- 项目设计见：/home/hanwen/C++/TradeEngine/refine/20261215/tradeengine_v2_evolution_technical_design.md
- 细节设计见：/home/hanwen/C++/TradeEngine/refine/20261215/tradeengine_v2_evolution_feature_record.md

# 要求
- 结合已有的两个设计文档，在不修改其大框架的基础上对细节进行完善
- 每次只实现一个Phase中的一个feature，实现结束后告诉我你修改了哪些文件
- 在写函数级别和类级别的注释时，要简洁明了；注释用中文
- 实现文件 `.cc` 中的关键逻辑也要写简洁中文注释，不能只给头文件写注释
- 每完成一个feature都要更新进度文档，然后结合这次修改的内容撰写commit提交

# 外部duckdb数据
- 数据库在：/home/hanwen/quant/data
- 使用方法可以查看quant目录下的说明文档，trading_common目录下有公共的bar读取接口
