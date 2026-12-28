# VLE 方向/锚点、length-only 路径物化与 c9 早停

> 状态：当前设计。
> 本文内容：VLE 方向/锚点的 Cascades 规则化、命名路径的拓扑化与路径节点谓词下推、c9 order-driven early stop（case study）。

## VLE 方向/锚点的 Cascades 规则化

> OR 谓词拆分组合、path/edge 反转与统计属于后续能力。
> 相关：[slots.md](../optimizer/slots.md)、[module-responsibilities.md](../module-responsibilities.md)。

### 1. 问题

"从哪一端开始走可变长路径"是**访问路径选择**，不是逻辑语义，也不是 lowering 细节。
当前实现处在一个尴尬位置：

- binder 把方向写进 `BoundVarLenExpandOp.direction`；
- 2026-09 的 physical lowering 曾把 VLE 反向重写、直接替换整棵子树，丢掉了已经下推的
  源侧谓词（short-6 从 1 行变 3,055,774 行，c9 从 1.7s 变 25.7s），该重写已删除；
- c12 由 `SplitVarlenOrByIndexRule` 这条宏规则救回：它自己拼 `UnionAll`、自己选索引、
  自己用 `cost_cardinality_hint` 造成本。它能跑，但**不可组合**：
  - 不能和 join 顺序、allow-set 剪枝、前缀/range probe 等规则组合；
  - `logical_exprs.size() == 1` 的单表达式门禁很脆弱；
  - 成本是规则局部约定，LogProp 看不到选择性；
  - 反向分支必须再套一个 `Project` 还原列序，而 `Project` 的 local cost 是整份输出
    基数，纯方向候选在 CBO 里**永远不划算**（不是方向贵，是 Project 替方向买单）。

结论：需要把"方向 + 锚点"作为一等的 Cascades 决策：逻辑等价候选、descriptor、统一
LogProp 成本、physical 只 lowering。

### 2. 不变量

| # | 不变量 | 说明 |
|---|---|---|
| I1 | 无 path/edge 输出时，VLE 结果多重集与遍历方向无关 | 每条路径反转得到双射；因此同一 group 内 forward/reverse 候选的 `LogProp.cardinality` 必须相同，否则 group 共享 LogProp 的成本会互相污染 |
| I2 | 逻辑输出 schema 固定为 binder 列序 `[src, dst, ...]` | 方向只决定 child 提供哪一端、新引入哪一端；父算子的列引用不因方向改变 |
| I3 | 方向/锚点是 optimizer descriptor，physical 只按 descriptor lowering | `anchor_at_destination` 由规则设置；physical 不重新判断方向，也不替换子树 |
| I4 | 反向候选只能替换"无源侧谓词/索引的 plain 单 label LabelScan" | 源侧谓词/索引留在 VLE 之上或原 child 中，结构上杜绝 short-6 丢谓词 |
| I5 | 谓词不丢 | 当前实现 的构造保留完整父 `Filter`（即使 anchor child 已消费同一谓词）；不靠"谓词被消费"来省 Filter |

当前实现 不覆盖：`path_variable`、`edge_variable`、`prev_edge_var`、`bound_edge_list`、
`shortestPath` / `allShortestPaths`。这些一律不产候选，forward 计划逐字不变。

### 3. 设计

#### 3.1 descriptor

`BoundVarLenExpandOp` 增加一个 optimizer-owned 字段（参与 clone/eq/hash）：

```cpp
/// true: 该表达式描述同一 pattern 的"反向遍历"——规则交换 src/dst 变量与 slot，
/// direction 写反向后的遍历方向。因此 src_variable 是锚点（pattern destination，
/// 由 child 绑定），dst_variable 是到达端（pattern source）；dst_label_ids 是到达端
/// label 过滤。逻辑输出仍是 binder 列序（physical 输出 [reached, anchor]）。
/// 由 GenerateVarLenDestination* 规则设置，physical 只读；forward 候选恒为 false。
bool anchor_at_destination = false;
```

- 反向候选的 `src_variable`/`dst_variable` **是遍历语义**：src = 锚点、dst = 到达端；
  这与既有 `FilterPushdown` 等规则"child 绑定 src、dst 是新引入列"的假设一致，
  因此源侧谓词不会被错误下推到锚点子树（short-6 类问题的结构防线）。
- `dst_label_ids` 在反向候选里是**到达端**（pattern source）的 label；锚点 label 由
  child 的 label scan / index scan 约束。
- `src_column_index`/`dst_column_index` 保留 binder 值作为元数据；输出列序由
  physical lowering 按 binder schema 构造（[reached, anchor]），不依赖这两个字段，
  避免 join 右侧的列偏移 remap 与交换索引冲突。

#### 3.2 成本模型（方向无关 + 锚点比例）

目标：forward 估计**逐字不变**，反向与 forward 共享同一份"总路径数"，只在锚点
选择性上缩放；不需要规则自带 hint、不需要 in-degree 统计。

```text
E_paths = |pattern_src_label| × Σ_h avgdeg^h        // 沿用现有公式，h 上限 4
output  = E_paths × (input.card / |anchor_label|)   // anchor = child 提供的那一端
```

- forward：`|pattern_src| = |anchor| = child 的 label 数`，化简即
  `input.card × Σ avgdeg^h`，与今天逐字一致；
- 反向、整表 anchor：`input.card = |dst label|` → `output = E_paths`，与 forward 相同；
- 反向、index probe anchor：`input.card = probe rows` → `output = E_paths × 选择率`；
- `avgdeg` 取 `catalog.getAvgOutDegree(edge_label)`（pattern 方向的每源平均度）；
  缺失时用 `Σ edge_count / |pattern_src_label|`；再缺省 `kDefaultAvgOutDegree`。
  反向不需要 in-degree：总路径数方向无关，缩放只乘锚点比例。

实现：把 `deriveVarLenExpand` 与 `deriveCandidateCardinality` 里两份 VLE 估计合并为
`LogPropDeriver::estimateVarLenRows(op, input_card)`；`cost_cardinality_hint` 仍优先
（兼容既有 OR split 候选），但新规则不再设置 hint。

VLE 的 local cost 保持 `output` 不变：方向差异全部由 anchor child 的访问路径成本体现
（小锚点端更便宜）。`input.card` 启动项留到后续阶段，用同机 A/B 决定，不先拍常数。

#### 3.3 规则集（小组件，可组合）

| 规则 | 层级 | 产出 | 不做什么 |
|---|---|---|---|
| `GenerateVarLenDestinationAnchor` | exploration，VLE group | `VLE(anchor_at_destination=true, child=LabelScan(dst label))`，输出列序不变 | 不选索引、不算成本、不碰父谓词；对 `anchor_at_destination=true` 的表达式不再产出（防递归） |
| `GenerateVarLenDestinationProbe` | exploration，Filter group | `Filter(原谓词) → VLE(anchor_at_destination=true) ← 新 group [Filter(dst 侧可下推谓词) → LabelScan(dst)]` | 索引/前缀/range 由既有 `GenerateIndexScanRule` 在 anchor group 内独立选择；父 Filter 完整保留（I5） |
| `ImplVarLenExpand` | 实现 | 按 descriptor 产出物理候选 | 不判断方向 |
| `SplitVarlenOrByIndex` | 保留在当前实现 | OR 专用 union 候选 | 单表达式门禁改为"定位唯一 forward VLE"；后续能力 重组 |
| `PruneVarlenOrFilters` | 保留 | allow-set 剪枝候选 | 同上 |
| `PushVarlenPathNodeFilter` | exploration，Filter group | `VLE(path_node_predicate=..., path_topology_only=true)`，消费顶层 `ALL(nodes(path))` Filter | 资格由 `extractVarlenPathNodeFilter` 判定；不解析执行策略、不直接读存储 |

