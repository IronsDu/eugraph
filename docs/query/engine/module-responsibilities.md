# 模块职责与代码归属

> 状态：当前设计。
> 新增/修改代码前先确认归属；边界不清时先问开发者，不要自行跨层放代码。
> optimizer 内部子目录的现状与待办见 §2.1。

## 1. 分层职责

| 模块 | 应该做 | 不应该做 |
|---|---|---|
| `query/parser` | AST、语法/关键字、chained comparison 等语法展开 | 绑定、索引、执行 |
| `query/planner/binder` | 名称/类型解析、SlotId 身份、语义绑定、WHERE 结构规范化与 Filter 拆分策略 | 选择索引、比较 access path、实例化物理算子 |
| `query/optimizer/analysis` | 与优化相关的分析：IndexCondition/range 合并、selectivity、requirements、slot 语义、LogProp | 创建 PhysicalOperator、分配执行 buffer |
| `query/optimizer/rules` | 逻辑/物理候选规则，输出 `ChosenPlan` / descriptor；refinement/prune 必须显式标注 | 手工 lowering、执行期决策、分配用户 slot、依赖 group 单例的隐藏选择 |
| `query/optimizer/normalization` | memo 前的语义规范化/标注（join conditions、endpoint probe、join safety）；不改选择、不读成本 | 产生 alternative、比成本、决定 access path |
| `query/optimizer/extraction` | PE 列/物化边界决策、需求归并、internal PE slot 分配 | 创建 PhysicalOperator、决定 access path/join tag；**当前仍含 expression lowering，待拆** |
| `query/lowering` | 消费已决定的 PE/alias/边界，把 bound tree 机械改写为 slot 引用（alias passthrough、column-index lowering） | 产生候选/比较成本/选择 access path；分配用户 slot；实例化物理算子 |
| `query/optimizer/framework` | Memo/GroupExpr/Task/RuleSet、`LogicalOpDescriptor`/`PhysicalOpDescriptor` 接口、`PhysicalOpPayload`、LogProp/PhysProp/ChosenPlan 数据类型（不 include 具体 `Bound*Op` 或 `optimizer/analysis/`） | 具体业务规则策略、concrete `Bound*Op`/`PhysicalOpTag` 分发、physical lowering |
| `query/optimizer/logical_model` | 编译期穷举的 `LogicalOpTraits<T>` / `LogicalOpDescriptor` 注册表、`operator_clone/eq/hash`、`LogPropDeriver` | 搜索循环控制、物理算子实例化 |
| `query/optimizer/physical_model` | 编译期穷举的 `PhysicalOpTraits<Tag>` / `PhysicalOpDescriptor` 注册表、算子代价公式、子代价调整、`InputReqdProp`/`FindPhysProp`、提取后处理钩子 | 搜索循环控制、具体执行算子实例化 |
| `query/physical_plan` | `ChosenPlan` → PhysicalOperator：schema/layout、column_index、表达式编译、PE/enforcer 实例化、internal PE slot | 选择 forward/reverse、决定 join tag、重新推断 property 语义、重新规划 access path |
| `storage/data` | KV/index 编码、range cursor 的 start/end 与 inclusive 语义、IO/事务 | Cypher 语义、Filter 拆分、优化决策 |
| `explain` | 只读展示：SlotSemantics + PEPlan + Catalog → 可读文本 | 改变计划/执行、隐藏实际算子/Filter |
| `tests` | 分层单元 + QueryExecutor 集成 + LDBC 对照 | 用测试掩盖语义 |
| `docs/benchmark` | 口径、参数、before/after 证据 | 把不同参数/空结果当性能结论 |

## 2. Physical planner 明确职责

### 必须做

- 消费 `ChosenPlan` / descriptor；
- `PhysicalOpTag` → 具体 PhysicalOperator；
- `Schema`、`BoundType`、`TupleSlotLayout`、`column_index`；
- 编译 `BoundExpression`（slot → column）；
- 构建 PE/enforcer 并分配 internal PE slot（由 optimizer 描述边界）；
- 实例化 internal-only 的执行细节（batch buffer、scan cursor 参数）。

### 绝对不能做

