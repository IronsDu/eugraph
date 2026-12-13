# 执行层文档

> 状态：当前。最后核验：2026-12-13，main `07c82af9`。

| 文档 | 内容 |
|---|---|
| [execution-model.md](execution-model.md) | Pull-based 火山模型、协程调度、IO/Compute 分离、流式执行 |
| [profile-design.md](profile-design.md) | PROFILE 语法、指标、Bolt/Web/Thrift 输出 |
| [transaction-model.md](transaction-model.md) | 事务生命周期、snapshot isolation、流式事务 |
| [error-model.md](error-model.md) | 错误分类到 Neo4j 状态码 |
| [temporal-semantics.md](temporal-semantics.md) | 时间类型/运算语义（对齐 neo4j） |
| [expression-io-boundary.md](expression-io-boundary.md) | 表达式求值不发起 IO；属性读取收敛到算子 |
| [evaluator-prefetch-design.md](evaluator-prefetch-design.md) | 算子边界 prefetch、批量加载 |
| [evaluator-scratch-reuse-design.md](evaluator-scratch-reuse-design.md) | 临时对象/列复用与分配优化 |

一次性 evaluator benchmark、Value 拷贝审计等历史记录在
[docs/archive/query/engine](../../../archive/query/engine/)。
