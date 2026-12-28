# 其他算子（PathCount / MERGE / Correlated EXISTS）

> 状态：当前设计。
> 本文内容：固定路径 count 融合、MERGE Clause、Correlated EXISTS probe。
> 这三个算子不属于主访问路径（Expand/PE/IndexProbe/TopN）；放在同一页便于查找，
> 但各自的语义/不变量仍按节独立维护。

## 固定路径 count 融合

> 适用范围：固定长度路径的最终 hop 计数，最终目的端仅被非 DISTINCT `count`
> 消费。原有未带 destination label 约束的形状为 OUT 展开；带 destination
> label 的反向 2-hop 链允许 IN 最终 hop；其他形状回退到通用计划。

### 1. 动机

For a three-hop walk with no final label/property constraint:

```cypher
MATCH (n:Person)-[]->()-[]->()-[]->(m)
RETURN count(m)
```

the plan materialises one row per third-hop edge. On sf0.1 this is about
85.3M rows even though `count(m)` only needs a scalar. The storage layer scans
only ~250k edges (neighbour cache), so the dominant cost is row construction
and consumption, not edge lookup.

The final hop can be counted without materialising its edges. For each prefix
path

```text
n -e0-> a -e1-> b
```

the number of valid `e2` successors is:

```text
outdegree(b)
  - (source(e0) == b ? 1 : 0)
  - (source(e1) == b ? 1 : 0)
```

because relationship uniqueness forbids reusing `e0` or `e1`. `source(e0)` and
`source(e1)` are already present in the prefix row. This formula generalises to
N hops: subtract every previous edge whose source is the current vertex.

### 2. 算子

`PathCountPhysicalOp`:

- input: the prefix plan after N-1 hops (including its uniqueness prefix
  filters);
- `source_column`: the current vertex column;
- `previous_edge_columns`: the N-1 previous EDGE/EDGE_KEY columns;
- optional `edge_labels`: the final Expand's edge-label restriction.
- `direction`: final-hop traversal direction (`LEFT_TO_RIGHT` for the original
  shape; `RIGHT_TO_LEFT` for a destination-anchored fixed chain).

For each prefix row it adds the number of valid final edges to a running
counter, then emits one INT64 row. Degrees are memoised per `VertexId` for the
duration of the operator.

No final `m`/edge columns are materialised.

When the final hop carries a destination-label filter, the optimizer only fuses
it into PathCount if the final edge-label set is **explicit and non-empty** and
**disjoint from every previous hop's edge-label set**. No physical edge can then
be both a previous edge and the final edge, so relationship uniqueness needs no
per-prefix previous-edge subtraction; the operator counts destination-labeled
out/in-degree per distinct source (still memoised in the same bounded cache).
Destination-label membership is memoised per distinct neighbour for the
operator lifetime, so a repeated destination label is fetched only once; both
caches share the `EUGRAPH_PATH_COUNT_CACHE_MAX_ENTRIES` bound. A labeled final
hop that cannot prove this disjointness keeps the regular
Expand/Filter/Aggregate plan. `PathCount` EXPLAIN shows `dstLabels=[...]`,
`direction=IN` when applicable, and `edgeReuse=impossible` for this shape.
PROFILE additionally reports the same descriptor markers plus
`cacheLimit`, degree/label cache hit/miss and entry counters.

### 3. 优化器识别

`PathCountFusionRule` rewrites the logical aggregate into `BoundPathCountOp`
when all of these hold:

- aggregate has no group keys and exactly one non-DISTINCT, non-internal
  `count`;
- child is the top relationship-uniqueness Filter over the final Expand; a
  destination-anchored fixed chain may wrap that Filter in a schema-restoring,
  column-forwarding Projection (every item is a bare column reference whose
  alias/slot preserve the source column; the Projection may reorder or drop
  columns, but preserves one row per input);
- final Expand is directed and its destination/edge are not bound. The
  original shape is `LEFT_TO_RIGHT`; the reversed 2-hop chain exposes a
  `RIGHT_TO_LEFT` final hop and is supported when it carries a destination
  label filter;
- final destination has no property pushdown and final edge properties are not
  requested; a destination label filter is accepted only when the final edge
  label set is explicit, non-empty and disjoint from every previous hop's edge
  label set (see above);
