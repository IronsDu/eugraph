# Shadowed-name slot 身份与 PE/VLE 布局契约

> 状态：2026-12-03，`perf/c12-index-anchored-or`。本文记录 c12 index-anchored OR split
> 启用前必须修好的跨层契约：**变量身份是 Binder SlotId，名字只是 presentation**。
> 相关：`pattern-join-planner-design.md` §4.4、`late-materialization-design.md`、
> `optimizer-architecture.md`、Issue #350。

## 1. 问题

c12 的 `tag` 在 WITH 前后各绑定一次（hierarchy 的 tag 与 pattern 的 tag），Binder 分配
两个不同 SlotId。旧计划能跑通只是因为 binder/normalization/extraction/物理布局**全部按
名字最后一次写入**解析，两套绑定恰好被当成同一列；split 规则按 OR 谓词对象的 SlotId 建
Project 后，两条链路的身份不一致暴露出来（VLE/scan 发射另一个 slot 的 coalesce，collect
读到 NULL → 0 行）。

根因不是 split 规则，而是四层契约各自缺失：

1. binder 不把 SlotId 发布到 Scan/LabelScan/VLE 等算子字段；
2. extraction 的 demand/PEPlan 按名字归并（同名绑定被合并成一份需求）；
3. 物理布局对新增列（VLE dst/path/edge、Expand edge/dst）不发布 slot，执行期回退到
   binder 的 column_index；PE 又用全局名字表重建 layout；
4. CBO 对 index-anchored 候选没有选择性成本，split 永远选不中。

## 2. 契约

### 2.1 Binder：算子上的 SlotId 是权威身份

- `BoundScanOp/BoundLabelScanOp::slot_id`、`BoundVarLenExpandOp::src_slot_id`
  （`dst/path/edge_slot_id` 既有）由 Binder 在绑定时写入。
- mutating 算子同样携带目标绑定：`BoundSetOp::SetItem::target_slot`、
  `BoundRemoveOp::RemoveItem::target_slot`、`BoundDeleteOp::DeleteTarget::variable_slot`、
  `BoundMergeOp::start_slot/edge_slot/end_slot`（ON CREATE/ON MATCH 的 SetItem 复用
  `target_slot`）。`resolveMutationColumn` 与 requirement collection 均优先用 slot，
  只有 INVALID 的 legacy 节点才回退名字。
- 这些字段参与 `cloneBoundLogicalOperator`、`operator_eq/hash`；任何 rename/rewrite
  walker（如 shared-prefix fork 的 `renameSubtree`/`collectNamePairs`）必须同步，
  否则新字段会让结构等价判断失败、候选丢失。
- 语义身份仍是 `VariableId = SlotId`；`ScopeId` 只做可见性。

### 2.2 物理布局：append-only + 发布 binder slot

- **叶子**（Scan/LabelScan）：layout = `[op.slot_id]`。
- **追加列的算子**（Expand/VLE/Unwind/Merge/ShortestPath）：layout = child layout +
  新增列的 binder slot，顺序与 output schema 一致；不得用 `makeSlotLayout` 按名字重建。
- **ProjectionExtract**：
  - 输入列的 slot 取 child 已发布 layout 中该物理位置的 slot（fallback 才是名字表）；
  - 输出 layout = spec 顺序的 slot 列表（passthrough 保留 child slot，追加列用 PEPlan
    分配的 internal slot）；
  - 布局必须在 `specs` 被 move 进算子**之前**构造。
- 叶子 op 被 PE 包裹时，先 `extractChildResult` 把 schema/layout 发布到 op，避免执行期
  compile 回退名字表。

### 2.3 PE/demand：按对象 SlotId 归属

- `collectExprReqs` 对 PropertyRef/DynamicPropertyRef/`labels()/type()/startNode()` 等，
  用对象表达式携带的 `(slot_id, scope_id)` 求 canonical slot（`SlotResolver::canonicalForRef`），
  只有没有 provenance 的引用才回退名字。
- `SlotResolver::canonicalForRef` 的 strict 分支必须**直接按 scope 解析出的 canonical slot
  查 PEPlans**；`planForName(name)` 会重新走全局（last-write）名字表，指向另一个同名绑定。