组合性：

- anchor child 是一个**普通 group**：label scan、index scan、prefix/range probe、
  Filter 都在里面长出来；方向规则只做等价重写 + descriptor；
- access-path 规则（`GenerateIndexScanRule` / `ResolveIndexProbeRule`）不需要知道 VLE
  的存在；
- 新候选与 forward 候选同属一个 VLE group，CBO 按 child 访问路径成本比较；
- 与 join 顺序、allow-set 剪枝、TopN 等规则互不影响：它们仍作用在自己的 group。

#### 3.4 physical lowering

`plan_expand_operators.cpp` 的 VLE 分支新增 anchored 路径：

- 要求 child schema 恰好是 `[src_variable]`（单锚点列，反向候选的 src 就是 pattern
  destination），否则 fail-fast；
- 输出 schema 按 binder 列序 `[dst_variable, src_variable]` = `[reached(pattern src),
  anchor(pattern dst)]`（当前实现 无 path/edge），layout 按 binder slot 发布；
- 遍历方向直接用 descriptor 的 `direction`（规则已写入反向后的值），physical 不再反转；
- 到达端 label 过滤用 `dst_label_ids`（反向候选里它就是 pattern source label）；
- `VarLenExpandPhysicalOp` 增加 `anchored_output` 参数：现有装配是
  `[child..., reached]`，anchored 模式按 `[reached, child(anchor)]` 写两列；0-hop 恒等
  路径两边都写 anchor 自身。路径/edge 列在 当前实现 不出现。

EXPLAIN 显示 `VarLenExpand(src=<pattern dst>, dst=<pattern src>, direction=<反向>,
dstLabels=[<pattern src label>], anchor=dst)`，形状即反向标记；父算子的列引用不变。

#### 3.5 可观测性 / 回退

- `EUGRAPH_VLE_REVERSE_OFF=1`：同二进制关闭两个方向候选（`condition()` 读取，A/B 用）；
- EXPLAIN：`anchor=dst` + 反转 direction + anchor child 的 `IndexScan/LabelScan`；
- `EUGRAPH_CBO_TRACE=1`：两个候选的 out_card/local/total 可见；
- 候选不选 / 开关关闭时，计划与 main 逐字一致；写计划与 RBO 路径不注入候选
  （`memo.commuteSafe()` 守卫）。读查询若 CBO 没有 winner、退回 RBO，可能选中同一
  group 内的等价反向候选——它同样可执行、结果一致（见 §8 验证）。

### 4. 边界与拒绝条件

两个规则共享同一份 eligibility（`optimizer/analysis/varlen_direction.*`）：

- VLE 的 child group 只有 1 个表达式，且是 **plain 单 label LabelScan**
  （`!index_scan && !index_scan_values && index_id == 0 && index_prop_ids.empty()`）；
- `dst_label_ids.size() == 1`、`!dst_label_missing`；
- `edge_variable` / `path_variable` / `prev_edge_var` 为空、`!bound_edge_list`、
  `!path_handled_by_varlen`；
- `!shortest_path && !all_shortest_paths`；
- `src_variable != dst_variable`，`src_slot_id` / `dst_slot_id` 有效；
- `src_filter_index_id == 0 && dst_filter_index_id == 0`（allow-set 语义不参与）；
- `cost_cardinality_hint < 0`（avoid 与既有 hinted 候选混用）；
- `memo.commuteSafe()`（写计划/共享锚点 comprehension 走 RBO，不注入候选）。

Probe 规则额外要求：Filter 的 top-level AND 合取中至少有一个
`dst.prop <op> literal`（可反向书写），把可下推的 dst 侧合取**重建**成 anchor child 的
`Filter`（ColumnRef 指向 anchor 的本地 0 列，slot 身份不变），父 Filter 保留原谓词。

### 5. 实现范围

| 能力 | 当前状态 |
|---|---|
| 方向感知成本、canonical 输出列序、anchor/probe exploration 规则、gate 与运行时开关 | 已实现；源侧 plain label scan、目的端单 label 的 VLE 才产候选 |
| OR 谓词拆分、path/edge 反转、shortestPath 锚点、join/correlated 锚点、统计/直方图启动项 | 后续能力；每项独立设计、A/B 与语义对照后再合入 |

候选不改变 forward 的 LogProp/local cost；新候选未胜出时 21 条 LDBC EXPLAIN 逐字不变。

### 6. 影响面 / 兼容性 / 回滚

- **外部兼容面**：不触碰 Bolt / KV 编码 / grammar / TCK 基线；Cypher 语义不变（I1）；
- **计划面**：forward 的 LogProp 与 local cost 数学上不变；新增候选只影响满足
  eligibility 的 VLE（源侧 plain label scan、目的端单 label），以 21 条 LDBC + 29 条
  EXPLAIN 逐字 diff 验证；
- **跨层字段**：`anchor_at_destination` 必须同步 `cloneBoundLogicalOperator`、
  `operator_eq/hash`、requirements/PE、lowering、explain，并加 clone 回归
  （AGENTS §5.3）；
- **回滚**：`EUGRAPH_VLE_REVERSE_OFF` 运行时关闭；单 commit revert；RBO/写计划不受影响。

### 7. 被否证的替代方案

1. **反向候选 + `Project` 还原列序（最小改法）**：CBO 给 Project 记 `input_card`
   （= VLE 输出基数），forward 没有这个 Project；即使方向本身更便宜，候选也永远输。
   实测/推演见 §1 与 `all_fwd`（208 ms vs 63 ms 的真实方向收益在成本模型里体现不出来）。
2. **保留 physical lowering 反向重写**：会替换子树、丢源侧谓词/索引（short-6、c9），
   属于计划形状决策，禁止放在 physical。
3. **规则自带 `cost_cardinality_hint` 的宏规则**：不可组合、成本不可解释；后续阶段退役
   OR split 的 hint。
4. **只做无索引目的 label 全扫描反向（不做 canonical 输出）**：Project 成本问题同上，
   候选永远不划算；必须先把列序成本问题解决。

### 8. 验证

- 计划：21 条 LDBC 在候选未胜出时 EXPLAIN 逐字不变；c12 warm 145–150 ms、4 行；
  `mon_fwd` 型 252→≤70 ms；short-6 1 行；边界形状不产候选；
- 语义：21 条 LDBC 与 neo4j 逐行对照；受影响 TCK 子集通过；
- 回退：`EUGRAPH_VLE_REVERSE_OFF` 恢复原计划；写计划/共享锚点 comprehension 不注入候选。

