# ProjectionExtract 与延迟物化

> 状态：当前设计。
> 本文内容：ProjectionExtract 按需属性物化、Late Materialization、延迟目标标签过滤。
> 表达式零 IO 的终态与迁移见 [explicit-property-load.md](../execution/explicit-property-load.md)。

## ProjectionExtract 按需属性物化

> `ProjectionExtractPhysicalOp` 是 EuGraph 查询引擎的按需属性物化算子。它插入在 Scan/Expand 等拓扑算子的输出位置，根据下游消费者的需求（Filter 过滤某属性、RETURN 返回整节点、SET/REMOVE 修改节点等），一次性加载所需的属性、标签或构造完整对象，输出适配下游需求的扁平列布局。核心原则：**拓扑算子只生产最小形态（VertexRef/EdgeKey），语义数据由 Extractor 按需追加。本文统称"Demand-Pull Lowering（DPL）"。**

### 一、核心数据结构

#### 1.1 SlotId

`SlotId` 是 `uint32_t` 标识符，在 binder/Optimizer 阶段分配，物理规划期通过 `TupleSlotLayout` 映射为物理列下标。两个区间：

- 用户可见 slot：`[1, 2^31)`，由 `SlotAllocator::next()` 分配
- 内部 slot（PE 追加列）：`[2^31, 2^32)`，由 `SlotAllocator::nextInternal()` 分配，bit 31 = `kInternalSlotFlag`

内部 slot 在物理列里是普通列，只是命名用 `__pe_<slot>` 前缀避免与用户变量名冲突。后续若需要过滤内部列，可直接判定 `isInternalSlot(id)`。

#### 1.2 PEPlan

每个变量的物化决策结果。一份 PEPlan 描述为一个变量追加的所有列。

```cpp
struct PEPlan {
    SlotId source_slot_id = INVALID_SLOT_ID;     // 源变量 canonical slot
    SlotId object_slot_id = INVALID_SLOT_ID;     // ConstructVertex/Edge 对象列
    // 扁平点属性列：(label, prop) → slot 的parallel arrays
    vector<pair<LabelId, uint16_t>> prop_order;
    vector<SlotId> prop_slot_ids;
    // 扁平边属性列
    vector<pair<EdgeLabelId, uint16_t>> edge_prop_order;
    vector<SlotId> edge_prop_slot_ids;
    SlotId labels_slot_id = INVALID_SLOT_ID;     // LoadVertexLabels
    SlotId type_slot_id = INVALID_SLOT_ID;       // LoadEdgeType
};
```

覆盖原则：若 `object_slot_id != INVALID`，所有 `prop_*` / `labels_*` / `type_*` slot 闲置（属性已在对象内），运行时从对象列取值。

若 source 本身已是构造对象（CreateNode/Merge 输出 VERTEX），`object_slot_id` 直接 alias `source_slot_id`，不追加列。

#### 1.3 VariableRequirement / PlanRequirements

下游消费者的需求声明，由阶段 1（Collect）遍历 BoundExpression 树汇总。

```cpp
struct VariableRequirement {
    bool need_whole_vertex = false;   // RETURN n / SET n / BoundDynamicPropertyRef
    bool need_whole_edge = false;     // RETURN r / BoundDynamicPropertyRef(edge)
    bool need_vertex_labels = false;  // labels(n) / n::Label
    bool need_edge_type = false;      // type(r)
    vector<pair<LabelId, uint16_t>> vertex_props;       // n.name / n.age 等
    vector<pair<EdgeLabelId, uint16_t>> edge_props;     // r.since 等
};
using PlanRequirements = unordered_map<SlotId, VariableRequirement>;
```

需求按 canonical slot 聚合，所有消费者的需求合并到同一 key 下。

#### 1.4 ColumnSpec（7 种）

`ProjectionExtractPhysicalOp` 按 `ColumnSpec` 数组生成输出列：

| Kind | 语义 | 触发条件 |
|------|------|----------|
| `Passthrough` | 原样复制上游列 | 无需求的中间变量 |
| `LoadVertexProp` | `store.getVertexProperty(vref, label, prop)` | 扁平点属性访问 |
| `LoadEdgeProp` | `store.getEdgeProperty(ekey, label, prop)` | 扁平边属性访问 |
| `LoadVertexLabels` | `store.getVertexLabels(vref)` → `List<String>` | `labels(n)` / `n::Label` |
| `LoadEdgeType` | 内存字典 `edge_label_id → name` | `type(r)` |
| `ConstructVertex` | `store.getVertexLabels + getVertexProperty` → `VertexValue` | `need_whole_vertex` |
| `ConstructEdge` | 内存组装 `EdgeValue` | `need_whole_edge` |

#### 1.5 SlotResolver

统一 name→canonical 解析的只读视图，持有 `NameSlotMap const&` 和 `AliasSlotMap const&`：

```cpp
class SlotResolver {
    SlotId slotForName(const string& name) const;
    SlotId canonicalOf(SlotId slot) const;           // alias_map 链式解析
    SlotId canonicalForName(const string& name) const; // name → slot → canonical
};
```

所有 read 路径统一经过 SlotResolver，避免各处复制 canonical 逻辑导致需求碎片化。

#### 1.6 ProjectItem 字段

`BoundProjectOp::ProjectItem` 内置于字段驱动 scope 隔离（方案 B'）：

```cpp
struct ProjectItem {
    BoundExpression expr;
    string alias;
    BoundType result_type;
    SlotId output_slot = INVALID_SLOT_ID;  // 物理 Project 输出槽
    SlotId input_slot  = INVALID_SLOT_ID;  // src 在输入 scope 的槽
    SlotId alias_slot  = INVALID_SLOT_ID;  // 本 Project 为 alias 分配的槽
};
```

`input_slot` / `alias_slot` 在 `allocateSlotsInOp` 中捕获，取代从全局 `name_to_slot` 取值。这是多层 WITH scope 隔离的关键基础设施（见 §5.1）。

### 二、六阶段管线

`PhysicalPlanner::planBound` 入口按顺序运行：

```
阶段 0:  Slot 预分配
  allocateAllSlots         → 每个变量名分配 slot_id
  collectAliasSlotMap      → 构建 alias_map（alias_slot → input_slot）
  buildFreshExpandMap      → 收集 WITH 后重新引入的 Expand 变量

阶段 1: 需求收集
  collectPlanRequirements  → 遍历下游表达式，汇总 per-slot VariableRequirement

阶段 2: 决策
  collectSourceTypes       → 获取各 slot 的 BoundTypeKind（VERTEX_REF vs VERTEX）
  buildExtractionInfo      → 根据 reqs + source_types 生成 PEPlan，分配内部 slot

阶段 3: 别名透传
  lowerAliasPassthrough    → 为每个 WITH alias 传播 PE 派生 slot

阶段 4: 表达式改写
  lowerColumnIndices     → BoundPropertyRef → BoundColumnRef(slot_id)
```

完成上述 Pass 后进入 `planBoundOperator`（RBO 遍历 Bound 树生成物理算子），最后 `compileOperatorTree` 把 `slot_id` 映射为物理列下标。

#### 阶段 0：Slot 预分配

