# EXPLAIN 语义元信息

> 状态：2026-11-25。EXPLAIN 读取 Binder SlotSemantics、PEPlan 和 Catalog，
> 把逻辑属性、PE 派生列和索引都渲染成用户可读名称；不改变计划与执行。
> 2026-11-30（R5 第一批）：`buildExplainSymbols` 与 label 展示顺序迁入
> `physical_plan/explain/`，输入显式参数化，explain 层不再依赖 physical planner；
> `PlanContext` 也不再携带 `explain_symbols` 展示状态。

## 1. 数据流

```text
Binder
  SlotSemantics (user slot → variable/property)

Physical planner
  PEPlan (internal slot → property/object/labels/type/coalesce)

explain (physical_plan/explain)
  buildExplainSymbols(var_slots, split_pe_plans, label_defs, edge_label_defs)
  → ExplainSymbolMap

ExplainContext
  slot_semantics
  symbols (user + PE internal)
  schema / catalog

formatExplainExpression / operator::explain
  → text tree / Bolt plan
```

`ExplainSymbolMap` 的 key 统一为 `SlotId`：

- user slot：来自 Binder；
- internal PE slot：来自 `PEPlan.prop_slot_ids` / `object_slot_id` /
  `labels_slot_id` / `type_slot_id` / `coalesce_vertices`。

找不到符号时回退旧格式（名称/`#slot`/`<prop#N>`），不抛异常。

## 2. 渲染规则

```text
BoundColumnRef(user variable)     → variable
BoundColumnRef(property)           → owner.property
BoundColumnRef(internal PE prop)   → owner.property
BoundColumnRef(whole object)       → owner
IndexScan properties               → catalog property name
IndexScanValues                    → label + index + property name
EdgeIndexScan properties           → edge-label property name
ProjectionExtract load/materialize → owner.property
```

示例：

```text
# before
IndexScan(variable=message, label=Message, properties=[<prop#2>], mode=range)
Filter(predicate=(message <= 1287230400000))
Project(mapping=[message AS postOrCommentId, coalesce(message, message) ...])

# after
IndexScan(variable=message, label=Message, properties=[creationDate], mode=range)
Filter(predicate=(message.creationDate <= 1287230400000))
Project(mapping=[message.id AS postOrCommentId, coalesce(message.content, message.imageFile) ...])
```

## 3. 覆盖范围

- c2：`message.creationDate`、`coalesce(message.content, message.imageFile)`；
- c5：`membership.joinDate`、`forum.title`；
- c6：`IndexScanValues(label=Tag, index=idx_Tag_id)`；
- c9：`properties=[creationDate]`、`message.creationDate`。

全量 LDBC EXPLAIN 快照对比：

- `<prop#N>` 占位符：3 → **0**；
- `index_id=N` 未解析索引：6 → **0**；
- 29 条 interactive 语句（含 update）全部成功生成计划。

P5 收口（2026-12-02）：

- 顶点/边 PE 符号在派生 label（如 Post ⊂ Message）或共享 edge label 上找不到属性时，
  回退到整张 label 表解析，不再输出 `<prop#N>` / `<eprop#N>`；
- `EdgeIndexScan` 的属性名走 edge-label 属性空间（`explainEdgePropertyList`），
  不再用顶点 label 的 property id 误解析；
- 回归覆盖：15 种算子形状的 EXPLAIN 矩阵、`buildExplainSymbols` 派生 label/edge
  共享属性单测、Bolt plan `Details`（Web 同一 `ExplainNode`）无占位符；
- 29 条 LDBC interactive EXPLAIN 逐字不变（0 diff）。

## 4. alias / 匿名变量清理

原则：**只改名称，不删除实际算子/Filter/列**；内部 alias 保留并标 `[internal]`，
verbose 显示完整名称。性能分析必须能看到实际工作。

- `__anon_edge_N` → `anon_edge_N`；
- `__anon_N` → `anon_N`；
- `__index_join_src` → `index_join_source`；
- `__fwd_*` / `__pe_*` / `__agg_*` / `__lc_*` / `__pc_*` / `__exists_*`
  保留在 Project/Aggregate mapping 中，并标 `[internal]`；
- `__edge_unique` → `edge_uniqueness`，Filter 算子保留；
- `ReexecuteSource` 保留，并输出 `reason=dynamic-index-key`、`source=non-owning`。

29 条 LDBC EXPLAIN 快照：

```text
before: "__" 220 次，[internal] 0 次，edge_uniqueness 0 次
after:  "__" 0 次，[internal] 39 次，edge_uniqueness 15 次
```

不隐藏实际执行节点：

- `edge_uniqueness` 是真实 Filter；
- `ReexecuteSource` 是真实执行路径，且是 P1 shared-source 债务
  （见 [optimizer-next-steps](../optimizer/optimizer-next-steps.md) P1）。

## 5. 扩展方式

- 新用户语义：在 Binder `SlotSemantics` 增加字段，`formatExplainExpression` 消费；
- 新 PE 列：在 `physical_plan/explain/explain_symbols.cpp` 的 `buildExplainSymbols` 注册
  internal slot（输入显式参数，不依赖 planner）；
- 新索引/属性来源：扩展 `explainPropertyName` / `explainEdgePropertyName`；
  属性列表统一走 `explainPropertyList` / `explainEdgePropertyList`（不要手拼 id）；
- operator 只在 `explain()` 中追加语义 detail，不解析 slot。

## 6. 验证

```text
optimizer_tests       188/188 passed
query_executor_tests  702/702 passed
ctest --preset release -E 'tck_tests|bolt_|web_console'
                      1749/1749，1 skipped（1748 passed + 1 skipped）

新增/覆盖：
- ExplainUsesSlotAndPeSymbols（n.name，无 `<prop#`）；
- ExplainHasNoPropertyPlaceholdersAcrossOperators（15 种算子形状矩阵，无
  `<prop#` / `<eprop#`）；
- ExplainSymbolsTest.ResolvesVertexPropertySharedAcrossLabelHierarchy /
  ResolvesEdgePropertySharedAcrossLabels（派生 label / 共享 edge label）；
- ExplainPropertyNameTest.EdgeIndexPropertiesUseEdgeLabels；
- Bolt TestExplain：plan Details 无 `<prop#` / `<eprop#`（Web 同一 ExplainNode）。
```
