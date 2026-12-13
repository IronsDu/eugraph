# Index-ordered scan / 流式有序扫描（P8.1 + P8.2 core）

> 状态：2026-12-13，**已实装并合并**（P8.1 + P8.2 core，PR #368）。
> P8.3 已把本设计中的 chosen-plan 特判替换为 exact required-property +
> `InputReqdProp`/`FindPhysProp` + required-order context，见
> [physical-properties.md](../optimizer/physical-properties.md)。本文件保留 P8.1/P8.2 首切片记录。
>
> 相关代码：`optimizer/framework/{order_key,cbo,chosen_plan,memo,task,physical_expr,cost_model}.*`、
> `optimizer/rules/physical/impl_rules.cpp`（双 Sort 候选）、
> `optimizer/rules/logical/generate_index_scan.cpp`（IS NOT NULL 全扫描）、
> `physical_plan/planner/{chosen_plan_materialization,plan_projection_operators}.cpp`。

## 1. 目标与非目标

**目标**：当 CBO 已经选中一个按索引键顺序输出的索引扫描时，消除其上的 Sort：

```text
TopN/Sort(keys)
  ProjectionExtract/Filter
    IndexScan(range/equality, index key = sortable(values)+entity_id)
```

索引 cursor 只支持 forward `next()`（[sync_graph_data_store.hpp](../../../../src/storage/data/sync_graph_data_store.hpp)
的 `IndexScanCursorImpl`），所以首切片只利用 **ASC** 顺序。Sort 仍在逻辑树中，但
`ChosenPlan.input_ordered` 告诉 lowering：child 已有序，无需 heap/full sort；若还带
Top-N 窗口，则用 `Skip(offset) → Limit(limit)` 流式执行，而不是有界堆。

**非目标**（首切片不做）：

- 不新增通用的无谓词 access path：只有 `GenerateIndexScanRule` 已经选中的 `IndexScan`
  或 `IS NOT NULL` 单属性全索引扫描才会被利用；`required=true` 且无 Filter 的
  full ordered scan 仍走 Sort/TopN；
- 不支持 DESC（cursor 没有 reverse 遍历）；
- 不支持 `index_scan_values` / `index_prefix`（`STARTS WITH`）；
- 等值前缀只支持“排序从第一个非等值 key 开始”（index(a,b)、`a = 1 AND b >= ... ORDER BY b`）；
  等值前缀本身作为排序 key 仍回退 Sort（值全相同，收益很小）；
- 不改 RBO fallback（`planBound` 没有 `ChosenPlan`，保持 Sort）；
- 不做 join/group 的 interesting-order 搜索（那需要完整的 `PhysProp` 传播，见 §6）。

## 2. 归属

- **物理属性**：`ChosenPlan::provided_order` 描述“这个物理计划已经按哪些 key 有序”。
  `Memo::extractChosen()` 在选定 winner 后，自底向上推导：
  - `IndexScan`：索引 key 顺序（`sortable(values...) + entity_id`）；
  - `Filter`/`Project`/`Limit`/`Skip`/Enrich/PropertyExtract：继承 child 的顺序；
  - `Sort`：自己提供排序键。
- **enforcer 判断**：`Sort` 节点检查 child winner 的 `provided_order` 是否覆盖自己的排序键；
  覆盖则 `ChosenPlan.input_ordered = true`。
- **lowering**：`materializeChosen()` 把 `input_ordered` 写到物化后的 `BoundSortOp`；
  `physical_plan` 只消费该标注，不再推断 child 是否有序。
- **access path**：仍由 `rules/logical/GenerateIndexScan` + CBO 选择；本切片不新增规则、
  不在 normalization 里抢 access-path 决策。

### P8.2：物理属性搜索（core）

在 P8.1 的 chosen-plan 推导之上，CBO 也把顺序作为物理属性：

- `PhysProp` 增加 `order_keys`（`OrderKey` 向量：slot + label + prop + direction），
  `satisfies()` 按前缀比较；
- `Winner` 单独记录 `provided_order`；`Group::getSatisfyingWinner(prop)` 同时检查
  materialization 和 required order；
- `ImplSortRule` 对可解析的 Sort 生成两个候选：
  1. 普通 Sort：child 要求 `any`，local cost = `n log n`；
  2. streaming Sort：child 必须提供排序键，local cost = 0；
  - streaming 候选只在 child group 已有逻辑 IndexScan 且其键序覆盖 sort keys 时生成，
    避免 DESC/不匹配形状误选；