**`allocateAllSlots`**：深度优先遍历 Bound 树，为每个变量（Scan/LabelScan/Expand/Create/Project alias/Aggregate 等）分配 slot_id。递归进入子节点（bottom-up）：先处理 child，再捕获 `input_slot`，最后分配 `alias_slot`。这是 scope 隔离的关键——child 结束后输入 scope 固定，再覆写 `name_to_slot` 才不会干扰 `input_slot` 捕获。

**`collectAliasSlotMap`**：遍历 Project 中 `BoundVariableRef(X) AS Y`（X ≠ Y），记录 `alias_map[slot(Y)] = slot(X)`。读取 `item.input_slot` / `item.alias_slot` 而非从 `name_to_slot` 查。

**`buildFreshExpandMap`**：当 MATCH 在 WITH 后重新引入同名变量（`WITH a AS b ... MATCH (a)-[r]->(b)`），binder 为 Expand 的 dst/edge 分配新的 planner slot（不与别名链混淆）。该 map 传给 阶段 1/阶段 2 以创建独立 PEPlan。

#### 阶段 1：需求收集

`collectPlanRequirements` 遍历整个 Bound 树，从每个下游消费者的表达式中提取需求：
- **Project/RETURN**：按 `BoundColumnRef` 类型标记 `need_whole_*`（VERTEX/EDGE/PATH 类型）；对 `BoundPropertyRef` 提取 `(label, prop)` 对；对 `labels(n)`/`type(r)` 标记标签/类型需求
- **Filter/Sort/Aggregate**：`PropertyRef` 提取属性需求
- **SET/REMOVE/DELETE**：目标变量标记 `need_whole_*`
- **MERGE/CREATE**：属性过滤表达式（`*_prop_filters` / `label_properties` / `properties`）和未解析表达式（`pending_props`）均提取需求
- **keys()/properties()**：对 VERTEX/VERTEX_REF 标记 `need_whole_vertex`，对 EDGE 标记 `need_whole_edge`，对 MAP 不标需求

所有变量引用经 `SlotResolver::canonicalForName` 解析为 canonical slot ID，需求按 canonical slot 聚合。

#### 阶段 2：决策

`collectSourceTypes` 记录各 slot 的 `BoundTypeKind`：Scan/Expand 输出 `VERTEX_REF`/`EDGE_KEY`，CreateNode/CreateEdge/Merge 输出 `VERTEX`/`EDGE`。

`buildExtractionInfo` 按变量逐个决策：

| source 已是构造对象 (VERTEX/EDGE) | `need_whole_*` | 决策 |
|----------------------------------|----------------|------|
| 是 | true | `object_slot_id = source_slot_id`（alias，不追加 Construct 列） |
| 是 | false | 仅按需追加扁平 prop/labels/type 列 |
| 否 | true | 分配 `object_slot_id`（ConstructVertex/Edge）+ 跳过扁平列（覆盖原则） |
| 否 | false | 按需分配扁平 prop/labels/type 列 |

覆盖原则：一旦 `object_slot_id` 是真正的 Construct 列（非 alias），所有扁平需求被吸收——运行时从构造对象取值。

#### 阶段 3：别名透传

`lowerAliasPassthrough` 的核心问题：`WITH n AS a ... RETURN a.name` 中，`a` 是 `n` 的透传别名。`n` 的 PEPlan 里有追加属性列，但 `a` 的 PEPlan（如果有的话）是空的——阶段 1 的需求收集 key 在 `n` 的 canonical slot 上。

解法：对所有 `BoundVariableRef(X) AS Y` 透传项，将 `X` 的 PEPlan 派生 slot 全部传播到 `Y`：为每个派生 slot 分配内部 alias slot，记录 `alias_map[alias_slot] = derived_slot`，并向 Project 追加 `BoundColumnRef(derived_slot) AS __alias_<Y>_<kind>` passthrough item。阶段 4 的 rewrite 自动将 `a.name` 的 `BoundPropertyRef` 的 target slot 从 `SLOT_N_OBJ` 改为 `SLOT_A_OBJ_ALIAS`。

#### 阶段 4：表达式改写

`lowerColumnIndices` → `rewriteOp` → `rewriteExpr` 递归处理所有 BoundExpression：

- `BoundPropertyRef(n.name)`：若 `n` 有 `object_slot_id`，重定向 `n` 的内层 `BoundColumnRef.slot_id` 到 `object_slot_id`，保留 `BoundPropertyRef` 外壳（运行时从 `VertexValue` 取值）。否则，用 `prop_order[i]` 匹配 `candidates`，找到后整体替换为 `BoundColumnRef(prop_slot_ids[i])`。
- `BoundVariableRef` / `BoundColumnRef`：若有 `object_slot_id`，重定向到对象列。
- CREATE/MERGE 的属性表达式和 `on_create/on_match` items：与 Filter/Project 同等改写。
- `BoundDynamicPropertyRef`：若有 object slot，重定向；否则不处理（需 whole-object 才可运行）。

### 三、物理算子

#### 3.1 ProjectionExtractPhysicalOp

输入：子算子的拓扑输出（含 `VertexRef` / `EdgeKey` / `VertexValue` 等）。输出：按 `ColumnSpec[]` 定义的列。执行流程：

1. 从子算子拉取 chunk
2. 遍历每个 ColumnSpec；**所有按行读取都按 chunk 批量预取**（unique vid + 行映射 + 一次
   batch 调用）：
   - `Passthrough`：整体复制上游列（共享 `VertexValuePtr`，不深拷贝）
   - `LoadVertexProp` / `LoadEdgeProp`：收集 chunk 内唯一 id，一次
     `batchGetVertexPropertiesProjected` / `getEdgePropertyBatch`，再按行回填
   - `LoadVertexLabels`：一次 `getVertexLabelsBatch`，再按行回填
   - `LoadEdgeType`：内存查字典 `edge_label_id → name`
   - `LoadVertexPropCoalesce`：一次批量读 labels，再按候选 `(label, prop)` 批量读属性
   - `ConstructVertex`：批量预取 labels + 全部属性；**同一 vid 在批内共享一个
     `VertexValuePtr`**；只读路径共享，需要清 `INVALID_LABEL_ID` / 补 anon 属性时写时复制；
     anon 属性只对 label 集合真的含 `__anon__` 的顶点查询
   - `ConstructEdge`：内存组装 `EdgeValue`；planner 传入 `EdgeLabelId → 声明属性数`，
     **无属性边不查 eprop 表**（`properties` 保持 `nullopt`）
3. `co_yield` 输出 chunk

#### 3.2 dispatchProjectionExtract

在 `physical_planner.cpp` 的 RBO 分支中，对每个 scan/expand 的 `PlanOperatorResult` 调用，查询 PEPlan 生成 `ColumnSpec[]` 并插入 `ProjectionExtractPhysicalOp`：

```cpp
plan_result = dispatchProjectionExtract(plan_result, var, ctx);
```

内部逻辑：遍历该变量的 PEPlan，按需 emit `Passthrough` + `LoadVertexProp`* + `ConstructVertex` 等 spec。若 `object_slot_id == source_slot_id`（source 已是构造对象），跳过 Construct。

#### 3.3 compileExpressions 协作

