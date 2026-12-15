# 执行层文档

> 状态：当前设计。

| 文档 | 内容 |
|---|---|
| [execution-model.md](execution-model.md) | Pull-based 火山模型、协程调度、IO/Compute 分离、流式执行 |
| [profile.md](profile.md) | PROFILE 语法、指标、Bolt/Web/Thrift 输出 |
| [transactions.md](transactions.md) | 事务生命周期、snapshot isolation、流式事务 |
| [error-model.md](error-model.md) | 错误分类到 Neo4j 状态码 |
| [temporal.md](temporal.md) | 时间类型/运算语义（对齐 neo4j） |
| [evaluator.md](evaluator.md) | 表达式求值、prefetch、临时对象复用、表达式 IO 边界 |
| [explicit-property-load.md](explicit-property-load.md) | 表达式求值零 IO；显式属性/端点/动态属性加载算子与迁移计划（Issue #275） |
| [memory-and-spill.md](memory-and-spill.md) | P10 内存预算与 spill 设计；MemoryTracker/预算、Sort spill 与阶段 2 HashJoin spill 已实现，DynamicIndexJoin/Aggregate/Distinct spill 待办 |

返回：[engine/README.md](../README.md)。
