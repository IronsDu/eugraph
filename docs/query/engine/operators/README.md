# 算子与访问路径文档

> 状态：当前。最后核验：2026-12-13，main `07c82af9`。
> 算子只消费 ChosenPlan/descriptor；归属见 [../module-responsibilities.md](../module-responsibilities.md)。

| 文档 | 内容 |
|---|---|
| [expand.md](expand.md) | Expand 输出预算/输入缓冲、邻居谓词下推、目标标签过滤 |
| [projection.md](projection.md) | ProjectionExtract、Late Materialization、延迟 dst label 过滤 |
| [order-topn.md](order-topn.md) | TopN、ORDER BY + LIMIT、索引有序流式扫描 |
| [vle.md](vle.md) | VLE 方向/锚点 Cascades 规则、c9 ordered probe/早停 case study |
| [index-access.md](index-access.md) | 索引 ASC/DESC、IndexProbe、DynamicIndexJoin |
| [pattern-comprehension.md](pattern-comprehension.md) | PatternComprehension shared-prefix fork |
| [aggregate.md](aggregate.md) | Aggregate typed 执行 |
| [misc-operators.md](misc-operators.md) | PathCount、MERGE、Correlated EXISTS |

返回：[engine/README.md](../README.md)。