### 9. 相关设计

- [slots.md](../optimizer/slots.md)：VLE 输出列与 slot 布局契约；
- [module-responsibilities.md](../module-responsibilities.md)：方向/锚点归属 optimizer，
  physical 只 lowering；
- 反向重写被移除的历史决策：见 Git 历史。

## 命名路径的拓扑化与路径节点谓词下推

`MATCH p = ...` 的命名路径变量如果只被 `length(p)`，或只被安全布尔 quantifier 的
`nodes(p)` 列表观察，完整 `PathValue`（逐路径加载每个顶点/边对象及其属性）是不必要的。normalization
`AnnotateVarlenPathTopologyNormalization` 在完整遍历计划后，当且仅当该路径变量的
**全部直接表达式引用**都是 `length(p)` 的参数或安全布尔 quantifier over
`nodes(p)` / `nodes(p)[slice]`（loop var 只通过属性/id 读取；quantifier 结果为
Boolean，vertex 不逃逸），且没有被相关子计划通过 `CorrelatedSource`/correlation
注入时，写 optimizer-owned
`BoundVarLenExpandOp.path_topology_only = true`；字段参与 clone/eq/hash。

- physical lowering 据此把 path 列类型从 `PATH` 改为 `PATH_TOPOLOGY`，并把
  descriptor 传给 `VarLenExpandPhysicalOp`；
- VLE 直接从 DFS 栈构造 `PathTopology`（只含 id/edges，不调用 `loadEdge`/
  `loadVertex`），`length()` 同时接受 `PathValue` 与 `PathTopology`；
- 路径被返回、`nodes(p)`/`relationships(p)` 作为结果逃逸、排序键、labels/label
  cast、pattern comprehension 或相关子计划观察时保持完整 `PathValue`，不改变语义；
- 安全 quantifier 的 loop var 属性访问由 evaluator 的按需 vertex-data prefetch
  提供：`ExpressionEvaluator::prefetch` 只为确实访问路径节点属性的
  `PATH_TOPOLOGY` 列加载 vertex data；仅 `length(p)`/identity 使用不触发加载；
- named path 在单 VLE 上由 VLE 自己组装路径；binder 为路径生成的匿名
  `__anon_edge_*` 列表列带有 `edge_variable_internal=true`，如果没有表达式/
  相关子计划/`__edge_unique` 观察，也置 `edge_list_unused=true`，physical 跳过
  逐边加载并保留未使用列，EXPLAIN 显示 `edgeList=skipped`；
- EXPLAIN/PROFILE 显示 `pathTopology=1`；`EUGRAPH_VLE_PATH_TOPOLOGY_OFF`
  （非空）可关闭该优化做同二进制 A/B；
- 计划遍历不完整（写算子/CALL 等未枚举字段）时保守回退完整 `PathValue`。

### 路径节点属性谓词下推

`MATCH path = ... WHERE ALL(n IN nodes(path)[1..-1] WHERE n.prop <op> constant)`
（#36 第一阶段）即使路径满足上述拓扑化条件，让 Filter 在每个 path 上构建
`nodes(path)` 并预取顶点属性，在 SF10 的 5M 路径级别仍然很贵。该形状按以下
optimizer 归属实现：

- **optimizer/analysis** `extractVarlenPathNodeFilter` 只读提取事实：VLE 已
  `path_topology_only`，Filter 谓词恰好是 `ALL`，列表是直接的 `nodes(path)` 或
  精确 `nodes(path)[1..-1]`，loop var 只读属性/id，且 `where` 不引用其他列；
  返回 `where` 的独立副本、loop column index 与 scope（all / intermediate）；
- **optimizer/rules** `PushVarlenPathNodeFilterRule` 在 Filter 的同一个 group 产出
  等价候选：克隆 VLE，写入 optimizer-owned descriptor
  `path_node_predicate` / `path_node_loop_column` /
  `path_node_intermediate_only`，移除 Filter；`cost_cardinality_hint` 取原 Filter
  group 的 LogProp cardinality，由 CBO 与原 Filter 候选比较，不在 physical 选策略；
- **physical VLE** 只消费 descriptor：对每个 distinct 节点加载
  VertexValue（labels/properties）并缓存一次谓词结果，在 DFS 扩展时剪掉不满足
  `ALL` 的分支；`[1..-1]` 只检查真正的中间节点，`nodes(path)` 还检查起点/终点。
  EXPLAIN/PROFILE 显示 `pathFilter=1`（配合 `pathTopology=1`）；无 Filter 残留；
- 规则未选中或 `EUGRAPH_VLE_PATH_NODE_FILTER_OFF`（非空）时，原 Filter 保留，
  拓扑化 quantifier 继续通过 evaluator 的按需 prefetch 正确执行，只是更慢；
- 第一阶段的边界：只支持直接 `ALL`、直接 `nodes(path)` / `nodes(path)[1..-1]`、
  不引用外部列、不含易变（volatile）函数、Filter 无其他残余合取；
  `prune_unique_endpoints`、anchored/shortest path 形状不产候选。`#38` 的
  pattern predicate（`EXISTS`）仍走原路径，不在本阶段扩大。
- SF10 实测（AMD Ryzen 7 5825U，release server，两份 SF10 数据拷贝，
  `--compute-threads 8 --storage-io-threads 4 --wt-cache-size-mb 2048 --wt-txn-sync none`，
  3 warmup + 10 轮交替顺序，查询使用 `PROFILE`）：#36 的 `pathFilter` off
  min/p50 为 **32.47s / 33.44s**，on 为 **7.98s / 8.09s**；两侧结果行一致，
  `RETURN count(*)` 同为 5,011,522；on 侧冷首查 17.33s。历史完整 `PathValue`
  基线（#407）为 389.2s。

### 路径节点模式谓词恒真剪枝（#38 第二阶段）

`ALL(p IN nodes(path)[1..-1] WHERE <pattern predicate>)` 里的 pattern predicate
（`EXISTS((p)-[:R]-())` 等）在 binder 中会被
`hoistQuantifierPatternPredicates` 提升为相关 `PatternComprehensionApply`：
Filter 谓词变成 `size(lc) = size(nodes(path))`，右侧是
`Aggregate(collect(true)) -> Filter(size(inner_lc) > 0) -> Apply(Unwind(nodes(path)), pattern)`。
该 Apply 把 `path` 作为相关变量注入，导致 VLE 无法 `pathTopology`；同时每个路径节点
都要执行一次 pattern 检查。

当 VLE 路径本身保证每个被枚举节点都满足该 pattern 时，整个 Filter/Apply 是无条件
恒真的。该剪枝按以下归属实现：