- for a destination-label-filtered final hop, the final hop's source label and
  destination label cardinalities must be known from catalog statistics and fit
  the configured bounded PathCount cache (`EUGRAPH_PATH_COUNT_CACHE_MAX_ENTRIES`,
  default 1,048,576 entries); otherwise the regular Expand plan is kept,
  because the label-membership cache cannot amortize and the ordinary Expand
  batches its destination-label filter per chunk. The label cache also stores
  non-matching neighbours reached through the final edge label, so this is a
  cache-fit heuristic rather than a guarantee;
- the aggregate argument is the final destination variable (not
  `count(DISTINCT ...)` / property / expression);
- for N>2, the final Expand child has the prefix `__edge_unique` filter for
  the first N-1 edges;
- the final edge-label set, if any, is supported by filtering the counted
  adjacency.

The rewrite is a Memo candidate: `ImplPathCountRule` produces the
`PhysicalOpTag::PathCount` alternative, so CBO compares it with the regular
Expand/Filter/Aggregate alternative. `PathCountPhysicalOp` only implements the
chosen logical operator; there is no Aggregate-branch special case in the
physical planner.

`count(*)`, `count(1)` and other non-NULL constant arguments are accepted in
addition to `count(m)`. `count(NULL)` and `count(DISTINCT ...)` are not.
Everything else keeps the regular Expand/Filter/Aggregate plan.

### 4. 正确性

- Relationship uniqueness: each previous edge whose source equals the current
  vertex is subtracted once; the prefix filter guarantees the previous edges
  are distinct. For the disjoint-edge-label shape no physical edge can be both
  a previous and the final hop, so no subtraction is needed; the descriptor
  carries `edge_reuse_impossible` and the physical operator enforces it.
- Self-loops: source and destination are both the current vertex; outdegree
  counts the self-loop once and the subtraction removes it when reused.
- Multi-edges: each physical edge contributes one to outdegree.
- Edge-label restriction: only matching entries in the final hop's direction
  are counted; destination-label membership is checked against the reached
  neighbour.
- `count(m)` vs `count(*)`: for a mandatory MATCH, `m` is a non-null vertex
  binding, so they are equivalent. Both forms (and `count(1)`) are recognized;
  no textual rewrite is required. OPTIONAL MATCH is not fused because `m` can
  be NULL.
- `count(m.firstName)` and any DISTINCT/grouped aggregate are not fused.
- `dst_label_ids` on the final Expand is only fused when the final edge labels
  are explicit and disjoint from all previous hop edge labels; otherwise the
  regular plan is kept (relationship-uniqueness subtraction cannot be proven
  free of label checks).
- The label-cache fit gate is an optimization eligibility guard, not a semantic
  condition: falling back to Expand/Filter/Aggregate preserves the exact rows.

### 5. 内存边界

`PathCountPhysicalOp` is streaming with respect to the prefix and never
materialises the final rows. Its growing containers are the per-operator degree
cache (`VertexId -> outdegree`) and, for a destination-labeled final hop, the
destination-label membership cache (`VertexId -> bool`).

That cache is bounded:

```text
EUGRAPH_PATH_COUNT_CACHE_MAX_ENTRIES
default: 1,048,576 entries
0: disable caching
```

When the bound is reached, new source vertices (for the degree cache) or new
destination vertices (for the label-membership cache) are counted without
inserting into that cache; existing entries remain usable and results are
unchanged.
The variable is listed in the central
[environment-variable reference](../../../reference/environment-variables.md).
The cache is per operator instance and is released when the operator finishes.
Multiple PathCount operators or concurrent queries therefore multiply the
bound, so a server-wide memory budget should be selected with that in mind.

Adjacency counting uses the existing streaming `scanEdges` batches (4096
entries per batch); it does not retain a complete supernode adjacency vector.
The current cache bound protects the large-graph case where the prefix reaches
millions of distinct vertices, while leaving normal LDBC-sized working sets
(about 327k distinct vertices) fully cached.

`EUGRAPH_PATH_COUNT_LABELED_OFF` (set) disables only the
destination-label-filtered final-hop fusion; the original unlabeled PathCount
fusion stays enabled. It exists for same-binary A/B and rollback.

### 6. 验证

- `PathCountMatchesUnfusedAggregate`: compares fused `count(m)`, `count(*)`
  and `count(1)` with their two-aggregate forms (which cannot fuse) for 2-hop
  and 3-hop graphs with self-loops.
- `RelationshipUniquenessRejectsReusedEdgeBeforeThirdHop`.
- `ExplainFinalHopCountFusion`: plan contains `PathCount`.
- `PathCountFusesLabeledFinalHopWithDisjointEdgeLabels`: destination-labeled
  final hop with disjoint edge labels fuses; overlapping or untyped previous
  edges stay on the regular plan; the labeled-off switch restores the regular
  plan with the same result. Also covers a labeled 3-hop forward chain, the
  source/destination cache-fit gates, a zero cache budget, and that the
  labeled-off switch leaves unlabeled PathCount fusion enabled.
