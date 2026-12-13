# Optimizer architecture and Columbia migration

> 状态：当前（框架契约）。最后核验：2026-12-13，main `07c82af9`。
> 本文记录 layer contract、目录布局与 Columbia 迁移缺口；详细规则框架见
> [cascades-optimizer.md](cascades-optimizer.md)。

## 1. Layer contract

| Layer | Responsibility | Must not do |
|---|---|---|
| Binder | AST → logical operators; names/scopes/types; collect semantic references | choose filter placement, scan property lists, join order |
| analysis/ | read-only plan/expression analysis | mutate plans |
| normalization/ | pre-memo invariants/annotations (join conditions, correlated-probe strategy, join safety) | produce Cascades alternatives or use cost |
| rules/ | equivalent-plan alternatives (Columbia `RULE`) | mutate the source expression |
| framework/ | memo, tasks, rule matching, CBO, cost/log properties | know query semantics |
| extraction/ | PE demand, slot allocation, expression lowering | be a transformation rule |
| physical planner | physical operators, access paths, PE dispatch | re-run logical optimization |

The binder now emits one global `__edge_unique` predicate. The optimizer rule
`EdgeUniquenessPushdownRule` recognises a fixed-length Expand chain and
produces the per-hop prefix alternative. It skips filters whose
`BoundFilterOp::uniqueness_scope` is `CorrelatedSubplan` (the right side of a
`PatternComprehensionApply`): there the global filter is cheaper and prefix
placement can disturb property-enforcer placement (complex-14 is the
regression case). The scope is logical-operator metadata, not Memo context, so
clone/equality/hash include it and the Memo remains context-free.

Property demand is modelled as a Cascades **required physical property**:
`QueryOptimizer` derives `VarRequirements` from the logical plan, puts them
in the root `PhysProp`, and lets `OInputsTask` insert `VertexPropertyExtract` /
`EdgePropertyExtract` / `PathPropertyExtract` enforcers. `materializeChosen`
folds the enforcer's `enrich_output` into the topology source's
`label_prop_ids` / `edge_prop_ids`, which the physical planner then consumes.
The former projection-pushdown pass is removed. The RBO fallback derives
property reads from expressions during projection extraction; the CBO path uses
`PhysProp`/Enforcer.

## 2. Directory layout

See [src/query/optimizer/README.md](../../../../src/query/optimizer/README.md).

- `framework/` — memo/tasks/rules/CBO.
- `analysis/` — `requirement_collector` + materialization model；`index_condition`
  （可索引条件/range 合并）、`property_demand`、`plan_analysis`、`plan_refs`
  （PlanRefIndex / 引用计数）、`slot_refs`（slot 引用遍历）、`endpoint_hoist`
  （只读事实：pattern comprehension 端点谓词可提升为 driving UNWIND 之上的一对列；
  不发 slot、不改计划）。
- `extraction/` — 按职责拆分为：`plan_data.hpp`（纯数据契约）、`slot_resolution`
  （SlotResolver/canonical slot/alias map/名字提取）、`requirement_normalization`
  （requirements 收集前的需求 shaping：`normalize*Refs`）、`requirement_collection`
  （per-slot demand、source types、topology-only guard）、`pe_plan_builder`
  （PE 列计划 + internal PE slot 分配）、`endpoint_hoist_plan`（endpoint-id hoist 的
  internal slot 分配 + 列计划）、`materialization_boundary`
  （pre-LIMIT/deferred 与逐节点边界）、`slot_representation`
  （slot → 运行期 `BoundType`）。依赖方向：data ← resolution ←
  {requirement_normalization, requirement_collection, materialization_boundary} ←
  pe_plan_builder；analysis/explain 只依赖 `plan_data.hpp`。
- `lowering/` — `slot_lowering.{hpp,cpp}`：`lowerAliasPassthrough` /
  `lowerColumnIndices`；`endpoint_hoist_lowering`：消费 extraction 的
  `EndpointHoistPlan`（driving UNWIND 上加 Project、补 correlation/pattern source、
  改写端点谓词；slot 在 extraction 分配）；只做机械改写，不产生候选、不比成本；
  `physical_plan/planner` 调用它，optimizer 不依赖它。