物理算子通过 `compileExpressions(input_layout)` 将表达式中的 `slot_id` 编译为物理列下标：

- `FilterPhysicalOp`：编译 predicate
- `ProjectPhysicalOp`：编译所有 items
- `SortPhysicalOp`：编译所有 sort key
- `CreateNodePhysicalOp`：编译 `label_prop_exprs_` + `pending_props_`
- `CreateEdgePhysicalOp`：编译 `prop_exprs_` + `pending_props_`
- `MergePhysicalOp`：编译 `*_prop_filters_` + `*_pending_props_` + `on_create/on_match items`
- `SetPhysicalOp`：编译所有 items 的 `value_expr`

`ExpressionCompiler` 通过 `TupleSlotLayout::getColumnIndex(slot_id)` 将表达式树中的所有 `BoundColumnRef.slot_id` 固化为 `column_index`，运行时直接按列号读 `chunk.columns[idx]`。

#### 3.4 性能不变量（回归红线）

以下几条是 complex-3 优化中验证过的底线，修改 PE 时不要退回去：

1. **不许逐行深拷贝大对象**：`VertexValue`（含 `unordered_map<LabelId, Properties>`）只读时
   共享 `shared_ptr`；同一 vid 在批内只物化一次。需要修改时先复制（COW），并在文档/测试中
   说明哪些路径会修改。
2. **batch API 必须容忍重复 vid**：一个已绑定顶点被 Expand 复制到整批行是常态；存储层先按
   唯一 vid 查询、再按输入顺序展开，调用方不应自己假设“批内无重复”。
3. **先按 schema 裁剪再查**：
   - 无 `__anon__` 标签的顶点不查 anon 属性；
   - 无声明属性的边类型不查 eprop；
   - 候选 label 不存在时不发属性查询。
4. **无属性边 / 无标签属性返回 `nullopt` 而不是空查询**：行为与“查了但没找到”一致，
   只是省掉 I/O；不要为了省查而改变 `properties` 的表示。
5. **性能改动必须同机交错 A/B 验证**，并记录 min/p50；详见
   [查询性能排查与优化笔记](../../../benchmark/methodology/query-performance-optimization-notes.md)。

### 四、示例

#### 示例 1：`MATCH (n:Person) WHERE n.name = 'Alice' RETURN n, n.age`

**Bound 树**（简化）：
```
BoundProjectOp(items=[n, n.age])
  BoundFilterOp(predicate=n.name = 'Alice')
    BoundLabelScanOp(variable=n, labels=[Person])
```

**阶段 0**：`allocateAllSlots` 为 `n` 分配 `SLOT_N=1`。

**阶段 1**：需求收集
- Filter 访问 `n.name` → `reqs[SLOT_N].vertex_props = [(Person, name)]`
- Project item 0：`BoundColumnRef(n)` of VERTEX_REF → `need_whole_vertex = true`

合并需求：`reqs[SLOT_N] = {need_whole_vertex=true, vertex_props=[(Person, name)]}`

**阶段 2**：决策
- LabelScan 输出 VERTEX_REF → 非构造对象
- `need_whole_vertex=true` → 分配 `SLOT_N_OBJ`（ConstructVertex）
- vertex_props 被覆盖原则吸收，不分配扁平列

PEPlan：`{source=SLOT_N, object=SLOT_N_OBJ}`

**阶段 3**：无 WITH alias，跳过。

**阶段 4**：改写
- Filter predicate `n.name`：`BoundPropertyRef` 找到 `PEPlan[SLOT_N].object_slot_id`，走 covering 路径 → 内层 `BoundColumnRef.slot_id = SLOT_N_OBJ`，外层保留 `BoundPropertyRef`（运行时从 VertexValue 取 name）
- Project item 1 `n.age`同上

**物理算子**（RBO 展开）：
```
ProjectPhysicalOp(items=[BoundColumnRef(SLOT_N_OBJ), BoundPropertyRef(BoundColumnRef(SLOT_N_OBJ), age)])
  ProjectionExtractPhysicalOp(specs=[Passthrough(SLOT_N), ConstructVertex(SLOT_N_OBJ)])
    LabelScanPhysicalOp(n)
```

**运行时**：LabelScan 输出 `[n:VertexRef]` → PE 追加 `[n_obj:VertexValue]` → Project 从 `n_obj` 读整对象和属性。

#### 示例 2：`MATCH (n:Person) WHERE n.name = 'Alice' RETURN n.name`

与示例 1 区别：Project 不要求整对象，只有 `n.name` 访问。

阶段 1 需求：`reqs[SLOT_N] = {vertex_props=[(Person, name)]}`（无 `need_whole_vertex`）。

阶段 2 决策：无覆盖 → 分配 `SLOT_N_NAME`（LoadVertexProp）。

PEPlan：`{source=SLOT_N, prop_order=[(Person, name)], prop_slot_ids=[SLOT_N_NAME]}`

阶段 4 改写：`n.name` 走 flat 路径 → 整体替换为 `BoundColumnRef(SLOT_N_NAME)`。

**物理算子**：
```
ProjectPhysicalOp(items=[BoundColumnRef(SLOT_N_NAME)])
  ProjectionExtractPhysicalOp(specs=[Passthrough(SLOT_N), LoadVertexProp(SLOT_N_NAME, Person, name)])
    LabelScanPhysicalOp(n)
```

与示例 1 对比：示例 1 因 `RETURN n` 走 ConstructVertex（加载全部属性），示例 2 因只返回 `n.name` 走 LoadVertexProp（加载单个属性）。这正是按需决策的核心——同一 Schema 不同需求对应不同的 PEPlan。

### 五、已知未解决问题

#### 5.1 多层 WITH 别名链 scope 隔离（部分已修复）

**现象**：`WITH7` scenario 1/2（多层 `WITH ... AS ...` 后再消费）返回 0 行或 null。

**根因**：`allocateSlotsInOp` 按"名字"分配 slot_id，同一名字在不同 scope 复用同一 slot_id。全局 `alias_map` 记录所有 Project 的别名关系，多层 WITH 反向 rename 时形成环（`SLOT_A → SLOT_B → SLOT_A`），`getCanonicalSlot` 循环检测返回错误 canonical，PEPlan 查不到对应 plan。

**已实施**：方案 B'（`ProjectItem` 加 `input_slot`/`alias_slot` 字段 + `collectAliasSlotMapOp`/`lowerAliasPassthroughOp` 改读 per-item 字段）+ fresh Expand scope-aware canonical resolution。两个改动将 scope 信息局部化到 item，等效替换全局 `name_to_slot` 查询。主要 case（With7Scenario1, Merge5Scenario16）已通过。

**残留**：还有少量边界场景（2/8 DPL 回归测试）未通过。完整替代方案（per-Op `OpAliasScope` + 5 个 visitor signature 链改造）工程量较大，暂未实施。

**风险**：低。当前实现不 crash，错误场景返回空结果或 null。方案 B' 已覆盖绝大多数实际查询。

**相关文件**：`src/query/optimizer/extraction/slot_resolution.cpp`、`src/query/physical_plan/planner/physical_planner.cpp`、`src/query/planner/slot_id.hpp`

#### 5.2 SlotId 分配是 binder 后补丁