- `PathCountFusesReversedLabeledFinalHop`: the destination-anchored reversed
  2-hop shape fuses into a `direction=IN` PathCount; results match the
  non-fused plan. Also covers a naturally written left-arrow IN 2-hop chain.
- `PathCountAnalysisTest.TransparentProjectionRequiresForwardedColumns` and
  `PathCountAnalysisTest.LabelProofChecksEveryPrefixAlternative`: cover the
  forwarding-Projection predicate and the per-alternative previous-edge label
  proof (untyped and overlapping alternatives are rejected).
- sf0.1:

```text
MATCH (n:Person)-[]->()-[]->()-[]->(m) RETURN count(m)
old:  ~25-32s, 85,350,462 rows through Aggregate
new:  ~0.9-1.6s, count(m)/count(*)/count(1) = 85,350,462
```

The property variant remains on the normal path:

```text
count(m.firstName) = 8,819,691, ~26-28s
```

- SF10 #412（AMD Ryzen 7 5825U / release server / 8 compute / 4 storage IO /
  2 GiB WT cache / `--wt-txn-sync none`，同二进制 on/off 交错，两份独立 SF10
  数据拷贝）：
  - #27 `Forum→HAS_MEMBER→Person→KNOWS→Person` 全局 `count(*)`：on 侧 2 轮
    warmup + 3 轮 measured，min **10.828s**、p50 **13.498s**（本机电源状态下
    measured 单轮 10.8–33.3s）；off 侧（`EUGRAPH_PATH_COUNT_LABELED_OFF=1`）
    单轮 **561.375s**，min 加速 **51.8×**；两侧结果均为 2151830727；on 计划为
    `PathCount(direction=IN, dstLabels=[Forum], edgeReuse=impossible)`，off
    回到普通 Expand 链。Neo4j 旧同机基线为 76.738s。
  - #28 `Comment→REPLY_OF→Post→HAS_CREATOR→Person` 全局 `count(*)`：其最终
    hop 的源/目的 label（Post 7.4M / Comment 21.8M）超过 bounded cache 的
    cache-fit gate，保持普通 Expand/Filter/Aggregate 计划（无 PathCount），
    结果 10776102 不变；本次 48.506s，处于原基线测量带内，未启用有标签的
    PathCount 融合以避免标签过滤回归。
- 回归：`optimizer_tests` **293/293**、`query_executor_tests` **859/859**；
  受影响 TCK 子集 **595 scenarios / 586 passed / 9 failed**（9 个均为既有
  property-ownership/show-indexes 失败）。
- `query_executor_tests` and TCK targeted features must pass; LDBC 21-query
  result verification is the external semantic check.

## MERGE Clause

### 语义概述

MERGE 是 Cypher 的 UPSERT 操作：**匹配已有数据或创建新数据**。三种形式：

| 形式 | 示例 | 行为 |
|------|------|------|
| 节点 MERGE | `MERGE (n:L {prop: val})` | 按 label + properties 匹配节点，无则创建 |
| 关系 MERGE | `MATCH (a),(b) MERGE (a)-[:R]->(b)` | 端点必须已绑定，按端点+类型+属性匹配边，无则创建 |
| 路径绑定 | `MERGE p = (a)-[:R]->(b)` | 匹配或创建完整 pattern，路径变量绑定到 `p` |

#### ON CREATE / ON MATCH

```
MERGE (a:L {prop: val})
  ON CREATE SET a.created = timestamp()
  ON MATCH  SET a.seen = a.seen + 1
```

- **ON CREATE**：仅当元素被创建时执行（首次运行）
- **ON MATCH**：仅当匹配到已有元素时执行（后续运行）

#### 幂等性（Read-Own-Writes）

同一查询内，后续行能看到前面行创建的数据：

```cypher
UNWIND [1, 1, 2] AS x
MERGE (n:Num {val: x})
```
三行输入只创建 **2** 个节点（val=1 和 val=2），第二行匹配第一行创建的节点。

---

### 设计决策

**新增 `BoundMergeOp` + `MergePhysicalOp`**，不拆解为现有算子的组合。

原因：MERGE 的"匹配或创建"决策是原子化的，且行间可见性（read-own-writes）要求算子内部持有已创建实体的状态。拆解为 MATCH + LeftJoin + Create + Set 的组合无法在流水线中跨批次共享此状态。