- **optimizer/analysis** `proveVarlenPathPatternQuantifierTautology` 只读证明：
  Filter 是顶层合取中的 `size(lc) = size(nodes(path))`，子节点是上述 hoisted shape；
  VLE 是 forward 单 VLE、`path_handled_by_varlen`、非 shortest/anchored/bound-edge-list；
  pattern 是单条固定长度 relationship，无节点/边属性或节点 label 约束，另一端点未被
  外层绑定；VLE 的显式 edge label 集被 pattern 标签集覆盖（pattern 无类型时任意路径边
  均可）；
  - `nodes(path)` 全节点要求 `min_hops >= 1`（0-hop 路径只有锚点，不保证有边）；
  - `nodes(path)[1..-1]` 允许 `min_hops >= 0`（0-hop 时切片为空，`ALL` 为空列表）；
  - pattern 无向时任意 VLE 方向成立；pattern 有向时仅中间节点切片 + 有向 VLE 成立
    （中间节点沿路径既有入边也有出边）；全节点或有向 pattern + 无向 VLE 回退；
  - 所有路径节点/slot/内部 list 列都用 `SlotId` 校验，不按变量名/标签名/查询文本/固定 id
    判断。
- **optimizer/normalization** `PruneVarlenPathPatternQuantifierNormalization` 在 memo
  前做确定性剪枝：用完整 `PlanRefIndex` 的 slot 级引用计数确认被删的内部 list 列只有
  该合取一个消费者；删除该顶层合取，若没有残余 predicate 则把
  `Filter(Apply(left,right))` 替换为 `Apply.left`，否则保留
  `Filter(residual) -> Apply.left`。随后 `AnnotateVarlenPathTopology` 重新计算路径需求，
  只有剩余引用安全时 VLE 才切到 `PathTopology`；path 被返回或被其他表达式观察时保持
  完整 `PathValue`。该剪枝是无条件语义等价，不产生 CBO 候选，也不在 physical 判断。
- **回退**：`WITH *`/`WITH DISTINCT *` 等会显式投影内部 list 列的计划因 slot 引用计数
  不为 1 而保留原计划；标签不被 VLE 覆盖、全节点 0-hop、有向 pattern + 无向 VLE、
  pattern 带节点/边约束、另一端点已绑定、PlanRefIndex 不完整等形状全部回退。
  `EUGRAPH_VLE_PATH_PATTERN_QUANTIFIER_OFF`（非空）可强制关闭该剪枝做同二进制 A/B；
- 生效计划不再有该 Filter/PatternComprehensionApply，EXPLAIN/PROFILE 显示
  `pathTopology=1`（`path` 只剩 `length()` 消费者时）。
- 验证（2026-12-23，AMD Ryzen 7 5825U，16 逻辑核，powersave 模式，release server，
  `--compute-threads 8 --storage-io-threads 4 --wt-cache-size-mb 2048 --wt-txn-sync none`）：
  - SF10 #38 原句 vs 等价无过滤句，plain query、3 warmup + 10 轮交错：原句
    min/p50 **6.296s / 6.429s**，等价句 **6.218s / 6.442s**；两侧 10 行一致，
    `RETURN count(*)` 同为 5,011,522；#428 记录的优化前原句为 **>180s cap**。
  - SF1（`default` 库，id 8599）同一 binary 的 on/off 单次对照（off 用
    `EUGRAPH_VLE_PATH_PATTERN_QUANTIFIER_OFF=1`；off 单次约 90s，未做多轮交错）：
    on 0.281s（另一次 0.284s）、等价句 0.277s，off 89.734s；10 行一致。
  - 回归：`optimizer_tests` 288/288、`query_executor_tests` 843/843、受影响 TCK
    子集 1503 scenarios（1494 passed，9 个既有 property-ownership/show-indexes 失败）。

## 唯一 endpoint 需求（DISTINCT 聚合）

`MATCH (p1)-[:KNOWS*2..4]->(p2) RETURN count(DISTINCT p2)` 这类查询只消费
endpoint 集合，不观察 path/edge；同一输入行内到达同一 endpoint 的多条路径对
DISTINCT 聚合不可见。optimizer/analysis 的 `analyzeVarlenEndpointPrune` 产出只读
资格 fact：VLE 是 bounded `min_hops >= 1`、`2 <= max_hops <= 64`、无
shortestPath/bound-edge-list/prev-edge/OR-filter/inline edge-property-filter 的
普通遍历，path/edge 输出没有表达式/相关子计划引用，且这些重复遍历行（只差
path/edge 列）只经过**确定性、保持行数**的算子链（`Projection` / `Filter` /
`Expand`）到达第一个 `Aggregate`；该 Aggregate 的所有聚合都是 DISTINCT、group
key/aggregate 参数不含 volatile 函数。`count(DISTINCT c)` 的上游先做 LIKES Expand
的形状（例如 SF10 #18/#19）因此可以直接在 VLE 内去重，不再把重复路径放大到下游。
直接 child 的旧形状等价于中间链为空。中间链出现 `LIMIT`/`SKIP`/`TopN`/`Sort`/
`Join`/`Apply`/`Distinct`/非 DISTINCT 聚合、volatile 表达式、path/edge 引用，或
`PlanRefIndex.complete=false` 时拒绝。normalization
`AnnotateVarlenEndpointPruneNormalization` 只消费该 fact 并写 optimizer-owned
`BoundVarLenExpandOp.prune_unique_endpoints = true`；字段参与 clone/eq/hash。

- physical VLE 对每个输入行输出每个可达 endpoint 一次，使用 per-node
  full-expand-depth 状态保留 relationship-uniqueness（不是节点 visited set）；
  路径/edge 列虽然仍在 schema 中，但在该需求下不可观察，保持未物化；
- `max_hops` 有界是该 pruning 状态的前提；`count(*)`、链上非 DISTINCT 聚合、
  per-hop `length(path)`、group-by path 等会观察路径多重性或路径列的查询保持全路径
  枚举；
- EXPLAIN/PROFILE 显示 `endpointPrune=1`；`EUGRAPH_VLE_ENDPOINT_PRUNE_OFF`（非空）
  可关闭该 descriptor 做同二进制 A/B；
- 该裁剪只删除“同一输入行、同一 endpoint 的 path-only 重复行”，不跨输入行去重，
  因此 `MATCH (p1)-[:KNOWS*2]->(p2) RETURN p1.id, count(DISTINCT p2)` 仍按锚点
  保留 endpoint 唯一性。

### 验证（链式 endpoint prune，#18/#19）

2026-12-24，AMD Ryzen 7 5825U（16 逻辑核，powersave），release server，
`--compute-threads 8 --storage-io-threads 4 --wt-cache-size-mb 2048
--wt-txn-sync none`；on/off 使用同一二进制和两份独立的 SF10 数据拷贝，3 轮
warmup + 5 轮 on/off 交错：

| 查询 | on min / p50 | off min / p50 | min 加速比 | 结果（两侧/Neo4j） |
|---|---:|---:|---:|---:|
| #18 `count(DISTINCT c)` after KNOWS*1..2 + LIKES | **12.223s / 12.552s** | 47.152s / 47.633s | **3.86×** | 537020 |
| #19 同形（KNOWS*2） | **12.199s / 12.926s** | 47.320s / 48.775s | **3.88×** | 535286 |

