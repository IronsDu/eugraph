# 算子与访问路径文档

> 状态：当前。最后核验：2026-12-13，main `07c82af9`。
> 算子只消费 ChosenPlan/descriptor；归属见 [../module-responsibilities.md](../module-responsibilities.md)。

| 文档 | 内容 |
|---|---|
| [expand-output-budget.md](expand-output-budget.md) | Expand 输出行预算、输入缓冲、batch、LIMIT 早停（#354/#379） |
| [expand-neighbor-predicate-pushdown-design.md](expand-neighbor-predicate-pushdown-design.md) | Expand 邻居标量属性谓词下推 |
| [expand-label-filter-optimization.md](expand-label-filter-optimization.md) | Expand 目标标签过滤（fetch vs label scan） |
| [projection-extract-design.md](projection-extract-design.md) | PE 按需属性物化、SlotId、六阶段管线 |
| [late-materialization-design.md](late-materialization-design.md) | 输出/LIMIT 延迟物化 |
| [deferred-label-filter-design.md](deferred-label-filter-design.md) | Expand dst label 过滤延迟到 PE |
| [topn-operator.md](topn-operator.md) | TopN 算子、ORDER BY + LIMIT、动态边界 |
| [index-ordered-scan.md](index-ordered-scan.md) | 索引顺序满足 ORDER BY 的流式扫描 |
| [index-direction-design.md](index-direction-design.md) | 索引 ASC/DESC 与混合复合索引 |
| [index-probe-operator.md](index-probe-operator.md) | IndexProbe/IndexProbeJoin 规则与 lowering |
| [dynamic-index-join-shared-source.md](dynamic-index-join-shared-source.md) | DynamicIndexJoin 单次 source 消费 |
| [varlen-direction-cbo-design.md](varlen-direction-cbo-design.md) | VLE 方向/锚点 Cascades 候选 |
| [c9-order-driven-design.md](c9-order-driven-design.md) | c9 有序索引 + probe join + 早停（case study） |
| [pattern-comprehension-shared-prefix-design.md](pattern-comprehension-shared-prefix-design.md) | PatternComprehension shared-prefix fork |
| [path-count-fusion.md](path-count-fusion.md) | 固定路径 count 融合 |
| [aggregate-typed-execution-design.md](aggregate-typed-execution-design.md) | Aggregate typed 执行 |
| [merge-clause-design.md](merge-clause-design.md) | MERGE 语义与 BoundMergeOp |
| [correlated-exists-probe.md](correlated-exists-probe.md) | 相关 EXISTS 执行期探测 |

已完成/被取代的 pattern comprehension batching、anchor sharing、旧 correlated endpoint probe、
旧 anchor/join order 等记录在 [docs/archive/query](../../../archive/query/)。