---

### 语法与 AST

ANTLR 语法规则（`grammar/CypherParser.g4`）：

```antlr
mergeSt      : MERGE patternPart mergeAction*
mergeAction  : ON (MATCH | CREATE) setSt
```

AST 节点（已实现，`src/query/parser/ast.hpp`）：

```cpp
struct MergeClause {
    PatternPart pattern;
    std::vector<SetItem> on_create;  // ON CREATE SET 项
    std::vector<SetItem> on_match;   // ON MATCH SET 项
};
```

Parser 已完整（`src/query/parser/cypher_parser.cpp:buildMergeClause()`）。实现工作集中在 Binder 和 Physical Operator。

---

### 日志算子（BoundMergeOp）

新增文件：`src/query/planner/logical_plan/operator/bound_merge_op.hpp`

```cpp
struct BoundMergeOp {
    // 路径绑定
    std::optional<std::string> path_variable;

    // 起始节点
    std::string start_var;
    std::vector<LabelId> start_labels;
    std::vector<std::pair<uint16_t, BoundExpression>> start_prop_filters;
    std::vector<std::pair<std::string, BoundExpression>> start_pending_props;

    // 关系（可选）
    bool has_relationship = false;
    std::string edge_var;
    std::optional<EdgeLabelId> edge_label_id;
    cypher::RelationshipDirection direction;
    std::vector<std::pair<uint16_t, BoundExpression>> edge_prop_filters;
    std::vector<std::pair<std::string, BoundExpression>> edge_pending_props;

    // 目标节点（如果有关系）
    std::string end_var;
    std::vector<LabelId> end_labels;
    std::vector<std::pair<uint16_t, BoundExpression>> end_prop_filters;
    std::vector<std::pair<std::string, BoundExpression>> end_pending_props;

    // ON CREATE / ON MATCH SET 项
    std::vector<BoundSetOp::SetItem> on_create_items;
    std::vector<BoundSetOp::SetItem> on_match_items;

    // 子算子（输入数据来源）
    BoundLogicalOperator child;
};
```

---

### Binder（bindMerge）

新增文件：`src/query/planner/binder/bind_merge.cpp`

#### 错误检查（绑定阶段）

| 错误 | 触发条件 | TCK 场景 |
|------|---------|---------|
| `VariableAlreadyBound` | MERGE pattern 中的变量在进入 MERGE 前已存在 | Merge1[15], Merge5[22][26] |
| `NoSingleRelationshipType` | 关系类型数 != 1 | Merge5[23][24][25] |
| `CreatingVarLength` | 关系 pattern 包含 `*min..max` | Merge5[28] |
| `UndefinedVariable` | ON CREATE/MATCH SET 引用未定义变量 | Merge2[6], Merge3[5] |
| `InvalidParameterUse` | 参数作为节点/关系断言 | Merge1[16], Merge5[27] |
| `MergeReadOwnWrites` | 属性值为 null | Merge1[17], Merge5[29]（运行时） |

#### 绑定流程

1. 从 `MergeClause` 提取单 `PatternPart`
2. 绑定起始节点：复用 `bindNodePattern()` 逻辑，注册变量到 `ctx_.symbols`
3. 若有关系链：绑定关系（要求单类型）、绑定目标节点
4. 绑定属性表达式：字面量解析为 `(prop_id, expr)`，动态表达式保留为 pending
5. 绑定 ON CREATE/MATCH SET items：复用 `bindSet` 逻辑，验证变量引用
6. 构造 `BoundMergeOp`，chain 到 child，注册所有新变量到 `ctx_.symbols`

---

### 物理算子（MergePhysicalOp）

新增文件：`src/query/physical_plan/operator/merge_physical_op.{hpp,cpp}`

#### 执行算法

```
for each DataChunk from child:
    output = new DataChunk(child_columns + new_columns)
    for each row in chunk:
        if has_relationship:
            src_id = extract from row (child column or created_vertices)
            dst_id = extract from row (child column or created_vertices)
            // 扫描已有边（无方向模式时双向扫描）
            edges = scanEdges(src_id, direction, edge_label_id)
                   + (direction==BOTH ? scanEdges(dst_id, reverse) : {})
            filter edges by properties + created_edges set
            if found:
                append row + existing edge to output
                execute ON MATCH SET items
            else:
                create edge + optionally create end node
                add to created_edges / created_vertices sets
                execute ON CREATE SET items
                append row + created edge to output
        else: // 节点 MERGE
            vertex = scan by label + properties + created_vertices set
            if found:
                append row + existing vertex to output
                execute ON MATCH SET items
            else:
                vertex = insertVertex(label(s), properties)
                add to created_vertices
                execute ON CREATE SET items
                append row + vertex to output
    yield output chunk
```