- on 侧 EXPLAIN/PROFILE：`endpointPrune=1`；#18 VLE rows 28854、下游 Expand rows
  13033897、Aggregate self 3.49s；#19 VLE rows 28528、Expand rows 12965151、
  Aggregate self 3.37s；off 侧无 `endpointPrune=1`，VLE 分别枚举 76022/74567 条路径；
- 结果与 #412 同机 Neo4j 历史基线（#18 537020 / 11.3055s，#19 535286 / 11.5056s）
  一致，on 侧为 Neo4j 的约 1.08× / 1.06×；feature 期望值 537021/535287 比两引擎实际
  大 1（#410 已记录，未修改查询/期望值）；
- 回归：`optimizer_tests` 290/290、`query_executor_tests` 857/857；
  受影响 TCK 子集（`clauses/match`、`expressions/aggregation`、
  `useCases/countingSubgraphMatches`、`tests/tck/features-eugraph`）595 scenarios
  / 2631 steps，586 passed、9 failed；9 个失败均为既有 property-ownership /
  show-indexes 失败，与本轮 #431 基线一致。

## 根输入源点邻接批量预取（#430）

`MATCH (c1:Comment)-[:REPLY_OF*1..5]->(c2:Comment) RETURN count(*)` 这类普通 VLE
枚举从 label scan 接收大量根输入行；旧执行路径对每个根 source 单独调用一次
`scanEdges`（cursor/IO dispatch 固定成本随源点数线性增长），而子节点邻接已经有
`scanEdgesBatch` 预取。VLE 现在对 read-only 语句的普通枚举路径增加根源点邻接
批量预取：

- 仅当语句 `PlanContext::read_only` 为真、存在 source 列、且不是
  `prune_unique_endpoints`/anchored/`dst_bound`/`edge_list_bound`/prev-edge/
  source/destination OR-filter/`path_node_predicate` 等复杂形状时启用；写计划
  保持逐源点扫描，避免提前预取跨越写语句的读窗口；
- 按输入行窗口收集唯一、有效的根 `VertexId`（默认窗口
  `EUGRAPH_VLE_ROOT_PREFETCH_ROWS=256`），用现有 `scanEdgesBatch` 按原 label/
  direction 填充 `adjacency_cache`，并批量 `preloadDstLabels`；仅当窗口内有效源行
  多于 1 时才执行批量预取，单源窗口回退逐源点扫描以避免批处理固定成本；随后逐行
  DFS 从同一 cache 取邻接，保持每个源点的边顺序、路径多重性和输出顺序；
- 预取窗口有界，避免下游早停（例如 LIMIT）迫使整个 label-scan chunk 提前读取；
  批量扫描只改变访问调度，不改变计划形状、访问路径选择、join 或物化边界，也不做
  跨语句/跨查询缓存或结果预计算；`adjacency_cache` 仍随 VLE operator/语句销毁；
- `EUGRAPH_VLE_ROOT_PREFETCH_OFF`（非空）强制回退逐源点 `scanEdges` 做同二进制
  A/B；EXPLAIN/PROFILE 显示 `rootPrefetch=1`，PROFILE 附带
  `rootBatches`/`rootSources` 计数；
- 验证（2026-12-23，AMD Ryzen 7 5825U，powersave，release server，8 compute /
  4 storage IO / 2 GiB WT cache / `--wt-txn-sync none`；测量开始时 CPU scaling
  ~65%、load ~2.6）：
  - SF10 #29 同二进制 on/off：warmup 各一次 `PROFILE`，随后 plain 实测
    **on 89.478s / off 193.972s**（约 2.17×），两边结果都是
    `count(*)=15,736,278`；
  - PROFILE（warmup）on：VLE self **87.292s**，`wtSearchNear=23,949,473`、
    `wtSearch=6,787,648`、`ioDispatches=2,256,745`，`rootPrefetch=1`、
    `rootBatches=85,413`、`rootSources=21,865,475`；off：VLE self **199.009s**、
    `ioDispatches=30,737,121`，`wtSearchNear`/`wtSearch` 不变；
  - 回归：`optimizer_tests` 288/288、`query_executor_tests` 855/855；受影响 TCK
    子集 643 scenarios（634 passed，9 个既有 property-ownership/show-indexes 失败）。
- 标准 LDBC SNB Interactive 21 条的 SF0.1/SF1（on/off/Neo4j）与 SF10（on/Neo4j）
  回归检查见 [SF0.1](../../../benchmark/ldbc-snb-sf0.1-comparison.md)、
  [SF1](../../../benchmark/ldbc-snb-sf1-comparison.md)、
  [SF10](../../../benchmark/ldbc-snb-sf10-comparison.md)；单源守卫后该 21 条只有
  `short-2` 实际执行预取（SF10 profile `rootSources=10`），其余 VLE 查询
  `rootBatches=0`，on/off 差异在噪声内。
### 分组 endpoint DISTINCT 的冗余消除（#431）

endpoint-pruned VLE 的每个 `(anchor, endpoint)` 对已经唯一；若 Aggregate 的 group
key 通过 PUBLIC unique index 唯一确定一侧 VLE 变量，并且该 unique index 的列由
`required` 属性或声明的主键保证非空，则同一组内另一侧变量也不再重复，
`count(DISTINCT other_side)` 等价于 `count(other_side)`。
只读判定由 `optimizer/analysis/varlen_endpoint_distinct.*` 的
`analyzeVarlenEndpointDistinct` 产出 `VarlenEndpointDistinctFact`（哪些 aggregate
item 可以去 DISTINCT）；normalization
`PruneRedundantVarlenEndpointDistinctNormalization` 只消费该 fact 并应用改写，
在 `AnnotateVarlenEndpointPruneNormalization` 之后执行，只处理：

- endpoint-pruned VLE 的直接 Aggregate child；
- VLE 输入是 **plain label scan**（普通 label scan 每个顶点只输出一次；带
  index-value 的 scan 可能因重复值放大输入，不作为唯一性事实）；
- group key 覆盖了源端或目的端标签上某个 PUBLIC unique index 的全部列，且这些列
  非空。这里的 unique index 事实来自 catalog，不按标签名/属性名/固定 id 特判；
- 聚合是 `count(DISTINCT x)`，`x` 是 VLE 的另一侧变量、不是 `internal` 聚合。

不满足任一条件（无唯一索引、索引列可为空且不是主键、group key 未覆盖索引列、
VLE 输入不是 plain label scan、其它聚合/表达式）时完全不改计划。`DISTINCT`
不是被跳过，而是由上述函数依赖 + endpoint pair 唯一性证明为冗余；因此结果保持
相同。EXPLAIN 上可见 Aggregate 从 `count DISTINCT(...)` 变为 `count(...)`，VLE
仍显示 `endpointPrune=1`；`EUGRAPH_VLE_GROUPED_DISTINCT_OFF`（非空）可关闭该
normalization 做同二进制 A/B。

### 验证（#431）