- 同名绑定存在时，有 slot 的引用**不得**回退到名字计划；只有无 slot 的 legacy 引用才用名字。
- `startNode(r).p/endNode(r).p` 不是 r 的属性：需求侧要求 whole edge，lowering 保留
  PropertyRef 给运行期求值，不扁平化到边的属性列。

### 2.4 filter-boundary deferral：只 defer 本子树可再物化的列

`computeFilterDeferral` 的候选是全局 PE 输出列。必须过滤为「source binding 在本
Filter 子树内被引入或被引用」的列，否则一个相关子计划的 Filter 会 defer 另一个子计划
的列，而 rematerialisation 边界不在那个子树里，列永远不会被发射。

### 2.5 CBO：规则自有成本描述符

index-anchored split 候选通过两个 **rule-owned** 成本字段让 LogProp 看见选择性：

- `BoundLabelScanOp::cost_cardinality_hint`：索引等值探针的期望行数
  （label count × `kIndexedSelectivity`）；
- `BoundVarLenExpandOp::cost_cardinality_hint`：单端锚定遍历的期望/上界行数
  （正向 = 目的地 label 顶点数；反向 = 探针行数 × 源/目的 label 数比）。

两者只由 `SplitVarlenOrByIndexRule` 设置，参与 memo 等价（避免与未标注候选合并），
不改变全局 `deriveLabelScan`/`deriveVarLenExpand` 对所有查询的估计。这样 c9/c14 的既有
计划不变，split 只在自身候选上变便宜。

## 3. 实现位置

| 层 | 文件 |
|---|---|
| binder 字段 | `bound_scan_op.hpp`, `bound_label_scan_op.hpp`, `bound_varlen_expand_op.hpp`, `binder/bind_match.cpp` |
| clone/eq/hash | `optimizer/framework/{memo,operator_eq,operator_hash}.cpp` |
| demand/PE | `optimizer/extraction/requirement_collection.cpp`, `requirement_normalization.cpp`, `pe_plan_builder.cpp` |
| lowering | `lowering/slot_lowering.cpp`（scope-resolved plan lookup、startNode 保留） |
| layout | `physical_plan/planner/{plan_scan_operators,plan_expand_operators,plan_helpers,plan_dml_operators,projection_extract}.cpp` |
| deferral | `optimizer/extraction/materialization_boundary.cpp` |
| cost | `optimizer/framework/log_prop.cpp`, `rules/logical/split_varlen_or_by_index.cpp` |
| explain | `physical_plan/explain/explain_symbols.cpp`（slot semantics 补名字）、`explain.cpp`（IS NULL 后缀） |

## 4. 验证

- `optimizer_tests`：196/196（+4：VLE OR 条件分析、requirement normalization 保留 bind slot、
  LogProp hint 只改基数不改 schema、memo 身份含 scan slot / VLE hint）。
- `query_executor_tests`：712/712（+4：shadowed-name、c9 shape、mutating target、WITH 别名 shadow）。
- SF0.1 21 条逐值 = baseline `30fb8c91`（c12 tagNames 集合归一）；c9 20 行、c14 4 行值不变。
- SF1（`eugraph-data-sf1-fix` / `sf1`）21 条逐值 = baseline。
- 同二进制 ON/OFF（`EUGRAPH_VLE_OR_SPLIT_OFF=1`）：c12 12.1/12.8 ms vs 193/204 ms
  （3 轮 × 5 次交错，min/median），其余 20 条无显著变化、行值一致。
- 29 条 EXPLAIN：同二进制 ON/OFF 只有 c12 计划变化；c12 计划含 `UnionAll`、
  `idx_Tag_name`、`idx_TagClass_name`、反向 VLE `direction=IN`。

## 5. 已知限制

- SF1 c12 仍明显慢于 SF0.1（161 ms vs 12 ms），主要成本在 c12 第二段 pattern（Comment/
  Post/HAS_TAG 展开）；本次只保证 split 被选中且行值正确。
- 规则成本描述符是基于 catalog 顶点数的上界/比例估计，不是统计直方图；P3 统计接入后
  应替换为统一 selectivity。
- `startNode(r).p` 仍会对每行构造 edge 对象（语义正确，非最优）；后续可在保持不扁平化
  的前提下按端点 id 直接取值。
- mutating 算子的 target SlotId 已补齐；`path_variable`/anonymous 变量等仍按名字处理，
  但它们不是可 mutate 的绑定，风险已收敛。