- leaf IndexScan winner 登记索引 key order（剔除前导等值分量；仅 orderable 标量类型）；
  order-preserving 算子（Filter/Project/Limit/Skip/Enrich/PropertyExtract）把 child 的
  provided order 继承到自己的 winner；
- CBO 用 cost 选择普通 Sort 或 streaming Sort；若 streaming 赢，
  `ChosenPlan.input_ordered` 来自 `PhysicalExpr::sort_streaming`，lowering 走
  `Skip+Limit` 或 no-op；
- 弱属性（`n.name`）有多个 label 候选时，streaming 候选只在候选唯一时生成；歧义情况
  由 P8.1 的 chosen-child provided-order 兜底。

**没有做的**：`O_INPUTS` 还没有把 required order 作为 Context 向所有 child group 传播；
当前只在 streaming Sort 的 child 查找时使用 order-only 属性，并由 winner 自带
provided order。`InterestingProps` / join/group 的 interesting-order 搜索也未实现。
这些是属性框架的扩展项，不影响当前显式 Sort 窗口的正确性。

### 无范围谓词：`IS NOT NULL` 的全索引扫描

`Filter(prop IS NOT NULL) -> LabelScan` 且 label 上有**单属性 PUBLIC v2 索引**时，
`applyIndexAccessPaths()` 直接把它改写为全索引扫描（无 lower/upper）。索引本身只包含
非空属性行，因此这既是 access path，也是 ORDER BY prop 的顺序 provider；Filter 可以删除。
这是“无范围谓词但有序 LIMIT”的首个安全切片（不需要 required property 或额外的 null 反扫）。
schema `required=true` 且无 Filter 的全索引扫描仍在后续。

### 2.1 启用证据（确认不是死代码）

- `EXPLAIN`：ordered 查询显示 `Limit → IndexScan`，没有 `Sort`/`TopN`；
  fallback 查询显示 `TopN(keys=...) → IndexScan`；
- CBO trace（`EUGRAPH_CBO_TRACE=1`）对 ordered 查询显示两个 Sort 候选：
  `tag=19 local=0 total=360`（streaming）与 `tag=19 local=664.4 total=1024.4`
  （普通），streaming 胜出；
- `EUGRAPH_INDEX_ORDER_OFF=1` 切回 `TopN`，单测逐行比对；
- 测试 `OrderedIndexScanEliminatesSortForAscLimit` / `...FullScanForIsNotNull`
  直接断言计划中无 `Sort(`/`TopN(`；
- 这些路径由 `ImplSortRule`/`ImplIndexScanRule`/`ChosenPlan.input_ordered` 消费，
  不是只加字段未接线。

### 为什么不是“在 Sort 分组里放一个有序扫描候选”？

Cascades 等价类中，`GroupExpr` 只能引用 child group；如果把 child group 里的
`IndexScan` 直接复制成 Sort 分组的一个候选，会与 child group 中的同一表达式重复，
`Memo::findDuplicate` 会尝试 merge Sort 分组和 child 分组，形成自引用（Sort 引用 child，
merge 后 child 变成自己），`mergeGroups` 的守卫会拒绝。因此顺序必须作为
**physical property + enforcer 候选** 处理，而不是一个简单的 logical candidate。

## 3. 生效条件

全部满足才设置 `input_ordered`：

- `IndexScan` 是 vertex index（`BoundLabelScanOp.index_scan`），且不是
  `index_scan_values`/`index_prefix`；
- 索引 schema 的 accessor 顺序可解析；前导等值分量从 provided order 中剔除；
- 属性类型是 `BOOL/INT64/DOUBLE/STRING`
  （temporal/array 的 sortable 编码不保序，不能用）；
- sort key 与索引 key 前缀逐项匹配：**slot 身份 + label_id + prop_id + 方向**；
  slot 必须相同（避免 `a.age` 的顺序被误认为 `b.age` 的顺序）；
  弱访问的 property 可能有多个 label 候选，按 child 已提供顺序的 label/prop 选定候选；
- child `provided_order` 覆盖 Sort 的全部 key（可以是多 key 的索引前缀）；
- 未设置 `EUGRAPH_INDEX_ORDER_OFF=1`。

## 4. 执行

`Sort` lowering：

```text
if input_ordered:
  if top_n:  Skip(offset) -> Limit(limit) -> child     // 流式窗口
  else:      child                                     // Sort 是 no-op
else:
  existing TopN/Sort path
```

- `Limit/Skip` 逻辑节点的 `absorbed_by_top_n` 仍然有效：窗口由 streaming Sort 执行，
  不会重复截断；