`allocateAllSlots` 是在 binder 完成后的预 Pass 中分配 slot_id，而非 binder 自己分配。这意味着别名、遮蔽、派生列的 slot 都是事后从 Bound 树反推。

理想方案：binder 在绑定时分配所有 slot（含 alias、shadowed、derived），消除外部 Pass 的复杂度。但 binder 改动大，当前风险低。

#### 5.3 变量遮蔽的 type gate 工作区

`WITH a.name AS a` 中 binder 复用 `a` 的 slot_id，但语义从 VERTEX 变为 STRING。`lowerAliasPassthroughOp` 通过 `isGraphKind(fwd_kind)` type gate 拦截——非图类型的 forward alias 不走 PEPlan 提升。这是工作区，根本修复需要 binder 在遮蔽时分配新 slot_id。

风险：低。type gate 覆盖了已知 case，仅在出现 binder 发出非图类型但 optimizer 错误认为是图类型的 forward 时漏。

### 六、身份需求与对象需求

#### 6.1 背景

c5（New groups）在 sf1 上的 PE 曾为每个 `HAS_MEMBER` 行构造完整的 `forum` VertexValue：

```
ProjectionExtract(specs=[friend<pass>, friend<ctor>,
                         membership<pass>, membership.joinDate<eprop>,
                         forum<pass>, forum<ctor>])
  rows = 538,726，wtSearch = 538,726（≈1 次/行）
```

forum 只有 72k 个，且 `forum` 只被 `WITH forum` / `GROUP BY forum` 转发、分组，最终只读 20 行的 `title`。
`ConstructVertex` 对每个不同 vid 执行 `getVertexLabelsBatch` + `batchGetVertexProperties(..., {})`（label + 全部属性），因此这是纯浪费。

#### 6.2 三类需求

| 类别 | 含义 | 典型位置 | 是否构造对象 |
|---|---|---|---|
| object | 需要完整 VertexValue/EdgeValue | 结果 Project 返回实体、SET/REMOVE/DELETE/MERGE 目标、`n[$k]`、`labels/type/properties/keys`、LabelCast、`toString(n)` | 是 |
| identity | 只需实体身份/引用 | 中间 `WITH n` / `WITH n AS m` 直接转发、`GROUP BY n`、pattern 端点、相等/IN | 否 |
| property | 只需具体属性 | `n.name`、`ORDER BY n.id` | 平铺加载 |

规则：只有 object 类设置 `need_whole_vertex/edge`；identity 类不设置；property 类照旧。

#### 6.3 需求收集阶段的调整

- `collectOpReqs` 的 Project 分支：item 是直接实体引用时**不**设置 whole-object；其它表达式仍走 `collectExprReqs`（列表/Map/函数参数/`collect(n)` 里的实体仍是 object）。
- `collectOpReqs` 的 Aggregate 分支：group key 是直接实体引用时**不**设置 whole-object；分组哈希/相等按实体 id 折叠（`RowHash/RowEqual`、`RowDigest`），语义不变。
- 新增 `collectTerminalEntitySlots(root)`：从根沿 `Limit/Skip/Distinct/Sort/Union` 下探，收集**语句输出**里的实体槽（结果 Project 的直接实体项、Aggregate 的 group key）。这些槽在需求收集后强制标 whole-object，保证 `RETURN n` / `RETURN a, count(*)` 仍输出 VertexValue。
- 引用解析以**名字**优先（与 `collectExprReqs` 一致），slot 仅作匿名引用兜底：`WITH n AS a ... RETURN a` 的 ref 可能携带过期的 bind-time slot，名字链才能解析到 canonical。

#### 6.4 表示类型必须跟随真实列

转发实体不再构造对象后，列的实际表示是 `VERTEX_REF` / `EDGE_KEY` / `ANY`，但 binder 的静态类型仍是 `VERTEX` / `EDGE`。如果 Project/Aggregate 的 `output_types` 继续声明 `VERTEX`，下游 `setValue` 会把 ref 写进 VertexValue 列并静默丢失（c5 的 forum 分组键会变成 null）。

- `planProjectOperator`：对直接实体 ref，用子结果的真实列类型（`actualRefKind`）修正输出类型；若该槽是 PE 构造对象槽（`object_slot_id`），保持 `VERTEX/EDGE`。
- Aggregate group key：同样修正 `output_type_kinds`；构造对象槽保持语义类型。
- 这样 Aggregate 的 group key 列可以是 `VERTEX_REF`/`ANY`，下游 `LoadVertexProp` 通过 `columnVertexId` 仍能读出属性。

#### 6.5 别名透传的补全

`lowerAliasPassthroughOp` 在无对象覆盖时会把 flat prop / label / type 列追加到 Project 输出；本次补上：

- **coalesce 列**（多候选属性）也必须转发，否则 `WITH n RETURN n.name` 在 `name` 跨多个 label 时读到被 Project 丢掉的槽；
- 追加的 `BoundColumnRef` 使用**非空名字**，`ExpressionCompiler` 才会按 `slot_id` 解析列号；匿名 ref 会被编译器跳过并固定读 column 0。

#### 6.6 验证

- 单测：`DemandClassificationTest.*`（中间 WITH / group key 不物化；结果 Project、SET、动态属性、`collect` 仍物化）。
- 集成：`WithForwardedVertexPropertyAccessDoesNotConstructObject`、`AggregateGroupKeyPropertyAccessDoesNotConstructObject`、`WithForwardedVertexReturnedWholeKeepsObject`、`C5LikeGroupKeyDoesNotConstructForumBeforeMembershipFilter`。
- 全量：query_executor_tests 627/627、optimizer_tests 124/124。
- sf1 交错 A/B（3 轮 baseline/new 交替）：c5 的 538k PE 不再出现 `forum<ctor-vertex>`，端到端 3.72s → 2.82s（-24%）；21 条 LDBC 结果哈希一致；c9 的 PROFILE dbHits 不变（916k creationDate），交错 A/B 在 ±1.5% 内；c2 不变。剩余优化：Filter 上方的 Project 仍抑制 filter-boundary 延迟，forum.title 在 538k PE 上物化；安全放宽该抑制是后续工作。

### 七、相关文件

