# Physical properties / order propagation（P8.3 / P16）

> 状态：2026-12-09 P8.3 核心实装完成（含 context 生命周期）。分支
> `perf/order-propagation`，基于 `perf/index-ordered-scan`（PR #368）；
> #368 合并后 rebase 到 main。
>
> 已实现：exact required-property winner、`InputReqdProp`/`FindPhysProp`、
> 两阶段 physical build + per-context CostContext 链、Sort 双候选（无逻辑 gate）、
> Project/alias order 映射、Expand/VLE/Apply/LeftJoin/IndexJoin 左序、
> HashJoin probe/build、Enricher 自引用拓扑输入、重复 ORDER BY 端到端测试。
> 未实现：`InterestingProps` / M_WINNER 预热、ordered+materialization 同时要求
> 的完整 Enricher 顺序属性、SF1 LDBC 真实数据对照。
>
> 参考实现：Columbia Optimizer（`/home/dodo/code/fuck/columbia`）。
> 相关代码：`optimizer/framework/{cbo,memo,task,physical_expr,cost_model}`、
> `optimizer/analysis/{order_analysis,log_prop}`、
> `optimizer/rules/{logical,physical}`、`physical_plan/planner`。

## 1. 目标

把“顺序”做成 Cascades 的**一等物理属性**，而不是 chosen-plan 事后检查：

- 每个物理算子声明：
  - `InputReqdProp(required, input_lp, input_no, possible)`：该输入需要什么属性；
  - `FindPhysProp(input_props)`：该算子实际提供什么属性；
- `O_GROUP` / `O_INPUTS` 用 required property 建立 context，向下传播；
- winner circle 按 **required property** 精确存储；
- Sort 由“普通 enforcer / pass-through”两个候选表达，由成本选择；
- 外层重复 `ORDER BY` 在 child 已提供同 key 顺序时被消除，外层 `LIMIT` 流式截断。

典型目标 query（P16）：

```cypher
MATCH (:Person {id: 933})<-[:HAS_CREATOR]-(message)
WITH message, message.id AS messageId, message.creationDate AS messageCreationDate
ORDER BY messageCreationDate DESC, messageId ASC
LIMIT 10
MATCH (message)-[:REPLY_OF*0..]->(post:Post),
      (post)-[:HAS_CREATOR]->(person)
RETURN messageId,
       coalesce(message.imageFile, message.content) AS messageContent,
       post.id AS postId, person.id AS personId,
       person.firstName AS personFirstName, person.lastName AS personLastName
ORDER BY messageCreationDate DESC, messageId ASC
LIMIT 3
```

内层 Sort+Limit 决定 message 组顺序；第二段 MATCH 如果保留左序（Expand/VLE/Apply
或 HashJoin 且 message 是 probe），外层同名 ORDER BY 是冗余的，外层 Sort 可消除。
内层 Sort 不能消除。

## 1.1 实现状态

已完成：

- `analysis/order_analysis.*`：column/property OrderKey、sort/index order、schema containment；
- `analysis/physical_properties.*`：`inputReqdProp` / `findPhysProp`；
- Winner exact（required property key）+ `getWinner`；`getSatisfyingWinner` 已删除；
- O_INPUTS 在 child 无 exact winner 时请求一次 child context；
- Sort normal/pass-through 双候选，删除 `childGroupProvidesOrder` gate；
- Project alias 的顺序映射（输出 alias slot ↔ 输入 property/column）；
- Expand / VLE / MultiExpand / PathBuild / Apply / LeftJoin / SemiJoin /
  IndexJoin / IndexProbeJoin / CorrelatedVertexProbe 左序传播；
- HashJoin 按 `build_left` 选择 probe 侧；
- `OrderKey::column`，property/column 不互相冒充；
- 测试：`DuplicateOrderByEliminatedAcrossExpand`（inner TopN + Expand，外层 Sort 消失）、
  `HashJoinPropagatesOrderToProbeSide`、P8.2/P8.1 回归。

未完成/偏差：

- `InterestingProps` / `M_WINNER` 没有实现；没有 join-key / group-by-key 预热。
- `O_GROUP` 的 ANY 语义已由“ANY build context 先 cost，再 cost sorted context”
  实现（见 1.2），但没有 Columbia `CONT::vc` 的动态 context 复用。
