# 用户 Slot 归属设计：alias slot 的分配点与继承契约（P1.1）

> 状态：2026-11-30 **v2 已实现**（v1 "把 `allocateAllSlots` 搬进 binder" 的方案已废弃：
> 那是把补偿机制固化，等于把第二身份永久化）。实现结果见 §11。
> 本文按"每个概念只有一个归属"重写。R12-1/R12-2 后 extraction 已拆分为
> `plan_data`/`slot_resolution`/`requirement_collection`/`pe_plan_builder`/
> `materialization_boundary`/`slot_lowering` 等文件，文中链接已指向拆分后的对应实现。
> 关联：[optimizer-next-steps.md](optimizer-next-steps.md) §3 P1.1、
> [module-responsibilities.md](../module-responsibilities.md)、[slot-id-design.md](../../../archive/query/engine/slot-id-design.md)、
> [pattern-join-planner-design.md](pattern-join-planner-design.md) §4.4。

## 1. alias slot 为什么存在：它回答两个被混在一起的问题

Project 是**行形状 + 名字绑定**同时变化的唯一算子。它的每个输出列都同时需要两件事：

| 问题 | 答案的性质 | 今天用谁表达 |
|---|---|---|
| **Q1 这一列绑定哪个用户变量？**（下游表达式按槽取列、EXPLAIN/UNION 需要语义名字） | 语义身份（`VariableId = SlotId`） | `alias_slot` |
| **Q2 这一列的值由哪个物理列承载？**（零拷贝透传时就是源列；派生值时是 PE 的属性列/对象列） | 执行布局 | `output_slot` |
| **Q3 Q1 的变量值来自哪个源槽？**（PE/需求要挂在"值产生处"，而 Project 只转手） | 分析推导 | `input_slot` + `alias_map` |