- `normalization/` — `NormalizationPipeline`：`JoinConditionNormalization`、
  `JoinSafetyNormalization`、`AnnotateCorrelatedEndpointProbeNormalization`、
  `AnnotateEndpointProbeNormalization`（endpoint-probe 语义事实）；
  这些是 memo 前的不变量/标注，不参与 alternative 搜索。
  **契约**：`JoinConditionNormalization` 只做语义规范化——把 Filter 下 Cross/Inner join 的
  等值谓词挂到 `join_conditions` 并保留 Filter 残差，**不选择 join 算法、不比较成本**；
  `join_conditions` 是 CBO 的事实输入，算法/tag 由 Impl 规则产出、由成本模型选 winner。
  **策略属性**：会改变执行策略但依赖运行期数据的标志（`build_left`、`batch_shortest_path`）
  是 `PhysicalExpr`/`ChosenPlan` 属性，由 Impl 规则产出、lowering 只转发；logical operator
  不再携带策略字段（P3 把 `batch_shortest_path` 从 `BoundVarLenExpandOp` 移出）。
  **join key**：`join_conditions` 就是 key descriptor（EQ 语义 + 两侧表达式）；Impl 规则先校验
  形状，lowering 只按 child layout 解析列，不做“列 → label/property”反解（E1）。
- `rules/logical/` — `FilterPushdown`、`EdgeUniquenessPushdown`、`PathCountFusion`、
  `JoinCommute`、`JoinAssociate`、`GenerateIndexScan`、`GenerateIndexJoin`、
  `GenerateIndexProbe`、`ResolveIndexProbe`、`PruneExpandEdgeLabels`、
  `PruneVarlenOrFilters`、`PatternComprehensionSharedPrefix`（stacked pattern
  comprehension 的共享前缀 fork 候选，纯结构等价 + CBO 选择）；不包含按 LDBC
  label/关系名特判的规则。
- `rules/physical/` — implementation rules.
- `post_cbo/` — removed (2026-11-28, P4): the shared-anchor fork rewrite it
  contained. **Correction (2026-11-30)**: the “0 ms” A/B was measured on an
  already-degraded build (781 vs 784 ms); the same-machine comparison now shows
  c14 586.7 → 863.1 ms (1.47×, [Issue #338](https://github.com/IronsDu/eugraph/issues/338)).
  The rule-based replacement landed 2026-12-02
  (`PatternComprehensionSharedPrefixRule` + `PhysicalOpTag::PatternComprehensionFork`);
  the post-CBO rewrite stays deleted.

## 3. Columbia mapping and gaps

Implemented:

- `Memo` / `Group` / `GroupExpr` / `Winner` / `Context`;
- rule matching (`OptRule::pattern/condition/substitute`), rule masks, task
  queue with exploration/optimization phases;
- `LogProp`, `CostModel`, physical properties, materialization Enrichers;
- logical→physical implementation rules;
- CBO chosen-plan extraction with RBO fallback.

Deliberately not yet implemented (framework supports adding them):

- general join-order enumeration/reordering rules；
- 通用 HashJoin 只覆盖可落到已有列的等值 join（Filter+CrossProduct）；构建侧是 CBO
  候选属性（`build_left`），成本含预算可行性（超过 `EUGRAPH_HASH_JOIN_MAX_BUILD_ROWS`
  或估计为 0 → 不可行，由 CrossProduct 兜底）；运行期算子仍有硬上限；lowering 解析
  失败已改为 fail-fast（不再静默回退）；
- general projection/column-pruning rules (projection pushdown is currently a
  deterministic pass, not a memo rule);
- aggregate/distinct pushdown rules;
- ~~full CBO for every full-object Enricher~~（2026-11-29 已解决：`need_entire` 只在
  查询输出链声明，中间 `WITH` 转发按 VertexRef 传递；CBO 路径不再需要“整对象 Enricher
  → RBO”回退，c4 1143 → 42 ms）。

Known framework debt:

1. Two requirement models (`VarRequirements` for logical Enrichers and
   `PlanRequirements` for PE) traverse expressions separately. They have
   different output contracts, so they are kept in `analysis/` and
   `extraction/` rather than merged; sharing the AST walk is a future cleanup.
2. R12-1 moved the extraction data contracts to `plan_data.hpp`; R12-2 split
   requirement collection, PE plan building, materialization boundaries and
   slot resolution into their own units; R12-3 moved expression lowering to
   `query/lowering` (planner no longer depends on extraction lowering). The
   remaining extraction unit is `requirement_collection` (demand facts), which
   is intentionally separate from `analysis/requirement_collector`.
3. Mandatory normalizations are now separated into `normalization/` rather than
   being hidden as rules. `OptRule::substitute` still cannot rewrite nested
   child-group metadata; extending Memo with a child-group normalization API
   would let `JoinConditionNormalization` become a true rule if desired.
4. RuleSet registration is explicit in `initRules`; `QueryOptimizer::addRule`
   is the extension hook for experiments (one optimizer instance per query).

## 4. Verification

- `query_executor_tests`: focused uniqueness/property tests pass;
  full suite must be rerun after the layout/rule change.
- TCK `Match7`/`Match8` and LDBC result/benchmark checks are required before
  merging.