- `extractChosen` 对 ordered child 仍允许一次 order-only / any 的 materialization
  回退；这是物理提取边界，不是 winner 语义。
- P16 的真实 SF1 LDBC query 未在本机数据上跑（只有小 fixture 端到端测试）。

### 1.2 Context 生命周期（已实装）

前几次在 O_GROUP 里加 ANY context / pending context / 两阶段 BuildDone 都失败，
根因不是 ANY 本身，而是 **context close 所有权**：

- `APPLY_RULE` 创建物理表达式时推入的 O_INPUTS 都是 `last=false`；
- 依赖“最后一个 O_INPUTS”关闭 context 不可靠；
- materialization Enricher 的 child group 是自身，O_INPUTS 向自身再要 context，
  会无限生成新 context（实测 g0 ctx=6..54，最后 100000 次迭代）。

最终实现：

1. **Build 阶段**：O_GROUP 直接在 ANY context 下枚举 logical expressions；
   `APPLY_RULE` 在 `group.building` 时不 push O_INPUTS；
2. **BuildDoneTask**：记录 build 开始的 logical 数量；O_EXPR/APPLY_RULE 完成后
   标记 `physical_built`，按 LIFO 先 cost ANY build context，再 cost 被挂起的
   sorted contexts；
3. **CostContextTask**：每个 context 一条显式成本链
   `CostContext(i) → O_INPUTS(expr i) → CostContext(i+1) → CloseContext`；
   Close 是唯一 context done / winner done 的点，不依赖 task `last`；
4. **O_INPUTS**：只负责 cost / 注册 winner / 请求 child context；不再关闭 context；
5. **Enricher 自引用**：当 `child_groups[i] == group.id` 且 tag 是
   Enrich/PropertyExtract 时，直接使用该 group 的 topology `PhysProp{}` winner，
   不请求 self context；
6. O_GROUP ANY 语义由“先 cost ANY build context、再 cost sorted context”实现，
   不再需要并发 context。

结果：

- ordered-index 7 个用例 + `DuplicateOrderByEliminatedAcrossExpand` 全部通过；
- 全量 `optimizer_tests 218/218`、`query_executor_tests 753/753`。

### 1.3 SF1 目标 query 证据（2026-12-09）

在 release + SF1 数据副本（reflink）上跑本文 §1 的 query：

```text
Plan source: CBO
Limit(3)
  └─ Expand(post → person)
     └─ VarLenExpand(message → post)
        └─ Project(message, messageId, messageCreationDate, ...)
           └─ TopN([message.creationDate DESC, message.id ASC], limit=10)
```

只有内层 TopN；外层 `ORDER BY messageCreationDate DESC, messageId ASC` 的 Sort 已消除，
外层 Limit 直接流式。5 轮（2 warmup）min 7.85 ms / p50 8.06 ms，3 行。

关键修复：`message.creationDate` / `message.id` 是 weak property（label 在 plan 时
可能不唯一），必须用 `(object slot, property name)` 作为 OrderKey 的稳定身份；
Project 输出 alias 与 weak property 通过 `SlotSemantics.source_slot/property_name`
归一化后比较。否则 alias 顺序会被错误地按 slot 匹配成另一个属性。

## 2. Columbia 对照

Columbia 的正统结构（详见 `header/ssp.h`、`cpp/tasks.cpp`、`cpp/physop.cpp`、
`cpp/rules.cpp`）：

- `WINNER` 存 **required** `PHYS_PROP` + plan + cost；`GROUP::GetWinner` 精确比较，
  不是 `satisfies` 扫描；
- `PHYS_OP::InputReqdProp` 返回每个输入需要的属性，并用
  `LOG_PROP.Schema->Contains(Keys)` 判断 `possible`；
- `PHYS_OP::FindPhysProp` 返回算子实际提供的属性；
- `O_INPUTS` 对每个输入：`possible` 检查 → child `search_circle(required)` →
  没有 winner 就 push `O_GROUP(child, required)` → 全部 cost 后
  `NewWinner(LocalReqdProp, ...)`；
- `O_GROUP` 的 sorted context 会同时 push 一个 **ANY** context；group optimized 后
  对 sorted context 重新 cost 所有 physical expr，必要时才插入 Sort enforcer；