- SF1 #14 同二进制 on/off（`EUGRAPH_VLE_GROUPED_DISTINCT_OFF` 切换；3 warmup +
  5 轮交错）：on min/p50 **7.417s / 7.455s**、off min/p50 **13.052s / 13.237s**，
  on/off 为 **1.76× / 1.78×**；两侧 10 行完全一致。单次 PROFILE：on wall 8.89s、
  Aggregate self 1.83s、`queryMemPeak=4.04MB`；off wall 12.13s、Aggregate self
  6.39s、`queryMemPeak=571.32MB`。on 计划 `Aggregate(aggs=[count(p2)])`，off
  计划 `aggs=[count DISTINCT(p2)]`；两侧 VLE 均为 `endpointPrune=1`。
- SF0.1 21 条 on/off：21/21 结果行数一致；complex-14 25.35/26.94ms vs
  24.98/27.13ms（噪声内），其余查询差异在噪声/亚毫秒级。
- SF10 #14 单次 PROFILE on（off 基线见 #431：>600s、2.7GB distinct-set spill）：
  wall **271.17s**，VLE rows **111,805,934**；VLE self 63.15s、
  ProjectionExtract self 127.27s、Aggregate self 80.73s；`queryMemPeak=28.12MB`，
  `spillPeakBytes=0`。>600s DNF 已消除，但 VLE/PE/Aggregate 仍是后续优化对象。
- 定向回归：`VarLenExpandGroupedDistinctPrunesUniqueGroupKey` 覆盖重复同名顶点
  （group by `id` 必须触发，group by `name` 不得触发）、VLE endpoint prune、
  on/off 结果逐行一致；normalization 单测覆盖无索引/非主键/非唯一输入/非 count
  等回退。
- 全量回归：`optimizer_tests` **289/289**、`query_executor_tests` **856/856**
  （2026-12-23）。
- 受影响 TCK 子集（`clauses/match`、`expressions/aggregation`、
  `useCases/countingSubgraphMatches`、`tests/tck/features-eugraph`）595 scenarios：
  **586 passed**，9 个既有 property-ownership/show-indexes 失败。

## c9 order-driven early stop（case study）

> #378 ordered probe join / 早停）；阶段 4 的 21 条回归与 benchmark 已在 main 验证。
> **默认 benchmark schema 不创建** `(creationDate DESC, id ASC)` 联合索引：
> c9 默认仍走旧计划（SF1 825.68ms）；显式创建后同一构建为 17.23ms
>（对 neo4j 30.12×；同二进制 A/B 826.29 → 17.50ms，约 47×），SF0.1 47.14 → 5.56ms
>（5.06×）。该索引是可选优化，见 §13。
> 关联：[order-topn.md](order-topn.md) §9.1.2、
>
> 这是计划级改动：改变访问路径/join/早停，必须走 **Memo rule + candidate + cost**，
> 不能作为 post-hoc descriptor。

> **2026-12-11 更新**：索引方向（ASC/DESC）设计已确定，见
> [index-access.md](index-access.md)。c9 order-driven 采用**正向混合索引**
> `(creationDate DESC, id ASC)` + full-order streaming TopN；不再需要 reverse cursor
> 或 partial-order TopN 的 tie 特判。索引能力在一个独立的索引 PR 完成；
> CBO/order provider 与 c9 order-driven 的 friend lookup/rule/cost 在后续阶段。本文中 reverse
> cursor/partial-order 的路径保留为历史备选，不是当前计划。

### 1. 目标与非目标

**目标**：让 c9 不再扫描 916k 条 `HAS_CREATOR` 边。利用
`Message.creationDate` 的有序索引，按 `(creationDate DESC, id ASC)` 流式产出；
对每条 message 查 creator 是否在 friend 集合中；凑够 TopN 的 `limit+offset` 就提前停。

**非目标**：

- 不做 producer 扩展的 raw scan 运行时边界（已评估 no-go：共享 producer 在 key 物化之后）；
- 不做动态属性读（a3）、复合 key 的 runtime 边界（a7）、通用 dynamic-filter（a8）；
- 不按 query 文本/query id/personId 特判；
- 不在 physical 里根据形状决定访问路径；所有选择由 CBO 的候选 + cost 产生。

### 2. 当前基线（SF1）

c9 现有计划（运行时边界 v1 ON）：

```text
IndexScan(Person.id)
  → VarLenExpand(KNOWS 1..2)
  → Aggregate(collect DISTINCT friend)
  → Unwind(friends)
  → Expand(HAS_CREATOR, IN)
  → Filter(message.creationDate < maxDate)
  → ProjectionExtract / LateMaterialize
  → TopN(creationDate DESC, id ASC, limit=20)
```

执行层优化/运行时边界 profile：

| 算子 | rows/规模 | self |
|---|---:|---:|
| `Expand(HAS_CREATOR)` | 916k 边；120,248 行（date filter 后） | 810ms |
| `ProjectionExtract`（两个） | 120,248 → 11,353 | 294ms |
| TopN | 20 | 6.66ms |
| VarLenExpand(KNOWS) | — | 2.25ms |
| c9 整体（运行时边界 ON） | 20 行 | ~0.81s（OFF ~1.08s） |

运行时边界 的运行时边界只把 Expand 输出 120,248 → 11,353，**916k 边扫描没有减少**；
c9 order-driven 要解决的是这 916k。

### 3. 只读数据准备

环境：SF1 `eugraph-data-sf1-fix`，personId=933，maxDate=1289908800000；
`Message` 上已有 `idx_Message_creationDate`（ASC）。查询用
`collect(DISTINCT friend)` 复刻 c9 的 friend 集合。

| 指标 | 数值 |
|---|---:|
| 不同 friend 数 | **2,089** |
| top20 第 20 条的 creationDate（B） | **1,289,899,854,684** |
| top20 第 20 条的 message.id | 687,197,580,066 |
| global `creationDate < maxDate` | 400,091 |
| global `[B, maxDate)` | **110** |
| global `creationDate = B` | 1 |
| friend messages `[B, maxDate)`（distinct message） | **20** |
| friend messages `creationDate = B` | 1 |

也就是说：**按 creationDate 倒序只需检查 110 条全局 message，就能覆盖 friend 的 top20**
（当前 Expand 扫 916k 条）。每条候选 message 再做一次 `HAS_CREATOR` creator probe +
friend hash 判定，约 110 次 probe。

复现查询（示意）：

```cypher
MATCH (root:Person {id:933})-[:KNOWS*1..2]-(friend:Person)
WHERE NOT (friend = root)
WITH collect(DISTINCT friend) AS friends
UNWIND friends AS friend
MATCH (friend)<-[:HAS_CREATOR]-(message:Message)
WHERE message.creationDate < $maxDate
RETURN message.creationDate, message.id
ORDER BY message.creationDate DESC, message.id ASC
LIMIT 20;
```

以及全局计数：

```cypher
MATCH (m:Message)
WHERE m.creationDate >= $B AND m.creationDate < $maxDate
RETURN count(*);
```

> 该 110 是数据相关的；SF0.1、不同 person 和不同 maxDate 需要重新测量。它是
> **可行性证据**，不是成本常量。必须配合 cost/fallback，不能假设所有 c9 实例都这样。

### 4. 候选计划