| 文件 | 角色 |
|------|------|
| `src/query/optimizer/extraction/plan_data.hpp` | `PEPlan`、`VariableRequirement`、`PEPlans`/`SplitPEPlans` 等纯数据契约（extraction 拆分） |
| `src/query/optimizer/extraction/plan_walk.hpp` | extraction 子树遍历（`IndexJoin` 为边界） |
| `src/query/optimizer/extraction/slot_resolution.{hpp,cpp}` | `SlotResolver`、canonical slot、alias map、名字提取 |
| `src/query/optimizer/extraction/requirement_collection.{hpp,cpp}` | per-slot demand、source types、topology-only guard |
| `src/query/optimizer/extraction/requirement_normalization.{hpp,cpp}` | requirements 收集前的需求 shaping（`normalize*Refs`） |
| `src/query/optimizer/extraction/pe_plan_builder.{hpp,cpp}` | PE 列计划 + internal PE slot 分配 |
| `src/query/optimizer/extraction/materialization_boundary.{hpp,cpp}` | pre-LIMIT/deferred 拆分与逐节点边界 |
| `src/query/lowering/slot_lowering.{hpp,cpp}` | alias passthrough、column-index lowering（extraction 拆分 移出 optimizer） |
| `src/query/optimizer/extraction/slot_representation.{hpp,cpp}` | slot → 运行期 `BoundType`（extraction 拆分 从 analysis/ 迁入） |
| `src/query/optimizer/analysis/requirement_collector.cpp` | `collectOpRequirements`（CBO 路径用） |
| `src/query/physical_plan/planner/physical_planner.cpp` | `planBound` 入口、`dispatchProjectionExtract`、`compileOperatorTree` |
| `src/query/physical_plan/operator/projection_extract_physical_op.hpp` | `ColumnSpec`、`ProjectionExtractPhysicalOp` |
| `src/query/physical_plan/expression_compiler.hpp` | `ExpressionCompiler`：slot→column 编译 |
| `src/query/planner/slot_id.hpp` | `SlotId`、`SlotAllocator`（用户/内部双区间） |
| `Git 历史` | SlotId 系统设计 |
| `Git 历史` | 物理算子职责审计 |
| `docs/benchmark/methodology/query-performance-optimization-notes.md` | 性能排查方法、complex-3 复盘与后续优化方向 |

## Late Materialization

### Goal

Move output-only property loads from the pre-LIMIT pipeline to the surviving
rows after LIMIT, without duplicating policy decisions in the physical planner.

### Ownership

- `optimizer/analysis`: `PropertyDemand` (read-only classification).
- `optimizer/extraction`: consumes demand and builds `PEPlans`; owns slot layout.
- `optimizer/extraction`: computes the per-boundary deferral sets
  (`SplitPEPlans::limit_deferrals` / `filter_deferrals`, keyed by the boundary
  node) from demand; `optimizer/analysis/slot_refs` provides the slot-reference
  walk this needs.
  Fork exception: a shared-prefix fork's `anchor`/`branches` are plain correlated
  sub-plans, not an Apply right side, so they are walked with
  `pc_statement=false`. This lets the branch labels PE be materialised above the
  anchor's endpoint Filter (c14: 152,440 → 426 rows, −158 ms); see
  [pattern-comprehension.md](pattern-comprehension.md) §13.5.
- `physical_plan`: lowers the chosen plan only; it looks each boundary up and
  must not recompute demand (the former `computeDeferredSlots` /
  `computeFilterDeferredSlots` fallbacks and their context flags are gone).
- `physical_plan/operator`: execution semantics only.

> 边界位置（要不要在某个边界延迟）是 demand 的确定性推论（LIMIT/Filter 只减行、延迟
> weakly better），因此当前由 extraction 统一计算；把它升级为 PhysProp/enforcer 让 CBO
> 做成本判断是后续项（`roadmap.md` §3 PE enforcer 后续）。

### Data flow

```
BoundLogicalPlan
  -> PropertyDemand analysis
  -> PEPlans split:
       pre_limit_plans   (required_below_limit)
       deferred_plans    (output_only)
  -> physical planner lowers pre_limit_plans normally
  -> Limit -> LateMaterialize(deferred_plans)
```

### Invariants

- `output_only` slots never appear in pre-LIMIT PEPlans.
- A slot may be in both sets only if an operator below LIMIT truly consumes it;
  then it is not output-only.
- Extraction must not re-infer demand from `Project` shape.
- Physical planner must not re-derive deferral sets (its former
  `computeDeferredSlots` / `computeFilterDeferredSlots` helpers are gone).
- Alias/canonical slot resolution happens in extraction, not operators.
- **A Filter may only defer PE columns whose source binding is introduced or
  referenced inside the subtree it guards** (2026-12-03). PE plans are global;
  without this guard a Filter in one correlated sub-plan deferred a sibling
  sub-plan's `labels()` column, whose rematerialisation point is not under that
  boundary, so the column was never emitted (c14 second comprehension returned
  empty lists). Implemented as `collectIntroducedSlots` in
  `materialization_boundary.cpp`; legacy plans whose operators carry no SlotId
  keep the old behaviour.
- **Whole-object demand (`need_entire`) is declared only on the query-output chain**
  (root … Limit/Sort/Project/Union); an intermediate `WITH n` forwards identity as a
  `VertexRef` and the root demand propagates down through O_INPUTS. Declaring it at
  every Project forced whole-vertex Enrichers (load every property) and cost LDBC c4
  28× (1143 → 42 ms after the fix, 2026-11-29).

### Whole-object vs flat-column deferral

The split above partitions **flat PE columns** (props / labels / type). A whole
`VertexValue`/`EdgeValue` construct is a different decision: it is controlled by
`need_whole_vertex/edge`, not by the LIMIT split. The demand collector therefore
must not raise whole-object demand for identity-only uses:

- an intermediate `WITH n` / `WITH n AS m` forward,
- an Aggregate group key that is a bare entity reference,
- `id(n)` / `elementId(n)` / `element_id(n)` (2026-11-12): the id lives in the
  `VERTEX_REF` / `EDGE_KEY` column and `function::scalar::idBatchFn` has a
  dedicated ref batch path, so the call is an identity consumer like the two
  cases above. Before the rule, the function-call walk descended into the
  argument and marked the entity `need_whole_vertex`, so
  `MATCH (n:Person) RETURN count(id(n))` on SF1 built 9,892 `VertexValue`s
  (2 extra storage reads each) and took **37.7 ms**; the same query now takes
  **1.6 ms** with no `ProjectionExtract` in the plan. Regression:
  `QueryExecutorTest.IdFunctionDoesNotConstructObject`, with
  `PropertiesFunctionStillConstructsObject` as the guard that
  `properties()/keys()` still materialise the object.
- 两个图实体的括号相等比较（`EQ` / `NEQ`，如 `NOT (person = friend)`）：
  实体相等是身份相等，运行时 `valueEquals` 已经把 `VertexRef`/`VertexValue`
  和 `EdgeKey`/`EdgeValue` 折叠到实体 id。需求收集对 `EQ`/`NEQ` 的直接实体
  操作数不再设置 whole-object；另一个操作数若是属性/函数/列表仍照常收集。

Only true object consumers (statement output that returns the entity, SET /
REMOVE / DELETE / MERGE, dynamic property access, labels()/type(), ...) raise it.
Statement-output entity slots are re-marked after the demand walk by
`collectTerminalEntitySlots`, so `RETURN n` and `RETURN a, count(*)` keep
building a VertexValue.

This is what removes the c5 538k-row `forum<ctor-vertex>`: c5 only groups by
forum and reads `title` after LIMIT. The construct is not replaced by a flat
column at the same boundary — it disappears entirely from the pre-LIMIT PE.

Representation metadata must follow the real column: a forwarded entity that is
still a `VERTEX_REF` must not be declared `VERTEX` by Project/Aggregate, or the
next operator stores the ref into a VertexValue column and silently loses it.

### API changes

- `materialization_boundary` accepts the analysis-owned `const PropertyDemand&`.
- `SplitPEPlans::aggregate_deferrals` keys flat group-key properties that move
  above an Aggregate; lowering only looks the boundary up and materialises the
  subset above it.
