# Physical properties / order propagation（P8.3 / P16）

> 状态：2026-12-09 核心实装完成（P8.3）。分支 `perf/order-propagation`，
> 基于 `perf/index-ordered-scan`（PR #368）；#368 合并后 rebase 到 main。
>
> 已实现：exact required-property winner、`InputReqdProp`/`FindPhysProp`、
> O_INPUTS required-order context、Sort 双候选（无逻辑 gate）、Project/alias
> order 映射、Expand/VLE/Apply/LeftJoin/IndexJoin 左序、HashJoin probe/build、
> 重复 ORDER BY 端到端测试。
> 未实现：Columbia `O_GROUP` 的 concurrent ANY-context fallback、`InterestingProps`
> / M_WINNER 预热；当前显式 Sort 的 required-order context 已能覆盖 P16。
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

- `O_GROUP` 没有 Columbia 的 sorted + ANY 并发 context；当前由 O_INPUTS 按候选
  请求 child context。这个简化对显式 Sort 有效，但 join/group 的全局 order
  探索仍不完整。
- `InterestingProps` / `M_WINNER` 没有实现；没有 join-key / group-by-key 预热。
- `extractChosen` 对 ordered child 仍允许一次 order-only / any 的 materialization
  回退；这是物理提取边界，不是 winner 语义。
- P16 的真实 SF1 LDBC query 未在本机数据上跑（只有小 fixture 端到端测试）。

### 1.2 O_GROUP ANY 尝试记录（已回退）

尝试过两种方式让 sorted context 先优化 ANY：

1. 在 sorted context 的 O_GROUP 里同时 push 当前 context 和 ANY context；
2. 增加 `pending_order_contexts`，ANY cascade 关闭 group 后再 resume sorted context。

结果：

- 方案 1 触发 100000 次迭代上限，CBO plan 变 null，ordered tests 回退 RBO；
- 方案 2 不再死循环，但 streaming Sort 候选没有重新 cost，计划退回普通 TopN；
- 两种都回退，保留当前 O_INPUTS 按需请求 child order context 的稳定实现。

根因：当前任务的 group `optimized` 是 group 级单一状态，没有 Columbia
`CONT::vc` + 每 context 的 winner circle 状态机；仅靠 task 重排无法安全表达
“ANY 完成后重新 cost sorted”。要做正统版本，需要把 group 优化状态和 winner
查询改成 per-context/per-property，而不是在 O_GROUP 里补一个 task。

后续又尝试了 per-context `ContextState{optimizing,optimized}`，把
O_GROUP/O_EXPR/O_INPUTS 的关闭逻辑从 group 级迁到 context 级：

- ordered-index 的 7 个测试可以通过；
- `DuplicateOrderByEliminatedAcrossExpand` 仍触发 100000 次迭代上限，CBO plan 回退 RBO；
- 说明只改“状态字段”不够：O_EXPR 关闭、O_INPUTS 关闭、APPLY_RULE 新建物理表达式
  三者的 last 传播必须由一个显式的 context 生命周期任务串起来。

**未提交**，避免把半成品留在分支。稳定实现仍是 current per-required-context。

### CostContextTask 链的实测结论

按“BuildDone → 每个 context 一条 CostContext 链 → 最后 CloseContext”实现后：

- g4/g1 等普通 group 的 context 能按 `CostContext idx0 → idx1 → CLOSE` 正常关闭；
- g0 在 `CostContext idx1` 停住，随后出现 ctx=6..54 的 context 无限增长，100000 次迭代；
- g0 的 physical_exprs=2：基础算子 + **materialization Enricher**；Enricher 的 child_group
  是同一个 g0（自引用）。

根因：O_INPUTS 把 Enricher 当普通物理算子 cost，向 `child_gid == group.id` 请求一个
新的 context；这个自引用 context 永远拿不到 winner，于是每轮生成新 context。

Columbia 的 enforcer 不是这样：enforcer 由规则插入，`InputReqdProp` 明确它的输入是
topology/any winner，不向自身 group 再要一个 context。我们的 `extractChosen` 对
Enricher 自引用已有特殊处理，但 `O_INPUTS` 没有。

正确修法：在 `O_INPUTS` 中，对 Enricher/PropertyExtract 且
`child_groups[i] == group.id` 的输入，直接使用该 group 的 `PhysProp{}`/topology winner
（或 any context 的 winner），不得请求新的 self context；CostContext 链条只对
非自引用 physical_exprs 生效。这个修法应放在 `O_INPUTS` 的 InputReqdProp 之前，
而不是在 context 调度层打补丁。

随后又尝试两阶段 `BuildDoneTask`：ANY 枚举一次物理表达式，BuildDone 后所有 context
只做 O_INPUTS。ordered-index 部分用例仍失败/RBO；调试显示 BuildDone 恢复的 context
拿到的 O_INPUTS `last` 归属不稳定（APPLY_RULE 创建物理表达式时 last=false），
context 无法可靠关闭。结论：不能继续用 Task `last` 包装来表达 context 生命周期，
需要独立于全局 TaskQueue 的 per-context scheduler（FIFO + 显式 CloseContext）。
下一步要做的是专门的 context 生命周期，而不是继续在 O_GROUP 里加状态分支：

1. `ContextState` 只负责 context；`Group::optimized` 不再参与调度；
2. 每个 context 一个 `Enumerate(any) -> BuildPhysical -> CostAll -> CloseContext` 串行任务链；
3. `CloseContext` 负责标记 context done / winner done；
4. ANY 与 sorted context 由 group 级 context 队列串行；
5. 加 context/winner trace，先让 P16 用例通过再打开 ANY fallback。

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

- O_GROUP sorted context：设计上同时 push 当前 sorted 和 ANY context；
  **当前实现只做了 O_INPUTS 的按需 context**（见 1.1 未完成）；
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
   ⏳ `O_GROUP` sorted/ANY 并发 context（未做）；
3. ✅ Sort 双候选（删除逻辑 gate）+ `extractChosen` 按 InputReqdProp；
4. ✅ 左序算子 + HashJoin probe/build；⏳ enricher 顺序保留在 ordered+materialization
   同时要求的场景仍用 order-only context；
5. ⏳ InterestingProps；
6. ✅ P16 小 fixture / 负向 / 全量回归；⏳ SF1 LDBC 对照。