```text
TopN(keys=[creationDate DESC, id ASC], limit=20, offset=0, streaming/early stop)
  ← Lookup/SemiJoin: message --HAS_CREATOR--> creator
       creator ∈ friend_set（hash）
       friend 输出 = creator（c9 RETURN 需要 friend 字段）
    ← IndexScan(Message, ordered by (creationDate DESC, id ASC), range: creationDate < maxDate)
```

- friend_set：仍然来自 c9 的 VLE + `collect(DISTINCT friend)`（2,089），构建 hash；
- 查询侧使用**正向** `(creationDate DESC, id ASC)` 混合方向索引（索引方向设计见
  [index-access.md](index-access.md)），正向扫描即产出完整顺序；
- 对每个候选 message，查其 `HAS_CREATOR` creator；若 creator 在 friend_set：
  - 把 message + creator 送入 TopN；creator 即 c9 的 friend；
  - 否则丢弃；
- TopN 的排序键就是索引顺序，因此可以用 **streaming TopN**（index-ordered 的 `input_ordered` 的
  Skip+Limit），凑够 `limit+offset` 条通过 lookup 的行后就停止拉取；
- Limit 停止 → lookup/索引扫描取消；不需要扫完 110 条之后的日期；
- `creationDate < maxDate` 作为索引 range；`id ASC` 由复合索引/索引 order key 提供；
- 结果与现有 c9 逐行一致：message 唯一的 creator；friend 是 creator；20 行。

#### 4.1 tie / 第二排序键

采用 `(creationDate DESC, id ASC)` 混合方向索引时，`id ASC` 是索引的显式第二分量，
正向扫描即完整顺序，streaming TopN 不需要 tie 特判。

只有 `creationDate` 单 key 索引（或没有混合方向索引）时才是历史备选：TopN 需要
heap + first-key boundary，扫到 `date < boundary` 并保留边界 tie；该路径不再作为
c9 order-driven 的主方案。本 阶段 0 数据在 B 上只有 1 条 message，tie 风险小，但不能依赖数据分布。

### 5. 前置条件与机制归属

#### 5.1 有序索引：index direction + order provider

索引层先支持逐 accessor `ASC/DESC`（[index-access.md](index-access.md)）；
`(creationDate DESC, id ASC)` 是一个**正向**索引，不需要 reverse cursor。

优化器阶段（**已实现**，见 index-access.md §11.3）：

- `indexProvidedOrder` 读取 accessor 方向，`PhysProp.order_keys`/`provided_order`
  能表达 `(creationDate DESC, id ASC)`（已实现，收敛为 analysis 单实现）；
- streaming Sort/TopN 的 `input_ordered` candidate 能在 cost 0 下选中（已实现，
  方向匹配时计划无 Sort/heap TopN）；
- 复合索引允许“第一个非等值分量 range + 后续分量只提供顺序”（已实现，
  c9 的 `creationDate < maxDate` + 混合 order 形状可被选中）；
- 若索引不可用/未选，回退现有 Expand 计划（保留）。

**验证（2026-12-12，SF1）**：c9 的扫描访问形状
`MATCH (m:Message) WHERE m.creationDate < 1289908800000 RETURN m.creationDate, m.id
 ORDER BY m.creationDate DESC, m.id ASC LIMIT 20`
计划为 `Limit → IndexScan(idx_Message_creationDate_id, directions=[DESC, ASC],
mode=range)`，无 Sort/heap TopN；`EUGRAPH_INDEX_ORDER_OFF=1` 时回退 `TopN`，
两者 20 行逐行一致。后续工作仍需把 friend lookup 接进 candidate/cost 才能减少
`HAS_CREATOR` 扫描。

#### 5.2 CBO：rule + candidate + cost

这是新的计划形状（有序 message 索引 + friend lookup + streaming TopN），不是
descriptor。需要在 Memo 里：

- 由规则产生候选：`TopN(sort on message.creationDate) over Expand(HAS_CREATOR) over
  friend set` 的替代，`message` 侧走有序索引，creator 侧做 lookup/semi-join；
- 由 cost 比较现有 Expand 计划与候选；
- cost 需要 friend coverage / message 日期分布（统计信息，或先启发式 + 回退）；
- 规则不得按 query 文本/personId/query id；只按 logical shape + index/stat 事实。

#### 5.3 执行层

- `IndexScanPhysicalOp` 的有序扫描（DESC/复合 order）；
- friend hash / lookup join：message → `HAS_CREATOR` → creator；输出 creator 作为 friend；
- streaming TopN 的 Skip+Limit/早停；Limit 取消上游；
- profile/explain 标记（例如 `order=index`、lookup 的 rows/probes）；
- 纯读计划才能取消；写计划不启用。

### 6. 成本模型（候选）

设：

- `friend_coverage = friend-authored messages / total messages`（在日期范围内）；
- 需要 `limit+offset` 条通过 friend 的 message；
- 期望扫描候选 ≈ `(limit+offset) / friend_coverage`；
- 加 creator probe 成本、friend hash 构建、TopN 成本；
- 与现有 Expand 的 916k 边/属性读成本比较。

在 SF1 数据上，110 candidates / 20 friend matches 的覆盖很高；但其他 person/日期范围
可能覆盖率低，候选扫描会退化。因此：

- cost 必须能回退到现有 Expand 计划；
- 没有统计时用保守启发式（例如仅当 friend coverage 下界足够高/候选上限有界才选）；
- 不能把 SF1 的 110 写成常量。

统计信息落地后，friend coverage / 日期直方图可以让 cost 更准；c9 order-driven 的实现可以在 统计信息接入之前
先用启发式 + 回退，但必须有可观测的 fallback。

### 7. 实施阶段

1. **当前实现：索引方向（独立索引 PR）**
   - DDL/metadata/编码/builder/scan/physical 的方向支持（单 PR）；
   - 重建 SF1/SF0.1 索引；测试 equality/range/prefix/composite/mixed；
   - 该 PR 不接 CBO，DESC 索引由 guard 跳过。
2. **后续方向：CBO order/rule/cost**
   - ~~方向感知 provided order + 移除 guard~~（已完成，索引方向后续 PR）；
   - 规则产生候选（有序 message 索引 + friend lookup）；cost 比较；
   - 不按 query 文本；fallback；EXPLAIN 显示候选选择原因；
   - 测试：c9 形状选择候选/不选；低覆盖率回退。
3. **后续方向：c9 order-driven 物理/规则**
   - 正向混合索引的 streaming TopN；friend hash/lookup join；creator 输出；
   - 早停/取消；profile/explain；
   - 测试：结果一致、maxDate、limit/offset、提前停。
4. **阶段 4：验证**
   - SF1/SF0.1 c9 21 条语义对照；A/B；
   - fallback 强制（例如 env/保守 cost）；
   - 全量 optimizer/executor/TCK；
   - 同机 A/B，记录 min/p50、候选扫描行数、probe 数。

### 8. 风险、回退与验收

**风险**：