#### 无方向关系（`-[r:TYPE]-`）

当关系模式不带箭头时，`direction` 设置为 `BOTH`：

- **匹配阶段**：双向扫描 `scanEdges(src, LEFT) ∪ scanEdges(src, RIGHT)`
- **创建阶段**：始终从左到右 `insertEdge(src → dst)`

对应 TCK 场景：Merge5 [11][12][13]。

#### Read-Own-Writes

- `created_vertices`: `absl::flat_hash_set<VertexId>` — 算子实例内跨批次共享
- `created_edges`: `(src_id, dst_id, edge_label_id, props_hash)` 集合
- 扫描存储前先查内存集合
- 创建后立即加入集合

#### SET 执行

复用 `SetPhysicalOp` 的 SetItem 执行逻辑，支持：
- `SET x.prop = val` — 属性设置
- `SET x:L` — 标签设置
- `SET x = node` — 属性拷贝（SET_PROPERTIES）
- `SET x += {k: v}` — map 合并（is_add_assign）
- `SET x.prop = null` — 属性移除

##### SET_PROPERTIES 的实体源（VertexValue / EdgeValue）

`SET r = a`（a 为顶点或边变量）走 SET_PROPERTIES 分支，源值到达 `executeSetPropertiesItem` 时是 `VertexValue` / `EdgeValue`（由 `ProjectionExtractPhysicalOp` 物化为整实体），而非 `MapValue`。直接当作 map 写入会落到 `std::holds_alternative<MapValue>` 之外的分支，导致属性被静默丢弃。

修复：在 `MergePhysicalOp::executeSetPropertiesItem` 中检测源值类型，若是 `VertexValue` / `EdgeValue`，调用辅助 `entityValueToMap` 按 `label_defs_` / `edge_label_defs_` 中已注册的 `PropertyDef` 把存储 `PropertyValue` 还原为命名 map；否则原样使用。然后走原有 `putVertexProperty` / `putEdgeProperty` 路径写入，确保后续 `properties(r)` / `keys(r)` 可见。

#### 动态边属性注册（TCK 场景）

TCK 通过 `ensureTypesForQuery` 自动建 label/edge_label 时**不注册属性定义**，运行时由 `ON CREATE SET r.name = ...` 触发动态注册。`MergePhysicalOp::registerPendingProps` 调用 `meta_.addEdgeLabelProperties(name, ...)`，但调用需 `edge_label_name_` 非空。

绑定阶段早期实现里，`edge_label_name` 仅在 `edge_label_id` 缺失时被赋值（`!rel_pat.rel_types.empty() && !edge_label_id.has_value()`）——TCK 路径下 label 已在 catalog 中（id 存在），导致 name 留空，`addEdgeLabelProperties` 被跳过，SET 写入未被注册的 prop_id，后续 `properties(r)` 读不到。修复：始终把 `rel_pat.rel_types[0]` 透传给 `BoundMergeOp::edge_label_name`，物理算子据此调用 `addEdgeLabelProperties` 把 ON CREATE/MATCH SET 列出的属性名注册到 edge label，再回填 `edge_label_defs_` 缓存供 SET 与读路径查找 prop_id。

#### 动态节点属性的归属（TCK 场景）

ON CREATE SET / ON MATCH SET 针对节点属性时（例如 `ON CREATE SET b.created = 1`），TCK 自动建的 label 不带属性定义。

旧实现会从 `search_labels` 中选第一个具体 label，调用 `meta_.addVertexLabelProperties(label_name, {{prop_name, ANY}})` 动态注册列——这违反「DML 不扩列」并导致 schema 随语句历史变化。

现在：**未声明的键写入弱空间 `__anon__`**（`getOrCreateAnonPropId` + 给顶点挂上隐藏 `__anon__` label，供 ProjectionExtract 预取），label 的声明 schema 保持不变；已声明（且只有唯一 label 声明）的键仍写该 label 的列，多 label 声明则报 `AmbiguousProperty`。规则见 [strong-weak-hybrid.md](../../../features/strong-weak-hybrid.md)。

---

### 输出 Schema