- 纯读时 `Limit` 拉到 `limit` 行即停止，索引 cursor 不再前进；
- 写子树仍走 `LimitPhysicalOp` 的 drain 逻辑（副作用对全部输入执行）；
- `EXPLAIN` 不再出现 `Sort`/`TopN`，而是 `Limit → ... → IndexScan`。

## 4.1 同二进制 A/B

一次性 scratch harness（未提交）：50,000 个 `Person`（`id`/`age` 递增），
`CREATE INDEX ... ON (n.age)`，查询：

```cypher
MATCH (n:Person) WHERE n.age >= 1000 RETURN n.id AS id ORDER BY n.age LIMIT 100
```

- 2 次 warmup/路径 + 7 轮交错；`EUGRAPH_INDEX_ORDER_OFF=1` 只切换 ordered 路径；
- release，16 逻辑核，测试进程内数据。

| 路径 | min (ms) | p50 (ms) |
|---|---:|---:|
| ordered index scan（无 Sort/TopN） | 1.19 | 1.21 |
| Sort/TopN 回退 | 28.55 | 29.05 |

EXPLAIN：

```text
ordered:  Limit(100) -> IndexScan(range=[1000..+inf], index=idx_...)
fallback: TopN(keys=[n.age ASC], limit=100) -> IndexScan(range=[1000..+inf])
```

收益来自提前停止：ordered 路径读约 100 行即结束；TopN 需要消费整个 range
（约 49k 行）才能确定前 100。绝对值不是 LDBC 口径，不作对外承诺。

## 5. 回退

- `EUGRAPH_INDEX_ORDER_OFF=1`：禁止 `extractChosen` 设置 `input_ordered`；测试用它
  做同二进制 A/B；
- 任何条件不满足：保持原 Sort/TopN 路径；
- RBO fallback：没有 `ChosenPlan`，保持原路径。

## 5.1 回归测试

`tests/test_query_executor.cpp`：

- `OrderedIndexScanEliminatesSortForAscLimit`：单列索引 range + ASC + LIMIT，
  计划无 Sort/TopN，结果正确；
- `OrderedIndexScanKeepsSkipWindow`：SKIP 仍生效；
- `OrderedIndexScanEqualityPrefixSuffix`：复合索引 `(age,name)`、`age = 10 ORDER BY name`；
- `OrderedIndexScanFallsBackWhenOrderDoesNotMatch`：DESC、不同 key、多 key、
  slot 不一致（`a.age` vs `b.age`）都回退 Sort/TopN；
- `OrderedIndexScanSwitchFallsBackToSort`：`EUGRAPH_INDEX_ORDER_OFF=1` 回退且逐行一致；
- `OrderedIndexScanKeepsRboFallback`：RBO 没有 ChosenPlan，保持 Sort/TopN。

## 6. 未完成项（明确记录）

以下都还未实现，当前行为是回退到既有 Sort/TopN（结果正确）：

1. **DESC / reverse index cursor**：`IndexScanCursorImpl` 只有 forward `next()`。
   需要扩展 `IIndexScanCursor`、`IndexScanCursorImpl`、async range API 和
   `IndexScanPhysicalOp` 的 reverse 语义，再让 `ImplIndexScan` 产出 DESC provider。
   跨 storage/physical，建议独立切片。
2. **`required=true` 且无 Filter 的 full ordered scan**：已验证 `IS NOT NULL` 守卫版本；
   无守卫版本需要 required property 语义或额外的 null/missing 反扫。
3. **`InterestingProps` / join/group interesting-order 搜索**：属性模型已能表达 order，
   但没有收集 join/group 的 interesting order，也没有把它作为 CBO 的 required order
   传播；当前只服务显式 Sort 窗口。
4. **`O_INPUTS` required-order Context 传播**：目前 streaming Sort 通过 winner 的
   provided order 查找，order-preserving 算子只继承 winner 顺序；没有给所有 child
   group 建立 order context。
5. **跨 Expand/VLE/Apply/LeftJoin 的重复 ORDER BY 消除**：内层 `Sort+Limit` 已排序后，
   如果中间是 per-left-row 执行且外层 ORDER BY 是同 slot 同方向前缀，外层 Sort 可消除
   （外层 LIMIT 直接流式）。需要 `provided_order` 继承到“保留左序”的算子、alias/column
   sort key，以及区分保留左序 vs HashJoin 的物理属性；详见 P16。
5. **等值前缀列本身作为 sort key**（值全相同，收益很小）。
6. **`STARTS WITH` order 前缀**。
7. **TopN 边界值下推（P9）与 ordered scan 组合**。