- 数据相关：110 只对 SF1 person 933；其他 person/日期范围可能退化；
- 索引方向是新的存储/index 能力，影响面大（独立索引 PR）；
- tie/第二 key 的正确性由显式 `id ASC` 索引分量解决；
- friend 输出需要 creator lookup，不能只做 semi-join 丢列；
- 取消/早停与写计划/副作用；
- cost 依赖统计，统计信息接入之前需要保守回退；
- c9 的 `collect(DISTINCT friend)` 子计划成本仍在；friend 2,089 的 hash 内存小。

**回退**：

- CBO 不选候选 → 现有 Expand 计划；
- 提供强制回退开关（例如 `EUGRAPH_C9_INDEX_EARLY_STOP_OFF=1`）用于 A/B/生产回退；
- 若索引 DESC 不可用/索引缺失，候选不产生。

**验收**：

- c9 20 行与现有结果逐行一致；21/21 LDBC；
- 候选计划 EXPLAIN 可见、profile 有 candidate rows/probes/early-stop 标记；
- 同机 A/B：c9 明显下降；低覆盖率 shape 回退不慢于现有计划；
- 没有 query 文本/ID 特判；没有 physical 形状决策；
- 无 fallback 时结果正确。

### 9. 未决问题

- 索引方向 PR 的落地/重新导入排期；
- c9 的 friend coverage 在其他 person/SF0.1 的分布；
- lookup join 的物理形态（IndexProbeJoin / SemiJoin+lookup / 新算子）；
- cost 在 统计信息接入前的最小可行启发式；
- `id ASC` tie 的处理（复合索引 vs 扫描 tie 日期）；
- 是否能把 friend set 的构建与 message 索引扫描并行/流水；
- c9 之外还有哪些 `TopN over Expand + ordered property` 形状可复用。

### 10. 混合索引 DDL（索引 PR 合并后）

```sql
CREATE INDEX idx_Message_creationDate_id FOR (n:Message)
  ON (n.creationDate DESC, n.id ASC);
```

### 11. 复现命令

SF1 服务（8 compute / 4 IO / 2048MB WT cache）：

```bash
./build/release/eugraph-server --data-dir /home/dodo/code/fuck/eugraph-data-sf1-fix \
  --bolt-port 7688 --web-port 0 --thrift-port 9091 \
  --compute-threads 8 --storage-io-threads 4 --wt-cache-size-mb 2048 --wt-txn-sync none
```

关键查询见 §3；c9 本体见
`ldbc_snb_interactive_v1_impls/cypher/queries/interactive-complex-9.cypher`，
参数 personId=933、maxDate=1289908800000。

### 13. 实现说明

**规则**：`optimizer/rules/logical/generate_ordered_probe.cpp`
（`GenerateOrderedProbeJoinRule`，pattern = Sort）。

- 匹配形状：`Sort(top_n, limit) ← Filter(range/equality on expand.dst.prop) ← Expand(src,dst)`；
  要求所有谓词都落在同一个属性上、可被单个探针表达，且无未消费谓词；
- 按**方向**选索引：在目标 label 上找第一个 accessor 与谓词属性相同的索引，并检查
  `indexAccessorOrder`（等值前缀之后）是否覆盖 `ORDER BY` 的全部 key——因此
  若存在 `(creationDate DESC, id ASC)` 会被选中，单纯 ASC 索引不会；
- 产出 `BoundIndexProbeJoinOp`：anchor = Expand 的完整左子树（friend 集合，来自
  `collect(DISTINCT friend)`/`UNWIND`），probe = 目标 label 的有序索引 + 反向边一步；
  物理 lowering 复用 `IndexProbeJoin` → `HashJoin(build=friend, probe=有序扫描 + creator 探测)`，
  `Limit` 直接取消上游扫描（早停），不需要新物理算子；
- 探针 descriptor 新增 `target_slot_id`，`findPhysProp` 据此声明 probe 侧 provided order，
  流式 Sort 候选才能命中；
- 语义：原 `Expand(friend→message)` 与其反向“扫 message、探 creator、与 friend 集合 join”
  产生相同的 `(message, friend)` 多重集；HAS_CREATOR 多重性由探针枚举全部 creator 保证，
  不依赖唯一性元数据。`id ASC` 是索引显式第二分量，tie 不需要特判。
- 成本：沿用 `IndexProbeJoin` 成本（build×1.1 + probe 基数；probe 基数 = 目标 label 数量 ×
  范围选择性 × 边平均度）。**尚未实现 friend-coverage/日期直方图启发式**：低覆盖率实例
  可能因估计偏高而回退到旧 Expand 计划（保守但正确）；该启发式留在 后续统计阶段。
- 回退开关：`EUGRAPH_ORDERED_PROBE_OFF=1` 关闭该候选（与旧计划同结果）。
- 联合索引的可选性：`Message(creationDate DESC, id ASC)` **不随 benchmark schema
  `pre_statements` 创建**（已从 `ldbc-sf01-composite.schema.json` 移除）；需要 c9 早停时
  显式执行 `CREATE INDEX idx_Message_creationDate_id FOR (n:Message) ON (n.creationDate DESC, n.id ASC)`。
  默认 benchmark c9 仍走旧 Expand/TopN：SF1 825.68 vs neo4j 530.68ms、SF0.1 47.14 vs
  27.86ms；创建该索引后同一构建/数据目录为 SF1 17.23ms（30.12×）、SF0.1 5.56ms（5.06×）。
- 验证（本机 Release，SF1 重导数据）：
  - c9 20 行与旧计划逐行一致；同机同二进制交错 A/B（15 轮 min，关/开 `EUGRAPH_ORDERED_PROBE_OFF`，
    索引存在）：**SF1 826.29ms → 17.50ms（约 47x）**，**SF0.1 48.58ms → 5.52ms（约 8.8x）**；
    同轮其余 20 条查询比值 0.86–1.13、绝对差均在亚毫秒/1ms 量级（噪声内），行数全部一致；
  - 默认 benchmark（不建该索引）SF1 21 条 4500.69 vs 3175.51ms（1.42×），SF0.1 21 条
    337.62 vs 327.58ms（1.03×）；c9 分别 825.68/530.68ms（慢 1.56×）与
    47.14/27.86ms（慢 1.69×）；
  - SF1 21/21、SF0.1 21/21 语义一致（neo4j-sf1 / neo4j-local）；
  - `optimizer_tests` 237、`index_e2e_tests` 104（+1 opt-in skip）、`query_executor_tests` 762；
  - 规则单测覆盖：方向匹配时产出候选、反向/无 limit 窗口时拒绝；probe descriptor 的
    `target_slot_id` 参与 memo 身份与 clone。
- 未做/后续：统计信息接入后的成本精化与显式 profile 标记；阶段 4 的全量 TCK/ASan 与
  SF1/SF0.1 双规模 A/B 报告（本记录已有 c9 单查询证据）。

### 12. 结论

基线数据支持 c9 order-driven 的可行性：**110 条 message + 110 次 creator probe** 可替代
**916k 条 HAS_CREATOR 边**。但它是计划级改动，依赖索引 DESC/复合 order、CBO rule+cost、
friend lookup join 和 streaming TopN/早停；必须先做 index-ordered scan 扩展与 cost/fallback，再实现。
在实现前，不改变任何现有计划或行为。
