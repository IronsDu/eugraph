# 表达式求值零 IO：显式属性加载设计（Issue #275）

> 状态：部分实现；当前处于“收尾 / 回归隔离”阶段（2026-12-14）。

## 0. 当前收尾计划（2026-12-14，待执行）

### 0.1 背景

PR #384（`feature/endpoint-ref-projection`）的单测与 release TCK 子集通过，但
CI 的 **Address Sanitizer (TCK)** 相对 main 出现 **9 个 scenario / 18 个 step**
回归（run `49188845036`）。失败包含 shortestPath、WITH WHERE、Sort 等形状。
在 bisect 完成前，**不得把 #384 转 ready 或合并**。

### 0.2 收尾目标

产出一个 **ASan TCK 绿**的 scoped PR，交付“显式 endpoint 加载 + 已验证修复 +
SET rollback + 文档”，而不是把未验证的 prefetch 删除一起合并。

### 0.3 bisect 顺序（按嫌疑从高到低）

1. `1367eacf refactor(executor): drop prefetch from covered read operators`
   - 回退 Aggregate/Sort/TopN/Unwind/VLE/Foreach 的 prefetch 删除；
   - 保留 Filter/Project fallback；
   - 重跑失败 TCK feature（WithWhere7、shortestPath、relationship direction、
     Sort expression）与单测。
2. 若仍回归，隔离 `c837598b feat(physical): add synthesized endpoint read operator`
   - 回退该 commit 或临时关闭 endpoint subscript 路径；
   - 确认 shortestPath 失败是否由该算子引入。
3. 若仍回归，隔离 `22d31211`（weak-only whole vertex）与 `527170c9`
   （LabelCast coalesce fallback）。
4. 若以上都不解决，按失败 scenario 二分 main..HEAD，不允许继续叠加补丁。

### 0.4 交付范围（green 后）

保留：
- endpoint pass 的 facts/slot/PE 归属与显式 `Project+PE`；
- endpoint 属性消费者接入与列共享；
- SET rollback 从物化 whole vertex 读取；
- 仅在 TCK 绿时保留 LabelCast / weak-only / shortestPath 算子；
- coverage gate 与回归测试；
- 本文档与已知限制。

暂不交付（另开 follow-up）：
- 6 类读算子的 prefetch 删除；
- pattern comprehension Apply 的 synthesized 扩展；
- Phase 4 MERGE/DELETE 内部读；
- Phase 5 删除 prefetch/dry-pass 机制。

### 0.5 合并门禁

- 全量 `query_executor_tests`、`optimizer_tests`、格式检查；
- 受影响 TCK feature 子集本地通过；
- **PR 的 ASan TCK required check 通过**；
- 全量 TCK / ASan 以 CI 为准，不把“本地 release 通过”当作删除 prefetch 的证明。

### 0.6 bisect 结果（2026-12-14）

本地 release 精确复现 9 个失败 scenario / 18 个失败 step，按顺序回退后得到：

| 回退 | 失败数 | 结论 |
|---|---:|---|
| 起点 HEAD | 9 | shortestPath ×6、Sort ×2、WithWhere ×1 |
| `1367eacf`（删除 6 类读算子 prefetch） | 9 | 不是主因，但为安全仍回退 |
| `c837598b`（shortestPath 专用算子） | 9 | 不是主因，从本次交付撤回 |
| `8c74fe4a`（prefetch 只扫描被观察列） | 5 | 修复 shortestPath nodes/length 4 个失败 |
| `22d31211` + `527170c9`（weak / LabelCast） | 2 | 修复 Sort、WithWhere 3 个失败 |
| 列表推导内跳过 endpoint rewrite | **0** | 修复 relationships(p) endpoint 2 个失败 |

最终受影响 TCK 子集：**100/100 scenarios，450/450 steps**。
本次交付因此只保留 endpoint 显式加载及其消费接入，恢复 prefetch fallback；
不再交付 prefetch 删除、precise-column、weak/LabelCast、shortestPath 专用算子。

### 0.7 后续独立 PR

1. 逐算子删除 prefetch：先证明该算子的全部消费形状有显式列，再删除；
2. pattern comprehension Apply 的 correlation-aware 载入；
3. Phase 4 `ReadEntityForWrite` / match-read descriptor（MERGE、DELETE）；
4. Phase 5 删除 prefetch/dry-pass 机制与一般化 coverage validator。