- `QSORT` 是 enforcer：`InputReqdProp` 对 ANY 返回 `possible=false`，对 sorted
  要求 child any；
- `HASH_JOIN` 只把 required prop 传给 **左（probe）** 输入，右 any；
- `IntOrdersSet` 收集 JOIN keys / ORDER BY keys / GROUP BY keys；
  `M_WINNER` 为每个 group 保存 interesting + schema-relevant 属性，`O_GROUP`
  额外优化这些属性。

## 3. 现状与偏差

当前 P8.2 是可工作的首切片，但不是完整 Cascades：

1. `Winner` 存 required prop，同时另存 `provided_order`；`getSatisfyingWinner`
   用 provided order 扫描。这绕过了 child group 在 order context 下的重新优化，
   不是 Columbia 的 exact winner 语义。
2. 没有 `InputReqdProp` / `FindPhysProp`；顺序逻辑散落在
   `ImplSortRule::childGroupProvidesOrder`、`OInputsTask::inputRequiredProp`、
   `Memo::chosenProvidedOrder`、`extractChosen`。
3. `OGroupTask` 缺 sorted context 的 ANY fallback。
4. `OInputsTask` 没有 required-order context 传播；streaming Sort 靠 winner 的
   provided order 查找。
5. 没有 schema containment（OrderKey 的 slot 是否在该 child 输出中）。
6. `isOrderPreservingTag` 只覆盖 unary；缺 Expand/VLE/Apply/LeftJoin/IndexJoin；
   HashJoin 没有按 `build_left` 区分 probe/build。
7. 没有 InterestingProps / M_WINNER。
8. `extractChosen` 的 child property 选择不是按 `InputReqdProp`，可能用属性 A
   选 winner、属性 B 取 child。
9. `ImplSortRule` 的 streaming 候选带逻辑 IndexScan gate，不是 enforcer。

## 4. 设计

### 4.1 PhysProp / Winner

- `PhysProp` = `order_keys` + `materializations`；
- order key：`slot_id` + optional `PropertyKey{label_id, prop_id}` + `ascending`；
  property ref → PropertyKey；column/alias → 只有 slot；
- `satisfies` 只用于**候选验证**（允许前缀/更强 order），不用于 winner key；
- `Winner` 只存 required `PhysProp`；`Group::getWinner` 精确；
- `Group::searchCircle` 精确；
- `O_INPUTS` 在候选通过 `FindPhysProp.satisfies(required)` 或 `InputReqdProp.possible`
  后，按 required 注册。

### 4.2 物理算子属性接口

新增 `optimizer/analysis/order_analysis`：

```text
InputPropResult { PhysProp prop; bool possible; }
inputReqdProp(const PhysicalExpr&, const PhysProp& required, int input_no,
              const LogProp& input_lp, const Memo&);
PhysProp findPhysProp(const PhysicalExpr&, const std::vector<const PhysProp*>& inputs,
                      const Memo&);
```

覆盖：

- leaf IndexScan：index key order（前导等值前缀剔除；orderable 标量）；
- Sort normal：child any，输出 keys；Sort pass-through：child keys，输出 keys；
- unary order-preserving：Filter/Project/Limit/Skip/Enrich/Extract/PathBuild/
  Expand/VLE/MultiExpand/PatternComprehensionApply；
- 左/锚保持 join：NestedLoopJoin/CrossProduct/LeftJoin/SemiJoin/IndexJoin/
  IndexProbeJoin/CorrelatedVertexProbe（需逐个确认执行顺序）；
- HashJoin：`build_left` 决定 probe；order 只给 probe child；
- Aggregate/Distinct/Union：不提供/不传播；
- 其他：any。

`possible` 用 child `LogProp.columns` + `SlotSemanticMap` 检查 order key 的 slot
是否在该 child 输出 schema 中；不在就候选失败。

### 4.3 O_GROUP / O_INPUTS

- O_GROUP：ANY build context 先 cost，再按 `pending_contexts` 执行每个
  sorted context 的 CostContext 链（见 1.2）；
- O_INPUTS：`InputReqdProp` → `possible` → child exact winner →
  缺 context 就 push 一次 `O_GROUP(child, reqProp)`；