- 选择 label scan / index scan / access path；
- 选择 forward/reverse、IndexJoin、HashJoin tag；
- 重新推断 `BoundColumnRef` 对应的 label/property；
- 查 catalog 选 index 或重新解析 range 谓词；
- 分配/重写用户 SlotId（**已归位**：`ProjectItem::slot` 由 binder 唯一分配，lowering 只读；
  校验见 [用户 Slot 归属设计](optimizer/slots.md) §5.3 与 `optimizer::auditUserSlots`）；
- 决定 PE / LateMaterialize 边界；
- 在 CBO 之后改变计划形状来“优化”查询。

判断句：

> 如果这个决定会改变计划或成本，它属于 optimizer；如果只是把已决定的计划
> 变成可执行对象，它属于 physical lowering。

## 2.1 optimizer 子目录边界

- `framework/`：搜索框架、memo/task/rule 扩展点、代价与 LogProp、ChosenPlan 结果类型；
  **不定义具体规则策略**。
- `analysis/`：只读事实（IndexCondition、requirements、slot/plan refs、property demand）。
  `analysis/expand_strategy.*` 目前输出的是 **interim 策略表**（V2–V5），不是纯事实；
  标注清楚，并在统计信息可用后候选化。
- `normalization/`：memo 前的语义规范化/标注，必须幂等、不产生 alternative、不读成本；
  `probe_bound_dst` / endpoint probe 是策略标注的过渡形态（R6/R14）。
- `rules/logical`：真正会改变计划/形状的候选应在这里；当前同时放着
  transformation（FilterPushdown/JoinCommute/Associate/PathCountFusion）、
  access-path descriptor（GenerateIndexScan/Join/Probe）、refinement/prune
  （ResolveIndexProbe/Prune*）。R13 负责明确分类，避免把三类语义混成一种“rule”。
- `rules/physical`：每个 Impl 规则产出 `PhysicalOpTag`/属性候选；`impl_rules.cpp`
  当前是多规则单文件，R13 拆文件。
- `extraction/`：单一职责的多个单元，依赖方向 data ← resolution ←
  {requirement_normalization, requirement_collection, materialization_boundary} ←
  pe_plan_builder（无环）：
  - `plan_data.hpp`：**纯数据契约**（`PEPlan` / `PEPlans` / `VariableRequirement` /
    `PlanRequirements` / `SplitPEPlans` / `SourceTypes` / `ProjectionCarriers`
    及简单 alias），只声明 extraction 决定什么、不声明怎么算；
  - `plan_walk.hpp`：extraction 的子树遍历；`BoundIndexJoinOp` 是边界
    （build side 由 `DynamicIndexJoin` 自己计划），与
    `analysis/forEachLogicalChild` 有意不同，不能互换；
  - `slot_resolution.*`：`SlotResolver`、canonical slot、alias map、名字提取；
  - `requirement_normalization.*`：requirements 收集前的需求 shaping
    （`normalizeEdgeUniquenessRefs` / `normalizePredicateRefs`；不消费 PEPlans、不分配 slot）；
  - `requirement_collection.*`：per-slot demand、source types、topology-only guard；
  - `pe_plan_builder.*`：PE 列计划 + internal PE slot 分配（唯一分配点）；
  - `materialization_boundary.*`：pre-LIMIT/deferred 拆分与逐节点边界；
  - `slot_representation.*`：slot → 运行期 `BoundType`（extraction 拆分 从 analysis 迁入）。
  analysis/explain 只依赖 `plan_data.hpp`，不反向 include extraction 实现头。
- `lowering/`：extraction 拆分 起承接 expression lowering（`slot_lowering.*`：
  `lowerAliasPassthrough` / `lowerColumnIndices`）。只做“已决定计划”的机械改写：
  不产生候选、不比成本、不决定 access path/物化边界、不改用户 slot；
  `physical_plan/planner` 调用它，但 lowering 不 include physical_plan。
- `query_optimizer.*`：只负责 normalize → Cascades → ChosenPlan/RBO fallback 编排。

判断新代码位置：会改变计划/代价 → `rules`（或 analysis 提供事实，由规则/成本选择）；
只把已决定计划实例化 → `physical_plan`；只读展示 → `explain`；
extraction 只应承载 PE/物化需求的推导，不应成为第二个 lowering 层。