- `pe_plan_builder` produces the PE columns; `materialization_boundary` splits them into
  pre-limit and deferred PEPlans.
- `physical_planner` receives the two PEPlans and lowers them; no local analysis.

### Acceptance

- complex-9: output property columns loaded for <=20 rows, not 916k.
- complex-2: output-only content/imageFile loaded after LIMIT.
- complex-5: the 538k-row PE no longer constructs forum (sf1 interleaved A/B,
  3 alternating baseline/new cycles: 3.72s → 2.82s, -24%).
- 2026-12-04 Aggregate boundary: flat properties of a group key that neither the
  group keys nor the aggregate arguments read are materialised above the
  Aggregate, once per group. c5 `forum.id`: 525k membership rows → 72k groups;
  SF1 same-binary A/B 3×5: c5 3.03–3.08s → 2.49–2.60s (min −17.7%), rows equal.
  Object/labels/type columns never cross the boundary (whole-entity group key);
  the Filter `suppress_filter` rule is unchanged because the TCK
  `WITH other WHERE r IS NULL` guard depends on it. Switch:
  `EUGRAPH_AGG_PROP_DEFERRAL_OFF=1`.
- complex-9 has identical PROFILE dbHits (916,576 creationDate reads); an
  interleaved A/B is within ±1.5%. c2 is unchanged (~34ms).
- Results equal neo4j; TCK passes; sf1 A/B before/after.

### Implementation status

- Whole-object identity rules (intermediate `WITH` / Aggregate group keys) are
  implemented in extraction, together with the representation metadata fix in
  `planProjectOperator` / Aggregate. c5 is verified; c9/c2 are unchanged.
- The extraction-owned LIMIT split is still partially pending: demand is
  currently derived from the plan root (a `Limit` for LIMIT queries), so
  `split_pe_plans.deferred` can be empty and the physical planner still falls
  back to `computeDeferredSlots`. This does not affect the whole-object change;
  it is tracked as separate ownership work.

### Collected-list element demand

`collect(x)` used to raise whole-object demand on `x` unconditionally. For

```cypher
WITH friend, city, collect(post) AS posts, person
RETURN size([p IN posts WHERE (p)-[:HAS_TAG]->()<-[:HAS_INTEREST]-(person)])
```

the list is only counted and its elements are only used as pattern endpoints, yet
c10/SF1 built 21,892 posts into full `VertexValue`s (labels + all properties,
three storage reads each, ~65k B-tree reads / ~79 ms).

The binder now marks a lowered list comprehension whose result is a direct
`size()` argument (`BoundPatternComprehensionApplyOp::size_only_output`). The
verification lives in the optimizer's requirement phase
(`optimizer/extraction`: `findTopologyOnlyCollectedEntities` +
`suppressTopologyOnlyCollectedDemand`, called by both the CBO and the RBO
extraction path since C2), where it verifies the whole bound plan:

- the collected entity appears in exactly one expression (the `collect` argument),
- the list variable appears in exactly one non-`size` expression (the `UNWIND`);
  any number of direct `size(list)` calls is allowed,
- the loop variable appears in exactly one expression (the comprehension's own
  `collect(loop var)`),
- neither the entity nor the loop variable is a path element,
- the `collect` is not DISTINCT.

Only then is `need_whole_vertex` cleared, so the PE passes the topology column
(`VERTEX_REF` / `EDGE_KEY`) into the list. `collect` stores the values verbatim,
`UNWIND` and the pattern endpoints read ids, and `size()` counts. The guard is
conservative: observing the list (`head(posts).id`), reading a property in the
comprehension body, returning the entity, using it in a path, or a DISTINCT
collect all keep the constructed object.

c10/SF1: 345–366 ms → **277–300 ms** (clean binary min 292 / p50 298); 10 rows unchanged.
Correctness coverage: `QueryExecutorTest.ListComprehensionPatternPredicateAcrossWith`
(positive + `head(posts).id` negative), and the TCK feature
`tests/tck/features-eugraph/correlated-endpoint-and-size-list-regressions.feature`
(14 scenarios whose expected rows were produced by neo4j SF1; includes two tags on
one element, `head`, and a second UNWIND over the collected list). See
Git 历史 for the
companion endpoint work.

### Correlated right-side PE suppression

An OPTIONAL MATCH / LeftJoin right side is planned with its own demand model.
When it consumes an outer binding only as an identity (pattern endpoint) and
never reads that binding's properties, the outer PE plan must not be
re-materialised once per right row. c5 was doing exactly that for `forum.title/id`
on 832k post rows: the right-side `CorrelatedSource` carries no slot_ids, so
`ProjectionExtract` fell back to the global name map and matched the outer
`forum` PE plan.

Ownership stays in extraction:

- `materialization_boundary.cpp` computes, per correlated LeftJoin, the flat PE
  plans whose source is **not introduced in the right subtree** and whose output
  columns the right subtree does not reference. Object/labels/type plans are
  never suppressed (the sub-plan's pattern may need the representation).
- The result is stored in `SplitPEPlans::left_join_suppressed_pe` keyed by the
  LeftJoin, expressed as the plans' flat output slots. Lowering passes that set
  as the right branch's deferred set; the existing `dispatchProjectionExtract`
  skip path applies it and lowering does not re-derive the set.

SF1 same-binary interleaved 3x(3 warmup+5): c5 **2613.5/2682.0 → 2005.2/2030.2 ms
(min/median, −23.3%/−24.3%)**, 20 rows unchanged; c11/c14 within noise.
Unit coverage: `MaterializationBoundaryTest.LeftJoinRightSideSkipsUnusedOuterPe`
(positive + negative where the right side reads the property slot).

### CorrelatedVertexProbe right-anchor property deferral

A `CorrelatedVertexProbe` matches its right-side LabelScan anchor by vertex id;
flat properties of that anchor are often demanded only by a Filter above the
probe. Extraction records those flat/coalesced PE output slots in
`SplitPEPlans::endpoint_probe_deferrals`, keyed by the annotated
`BoundBinaryJoinOp`. Lowering passes that set to the right sub-plan only when
CBO actually picked `CorrelatedVertexProbe`, then calls `materializeDeferred`
immediately above the probe. The LabelScan still supplies the identity column
used for matching; property loads move above the probe. Representation columns
(object/labels/type) are not moved by this boundary.

SF30 c14: the CVP right LabelScan (231,990 rows) no longer carries an
`a.id` ProjectionExtract; the first `a.id` load is above the probe on its 4
matching rows. A second `a.id` load remains above the later Expands (6,825 rows)
for the upper endpoint Filter; that residual is part of the endpoint-id index
seed follow-up, not this boundary. Unit coverage:
`MaterializationBoundaryTest.EndpointProbeRightPropertiesDeferAboveCvp`.
Single warm PROFILE root inclusive moved 214.2 ms → 54.8 ms; measurement
protocol and caveats are in the
[SF30 benchmark report](../../../benchmark/ldbc-snb-sf30-comparison.md).

Cost guard (review, 2026-12-18): moving a property load above the probe changes
its cost from once per right-scan row to once per emitted match. Anchor property
deferral is therefore only considered when the right anchor is a plain
single-label LabelScan whose label cardinality (from the catalog) exceeds the
CVP cache row budget (`EUGRAPH_CVP_CACHE_MAX_ROWS`, default 65536). Small
cache-fit anchors, index-backed scans and multi-label scans keep their property
loads on the right side. This removes the high-fanout small-anchor case where
per-match loads could multiply; a full CBO match-cardinality estimate for
large-label outliers remains a possible follow-up.

### Flat-property forwarding transparency

`lowerAliasPassthrough` appends internal `__fwd_*` Project items so a forwarded
graph entity keeps its PE columns alive across a `WITH`/Project boundary. For
flat vertex properties and coalesced properties those items are carriers, not
consumers: if a Filter or LIMIT above can defer the property, the forwarding
item must not make the property look used below the boundary.

`computeMaterializationBoundaries` now lifts those flat vertex-property
forwarding items before walking the tree, records each Project's inherited
deferral context, and restores an item only if its property was not deferred
above that Project. Object/labels/type and edge-property forwarding stays in
the tree, so representation boundaries are not weakened. The restore/drop
decision is extraction-owned; lowering only consumes the resulting boundary
maps. LIMIT demand (`limit_deferrals`) is computed on the lifted tree with the
direct Limit Project's own lifted forwarding items added back as output columns;
forwarding items deeper below the LIMIT stay transparent for
`required_below_limit`. The moved-above-LIMIT Project therefore sees its
carriers as outputs, while child forwarding items do not look like consumers.
SF30 c11: `friend.firstName/lastName` now materialise above LIMIT
(10 rows) and `friend.id` above the filter chain (23 rows); the VLE output no
longer has a friend property ProjectionExtract. Unit coverage:
`MaterializationBoundaryTest.FilterDefersFlatPropertyCarriedByInternalForwarding`,
`MaterializationBoundaryTest.LimitKeepsForwardedPropertyDemand`, and
`MaterializationBoundaryTest.LimitSeesThroughDeeperForwardingItems`.

## 延迟目标标签过滤

> 2026-11-30 上移 `optimizer/analysis`（residue audit V2）。目标：消除 LDBC c9
> （`label_fwd_Message` 286,744 行扫描，
> 实测 ~26 ms）与 c6（`label_fwd_Post` 135,701 行，13.3 ms）这类“目标标签成员判定”
> 成本；不改变查询语义，不新增 KV 编码/Thrift 字段。

### 1. 现状与根因

`BoundExpandOp.dst_label_ids` 在 `ExpandPhysicalOp` 里做目标标签过滤：

- 邻居数 < 4096：`getVertexLabelsBatch(neighbors)`，每个邻居一次 `search_near`；
- 邻居数 ≥ 4096：`scanVerticesByLabel(label)` 扫**整张** `label_fwd_{label}` 建成员集合，
  再用集合过滤邻居。

第二种策略在 c9/c6 上是纯浪费：c9 为 53,192 条边扫 286,744 行（~26 ms），c6 为 53,192
条边扫 135,701 行（13.3 ms）。而下游 `ProjectionExtract`（PE）本来就要读同一批目标顶点
的属性（c9 的 53k 次 coalesce，~65 ms），标签行（`vertex_data` kind 0x00）与属性行
（kind 0x01）在**同一个 `{vid}` 前缀**下——可以顺带读出来，零额外 B-tree 下降。

### 2. 不变量（决定“能延迟到哪里”）

Expand 的目标标签过滤只决定**该行是否继续**。因此把它移到下游是安全的，当且仅当：

1. 从 Expand 到执行该过滤的算子之间，**没有改变行数/行身份语义的算子**
   （Aggregate / Sort / Limit / Distinct / LeftJoin / PC Apply / VarLenExpand 等）；
2. 目标顶点在其间没有被当作“完整顶点”使用（`labels()`、`n:Label` 谓词、ConstructVertex
   之外的属性读取可以，因为属性读取不依赖标签集合）；
3. 过滤在使用该顶点的所有分支之前执行（plan 是树，PE 是 Expand 的唯一父节点即可）。

最简且可证明安全的落点：**Expand 的直接父节点恰好是 materialize 该 dst 变量的
`ProjectionExtractPhysicalOp`**，且该 PE 的 spec 已包含 `LoadVertexPropCoalesce` 或
`ConstructVertex`（c9 是前者）。其他形态（c6 的 Expand 后面直接接另一个 Expand）不适用，
需要单独的 labels-only PE（见 §6）。

#### 2.1 LIMIT 行界不能穿过会丢行的 PE

挂载 `required_labels` 的 PE 会按标签集合丢弃行，因此它不是行保持算子。
`ProjectionExtractPhysicalOp::supportsLimitPushdown()` 在任一 spec 带
`required_labels` 时返回 false，祖先 `Limit(n)` 不会把 "只要 n 行" 的 row bound
继续下传给 child（Expand/Sort）。否则 child 先产出 n 行、PE 再丢掉其中若干行，
`Limit(n)` 会少返回行。普通不丢行的 PE 仍保持 limit 传播。

### 3. 设计

#### 3.1 存储 API

新增（`IAsyncGraphDataStore` / `AsyncGraphDataStore` / `SyncGraphDataStore`）：

```cpp
struct VertexDataBatchEntry {
    std::vector<PropertyValue> values;  // 按 coalesce_candidates 顺序
    LabelIdSet labels;                  // 该顶点的全部标签（不含 INVALID）
};
Task<std::vector<VertexDataBatchEntry>>
batchGetVertexCoalescePropertiesAndLabels(const std::vector<VertexId>& vids,
                                          const std::vector<std::pair<LabelId, uint16_t>>& candidates);
```

实现：沿用 `getVertexCoalescePropertiesBatch` 的“按 vid 排序探测 + 复用 cursor/prefix”
骨架，把前缀从 `{vid}{0x01}` 改为 `{vid}`，循环中按 kind 分派：

- `kind == 0x00` → `decodeVertexDataLabelKey`，插入 labels；
- `kind == 0x01` → 命中 candidate 则 decode value；
- `kind == 0x02/0x03` → 停止（邻接记录与本次无关）。

一次 B-tree 下降 + (标签行数 + 属性行数) 次 `next`，替代“整表扫描 + 另一次属性下降”。
标签行通常 2–4 行（Message 为 Message+Post/Comment），成本可忽略。

#### 3.2 PE（ProjectionExtract）

- `ColumnSpec` 增加 `std::vector<LabelId> required_labels`（空 = 不过滤）。
- Prefetch：当 spec 是 `LoadVertexPropCoalesce` 且 `required_labels` 非空，调用上面的
  新 API，把 values 存进现有 `vertex_coalesce_cache`，labels 存进新增的
  `vertex_label_filter_cache[i][row]`。
- 执行：先按 spec 计算每行 `keep`（labels 含全部 required_labels）；然后**压缩输出**：
  - 维护 `dst` 行号，所有 spec 写入 `dst` 而不是 `row`；
  - `copyValueFrom(src, row, dst)` / `setValue(dst, …)` / typed 直写用 `dst`；
  - `output.count = dst`；CONSTANT 列保持广播，不需要逐行写；
  - validity 只对 `dst` 行有意义，尾部残留不影响（下游只看 count）。
- 无 required_labels 时 `dst == row`，零行为变化（编译期无法区分，运行时布尔判断即可；
  建议把 `keep` 为空时走原循环，避免额外分支拖慢所有 PE）。

#### 3.3 Planner 接入（保持“有 PE 才延迟”）

在 `planBoundOperator` 的 `BoundExpandOp` 分支：

1. 照常构造 `ExpandPhysicalOp`（带 `dst_label_ids`）并 `dispatchProjectionExtract`；
2. 若 `ExpandStrategy::defer_dst_label_filter` 命中该 Expand，且返回的
   `PlanOperatorResult.op` 是 `ProjectionExtractPhysicalOp`、该 PE 有
   `LoadVertexPropCoalesce`/`ConstructVertex` spec 的 `source_col` 对应 dst 变量列：
   - 调 `expand->clearDstLabelFilter()`（新增 setter，清 `dst_label_ids_`）；
   - 调 `pe->setRequiredLabels(source_col, v.dst_label_ids)`；
3. 否则保持现状（Expand 内部过滤），无行为变化。

延迟资格（只读 + 目标 label 基数门控）由 `optimizer/analysis::analyzeExpandStrategy`
产出（`ExpandStrategy::defer_dst_label_filter`），lowering 只做“PE 是否直接在 Expand
之上且能 attach `required_labels`”的结构检查；不再在 lowering 里读
`label_vertex_counts` 或持有 64K 魔数。c9 命中，c6 不命中。

#### 3.4 只读门控

与 PC 邻居缓存一致：仅在 `ctx.read_only` 时允许延迟。写语句不延迟（避免 Expand 与 PE
之间出现写入改变标签）。

### 4. 预期收益

| 查询 | 现状 | 延迟后 | 依据 |
|---|---:|---:|---|
| c9 | ~117 ms | **−20~26 ms** | 去掉 286k 行 label 扫描；coalesce 顺带读 2–4 行标签 |
| c14 | ~85 ms | −2~4 ms | 目标 Person 的 label 点查可省（PE 已在读 b 属性） |
| c3 | ~98 ms | 0 | 无 dst label 过滤 |
| c6 | ~64 ms | 0（首版） | Expand 后直接是另一个 Expand，无 PE；见 §6 |

判据：`PROFILE` 中该 Expand 的 `scanRows` 从 339,936 降到 53,192，`wtSN` 不增加；
同机交错 A/B c9 ≥10% 下降；21/21 结果一致。

### 5. 测试

- 新增单测（`test_query_executor.cpp`）：
  1. 目标标签过滤结果正确（含多标签、非目标标签被丢弃）；
  2. 延迟路径确实生效（可加 `ProjectionExtractPhysicalOp::labelFilterDeferredCount()` 诊断计数）；
  3. 写语句不延迟（构造一个 CREATE+PC/Expand 的语句，计数为 0）。
- 回归：`query_executor_tests`、全量 `ctest`（TCK 含大量 label/pattern 语义）、
  `verify_ldbc_results.py` 21/21。
- 存储单测：新 API 的 values/labels 与现有 coalesce + labels 组合结果一致（同一顶点、
  多标签、缺属性、空顶点）。

### 6. 后续扩展（不在首版）

- c6 形态：在 Expand 后插入 `LoadVertexLabels` + 行压缩 Filter（不依赖 PE 已物化属性），
  或把延迟判定改成“只要下游存在 labels-only PE 即可”。
- `ConstructVertex` 形态：PE 已经读 labels，可直接复用，不增加 IO。
- 若延迟条件不满足但边数远小于标签表，保留现有“全表扫描 vs 点查”启发式即可。

### 7. 与其它方向的关系

- 该改动不触碰 KV 编码/Thrift，兼容面小；
- 与 PC 邻居缓存、prefetch 快路径互不依赖；
- 若要进一步消除 c5 的 89k 次 per-edge seek，仍需 planner 半连接/反向展开（见
  历史记录见 Git 历史）。

### 8. 实现与实测

首版按 §3 实现，并增加 **label 顶点数门控**：只有目标标签的统计顶点数 ≥ 64K 时才延迟。
`GraphManager` 在图 open 时扫描一次 `label_fwd` 得到每标签计数（本机 sf0.1：20 个标签、
623,747 个标签-顶点对，**74 ms**），存入 `GraphSchema::label_vertex_counts`；写入后可能
漂移，仅作启发式。这样 c9 的 `Message`(286,744) 命中，c5 的 Person/Forum 与 c14 的
Person（1,528）不命中。

- 结构判据：c9 Expand `scanRows` **339,936 → 53,192**，结果 20/20 一致。
- 同机交错 A/B（15 轮，min；两棵二进制、两份数据副本）：

```text
query        base min   opt min   opt/base     (对调数据副本)
complex-9     130.15     110.16     0.846      134.67 → 110.40（0.820）
complex-5     195.31     210.79     1.079      190.90 → 207.19（1.085）
complex-14     95.82      98.69     1.030       93.22 →  93.13（0.999）
complex-3      99.28      96.32     0.970
```

  c5/c14 的差值落在 **self-A/B**（同一二进制、两份数据副本）观察到的 ~10% 噪声内
  （self-A/B 的 c5 为 215.90 vs 195.25）；c9 的 −15~18% 超出噪声，为真实收益。
- 新增测试：`CoalesceDataBatchMatchesSeparateCalls`（新 API 与现有 coalesce+labels
  结果逐项一致）；`DeferredDestinationLabelFilterDropsRows`（断言
  `deferredLabelFilterCount() > 0`，且缺少目标标签的目的顶点被丢弃）。
- 验证：`query_executor_tests` **609/609**；`ctest --preset debug` 全量（含 TCK）；
  `verify_ldbc_results.py` 21/21。
- 剩余：c9 的 53k 次 coalesce 属性读仍是主体（~65 ms），需要存储布局；c14 的 Person
  标签不在门控内（小标签，延迟无收益）。

**2026-11-30 裁决（residue audit V2）**：§3.3 初版写“只按物理形状、不依赖标签表估计”，
但实测 c5 在小标签上延迟会回退，因此 §8 的 ≥64K 门控保留；审计指出的“lowering 拥有
统计门控”已修正——只读资格与 label 基数门控上移
`optimizer/analysis::analyzeExpandStrategy`（`defer_dst_label_filter`），lowering 只消费
策略并检查 PE 结构。PE enforcer 后续（PE enforcer 化）后，物化边界本身也应成为计划属性，届时这里
仅剩纯结构检查。

### 9. c6 Expand→Expand 扩展（2026-11-07，已回退）

2026-11-07 曾按 §6 的 D1 方向实现 labels-only PE，但热身后同轮 A/B 发现：
c10 59→41ms、c14 127→85ms（关闭 D1 后恢复），D1 的 labels-only PE 对
Comment/Post 等大标签的普通 Expand 是纯额外 reading，收益只在 c6 的
Expand→Expand 形状；而 c6 已由 tag-anchored join reorder 取代（2.1s→56ms）。
因此 D1 wrapper 已完整回退，仅保留 coalesce 路径的 `setRequiredLabels`。