- 所有输入 cost 后，候选 `FindPhysProp` 必须 satisfies local required；
- `extractChosen` 用选中 expr 的 `InputReqdProp` 递归取 child，不再事后兜底；
- 删除 `getSatisfyingWinner` 在计划选择中的使用。

### 4.4 Sort

`ImplSortRule` 只产生两个候选，无逻辑 gate：

```text
normal:      child any,       local = n log n
pass-through: child sorted keys, local = 0
```

`inputReqdProp` / `findPhysProp` 由 Sort 的 source items 计算；`sort_streaming`
flag 进入 hash/equal/clone。Sort 的 `ChosenPlan.input_ordered` 只由 pass-through
候选设置。

### 4.5 InterestingProps（未实现）

- `Memo::interestingOrders` 从 JOIN equality keys、ORDER BY、GROUP BY 收集；
- 每个 group 建 `interesting_props`（any + 相关 order）；
- `O_GROUP` 首次优化时调度这些 context，作为 winner circle 的预热；
- 只保留 schema-relevant、去重后的 order，避免组合爆炸。

### 4.6 HashJoin

- `build_left=false`：probe=left；left child required order；right any；
  `FindPhysProp` 返回 left child order；
- `build_left=true`：probe=right；right child required order；left any；
  `FindPhysProp` 返回 right child order；
- required keys 不在 probe schema → `possible=false`；
- 不把 build 侧顺序当作输出顺序。

### 4.7 Enricher

Enricher/PropertyExtract 是逐行的，显式继承 child 的 order；`InputReqdProp` 把
required order + materialization 一起传下去；`FindPhysProp` 返回 child order +
output materializations。这样“需要物化但已有序”的输入不会丢顺序。

## 5. 目标 query 的预期路径

```text
内层 Sort(keys=[date DESC, id ASC]) LIMIT 10
  -> 输出 message 组顺序
第二段 MATCH
  -> Expand/VLE/Apply：left order
  -> 或 HashJoin 且 message 是 probe：probe order
外层 Sort pass-through
  -> child 已提供同 keys；cost 0
  -> 外层 Sort 消除，LIMIT 3 流式
```

若 message 是 HashJoin build 侧，外层 Sort 保留；不强行改 join 算法。

## 6. 验收

- 上述 LDBC query 在 SF1 上 EXPLAIN 只剩内层一个 Sort/TopN（待 SF1 数据验证）；
- 小 fixture 的 `DuplicateOrderByEliminatedAcrossExpand` 已通过：inner TopN + Expand，
  外层 Sort 消失，结果逐行一致；
- 负向：外层 key 来自右侧变量、方向不同、多 key、HashJoin build 侧、
  Distinct/Aggregate，仍保留外层 Sort；
- Unit：winner exact、InputReqdProp possible/schema、Sort 双候选、
  HashJoin probe/build、column/alias OrderKey；
- 全量 optimizer/query_executor + 受影响 TCK；
- `EUGRAPH_INDEX_ORDER_OFF=1` 回退路径仍可命中。

## 7. 非目标

- 不新增 MergeJoin；
- 不对 Distinct/Aggregate/Union 做顺序假设；
- 不按查询文本/变量名特判；
- DESC/reverse cursor、required-property 无 Filter full scan 仍独立；
- 不改 RBO fallback。

## 8. 风险

T2：改动 winner circle / O_GROUP / O_INPUTS / chosen extraction，可能改变既有
计划选择。每一步都跑全量回归；先做物理属性主干，再接 P16 query。

## 9. 实施步骤

1. ✅ `FindPhysProp` / `InputReqdProp` + `OrderKey` column + schema containment；
2. ✅ Winner exact + `searchCircle` + `O_INPUTS` contexts；
   ✅ 两阶段 BuildDone + CostContext 显式 context 生命周期（含 ANY 先 cost）；
3. ✅ Sort 双候选（删除逻辑 gate）+ `extractChosen` 按 InputReqdProp；
4. ✅ 左序算子 + HashJoin probe/build；⏳ enricher 顺序保留在 ordered+materialization
   同时要求的场景仍用 order-only context；
5. ⏳ InterestingProps / M_WINNER 预热；
6. ✅ P16 小 fixture / 负向 / 全量回归；⏳ SF1 LDBC 对照。