## 3. 判断代码归属的问题

1. 它是在**解析语法**、**确定语义身份**、**选择计划**、**实例化执行**、**存储编码**，还是**展示**？
2. 这个决策会改变计划/代价吗？会 → optimizer；只是机械实例化 → physical lowering。
3. 这个值需要跨 module 共享吗？需要 → 放到 `optimizer/analysis` 的只读结构，而不是复制到 physical planner。
4. 如果现有模块边界本身是错的，先停下来问开发者是否调整模块，不要为了方便把代码塞进最近的文件。

## 4. 近期案例

### c3 范围索引

```text
parser: chained comparison → AND              正确
binder: 保留同一 property 的范围 conjunct      正确
optimizer/analysis: normalize + merge bounds  正确
storage: start/end inclusive encoding         正确
physical planner: 实例化 IndexScan            只能消费上面结果
```

反例：在 physical planner 里对 GTE/LTE 做 `value ± 1`，或在 physical planner
里重新实现一套 range merge，属于临时补丁。

### Dynamic IndexJoin

```text
optimizer/rule: 产生 IndexJoin descriptor
physical: DynamicIndexJoinPhysicalOp 实例化
```

反例：`ReexecutePhysicalOp` 让 physical 层隐式决定“source 可以再执行一次”，
既不是 optimizer 候选，也不是显式执行契约。

### Correlated 端点（EXISTS / pattern predicate / comprehension）

```text
binder: 外层已绑定的链端点直接绑成 Expand 的目的列（dst=bound），不造后置等式 Filter
optimizer: AnnotateCorrelatedEndpointProbe 只标注 probe 策略（不改形状、不比成本）
physical: 只实例化 bound-dst Expand / 已标注的 probe
```

反例：先造 `Filter(id(dst)=id(saved))` 再让某层折叠（形状与策略耦合），
或让 physical 按“是否相关”决定 probe。策略的成本化（Impl 候选）等统计信息接入。

### 迁移后的形状/语义守卫

- **前缀索引**：`STARTS WITH` 必须走 `IndexableCondition → chooseIndexScan → ScanMode::PREFIX`
  （单列/复合末位/复合首列），不要退化成 LabelScan+Filter；只有全部谓词被索引消费时才丢 Filter。
- **VLE 方向**：lowering 不得把“从目的 label 反向开始”作为优化重写（会替换子树、丢源侧谓词）；
  方向选择属于 optimizer 规则（见 `roadmap.md` §3 R1）。
- **UNION slot 身份**：分支 BindContext 必须延续全局 `SlotAllocator`（`VariableId = SlotId`），
  否则跨分支 slot 冲突会让按槽取值错位（`pattern-join.md` §4.4 第 11 条）。

### 策略属性（HashJoin build 侧 / shortestPath batch）

```text
optimizer/rules/physical: Impl 规则产候选并携带策略属性（build_left / batch_shortest_path）
physical: lowering 只转发 ChosenPlan 属性，不按形状推断策略
binder/normalization: 只产语义形状与不变量，不写策略字段
```

反例：把 batch 放回 logical operator 由 normalization 设置（策略进入 hash/eq、与形状耦合），
或让算子按形状猜。与形状绑定但尚未成本化的策略（correlated 端点 probe）先以只读标注存在，
成本化随统计一起做。

## 5. 评审清单

- 新 helper 是否在最低层、且没有反向依赖？
- 是否复制了另一层已有的语义（range、slot、property、cost）？
- 新增 descriptor 字段是否同时更新 clone/visitor/explain？
- 是否引入 physical planner 的“策略选择”？如果是，移到 optimizer。
- 是否在 binder 里做索引选择？如果是，移出。
- 是否在 storage 里做 Cypher 语义？如果是，移出。

## 6. 相关文档

- [Optimizer 架构与 Columbia 迁移](optimizer/cascades.md)
- [Optimizer / Access Path 后续规划](../../development/optimizer-roadmap.md)
- Physical planner 遗留决策清单
- [EXPLAIN 语义元信息](explain/explain.md)
- [Dynamic IndexJoin 单次 Source 消费](operators/index-access.md)