**根源不是这三个字段多余，而是 Q1 与 Q2 被塞进了同一个来源**：binder 只填 `output_slot`
（WITH 路径 [bind_return.cpp:3180-3186](../../../../src/query/planner/binder/bind_return.cpp#L3180-L3186)：
转发沿用源槽、派生 `allocateNamedSlot`；RETURN 路径 [bind_return.cpp:2576-2596](../../../../src/query/planner/binder/bind_return.cpp#L2576-L2596)：
**派生列缺 else**，`output_slot` 留 INVALID、`symbols[alias]` 也不给 slot）。

于是 extraction 用一次树遍历补齐，并在补齐过程中：

1. 为每个别名再造一个 `alias_slot`（Q1 的第二份答案，且**覆盖** binder 的决定）；
2. 记 `input_slot`（Q3），建 `alias_map`（Q3 的链）；
3. 让"名字"变成权威（[requirement_collection.cpp:45](../../../../src/query/optimizer/extraction/requirement_collection.cpp#L45)：
   `// Names are authoritative for demand`），因为槽已经不可信；
4. lowering 再把 `output_slot` 写回树、并顺手改 `expr.slot_id`（[slot_lowering.cpp:440](../../../../src/query/lowering/slot_lowering.cpp#L440)）。

**结论：`alias_slot` 是 Q1 的答案，但它现在是对 binder 答案的重复实现。**
问题不在"它放在哪个文件"，在"Q1 的答案只有一个权威来源"。

## 1.1 实测：同一条输出列在链路中出现 4 个不同槽

2026-11-30 实测（release，临时 `EUGRAPH_SLOT_DEBUG=1` 埋点，已撤销）。

**语句 A**：`MATCH (n:Person) WITH n.name AS name RETURN name ORDER BY name`

| 阶段 | 同一列 `name` 的槽 | 来源 |
|---|---|---|
| binder 符号表 / WITH item 的 `output_slot` | **2** | binder 分配（唯一语义身份） |
| binder 末尾 `allocateAllSlots` 给 WITH item 的 `alias_slot` | **3** | 同列的第二身份 |
| lowering 再跑 `allocateAllSlots` → `alias_slot` / `output_slot` | **4** | 同列的第三身份 |
| 真正装值的 PE 属性列 | **0x80000001** | 内部槽（`nextInternal`） |

实测输出：

```text
[slotdbg][bind]         names: n=1 name=2
[slotdbg][bind]         project alias=name expr_slot=0  alias_slot=3 input_slot=0 output_slot=2
[slotdbg][cbo-lowering] project alias=name expr_slot=2147483649 alias_slot=4 input_slot=0 output_slot=4
[slotdbg][cbo-lowering] pe src_slot=1 object_slot=0 prop_slots=2147483649,
```

两个后果都能直接看到：

1. WITH item 的 `expr` 在 lowering 时被改写成指向 `0x80000001`（**逻辑树在 lowering 期被改**）；
2. 输出列按槽 **4** 布局，而 `SlotSemantics` 只登记了 **2** → 该列无法按语义命名（P5 `<prop#N>` 泄漏的来源）；
   上层 RETURN item 仍引用 **2**，与子层布局的 **4** 不一致，只能靠 `column_index` legacy 回退命中（单列时侥幸正确）。

**语句 B**：`MATCH (n:Person) RETURN n`

```text
[slotdbg][bind]         project alias=n expr_slot=1 alias_slot=1 input_slot=1 output_slot=1
[slotdbg][cbo-lowering] project alias=n expr_slot=2147483649 alias_slot=1 input_slot=1 output_slot=2147483649
[slotdbg][cbo-lowering] pe src_slot=1 object_slot=2147483649
```

→ 同一条输出列的 `output_slot` 在 bind 期是**用户槽 1**，在 lowering 后变成**内部槽 0x80000001**。
一个字段横跨两个命名空间，这是 Q1/Q2 混装的直接证据。

## 1.2 PE 分配的 slot 是什么（不是越界，但被放错了地方）

- PE（ProjectionExtract）为**执行列**分配槽：`object_slot_id`、`prop_slot_ids`、
  `edge_prop_slot_ids`、`labels_slot_id`、`type_slot_id`，全部走 `nextInternal()`
  （[pe_plan_builder.cpp:31](../../../../src/query/optimizer/extraction/pe_plan_builder.cpp#L31)），高位置位、`isInternalSlot()` 为真。
- 这些槽是 lowering 自己的执行布局，**由 lowering 分配是对的**；错的是它们被写进
  `ProjectItem::output_slot`——那是逻辑树的字段。
- 目标模型下 PE 槽只出现在 layout（`slot → column_index`）里：
  `RETURN n` 的列布局 = `{1 → PE 对象列索引}`，而不是把身份 1 改写成 `0x80000001`。

## 2. 模块职责对照（每个概念只能有一个写者）

| 概念 | 唯一归属 | 依据 |
|---|---|---|
| 名字 → 绑定、SlotId 身份（Q1） | **binder** | [module-responsibilities.md](../module-responsibilities.md) §1–2：binder 负责"名称/类型解析、SlotId 身份"；physical **绝对不能**分配/重写用户 SlotId |
| 值来源关系（Q3） | **optimizer/analysis** | 它是"可复用的计划分析"，由 `(item.slot, item.expr)` 纯函数推导；不是算子状态 |
| 承载列 / layout（Q2） | **physical lowering** | `ChosenPlan` → 算子 + layout + 表达式编译；PE 的列选择是 `PEPlan` 的既有输出 |
| 规则 | **只继承** | [module-responsibilities.md](../module-responsibilities.md) §1：rules 不分配用户 slot |
| 展示 | **explain** | 只读 `SlotSemantics` |

一句话判据：**能改变"这一列是谁"的 → binder；能改变"这一列在哪"的 → lowering；
两者之间的关系 → analysis 现算。**

## 3. 目标模型（终态）

```text
BoundProjectOp::ProjectItem
  expr          : 值表达式（其 slot 携带源身份 → Q3 由它推导，不落字段）
  alias         : 展示名
  result_type
  slot          : 该输出变量（绑定）的用户 SlotId —— binder 写，全链路只读   ← Q1
```

- **Q1 由 binder 在创建输出绑定时写入**，且就是 `ctx_.symbols[alias].slot_id` 那一个值
  （同一件事只推导一次，不再有"extraction 版 slot"）。
- **Q2 不写在逻辑树上**：lowering 用 `item.slot` + `PEPlan` 现算 layout；
  PE 对象槽是 `PEPlan::object_slot_id`（内部槽），不是 `ProjectItem` 字段。
- **Q3 不写入任何字段**：`item.expr` 的 slot 就是源身份；`alias_map` 若仍需要，
  是 `optimizer/analysis` 由 `(item.slot, expr slot)` 构造的**只读派生结构**，不进 `PlanContext`。

### 3.1 为什么 identity 必须"每个绑定一个 slot"（而不是复用源槽）

反例：`WITH n, n AS m`（合法，两列同值不同名）。若别名复用源槽，layout 里两列同槽，
`slot → column_index` 不可判定；今天之所以没炸，是因为"两列值相同"这一隐含假设。
那正是历史负担。**每个输出绑定一个唯一 slot ⇒ layout 恒可判定 ⇒ 无需假设。**

代价是零拷贝透传时要在 layout 里表达"identity 槽 → 源列"的映射——这本来就是 lowering 的活，
今天只是没建立这个映射，才靠"把 output_slot 改写成源槽"来掩盖。

## 4. 分配点设计：binder 一次写全（不是搬 pass）

### 4.1 规则（两条，与 WITH 路径已存在的实现一致）

```text
对 Project 的每个 item（bind_return 的 RETURN / WITH / 聚合 Project 三个构造点）：
  if (alias 已在当前作用域有 slot)        slot = 已有 slot        # RETURN * / WITH * / 重复投影
  else if (expr 是裸变量/列引用)           slot = 复用 expr 的源 slot  # 同值转发
  else                                    slot = allocateNamedSlot(alias)  # 派生值
  item.slot = slot
  symbols[alias].slot_id = slot            # 与 item 同源，不允许出现第二个值
```

`bind_return.cpp` 需要补的只有两处**缺口**（不是新机制）：

1. RETURN 路径派生列缺 `else`（[:2576-2596](../../../../src/query/planner/binder/bind_return.cpp#L2576-L2596)）；
2. RETURN 路径 `symbols[alias]` 不给 `slot_id`（同段 2589-2596）。

WITH 路径（[:3180-3186](../../../../src/query/planner/binder/bind_return.cpp#L3180-L3186)、
`WITH *` [:3164-3165](../../../../src/query/planner/binder/bind_return.cpp#L3164-L3165)）已经是正确形状，
只需把 `output_slot` 改名为 `slot`、去掉对 `input_slot` 的写入。

### 4.2 这不是"又加一个 pass"

- 不新增遍历：写入发生在 binder 本来就在构造 `ProjectItem` 的那几行；
- 不新增字段：`slot` 取代 `output_slot` 的身份语义；
- 净效果是**删除**：`alias_slot`、`input_slot`、`allocateAllSlots`、`alias_map`(存储)、
  `g_alloc_inside_left_join` 全部消失。

## 5. 消费契约

### 5.1 extraction（optimizer/extraction）

- `allocateSlotsInOp` / `guess input_slot` / `name_to_slot[alias] = fresh` 删除；
- 需求收集一律用 `item.slot` 与 `expr` 的 slot；删除"名字权威"回退；
- `alias_map` 若仍需（PE 需求归并），改为 analysis 由树推导的局部结构，
  **不再写 `PlanContext`、不再被 lowering 依赖**。

### 5.2 lowering（physical_plan）

```text
删：physical_planner.cpp:1184 / :1512  optimizer::allocateAllSlots(...)
删：physical_planner.cpp:119 / :663 / :2522 / :2588 / :2741  slot_allocator.next() 兜底
删：lowerAliasPassthrough 的兜底分配与"改写 expr.slot_id"
改：Project layout = 每列 (item.slot → 承载列索引)，承载列由 PEPlan 决定（对象/属性槽或源列）
```

`ProjectItem` 不再被 lowering 回写；逻辑树在 lowering 期间不可变（顺带消掉
"分析结果在 lowering 后失效"这类隐患）。

### 5.3 校验（替代 backfill，可机械检查）

`optimizer::validateUserSlots`（只读，`planBound`/`planChosen` 入口）：

| ID | 断言 |
|---|---|
| V-a | 每个 Project item 的 `slot` 已定（INVALID 即 binder 缺口） |
| V-b | 每个被引用的用户 slot 都在 `symbols` 导出集 `var_slots` / `SlotSemantics` 里 |
| V-c | lowering 期间新分配的槽必须 `isInternalSlot()`；用户槽全部 `< user_high_water` |

开关 `EUGRAPH_SLOT_VALIDATION=warn|enforce`（迁移期 warn，之后默认 enforce）。

## 6. 迁移步骤（每一步都是减法）

| 步 | 内容 | 净效果 |
|---|---|---|
| **S0** | 加校验器（warn）+ fail-before 测试；跑全量单测，输出"binder 未给 slot"的清单 | +校验（可长期保留） |
| **S1** | binder 补齐 §4.1 两处缺口；`output_slot` → `slot`；`symbols[alias].slot_id` 与之同源 | 身份只有一个来源 |
| **S2** | 删 extraction 的 `alias_slot`/`input_slot`/`allocateAllSlots`/名字权威回退；`alias_map` 降级为 analysis 派生 | −3 概念、−1 遍历 |
| **S3** | 删 physical 的 2 处调用 + 5 处兜底；layout 由 `item.slot`+`PEPlan` 现算；删 `output_slot` 字段 | −7 分配点、树不可变 |
| **S4** | 清死残留：`planner_*_slot_id`、`tryPlanListIndexJoin` 声明、`setAllowedDst*`、`PlanContext::index_registry`/`txn_start_generation` | −4 死代码 |

终态：`ProjectItem` 只剩 **1 个身份字段**；`optimizer/` 与 `physical_plan/` 中
`slot_allocator.next()` 出现 **0 次**；"名字当身份"的解析 **0 处**。

## 7. 验收判据

1. `grep -rn "alias_slot\|input_slot\|allocateAllSlots" src/query` → 0（终态）；
2. `grep -rn "\.next()" src/query/optimizer src/query/physical_plan` → 0（只允许 `nextInternal()`）；
3. fail-before：构造"派生列未分配 slot"的查询 → S0 校验报错；修复后通过；
4. 全量 `optimizer_tests` + `query_executor_tests`；
5. LDBC 21 条：EXPLAIN 逐字一致（0 diff）+ 结果行一致；
6. SF1 c1/c2/c3/c4/c10/c12/c14 min 不回退（>5% 视为回归需定位）；
7. TCK 受影响子集（With/Return/Union/Pattern 相关 feature）；
8. `slot → column_index` 唯一性断言：同一 row layout 内不得出现重复用户槽。

## 8. 风险与回滚

| 风险 | 缓解 |
|---|---|
| 槽重新编号（identity 不再复用源槽） | 槽是内部标识；EXPLAIN 用 `SlotSemantics`，名字不变；验收 5/6 把关 |
| 零拷贝透传被布局化后多一次列复制 | S3 用 layout 映射表达（不复制）；SF1 A/B 对比确认无回退 |
| `WITH n, n AS m` 等重复投影 | 新模型下每列独立槽，天然正确；补单测 |
| `BoundVariableRef`（无 slot 的名字引用） | S0 清单里统计；binder 侧收敛为携带 slot 的引用，或 analysis 用 scope 解析一次 |
| UNION 跨分支 | 全局 allocator 机制不动（[binder.cpp:521-533](../../../../src/query/planner/binder/binder.cpp#L521-L533)） |
| 回滚 | S0 只有校验；S1/S2/S3 各自独立 commit，可单独 revert |

## 9. 非目标

- 不改 PE/enforcer 边界（P2）；
- 不把 V2–V5（[physical-planner-residue-audit.md](../../../archive/query/engine/physical-planner-residue-audit.md) §1.1）混入；
- 不把 `Schema`（`std::vector<std::string>`）槽位化——那是另一个独立议题；
- 不改 memo hash/eq 字段集合。

## 10. 待评审决策

1. **D1 身份语义**：确认"每个 Project 输出绑定一个唯一 slot（含 `WITH n AS m` 与 `WITH n, n AS m`）"，
   即别名是新变量身份，而不是复用源槽？（本文的终态与校验都依赖它）
2. **D2 `slot` 字段名**：直接叫 `slot`，还是保留 `output_slot` 名字但只给 binder 写？
3. **D3 零拷贝布局**：接受"layout 表达 identity→源列映射"（S3 的主要改动），
   还是暂时保留 lowering 写回 `output_slot`（少改一处，但树在 lowering 期仍可变）？

## 11. 实现记录（2026-11-30）

### 11.1 落地内容

| 设计点 | 实现 |
|---|---|
| Q1 只在 binder 分配 | `Binder::projectionSlotFor` 是唯一决策点；`BoundProjectOp::ProjectItem` 三个字段收敛为 `slot` |
| 各构造点补全 | RETURN / RETURN * / WITH / WITH * / 聚合 RETURN / 聚合 WITH / pattern-comprehension 内部 Project |
| 规则只继承 | `cloneBoundLogicalOperator` 复制 `slot`；hash/eq 不含该字段（去重行为不变） |
| extraction 不再分配 | `ensureSlot` 只查不造；Project 分支删除 `input_slot`/`alias_slot` 推导；`alias_map` 由 `(item.slot, expr slot)` 推导 |
| lowering 不该分配用户槽 | 删除 2 处 `resolveSlotReferences` 调用与 5 处 `slot_allocator.next()` 兜底；内部槽仍用 `nextInternal` |
| 校验 | `optimizer::auditUserSlots`（`optimizer/analysis/slot_validation`）+ `EUGRAPH_SLOT_VALIDATION=off|warn|enforce`，默认 warn |

### 11.2 与 v2 设计的一处偏差：carrier（Q2）作为 lowering 状态

设计里写的是"layout 由 `item.slot` + `PEPlan` 现算"。实现时发现下游表达式会被
`rewriteExpr` **promote 到 PE 的 object/source 槽**（`rewriteExpr` 的 ColumnRef 分支），
因此 Project 输出 layout 必须暴露同一个 carrier 槽，否则上层引用解析不到（4 个测试暴露）。

最终的归属仍然清晰：

- `ProjectItem::slot`（Q1，binder）——逻辑树不可变；
- `PlanContext::projection_carriers`（Q2，lowering）——`lowerAliasPassthrough` 产出、
  `planProjectOperator` 消费；**不写回逻辑树**；
- `alias_map`（Q3，分析派生）——不再被任何分配/改写路径依赖。

### 11.3 验证

| 项 | 结果 |
|---|---|
| `optimizer_tests` | 178/178（含 3 个新边界回归） |
| `query_executor_tests` | 697/697，`user-slot audit` 违规 **0** |
| `ctest --preset release -E 'tck_tests|bolt_|web_console'` | 1731/1731（1 skipped） |
| 格式 | `check-format.sh` 通过 |
| LDBC 21 条 EXPLAIN / SF1 A/B | **未执行**（需要启动 SF1 server；留待 PR CI/后续会话） |
| TCK 子集 | **未执行**（同上） |

### 11.4 后续项处置

| 项 | 处置 | 说明 |
|---|---|---|
| `ExpandPhysicalOp` allowed-dst 死代码（`setAllowedDst*` 无调用者、`allowed_dst_*` 恒空） | **已删除** | 连带 `allowed_filter` 的 4 个分支、`allowed_seen` 与 `!allowed_filter &&` 守卫一并移除；Expand 相关 106 个测试 + 全量 697/178 通过 |
| `planner_*_slot_id` / fresh-expand 机制 | **已删除（2026-12-01）** | P1.1 后 `resolveSlotReferences` 的 `ensureSlot` 只查不造，`dst_slot_id` / `edge_slot_id` 在 binder 构造点已全部写入，`planner_*` 分支从未命中；该 pass 连带 `buildFreshExpandMap` / `findFreshExpandSlot` / hash/eq 字段一并删除，binder 不再 include/call optimizer |
| UNION 分支 name→slot 丢失（第二分支实体返回 null） | **已修复（2026-12-01）** | UNION 子查询在临时 BindContext 中绑定后 restore，分支 symbols/binding_order 被丢弃；P1.1 的 `ensureSlot` 只查不造后暴露。现在 `Binder` 收集 `union_var_slots_` 并在最终 `var_slots` 合并，同时把 slot 高水位推进到所有分支；回归 `UnionBranchesKeepEntityMaterialization`，TCK union/with/match 422/422 |
| 内部列（`__agg_*` / `__pc_*` / reduce `index_slot`）迁到内部槽命名空间 | **未做（下一步）** | 需要同时给 `SlotAllocator` 增加内部高水位并在 UNION 分支/executor 双计数器 seed，否则 binder 内部槽会与 PE 的 `nextInternal()` 撞号；触碰 explain/SlotSemantics。高水位校验已覆盖边界不变量，故不与本次合并 |
| V5 Expand 邻居缓存策略（residue audit §1.1） | **已归位** | `optimizer/analysis::analyzeExpandStrategy` 从逻辑计划算出策略表（链式 Expand / pattern-comprehension 右子计划 / read_only），lowering 只查表；`hasExpandDescendant` 删除 |
| 边界回归 | **已加** | `ProjectSlotOwnershipTest.CloneKeepsOutputIdentity`（规则 clone 必须保真 identity）、`UserSlotAuditTest.FlagsProjectItemWithoutIdentity` / `FlagsUserSlotAllocatedAfterBinding`（校验器 fail-before 语义） |