> 关联：[Issue #275](https://github.com/IronsDu/eugraph/issues/275)、
> [evaluator.md](evaluator.md#表达式求值不发起-io)、
> [projection.md](../operators/projection.md)、
> [slots.md](../optimizer/slots.md)、
> [explain.md](../explain/explain.md)。

## 1. 问题

### 1.1 现象

当前查询执行中，“取属性”可以发生在**表达式求值之前的隐式 prefetch** 里：

- `ExpressionEvaluator::evaluate/evaluatePredicate` 本身不访问存储，只读
  `prefetched_vertex_data_`；未命中时 `missingPrefetchCount++` 并返回 NULL。
- 但每个带表达式的算子在求值前调用 `ExpressionEvaluator::prefetch(exprs, chunk)`；
  该协程会执行 `batchGetVertexData()`、dry pass 和 label 定义读取——**这是真实 IO**。
- `prefetch()` 不是物理算子：EXPLAIN 只显示 `Filter` / `Project` / `Expand`，
  看不到“这个算子要加载哪些属性”；PROFILE 把 IO 计入消费者算子，
  容易让人误判“Filter 自己做了存储读”。

代码位置：

| 位置 | 作用 |
|---|---|
| [filter_physical_op.cpp](../../../../src/query/physical_plan/operator/filter_physical_op.cpp#L262) | Filter 求值前 `prefetch(predicate)` |
| [project_physical_op.cpp](../../../../src/query/physical_plan/operator/project_physical_op.cpp#L38) | Project 求值前 `prefetch(items)` |
| [aggregate_physical_op.cpp](../../../../src/query/physical_plan/operator/aggregate_physical_op.cpp#L228) | Aggregate 求值前 `prefetch(keys+args)` |
| [sort_physical_op.cpp](../../../../src/query/physical_plan/operator/sort_physical_op.cpp#L62) | Sort key prefetch |
| [topn_physical_op.cpp](../../../../src/query/physical_plan/operator/topn_physical_op.cpp#L115) | TopN key prefetch |
| [unwind_physical_op.cpp](../../../../src/query/physical_plan/operator/unwind_physical_op.cpp#L102) | Unwind 表达式 prefetch |
| [varlen_expand_physical_op.cpp](../../../../src/query/physical_plan/operator/varlen_expand_physical_op.cpp#L353) | VLE inline edge-filter 表达式 prefetch |
| [merge_physical_op.cpp](../../../../src/query/physical_plan/operator/merge_physical_op.cpp#L884) | Merge 求值前 prefetch（写路径） |
| [set_physical_op.cpp](../../../../src/query/physical_plan/operator/set_physical_op.cpp#L61) | Set 求值前 prefetch（写路径） |
| [delete_physical_op.cpp](../../../../src/query/physical_plan/operator/delete_physical_op.cpp#L112) | Delete 求值前 prefetch（写路径） |

`ExpressionEvaluator` 侧：

| 位置 | 作用 |
|---|---|
| [eval_property.cpp](../../../../src/query/evaluator/expr/eval_property.cpp#L168) | 声明“求值不得访问存储”，未命中只记账 |
| [eval_prefetch.cpp](../../../../src/query/evaluator/expr/eval_prefetch.cpp#L380) | dry pass：先试算一次，记录合成顶点 id，再批量加载 |
| [expression_evaluator.hpp](../../../../src/query/evaluator/expression_evaluator.hpp#L62) | `prefetch()` 接口与 `EvalContext.store/meta` |

### 1.2 实测：EXPLAIN 看不到的端点属性读取

查询：

```cypher
MATCH (a:Person)-[r:KNOWS]->(b:Person)
WHERE startNode(r).firstName STARTS WITH 'A'
RETURN count(*) AS c
```

EXPLAIN：

```text
Filter(predicate=(startNode(r).firstName STARTS WITH 'A'))
└─ ProjectionExtract(materialize=[r])
   └─ Expand(src=a, dst=b, edge=r, labels=[KNOWS], direction=OUT)
      └─ NodeByLabelScan(variable=a, labels=Person)
```

`ProjectionExtract(materialize=[r])` 只物化了边 `r`；**没有“加载 startNode(r) 的 firstName”节点**。

PROFILE：

```text
Filter rows=3010 self=12.629 io=1 near=1199
  ProjectionExtract(materialize=[r]) rows=14073 self=39.510 io=14073 near=14073
    Expand rows=14073 ...
```

Filter 名下的 `near=1199` 就是端点顶点属性的隐藏读取，来自 `prefetch()` 的 dry pass，
而不是 Filter 的谓词逻辑。EXPLAIN-only 的计划分析无法看到这笔 IO；PROFILE 虽然能看计数，
但归属在 Filter 上，不能直观回答“这是哪一次属性加载”。

### 1.3 对照：已经显式化的普通属性

```cypher
MATCH (n:Person) WHERE n.lastName STARTS WITH 'A' RETURN count(*) AS c
```

```text
Filter(predicate=(n.lastName STARTS WITH 'A'))
└─ ProjectionExtract(load=[n.lastName])
   └─ NodeByLabelScan(variable=n, labels=Person)
```

普通属性需求已经由 PE 显式物化，所以**不是所有查询都有隐藏 IO**；
缺口集中在 PE 需求覆盖不到的形状：

| 缺口 | 现状 | 代码位置 |
|---|---|---|
| `startNode(r).p` / `endNode(r).p` | 需求只标 `need_whole_edge`，端点属性由 prefetch dry pass 读 | [requirement_collection.cpp](../../../../src/query/optimizer/extraction/requirement_collection.cpp#L195)、[slot_lowering.cpp](../../../../src/query/lowering/slot_lowering.cpp#L118) |
| 动态属性 `n[$key]` | 计划期无法拍平成扁平列 | [evaluator.md](evaluator.md#表达式求值不发起-io) |
| VLE/Expand inline edge-filter 表达式 | 外层变量属性在 VLE/Expand 内 prefetch | [varlen_expand_physical_op.cpp](../../../../src/query/physical_plan/operator/varlen_expand_physical_op.cpp#L353) |
| `SET` / `MERGE` / `DELETE` / `CREATE` | 写前读旧属性/标签由算子内部 prefetch | 各 DML 算子 |

### 1.4 为什么必须修

1. **计划不可解释**：EXPLAIN 的节点不能代表实际执行；回答“这 1199 次读是谁发的”只能靠插桩。
2. **成本不可比较**：CBO 看不到 prefetch 的 IO，物化边界/访问路径的成本被低估。
3. **可能过读**：prefetch 扫描 chunk 的所有图列（除非表达式只引用部分列），把谓词不用的
   顶点也读出来；历史 c14 evidence 见 [evaluator.md](evaluator.md#本轮的三条实证都是隐藏-io-的直接后果)。
4. **失败静默**：prefetch 漏覆盖时求值器返回 NULL，而不是报错；结果错得很安静。
5. **职责混乱**：Filter/Project 同时做“表达式求值”和“数据加载”，违反单一职责，
   也让算子级 profile 的 self time 混入 IO 等待。

### 1.5 已有设计

[evaluator.md](evaluator.md#表达式求值不发起-io) 已记录目标不变量和五步落地计划，
但状态是“设计（未实施）”。本文把它具体化为可执行的终态架构、算子契约和迁移顺序。

---

## 2. 目标与非目标

### 目标

1. **表达式求值零 IO**：`ExpressionEvaluator` 不持有 `store/meta`，只读 `DataChunk`
   列与常量；没有 `prefetch()`、dry pass、`missingPrefetchCount`。
2. **每次数据读取都有一个物理算子**：EXPLAIN 的节点与执行一一对应；每个 IO 都能
   在 PROFILE 中归属到显式 load 算子。
3. **每个算子职责单一**：
   - Filter 只做谓词；Project 只做投影；Aggregate 只做聚合；
   - 属性/标签/类型的读取由专门的 load 算子完成；
   - load 算子只加载，不做过滤、join、投影决策。
4. **需求和计划分层**：
   - binder 只产身份；
   - optimizer/analysis 产需求事实；
   - optimizer/extraction 决定在哪里物化、输出哪个 slot；
   - physical/lowering 只实例化；
   - explain 只读展示。
5. **计划与执行一致**：EXPLAIN 的结构、details、PROFILE 的 IO 归属都可直接对应到
   “哪个算子读了什么”。

### 非目标

- 不改 Bolt/KV/Thrift/grammar/公共 API/TCK 基线。
- 不改变 Cypher 语义、三值逻辑、strong/weak 属性解析规则。
- 不引入缓存/预计算（沿用现有 PE 查询级缓存只允许在 load 算子内部）。
- 不在本设计里重做 CBO 统计/直方图；load 成本先用规则描述符，后续接 P3。
- 不一次性重写整个 extraction；按阶段迁移，每阶段可独立回滚。

---

## 3. 不变量

| ID | 不变量 | 验证方式 |
|---|---|---|
| I1 | `ExpressionEvaluator` 不访问 `IAsyncGraphDataStore` / `IAsyncGraphMetaStore` | 代码审查 + 删除 `EvalContext.store/meta` 后编译失败 |
| I2 | 每个属性/标签/类型读取都由一个物理 load 算子执行 | lowering 后 `validatePropertyCoverage`；EXPLAIN 节点 |
| I3 | load 算子只加载，不改变行数、不做过滤/join/投影决策 | 单测：输入 N 行 → 输出 N 行（除 NULL 语义） |
| I4 | load 算子 append-only：保留所有输入列，新增列有明确 slot/layout | layout 单测、EXPLAIN identifiers |
| I5 | 每批按 chunk 批量、按 entity id 去重；不得逐行发起 IO | 单测计数器、`ioDispatches` |
| I6 | 非 IO 算子的 `wtSearchNear` / `ioDispatches` 为 0 | PROFILE 不变量测试 |
| I7 | 计划里每个 IO 都进入 CBO 成本（或有显式 rule-owned cost descriptor） | 成本 trace/单测 |
| I8 | 写算子（SET/MERGE/DELETE）的读旧值也是显式 load，或在文档中声明的 DML 例外 | 写路径测试/例外清单 |

---

## 4. 职责边界

| 层 | 唯一职责 | 不做什么 |
|---|---|---|
| binder | 名称/类型解析、SlotId 身份、作用域 | 不做数据访问/物化决策 |
| optimizer/analysis | 从表达式/计划推导 `PropertyDemand`、端点/动态需求、selectivity | 不选 winner、不插算子 |
| optimizer/extraction | 把 demand 变成 `PEPlan`/load 计划；决定物化位置、输出 slot、边界 | 不做 lowering、不读数据 |
| optimizer/rules | 计划候选/成本/物化边界（如 early/late materialization） | 不在 physical 里特判 |
| physical_plan/operator | 执行 load：批量读、去重、布局、计数 | 不做访问路径/物化边界决策 |
| physical_plan/lowering | 把 descriptor 实例化为算子；把表达式改写成列引用 | 不重新推导需求/表示类型 |
| explain | 只读展示算子、details、slot 名 | 不改计划 |
| evaluator | 纯函数：只读 chunk 列/常量 | 不访问存储、不 prefetch |
| storage | KV/index 编码与 cursor | 不做 Cypher 语义 |

---

## 5. 终态架构

### 5.0 数据流总览

```text
Bound expression
  │  analysis：收集 PropertyDemand / EndpointPropertyDemand / DynamicPropertyDemand
  ▼
PlanRequirements / LoadDemand
  │  extraction：决定物化位置、输出 slot、materialization boundary
  ▼
PEPlan / LoadPlan（descriptor）
  │  lowering：实例化 load 算子；把表达式改写为列引用
  ▼
Physical plan: LoadOperator → Consumer(Filter/Project/Aggregate/...)
  │  evaluator：只读 DataChunk
  ▼
结果
```

每一层只回答一个问题：需要什么（analysis）→ 在哪加载（extraction）→ 谁加载（physical
operator）→ 怎么求值（evaluator）。计划树里的每个 load 节点就是一次实际数据访问。

### 5.1 Demand：需求事实

在 `optimizer/analysis` 中把“表达式需要什么数据”变成纯事实，按 consumer/slot 聚合：

```text
SlotPropertyDemand
  entity_slot, entity_kind(vertex/edge), label_id, prop_id,
  strong/weak, output_slot, consumer

EndpointPropertyDemand
  edge_slot, endpoint(START/END), label_id, prop_id,
  output_slot, consumer

DynamicPropertyDemand
  entity_slot, key_expr/key_slot, output_slot, consumer

WholeEntityDemand
  entity_slot, vertex/edge, output_slot

LabelsDemand / TypeDemand
  entity_slot, output_slot

PathElementPropertyDemand
  path_slot, element_index/expression, prop, output_slot
```

`PlanRequirements`/`VariableRequirement` 继续作为 per-slot 聚合容器；新增
`endpoint_props`、`dynamic_props`、`path_element_props` 等字段，或拆出独立的
`LoadDemand` 结构。原则：**analysis 只产事实，不决定插在哪个算子下面**。

### 5.2 Load 算子族

| 算子 | 职责 | 输入 → 输出 | 替代的隐藏路径 |
|---|---|---|---|
| **`Project` + `EndpointRef`（新增纯结构表达式）** | 从边列取 start/end 端点，输出 id-only `VertexRef`；**零 IO** | 边列 → 端点顶点列 | `startNode(r)` / `endNode(r)` 的端点身份 |
| `ProjectionExtract`（现有） | 为已绑定 slot 物化点/边属性、标签、类型、整对象、coalesce | 拓扑列 / `VertexRef` → 追加列 | 普通 `n.p` / `startNode(r).p` / `endNode(r).p` |
| **`LoadDynamicProperty`（新增）** | 用运行期 key 列加载实体属性 | 实体列 + key 列 → 追加 ANY 列 | `n[$key]` / `r[$key]` |
| `PathElementPropertyRead`（现有，可改名/归位） | 路径元素属性批量读取 | path 列 → 追加列 | `nodes(p)[i].p` |
| **`ReadEntityForWrite`（新增，Phase 4）** | 写前读旧 labels/props，交给 SET/MERGE/DELETE | 实体列 → 追加旧值列 | DML 内部 prefetch |

约束：

- `EndpointRef(r, START/END)` 是**纯结构表达式**：只读 `EdgeKey/EdgeValue` 的
  `src_id`/`dst_id`，返回 id-only `VertexRef`；不得调用 `startNode(r).p` 的旧求值
  路径（那会触发 prefetch）。`.p` 交给下游 `ProjectionExtract`。
- **`startNode(r).id` 不是结构字段**，而是普通的属性访问（`Person.id` 在 LDBC 里
  是用户属性；结构 id 是 `id(startNode(r))` 函数）。因此 endpoint 路径把它和 `.p`
  统一处理：按 catalog candidates 选择 `LoadVertexProp`（单 label）或
  `LoadVertexPropCoalesce`（多 label），**不会**重写成 edge 的 `src_id`/`dst_id`
  （否则 933 会变成内部顶点 id）。`endpointId` 纯函数只保留给内部结构化身份用途，
  不用于用户 `.id` 语义。
- 关系上的 `r.id` / `r.src_id` / `r.dst_id` / `r.label_id` 同样是普通的弱模式属性
  访问；内部 edge id 用 `id(r)`，端点用 `startNode`/`endNode`，关系类型用
  `type(r)`。不存在按 catalog 声明回退到结构字段的路径。
- `Project` 只做行保持的列计算；它不读属性、不做过滤/join。
- `ProjectionExtract` 只加载；它可以消费 `VertexRef` 列（端点或普通顶点），
  按 `LoadVertexProp` / `LoadVertexPropCoalesce` 批量、按 VertexId 去重。
- 每个算子只认一种输入形态；load 算子 append-only；输出 schema/layout 必须发布
  binder slot 或内部 slot。
- load 算子的 `explain()` 必须打印：
  `source=..., endpoint=start|end, label=..., property=..., output=...`；
  动态属性打印 `entity=..., key=..., output=...`。
- 不再新增专用 `LoadEndpointProperty` 算子：端点身份由 `EndpointRef` 投影，
  属性由现有 PE 加载；如果未来 profiling 证明额外的 Project 节点不可接受，
  再评估把两者融合为一个 load 算子，但不作为终态。

### 5.3 计划形状（终态）

普通属性：

```text
Filter(predicate=(lastName = 'A'))
└─ ProjectionExtract(load=[n.lastName])
   └─ NodeByLabelScan(n:Person)
```

端点属性（`startNode(r).p` / `endNode(r).p`）：

```text
Filter(predicate=(start.firstName = 'A'))
└─ ProjectionExtract(load=[start.firstName])
   └─ Project(items=[edge=r, start=EndpointRef(r, START)])
      └─ Expand(src=a, dst=b, edge=r, labels=[KNOWS], direction=OUT)
         └─ NodeByLabelScan(a:Person)
```

如果同时使用两个端点：

```text
Project(items=[edge=r, start=EndpointRef(r, START), end=EndpointRef(r, END)])
```

只使用一个端点时只投影一个，不物化另一个。

动态属性：

```text
Project(mapping=[v AS v])
└─ LoadDynamicProperty(entity=n, key=$key, output=v)
   └─ NodeByLabelScan(n:Person)
```

inline VLE edge-filter（外层变量属性）：

```text
VarLenExpand(... edgeFilter={score: f})
└─ ProjectionExtract(load=[a.name AS f])
   └─ NodeByLabelScan(a:Person)
```

写前读：

```text
Set(items=[n.count = n.count + 1])
└─ ReadEntityForWrite(entity=n, labels+props)
   └─ NodeByLabelScan(n:Person)
```

计划的父子关系就是实际执行顺序；没有“算子内部悄悄加载”的边。

### 5.4 表达式 lowering 契约

1. `rewriteExpr` / slot lowering 把每个 `BoundPropertyRef` /
   `BoundDynamicPropertyRef` / `startNode/endNode` 属性访问解析为
   **输入列引用**（`BoundColumnRef`）。
2. 如果解析不到，说明 extraction 漏了 demand：lowering 必须 fail-fast，而不是留到运行时
   prefetch。错误信息包含 `operator / variable / property / slot`。
3. `startNode(r).p` 和 `startNode(r).id` 都走
   `Project(EndpointRef(r, START))` + `ProjectionExtract(load=[start.p])`；`.id` 是
   用户属性，不按结构 id 重写（见 §5.2 的语义说明）；只有 `RETURN startNode(r)`
   （整个对象）才走 `ConstructVertex`。三者可以同时存在（不同 consumer 不同需求）。
4. 动态属性 `n[$key]` 走 `LoadDynamicProperty`；key 本身是标量列，不触发额外 IO。
5. 表达式中不允许出现“运行期猜属性”的 fallback；唯一例外是显式的动态属性算子。

### 5.5 EXPLAIN / PROFILE 契约

- EXPLAIN 节点 = 物理算子；load 节点必须出现，且 details 可读（无 `__pe_*` 泄漏，
  用 SlotSemantics 显示变量/属性）。
- PROFILE 的 `ioDispatches` / `wtSearchNear` / `scanRows` 归属发起该存储调用的算子；
  Filter/Project/Aggregate/Sort/Unwind/TopN 的对应计数应为 0。
- `prefetchHits/prefetchMisses` 字段在迁移完成后删除；迁移期只允许作为诊断字段。
- 新增 explain 测试矩阵：普通属性、端点、动态、labels/type、整对象、inline VLE、DML。

### 5.6 CBO 成本

- load 算子有独立的 local cost（行数 × 属性读成本；批量/去重后的估计）。
- “属性在 Filter 前物化还是 Filter 后物化”是 optimizer 的物化边界决策
  （P2/PE enforcer），不是 physical 的临时判断。
- Phase 1–3 可以先用 rule-owned cost descriptor（与 #351 的
  `cost_cardinality_hint` 同一模式），等 P3 统计后替换为统一 selectivity。

---

## 6. 为什么是这些设计选择

### 6.1 为什么不保留 prefetch、只加 EXPLAIN 注解

注解只能让隐藏 IO “看得见”，不能消除：
- Filter/Project 仍然同时做求值和加载；
- prefetch 仍是投机性的，可能过读；
- miss 仍会静默 NULL；
- CBO 仍看不到 IO 成本。

注解可以作为 Phase 0 的迁移观测，但不能作为终态。

### 6.2 为什么不做一个通用 `PrefetchOperator`

通用算子看起来省事，但：
- 它仍要“猜”表达式需要哪些属性，和当前 prefetch 同源，容易过读；
- 与 PE 重复所有权：谁负责物化、谁负责消费不清晰；
- 成本模型无法区分“加载了什么”，只是把隐藏点换了个位置；
- 动态 key / 端点 / 写前读的语义差异被塞进一个算子，违反单一职责。

因此选择**按输入形态拆分的 load 算子族**，共享批量/去重/布局工具，但不共享语义分支。

### 6.3 为什么不在 physical 里判断

“这里要不要物化、物化哪个变量、输出哪个 slot”会改变计划形状/成本/物化边界，
属于 optimizer/analysis + extraction + rules；physical 只实例化 descriptor。
这与 [AGENTS.md](../../../../AGENTS.md) §0.2.1/§5.1.2 的归属判定一致；#336 已经
把访问路径决策从 physical 移走，本设计不回退。

### 6.4 为什么用 `Project(EndpointRef)` + PE，而不是端点专用 load 算子

- 端点身份和端点属性是两件事：身份来自边的 `src_id/dst_id`，是纯结构；属性才需要 IO。
  把它们拆开后，`startNode(r).id` 不再经过 `startNode(r).id` 的 prefetch 路径。
- `EndpointRef` 只返回 id-only `VertexRef`，不读属性；`Project` 行保持、无 IO。
- `ProjectionExtract` 已经能消费 `VertexRef` 并按 `VertexId` 批量/去重；不需要新的
  属性读取实现。
- 端点列可以被 `startNode(r).p`、`endNode(r).p` 共享；专用
  `LoadEndpointProperty` 反而要为每种属性访问重复处理端点身份。
- 代价是多一个轻量 Project 节点；它只做 id 投影，不改变行数，成本可忽略。
- 如果未来 profiling 显示 Project 节点在高频小查询上有明显开销，再把
  `Project(EndpointRef)` 与紧随其后的 PE 融合为一个 load 算子；那是执行层优化，
  不改变逻辑计划语义。

---

## 7. 迁移计划

每个 Phase 独立 PR；Phase 1 之后涉及计划形状的都要按 T2 评审 + 同机 A/B。

### Phase 0：让隐藏 IO 变响（无计划形状变化）

- `ExpressionEvaluator` 增加 `unplanned_io` 计数；debug 构建 miss 时 assert/ERROR。
- lowering 后新增 `validatePropertyCoverage`：遍历物理树，检查每个算子表达式的
  `PropertyRef`/`DynamicPropertyRef` 是否被输入列覆盖；warn 模式打印
  `operator / variable / property`，enforce 模式报错。
- EXPLAIN 临时显示 `prefetch=[...]`（迁移观测，Phase 5 删除）。
- 测试：`startNode` 形状的 fail-before；现有查询 warn 清单。
- 开关：`EUGRAPH_PROPERTY_COVERAGE=warn|enforce`。

### Phase 1：`Project(EndpointRef)` + PE

- 新增纯结构 `EndpointRef(r, START/END)` 表达式/函数：只读 `EdgeKey/EdgeValue`
  的 `src_id`/`dst_id`，返回 `VertexRef`；不访问存储。
- analysis 收集 `startNode(r).p` / `endNode(r).p` 的端点属性 demand；extraction
  分配端点列/属性列的 internal slot；lowering 在消费者下插入
  `Project(EndpointRef)` + `ProjectionExtract(load=...)`，并把原属性访问改写为
  PE 输出列。
- 覆盖 start/end、匿名端点、`startNode(r).p` 属性读取；不改变 `startNode(r).id`
  的用户属性语义。
- 测试：`Filter`/`Project` 的 `wtSearchNear==0`；端点属性值/Null/strong-weak；
  多行批量/去重；EXPLAIN 出现 `Project(start=EndpointRef(...))` 和
  `ProjectionExtract(load=[...])`。
- 开关：`EUGRAPH_ENDPOINT_REF_OFF=1` 回退旧 prefetch。
- 验收：21 条 LDBC/c9/c12/c14 行值一致；性能不回退。

### Phase 2：多 label endpoint 属性 + 动态属性

**Phase 2a（已实现）**：`startNode(r).p` / `endNode(r).p` / `.id` 统一走 endpoint
属性 demand；单 label 用 `LoadVertexProp`，多 label 用 `LoadVertexPropCoalesce`；
`.id` 保持用户属性语义。

**Phase 2b（待办）**：真正运行期 key 的 `n[$key]` 用 `LoadDynamicProperty` 显式化；
输出 ANY 列；覆盖路径元素动态属性。测试：NULL key、属性歧义、批量去重；
开关 `EUGRAPH_DYNAMIC_PROPERTY_LOAD_OFF=1`。

### pattern comprehension 的 Apply 边界

尝试把 synthesized operator 扩展到 Apply 子计划：reduce 两个用例通过，但
`PatternComprehensionSharedPrefixRejectsOtherDiffs` 得到 weight 0。Apply 的
right 输出布局与 correlation/list 列位置有固定契约，追加 endpoint 列会改变
branch/list 归属。Apply/Fork 仍保留 skip；不能直接复用 shortestPath 的算子。

### synthesized endpoint 专用算子（实验，已从本次交付撤回）

`SynthesizedEndpointReadPhysicalOp` 直接对 list 列 + index 表达式求值，索引出
EdgeKey/EdgeValue，再批量加载 endpoint 顶点属性，不再经过通用 function-arg /
subscript。shortestPath 的 `startNode(rels[i]).p` / `endNode(rels[size-1]).p`
已走该算子；`ShortestPathEndpointPropertiesTriggerPrefetch` 在 enforce 下通过。
修复点：endpoint fact 必须按 start/end 分别保存 list/index（此前只记录第一次调用，
导致 endNode spec 丢失）。

### Phase 3：其它读消费者 / 清理读路径 prefetch

**Phase 3a（已实现）**：Aggregate/Sort/TopN/Unwind 消费者接入 endpoint 投影；
同一 edge 的多个消费者共享 endpoint 列，顶层 Project 复用下层 PE，不再重复加载。
测试：Aggregate/Sort/TopN/Unwind 的 EXPLAIN、结果、`missingPrefetchCount==0`。

**Phase 3b（部分实现，coverage 门禁已可强制）**：
- 已接入 VLE inline `edge_prop_filter_exprs` 和 Foreach `list_expr` 的 endpoint 属性；
- 待办：pattern comprehension/correlated subplan、path elements、动态属性；
- 在 coverage 完整后删除 Filter/Project/Aggregate/Sort/TopN/Unwind/VLE/Expand 的
  `prefetch()` 调用；
- 测试：这些算子的 `wtSearchNear==0`；EXPLAIN 中所有属性读取都有 load 节点。

### Phase 4 内部读分类（当前）

- SET：rollback 旧值已改为读取物化 whole vertex（partial 才回落存储）。
- MERGE：`getVertexProperties` 是 **match candidate** 的属性过滤（scan/index
  candidate），不是可替换的 rollback 读；需要独立 match-read descriptor。
- DELETE：incident-edge / constraint / index-entry 读取属于删除语义本身，
  需要 `ReadEntityForWrite` 才能显式化。
- CREATE：无旧值读。

### Phase 4：写路径

- **已实现**：SET/MERGE/DELETE/CREATE 的 `ExpressionEvaluator::prefetch` 调用已移除；
  写算子的表达式由需求侧 PE 物化。
- **SET 旧值 rollback** 已优先从 whole-vertex `VertexValue.properties` 读取，
  仅 partial object 才回落 `getVertexProperties`；存储读不再是默认写前路径。
- 全量 `query_executor_tests` 771/771、`optimizer_tests` 238/238 通过。
- 待办：把写算子内部的旧值/标签读取抽成 `ReadEntityForWrite`（或明确的 DML 内部读
  例外清单），并写入 explain/PROFILE；DML 并发/事务边界测试。

进一步实验：先把 `rels[i]` 投影成独立 Project 列、再让 endpointRef 读该列，
Project 求值结果仍是 `ListValuePtr`。因此 generic subscript 对 path relationship
list 的求值本身没有返回元素；旧路径不是走这个表达式，而是路径元素/合成实体专用路径。
shortestPath endpoint 需要专用 synthesized/PathElement 算子，不能复用普通 subscript。

`endpointRefAt(list, index)` 也失败：把 list/index 拆成两个独立实参后，
`list.elements[index].value` 仍是 `ListValuePtr`（variant idx=14）。说明
`relationships(p)` 这条 list 的 element 表示或实参绑定与预期不同，不能靠
函数层直接索引解决；需要先确认 `rels` 的实际列表示（或先 Project 出 element 列）。

### shortestPath endpoint 的已知阻塞

`startNode(rels[0]).name` 目前仍走旧路径。实测把 subscript 作为 `endpointRef`
实参时，运行时 Value 是 `ListValuePtr`（variant idx=14），不是 EdgeKey/EdgeValuePtr；
说明 function-call 实参里的 subscript 求值边界没有把 list 元素拆出来。下一版应显式
引入 `edgeAt(list, index)`（或先 Project 出元素列）再交给 endpoint 加载，而不是把
subscript 直接塞进 endpointRef。

### Phase 5：删除机制 + 强制不变量

- **已实现 opt-in 门禁**：`EUGRAPH_PREFETCH_ENFORCE=1` 时，`prefetch()` 在发现
  表达式仍需 prefetch 兜底时直接抛 `PrefetchCoverage`；测试覆盖“endpoint 显式
  加载通过 / 动态属性被拦截”。
- 待办：在 CI/测试矩阵中启用该门禁，补完剩余 coverage 后删除 `prefetch()`、
  `prefetched_vertex_data_`、`dry pass`、`EvalContext.store/meta`、
  `missingPrefetchCount`。
- `EUGRAPH_PROPERTY_COVERAGE` 默认 enforce（测试/debug），CI 全量。
- 不变量测试：
  - 任意查询执行后，非 IO 算子 `wtSearchNear==0` / `ioDispatches==0`；
  - 不存在未覆盖的 property demand；
  - EXPLAIN 节点数与物理算子数一致。
- 文档同步：删除 evaluator.md 的旧 prefetch 设计，改为“当前实现”。

---

## 8. 测试计划

### 8.1 单测

- `EndpointRef` + `Project` + `ProjectionExtract`：
  - start/end、匿名端点、单值/多值、NULL 属性、缺失 label；
  - `startNode(r).p` 的 IO 只在 PE；`startNode(r).id` 的属性解析语义不变；
  - 一个 chunk 多行、重复边、空 chunk；
  - `ioDispatches`/`wtSearchNear` 计数符合批量+去重；
  - strong/weak 语义与现有属性读取一致。
- `LoadDynamicProperty`：
  - key 为字符串/参数、key 为 NULL、不同 label 属性歧义；
  - 输出类型 ANY、NULL 语义；
  - 批量去重。
- `ProjectionExtract` 现有用例回归（普通属性/整对象/coalesce/labels/type）。
- `ReadEntityForWrite`：写前旧值、无旧值、并发边界。

### 8.2 计划/EXPLAIN

- 每个形状的 EXPLAIN 含对应 load 节点和 details；
- 没有 `prefetch`/隐藏 child；
- lowering validator fail-before：构造未覆盖 demand，应报错；
- `PROFILE` 非 IO 算子计数为 0。

### 8.3 语义/性能

- 21 条 LDBC 逐值；c9/c12/c14 行值 + A/B；
- 受影响 TCK 子集 → 全量 TCK（CI）；
- ASan/UBSan（CI 或本地 L3）；
- 同二进制交错 A/B：端点/动态/普通属性查询；
- 重点回归：Filter/Project `wtSearchNear` 从隐藏计数变为 0，load 算子承担同等或更少
  的总 IO（批量+去重不得变差）。

---

## 9. 兼容性、风险、回滚

### 兼容性

- 不改 Bolt/KV/Thrift/grammar/公共 API/TCK 基线。
- EXPLAIN 文本会增加 load 节点（预期变化）；相关快照测试同 PR 更新。
- 语义不变：属性/标签/类型读取结果、NULL/三值逻辑、strong/weak 规则保持一致。

### 风险

| 风险 | 缓解 |
|---|---|
| 计划形状/成本变化导致性能回退 | 每 Phase 同机 A/B；开关回退；21 条比对 |
| 多一个算子的调度开销 | load 算子批量执行；小查询 A/B；必要时把多个 demand 合并到一个 load 算子 |
| 端点/动态属性语义复杂 | 先做单测矩阵；strong/weak/multi-label/NULL 与现有 PE 对齐 |
| DML 读旧值边界 | Phase 4 单独评审；事务/并发/TCK |
| 迁移期覆盖不全导致 NULL | validator warn→enforce；fail-before；`unplanned_io` 断言 |
| explain 快照大量变化 | 分批更新；只改受影响的形状 |

### 回滚

- 每个 Phase 独立 commit；可用 `EUGRAPH_PROPERTY_COVERAGE` /
  `EUGRAPH_ENDPOINT_LOAD_OFF` / `EUGRAPH_DYNAMIC_PROPERTY_LOAD_OFF` 回退到旧 prefetch。
- Phase 5 删除机制前，保留一个发布周期的开关；确认无回退后再删。
- 不涉及数据格式，回滚不需要重导数据。

---

## 10. 验收判据

1. `ExpressionEvaluator` 不再持有 `store/meta`，`evaluate` 无 IO/无协程。
2. 任意只读查询的 PROFILE：Filter/Project/Aggregate/Sort/Unwind/TopN 的
   `wtSearchNear==0`、`ioDispatches==0`。
3. EXPLAIN 中每个属性读取都能追到 `ProjectionExtract` / `LoadDynamicProperty` /
   `PathElementPropertyRead` 节点；端点身份能追到 `Project(EndpointRef)`。
4. `startNode(r).p` / `n[$key]` 的计划形状符合 §5.3；没有 hidden prefetch。
5. 21 条 LDBC 逐值一致；c9/c12/c14 A/B 不回退；TCK/单测全绿。
6. validator 在 enforce 模式下无未覆盖 demand；fail-before 测试能失败。
7. load 算子批量/去重计数符合预期；总 IO 不高于迁移前（同数据/同查询）。

---

## 11. 未决问题

1. `PathElementPropertyRead` 是否并入统一的 `LoadProperty` 家族，还是保留独立算子
   （取决于路径元素 demand 的形态）。
2. DML 写前读是新增 `ReadEntityForWrite` 还是保留“写算子内部读”的例外；需要
   事务/并发评审。
3. 动态属性的 key 是否允许非字符串/运行期函数；若允许，key 求值本身必须已是列。
4. 多个 endpoint demand 的 Project 是否共享（同一 edge producer 下只插一次）还是
   每个消费者各插一次；Phase 1 先按消费者插入并保证正确，后续用 A/B 决定共享。
5. load 成本的统计口径；P3 统计接入前使用 rule-owned descriptor。

---

## 11.1 实现进展（2026-12-13）

Phase 1 的第一个可运行切片已在本地实现（`feature/endpoint-ref-projection`）：

- 新增纯结构 `EndpointRef` / `EndpointId` 函数（只读 `EdgeKey/EdgeValue` 的
  `src_id`/`dst_id`，不访问存储）；
- analysis 收集 Filter/Project 消费者上的 `startNode(r).p` / `endNode(r).p` 事实；
- extraction 分配 endpoint 内部 slot；lowering 在消费者下插入
  `Project(EndpointRef)` + `ProjectionExtract(load=[...])`，并改写原属性访问；
- 已覆盖 Filter 和 Project 消费者，以及 late-materialization 的 `Project(Limit(...))`
  路径；
- 单测：`EndpointRef`/`EndpointId` 拓扑读取，Filter/Project 的 EXPLAIN 形状与结果；
- Phase 2 已接入：多 label weak 属性走 `LoadVertexPropCoalesce`；
  `startNode(r).id` 与 `.p` 共用同一条 endpoint 属性路径（`.id` 作为用户属性，
  不按结构 id 重写）；
- 已覆盖 Filter/Project、late-materialization Project、匿名端点；
- 单测：`EndpointRef`/`EndpointId` 拓扑读取，Filter/Project 的 EXPLAIN 形状与结果，
  multi-label coalesce，`startNode(r).id` 用户属性语义；
- Phase 3 已接入 Aggregate/Sort/TopN/Unwind/Foreach 消费者与 VLE inline 表达式，并在同一 edge 的多个消费者间共享 endpoint 列；
- endpoint pass 现在自己分配 endpoint 属性列 slot，并直接构造
  `Project(EndpointRef)` + `ProjectionExtract`，不再依赖通用 PE builder 为 endpoint
  ref slot 生成属性计划；为后续 synthesized entity 路径打基础。
- 新增 `EUGRAPH_PREFETCH_ENFORCE=1` opt-in coverage 门禁：仍需要 prefetch 兜底的表达式直接报 `PrefetchCoverage`；
- VLE inline 表达式的**外层变量属性需求**已加入 requirement collection / lowering（不再只处理 endpoint 属性）；
- 全量 `optimizer_tests` 238、`query_executor_tests` 773 通过；受影响 TCK 子集
  76/76 scenarios、342/342 steps；SF0.1 21 条与 baseline 21/21 行值一致。
- 实现 PR：[#384](https://github.com/IronsDu/eugraph/pull/384)。

当前限制（有意保留 correctness）：

- 属性名在 catalog 中不存在（运行期才创建的 label/property）时仍回退旧 prefetch；
- pattern comprehension / correlated subplan 内部仍走既有 endpoint hoist/prefetch；
  这些子计划的 correlation 列与 PE 布局尚未统一；
- Set/Merge/Delete/Create 等写消费者仍走内部 prefetch，Phase 4 处理；
- 路径元素 `rels[i]`/`nodes(p)[i]` 仍走 `PathElementPropertyRead`，不混入 endpoint
  投影；
- 动态 `n[$key]` 仍走旧 prefetch，Phase 2b 处理；
- **第一批读路径 prefetch 已删除**：Aggregate / Sort / TopN / Unwind / Foreach / VLE
  的 `prefetch()` 调用已移除，表达式读取显式 PE 列；Filter / Project 保留 fallback。
- 新增 `prefetchIoDispatches` / `prefetchVertexLoads` 计数，并用
  `CoveredSortAndEndpointDoNotPrefetchIo` 断言 covered Sort / endpoint / Aggregate
  查询的 prefetch IO 为 0。
- `EUGRAPH_PREFETCH_ENFORCE` 保持 **opt-in**；weak-only / LabelCast 的 coverage
  实验已撤回，静态缺口仍在，不能宣称全绿。
- 本次保留：endpoint 显式加载及消费接入、endpoint 列共享、SET rollback、
  `EUGRAPH_ENDPOINT_REF_OFF` kill switch，以及 list comprehension 内的 endpoint
  rewrite skip（TCK path-element 形状回退到 prefetch）。
- 进一步尝试 `prefetchSynthesized`（只跑 dry-pass）仍失败 10 个 synthesized 测试：
  dry-pass 不能替代完整 prefetch 的缓存/标签准备。该实现已回退；Filter/Project
  继续使用完整 prefetch，直到专用 PathElement/synthesized 算子落地。

### weak-only 属性的修复（实验，已撤回）

仅存在于 `__anon__` 的 weak 属性（如 undeclared `nickname`）现在在 requirement
阶段标记 `need_whole_vertex`，由 home 解析取值；隔离 enforce 下
`CreateUndeclaredPropertyGoesToWeakSpace` 已通过。

### LabelCast 的修复（实验，已撤回）

`MATCH (n:Person) RETURN n.firstName, n::Person.firstName` 之前同一对象同时有
flat 和 coalesced 需求，strong PropertyRef 找不到精确 flat slot，残留成裸 ref。
lowering 现在在 flat slot 缺失时复用同一属性名的 coalesced 列；隔离 enforce 下
`LabelCastReadAlongsidePlainProperty` 已通过。

### PathElement semantics 也不能救 generic subscript

尝试在 shortestPath 输出后插入 `PathElementPropertyReadPhysicalOp`，把
PathTopology 升级为 semantic PathValue；随后仍用 `endpointRef(rels[i])`。
结果仍是 `TypeError: InvalidArgumentValue idx=14`（`ListValuePtr`），说明
`relationships(p)[i]` 的 generic subscript 求值不返回边元素，即使 path 已语义化。
shortestPath 必须走专用 PathElement/synthesized 算子，不能依赖通用 subscript。

### endpoint wrapper 的 subscript 不是列映射问题

对 wrapper 里 clone 的 subscript 按输入 `TupleSlotLayout` 显式重映射后，endpointRef
仍收到 `ListValuePtr`（idx=14）。`ExpressionCompiler` 本身对 `BoundSubscript`
有正确的 list/index 递归，`evalSubscript` 也按 list element 取值。下一步应检查
**function-call 实参求值**（或 wrapper 生成的 function arg 列）本身是否被替换成
list 列，而不是继续改 column_index 或 path 语义。

## 12. 相关文档

- [evaluator.md](evaluator.md)：现有 prefetch 机制、目标不变量和迁移计划。
- [projection.md](../operators/projection.md)：PE / ColumnSpec / 延迟物化。
- [slots.md](../optimizer/slots.md)：slot 身份、PE 布局、startNode 处理。
- [explain.md](../explain/explain.md)：EXPLAIN 树和已知缺口。
- [execution-model.md](execution-model.md)：算子边界、IO/Compute 分离。