| Pattern | 新增列 |
|---------|--------|
| `MERGE (n:L {p:v})` | `n` (VERTEX) |
| `MERGE (a)-[:R]->(b)` | `a` (VERTEX, 如非预绑定), `b` (VERTEX), `r` (EDGE) |
| `MERGE p = (a)-[:R]->(b)` | 同上 + `p` (PATH) |

预绑定变量（从前置子句传入）不在输出中重复列。

---

### 需要修改的文件

#### 新增

| 文件 | 说明 |
|------|------|
| `src/query/planner/logical_plan/operator/bound_merge_op.hpp` | BoundMergeOp 结构体定义 |
| `src/query/planner/binder/bind_merge.cpp` | `Binder::bindMerge()` 实现 |
| `src/query/physical_plan/operator/merge_physical_op.hpp` | MergePhysicalOp 类声明 |
| `src/query/physical_plan/operator/merge_physical_op.cpp` | executeChunk 主逻辑 |

#### 修改

| 文件 | 修改 |
|------|------|
| `src/query/planner/bound_logical_plan_fwd.hpp` | 前向声明 + variant 新增 `unique_ptr<BoundMergeOp>` |
| `src/query/planner/bound_logical_plan.hpp` | include bound_merge_op.hpp |
| `src/query/planner/binder.hpp` | 声明 `bindMerge()` 方法 |
| `src/query/planner/binder/binder.cpp` | `bindSingleQuery()` 新增 `MergeClause` 分发 |
| `src/query/planner/column_resolver.cpp` | 新增 `BoundMergeOp` 表达式解析分支 |
| `src/query/optimizer/framework/opt_rule.hpp` | `OptNodeType::Merge = 24` |
| `src/query/optimizer/framework/opt_rule.cpp` | `nodeTypeFromVariantIndex` 新增 Merge 映射 |
| `src/query/physical_plan/planner/physical_planner.cpp` | 新增 `BoundMergeOp` → `MergePhysicalOp` |

---

### 已知限制

- ✅ **端点自创建**：`MERGE (a:L1 {p:1})-[:R]->(b:L2 {p:2})` 在单次 MERGE 中创建整个模式（端点+关系）。已实现，自定义测试覆盖。
- ✅ **多标签节点 MERGE**：`MERGE (n:L1:L2 {p:v})` 支持多标签匹配和创建。当前使用朴素 label scan + 属性过滤方式，性能优化（如复合标签索引扫描）留待后续。
- ✅ **边扫描延迟解析**：`CreateEdgePhysicalOp` 延迟到子算子执行后再解析标签 ID，解决子算子（如 `CreateEdgeLabelPhysicalOp`）共享映射尚未填充的问题。
- ✅ **LIMIT 0 副作用**：`LimitPhysicalOp` LIMIT 0 正确消费子数据触发副作用，仅结果集为空。
- **边扫描**：分支上 `MATCH ... CREATE` 边后，`ExpandPhysicalOp` 通过 `scanEdges` 扫描不到刚创建的边（`insertEdge` 未被调用，原因待查）。这是已有问题，非 MERGE 引入，但影响边 MERGE 的匹配阶段。
- **ON MATCH SET 边属性不可见**：ON MATCH 分支中通过 `putEdgeProperty` 写入的边属性在后续 snapshot 查询中不可见（Bug J）。ON CREATE 分支正常。影响 7 个 TCK 场景。
- **动态属性访问 `r[key]`（已修复）**：原本 `projection_extraction` 未识别 `BoundListComprehension` / `BoundAllExpr` 等，列表推导式和量词表达式内外部变量引用都不会触发 `need_whole_edge` / `need_whole_vertex`。表现：`RETURN keys(r)` 单独可用，但 `RETURN [key IN keys(r) | r[key]]` 因 `r` 未物化为 `EdgeValue` 而返回空。修复：`collectExprReqs` 递归进入 `list_expr / projection / where_pred`，并把循环变量名作为 `loop_var_skip` 传入，避免把循环变量误登记为 plan column 的 requirement。
- **findMatchingEdge 只返回首条**：扫描边时不验证所有属性约束即返回（Bug L）。影响 1 个 TCK 场景。
- **findMatchingNode 匹配不完整**：扫描标签表不过滤已删除节点（Bug M）。影响 3 个 TCK 场景。

### 当前 TCK 状态

**55 / 75 MERGE 场景通过**（73%），20 个失败场景详见 `docs/tests/tck-results.md` MERGE TCK 专项。

## Correlated EXISTS probe

