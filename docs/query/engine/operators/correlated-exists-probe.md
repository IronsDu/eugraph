# Correlated EXISTS probe（执行期存在性探测）

> 状态：当前（已实现）。最后核验：2026-12-13，main `07c82af9`；基于 PR #341 合并后的实现。
> 目标：让相关 `EXISTS { (a)-[:R]->(b:Label) }` 不再物化右侧全部边，而是
> 在第一条满足 edge label + destination label 的邻边出现时停止。

## 1. 问题与基线

LDBC SF1 上的查询：

```cypher
MATCH path = (p1:Person {id: 933})-[:KNOWS*1..3]->(p2:Person)
WHERE EXISTS { (p2)-[:LIKES]->(:Comment) }
RETURN p1.id, p2.id, p2.firstName, length(path)
ORDER BY length(path), p1.id, p2.id LIMIT 20;
```

旧计划把 EXISTS 降成普通 `SemiJoin`，右侧 `Expand(LIKES)` 为 43,683 个候选 p2
展开全部 LIKES 边（15.38M 行 / 32.5M dbHits，约 20.1s）。EXISTS 只需要证明
至少存在一条匹配边，物化全部边是多余工作。

优化后：Q1 **23.6s → 5.2s**（warm 3+5，min；结果 20 行逐行一致），右侧
`Expand` 不再执行；剩余瓶颈是 `VarLenExpand` 的 2.8s。

## 2. 模块归属

这是一个**计划/访问路径选择**，按
[AGENTS.md](../../../../AGENTS.md) §0.2.1 与
[module-responsibilities.md](../module-responsibilities.md) §2.1：

```text
analysis (facts) → ImplExistsProbeRule (candidate/descriptor)
                 → ChosenPlan (tag + descriptor)
                 → physical lowering (instantiate only)
```

禁止在 `plan_join_operators.cpp` 里通过读取 `BoundSemiJoinOp`/`BoundExpandOp`
形状来决定是否 probe；那会违反 planner 只做 lowering 的边界。

## 3. 组件

| 层 | 文件 | 职责 |
|---|---|---|
| analysis | `optimizer/analysis/exists_probe.{hpp,cpp}` | 校验精确形状，产出 `ExistsProbeDesc{edge_label, dst_labels, direction}`；不选 winner |
| rule | `optimizer/rules/physical/impl_rules.{hpp,cpp}` | `ImplExistsProbeRule` 产出 `PhysicalOpTag::ExistsProbe` 候选；`ImplSemiJoinRule` 对同一精确形状不再产出物化候选 |
| descriptor | `optimizer/framework/physical_expr.hpp`, `chosen_plan.hpp` | `PhysicalExpr`/`ChosenPlan` 携带 `exists_probe` |
| lowering | `physical_plan/planner/chosen_plan_materialization.cpp` | 把 descriptor 按 materialized SemiJoin 地址写入 `PlanContext::chosen_exists_probes` |
| lowering | `physical_plan/planner/plan_join_operators.cpp` | **只读** descriptor，转成 `ExistsProbeSpec` |
| execution | `physical_plan/operator/semi_join_physical_op.*` | 每左行扫描邻接，找到第一条匹配目标 label 的边即返回 |
| explain | `semi_join_physical_op.hpp` | `probe=exists` 标记 |

## 4. 守卫（必须全部满足）

- `SemiJoin.correlation.size() == 1`；
- 右侧 group 中存在唯一 `BoundExpandOp`；
- 其 child group 中存在 `BoundCorrelatedSourceOp`，且 source 变量属于相关变量；
- 恰好一个 edge label，且不是 `all_edge_labels`；
- destination label 集合非空；
- 不是 `probe_bound_dst`；
- edge/destination 变量匿名（空或 `__anon_*`）。

不满足时 `ImplSemiJoinRule` 走普通 SemiJoin，没有行为变化。

## 5. 执行语义

`SemiJoinPhysicalOp::probeExists(src)`：

1. 按 direction 选择 OUT/IN（UNDIRECTED 先 OUT 再 IN）；
2. `scanEdges(src, dir, edge_label)` 扫邻接；
3. 对每条邻边检查 destination 是否包含全部 `dst_labels`；
4. 第一条同时满足的边返回 true；没有则扫完返回 false；
5. anti-semi-join 仍由 `anti_` 反转 matched，语义不变。

没有缓存/预计算/按查询文本特判；edge label 与 destination label 都来自
binder 的逻辑计划，不是物理层的硬编码。

## 6. 选择与成本

当前没有 P3 degree/selectivity 统计。精确 EXISTS 形状下，probe 的语义工作
严格少于“物化右侧全部边 + semijoin”，因此 `ImplSemiJoinRule` 对该形状不提供
普通 SemiJoin 候选；成本模型给 `ExistsProbe` 记 `input0Cardinality`（每左行
一次探针），作为后续统计驱动的起点。

后续 P3 可以改成两个候选（普通 SemiJoin / ExistsProbe）+ 期望首命中成本，
由 CBO 选择；当前确定性规则只覆盖可证明更少工作的精确形状。

## 7. 验证

- `optimizer_tests` 184/184；
- `query_executor_tests` 700/700；
- EXISTS 回归 22/22，含 `ExistsSingleHopUsesExistsProbe`（断言 EXPLAIN
  `probe=exists` 且结果正确）；
- SF1 Q1：23.6s → 5.4s，20 行逐行一致；Q2 不受影响（1.8ms）；
- EXPLAIN 旧路径/new 路径都有明确标记，fallback 是原 SemiJoin。

## 8. 未覆盖 / 后续

- 多 edge label、多跳 EXISTS、带 edge property/filter 的 EXISTS 仍走普通
  SemiJoin；
- P3 后做成本化并评估首命中较晚的数据分布；
- Q1 后续性能（probe 批量化/目标 label 成员缓存、VLE top-N）记入
  [optimizer-next-steps.md](../optimizer/optimizer-next-steps.md) §3 **P7**；
- Q2 的 `__fwd_*` 内部列宽度收敛记入 R12-3（Q2 本身 1.7ms，不是性能问题）；
- 相关执行细节（批量 probe、label 批查）属于后续性能项，不改变本文的边界。