> 目标：让相关 `EXISTS { (a)-[:R]->(b:Label) }` 不再物化右侧全部边，而是
> 在第一条满足 edge label + destination label 的邻边出现时停止。

### 1. 问题与基线

LDBC SF1 上的查询：

```cypher
MATCH path = (p1:Person {id: 933})-[:KNOWS*1..3]->(p2:Person)
WHERE EXISTS { (p2)-[:LIKES]->(:Comment) }
RETURN p1.id, p2.id, p2.firstName, length(path)
ORDER BY length(path), p1.id, p2.id LIMIT 20;
```

旧计划把 EXISTS 降成普通 `SemiJoin`，右侧 `Expand(LIKES)` 为 43,683 个候选 p2
展开全部 LIKES 边（15.38M 行 / 32.5M dbHits，约 20.1s）。EXISTS 只需要证明
至少存在一条匹配边，物化全部边是多余工作。

优化后：Q1 **23.6s → 5.2s**（warm 3+5，min；结果 20 行逐行一致），右侧
`Expand` 不再执行；剩余瓶颈是 `VarLenExpand` 的 2.8s。

### 2. 模块归属

这是一个**计划/访问路径选择**，按
[AGENTS.md](../../../../AGENTS.md) §0.2.1 与
[module-responsibilities.md](../module-responsibilities.md) §2.1：

```text
analysis (facts) → ImplExistsProbeRule (candidate/descriptor)
                 → ChosenPlan (tag + descriptor)
                 → physical lowering (instantiate only)
```

禁止在 `plan_join_operators.cpp` 里通过读取 `BoundSemiJoinOp`/`BoundExpandOp`
形状来决定是否 probe；那会违反 planner 只做 lowering 的边界。

### 3. 组件

| 层 | 文件 | 职责 |
|---|---|---|
| analysis | `optimizer/analysis/exists_probe.{hpp,cpp}` | 校验精确形状，产出 `ExistsProbeDesc{edge_label, dst_labels, direction}`；不选 winner |
| rule | `optimizer/rules/physical/impl_rules.{hpp,cpp}` | `ImplExistsProbeRule` 产出 `PhysicalOpTag::ExistsProbe` 候选；`ImplSemiJoinRule` 对同一精确形状不再产出物化候选 |
| descriptor | `optimizer/framework/physical_expr.hpp`, `chosen_plan.hpp` | `PhysicalExpr`/`ChosenPlan` 携带 `exists_probe` |
| lowering | `physical_plan/planner/chosen_plan_materialization.cpp` | 把 descriptor 按 materialized SemiJoin 地址写入 `PlanContext::chosen_exists_probes` |
| lowering | `physical_plan/planner/plan_join_operators.cpp` | **只读** descriptor，转成 `ExistsProbeSpec` |
| execution | `physical_plan/operator/semi_join_physical_op.*` | 每左行扫描邻接，找到第一条匹配目标 label 的边即返回；read-only 语句内按 `VertexId` 做 bounded probe memo |
| explain | `semi_join_physical_op.hpp` | `probe=exists` / `probeMemo=1` 标记 |

### 4. 守卫（必须全部满足）

- `SemiJoin.correlation.size() == 1`；
- 右侧 group 中存在唯一 `BoundExpandOp`；
- 其 child group 中存在 `BoundCorrelatedSourceOp`，且 source 变量属于相关变量；
- 恰好一个 edge label，且不是 `all_edge_labels`；
- destination label 集合非空；
- 不是 `probe_bound_dst`；
- edge/destination 变量匿名（空或 `__anon_*`）。

不满足时 `ImplSemiJoinRule` 走普通 SemiJoin，没有行为变化。

### 5. 执行语义

`SemiJoinPhysicalOp::probeExists(src)`：

1. 按 direction 选择 OUT/IN（UNDIRECTED 先 OUT 再 IN）；
2. `scanEdges(src, dir, edge_label)` 扫邻接；
3. 对每条邻边检查 destination 是否包含全部 `dst_labels`；
4. 第一条同时满足的边返回 true；没有则扫完返回 false；
5. anti-semi-join 仍由 `anti_` 反转 matched，语义不变。

只读语句（`PlanContext.read_only`，即 `!planHasWriteOperator`）会在
`SemiJoinPhysicalOp` 内对 `probeExists(VertexId)` 的结果做**每语句、每 operator
实例的 memo**：key 是该 operator 固定 `ExistsProbeSpec` 下的 `VertexId`，value 是
bool；重复的左行 key 复用结果。写计划不启用。memo 有硬条目上限
（`EUGRAPH_SJ_PROBE_MEMO_MAX_ENTRIES`，默认 65,536），并按保守每 entry 估算通过
`PhysicalOperator::memoryTracker()` 的 `MemoryReservation`（`MemoryClass::Cache`）
计入 query/global 预算；`tryGrow` 失败或条目满后不再插入、继续逐行 probe，结果不变。
`EUGRAPH_SJ_PROBE_MEMO_OFF` 可整体关闭做同二进制 A/B；EXPLAIN/PROFILE 在生效时显示
`probeMemo=1`，PROFILE 还带 `memoHits`/`memoMisses`/`memoEntries`。

不做跨语句/跨查询缓存或结果预计算；edge label 与 destination label 都来自
binder 的逻辑计划，不是物理层的硬编码，也不按查询文本/固定 id/标签名特判。

### 6. 选择与成本

当前没有 统计信息 degree/selectivity 统计。精确 EXISTS 形状下，probe 的语义工作
严格少于“物化右侧全部边 + semijoin”，因此 `ImplSemiJoinRule` 对该形状不提供
普通 SemiJoin 候选；成本模型给 `ExistsProbe` 记 `input0Cardinality`（每左行
一次探针），作为后续统计驱动的起点。

后续 统计信息 可以改成两个候选（普通 SemiJoin / ExistsProbe）+ 期望首命中成本，
由 CBO 选择；当前确定性规则只覆盖可证明更少工作的精确形状。

### 7. 验证

- `optimizer_tests` 184/184；
- `query_executor_tests` 700/700；
- EXISTS 回归 22/22，含 `ExistsSingleHopUsesExistsProbe`（断言 EXPLAIN
  `probe=exists` 且结果正确）；
- SF1 Q1：23.6s → 5.4s，20 行逐行一致；Q2 不受影响（1.8ms）；
- EXPLAIN 旧路径/new 路径都有明确标记，fallback 是原 SemiJoin。

2026-12-23 重复 endpoint probe memo（#429 / #37）补充验证：

- SF1（`eugraph-data-dir-sf1-main` 的 `default` 库，id 8599）同一 binary on/off
  各 3 warmup + 10 轮交错 plain query：on min/p50 **0.553s / 0.560s**，
  off（`EUGRAPH_SJ_PROBE_MEMO_OFF=1`）**14.336s / 14.458s**；10 轮 20 行一致。
  PROFILE：SemiJoin self 14.083s → 0.251s，`wtSearchNear` 317,306 → 7,118，
  `memoHits=310,188`、`memoMisses=7,118`、`memoEntries=7,118`。
- SF10 #37 原句（on）3 warmup + 10 轮交错 plain query：min/p50
  **11.152s / 11.365s**，20 行且 `ORDER BY hops, source, target` 保持；
  PROFILE：SemiJoin self 4.267s，`wtSearchNear=55,352`、
  `memoHits=4,956,170`、`memoMisses/memoEntries=55,352`，VLE rows 5,011,522；
  #429 记录的优化前基线为 >240s cap。SF10 off 未重跑（cap 成本高），
  同 binary on/off 对照由 SF1 提供。
- 测量环境：AMD Ryzen 7 5825U，16 逻辑核，powersave；SF1 测量开始 CPU scaling
  ~57%、load ~1.5，SF10 测量开始 ~73%、load ~2.5；release server，
  `--compute-threads 8 --storage-io-threads 4 --wt-cache-size-mb 2048 --wt-txn-sync none`。
- 回归：`optimizer_tests` 288/288、`query_executor_tests` 848/848；受影响 TCK
  子集（`expressions/existentialSubqueries`、`expressions/pattern`、`clauses/match`、
  `clauses/match-where`、`tests/tck/features-eugraph`）643 scenarios，
  634 passed，9 个既有 property-ownership/show-indexes 失败。

### 8. 未覆盖 / 后续

- 多 edge label、多跳 EXISTS、带 edge property/filter 的 EXISTS 仍走普通
  SemiJoin；
- 统计信息 后做成本化并评估首命中较晚的数据分布；
- Q1 的重复 endpoint probe memo 已实现（见 §5）；目标 label 成员缓存、VLE top-N
  等后续性能项记入 [优化器路线图](../../../development/optimizer-roadmap.md)；
- Q2 的 `__fwd_*` 内部列宽度收敛记入 extraction 拆分（Q2 本身 1.7ms，不是性能问题）；
- 相关执行细节（批量 probe、label 批查）属于后续性能项，不改变本文的边界。
