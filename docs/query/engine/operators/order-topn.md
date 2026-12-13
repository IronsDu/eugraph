# TopN 与有序扫描

> 状态：当前（合并文档）。最后核验：2026-12-13，main `07c82af9`。
> 本页由该主题此前的多篇设计记录合并而成；历史推导见 Git 历史与相关 PR。
> 各节保留原设计记录的日期/状态；当前状态以页首“当前”与代码为准。
> 本页内容：Top-N 算子（ORDER BY + LIMIT）、Index-ordered scan / 流式有序扫描。


## Top-N 算子（ORDER BY + LIMIT）

> 状态：2026-12-13，**已实装并合并**（TopN #366/#372、boundary capability #373）。
> 相关代码：`src/query/optimizer/normalization/plan_normalizations.cpp`（决策）、
> `src/query/planner/logical_plan/operator/bound_sort_op.hpp`（`top_n` 标注）、
> `src/query/physical_plan/operator/topn_physical_op.*`（算子）、
> `src/query/physical_plan/planner/plan_projection_operators.cpp`（lowering）。

### 1. 目标与非目标

**目标**：`ORDER BY ... LIMIT n`（可带常量 `SKIP`）不再走「全量 Sort 物化 + LIMIT 截断」，
而是 lowering 成有界 `TopN` 算子：流式维护容量 `LIMIT+SKIP` 的 max-heap，只保留可能进入结果
窗口的候选行，最后排序并输出 `[SKIP, SKIP+LIMIT)`。同时把 `LIMIT`/`SKIP` 节点吸收进
Top-N，EXPLAIN 里不再出现无意义的 `Limit(Sort(...))` 组合。

**非目标**：

- 不做索引序扫描（`ORDER BY age LIMIT n` 借索引避免排序，属 access path，另立规则）；
- 不做统计信息驱动的「limit 很大时回退全排序」启发式（DuckDB `TopNHeap::CanOptimize` 依赖
  基数估计；本仓库统计信息是 P3 待办）；
- 不做运行时动态 filter 下推（DuckDB 把 Top-N 边界值推进 scan，需要跨层 descriptor）；
- 不融合 `DISTINCT`/聚合/非常量 LIMIT；
- 不新增逻辑算子 `BoundTopNOp`（见 §2 归属说明）。

### 2. 归属判定

- **目标**：为 ORDER BY + LIMIT 提供有界物化与有界排序的执行路径。
- **改变了什么**：物理计划形状（`Limit/Skip` 被吸收，`Sort` → `TopN`）、执行路径
  （Sort 全量 partial_sort → 有界 heap）、物化边界（只保留 top-N 候选所引用的 chunk）；
  逻辑树形状不变，只在 LIMIT/SKIP 与 Sort 上增加标注。
- **归属层**：`optimizer/normalization` 的 `AnnotateTopNNormalization` 在 CBO 之前把常量
  窗口写到 `BoundSortOp::top_n`，并在对应 `Limit`/`Skip` 上置 `absorbed_by_top_n`；
  `optimizer/framework` 负责这些标注的克隆/等价性/哈希/基数；`physical_plan` 只读标注
  实例化 `TopNPhysicalOp`，并跳过被吸收的 `Limit`/`Skip`。逻辑节点本身保留：LIMIT 边界
  LateMaterialize 和 FilterPushdown 屏障仍依赖它们。
- **上游决策/标注**：`QueryOptimizer::optimize()` 的 normalization pipeline 在
  `memo_.copyIn()` 之前运行，因此 CBO 搜索空间、`ChosenPlan` 克隆以及 RBO 的
  `plan.root = memo_.copyOut(...)` 看到的都是带标注的逻辑树；`planBound`/`planChosen`
  两条物理规划路径不需要各自再判断。
- **为什么不放其他层**：
  - physical 不允许根据逻辑形状自行选择执行路径（AGENTS §5.1.2）；
  - Cascades 变换规则在 `Limit` 分组上无法跨过中间的 `Project` 分组去改写孙子的
    `Sort`（候选只能引用已有 child group），要支持就得引入新的 logical Top-N 变体并
    波及所有 visitor/克隆/Memo/等价性分析；
  - 本融合没有需要 CBO 代价比较的替代方案，DuckDB 的 `TopN::Optimize` 同样是无条件
    树重写而不是探索候选。本仓库对应的“CBO 前固定 pipeline”就是 normalization，
    与 `JoinConditionNormalization` 等同类。
- **新增的跨层字段**：`BoundSortOp::top_n` 是 normalization 产出的计划形状标注，
  与 `BoundLabelScanOp::index_*`、`BoundExpandOp::probe_bound_dst` 同属 descriptor
  模式。已同步 clone/`operator_eq`/`operator_hash`/`log_prop`，并有 clone 回归测试。
- **Filter 下推屏障**：`Limit` 节点保留，仍是 `FilterPushdownRule` 的屏障；另外
  `canPushThroughPredicate()` 对带 `top_n` 的 `Sort` 也显式返回 false——否则一旦将来
  移除 `Limit` 节点，`Filter(TopN)` → `TopN(Filter)` 会改变结果。非融合 Sort 保持
  原有可穿透行为。

### 3. 计划形状与生效条件

normalization 识别（bound logical tree）：

```text
Limit[constant L > 0]
  Skip?[constant O >= 0]
    Project*            // 仅行保持的 Project 链
      Sort(X)
```

normalization 后的逻辑树（节点保留，带标注）：

```text
Limit(absorbed_by_top_n=true)
  Skip?(absorbed_by_top_n=true)
    Project*
      Sort(top_n={capacity=L+O, offset=O}, X)
```

物理 lowering：

```text
Project*
  TopN(keys, limit=L, skip=O)
    X
```

条件（全部满足才融合）：

- `LIMIT` 是编译期常量且 `> 0`；
- 可选 `SKIP` 是常量且 `>= 0`（`capacity = L + O`，饱和加法）；
- Limit 与 Sort 之间只有 `BoundProjectOp`（binder 的排序/投影顺序：非聚合路径是
  `Sort→Project`，聚合路径是 `Project→Sort`，两者都可识别）；
- Sort 至少有一个 key。

回退（保持原行为）：

| 情况 | 原因 |
|---|---|
| `LIMIT $n` / `LIMIT` 表达式 | 规划期无预算，保留 Sort + runtime limit hint |
| `LIMIT 0` | 保留 Limit 的副作用 drain 语义（现有 `LimitZero*` 契约） |
| `DISTINCT` 位于 LIMIT 与 Sort 之间 | top(k) 行不等于前 k 个 distinct 行 |
| `SKIP` 非常量 | 无法确定 capacity |
| `EUGRAPH_TOPN_OFF=1` | 观测/回滚开关；测试用它驱动 Sort 回退路径 |

### 4. 执行算法

`TopNPhysicalOp::executeChunk()`：

1. 容量 `capacity = limit + offset`，`std::vector<Candidate>` 作为 max-heap；
   `Candidate = {shared_ptr<DataChunk>, row, keys}`。
2. 逐 chunk 求 sort key（与 Sort 相同的 `ExpressionEvaluator` + `prefetch`），逐行与堆顶
   （最差候选）比较：堆未满直接入堆；已满时仅当严格更优才替换。键比较统一用
   `cypherCompareValues`，ASC/DESC、多 key、NULLS LAST 与 Sort 完全一致。
3. chunk 以 `shared_ptr` 被候选共享；某个 chunk 的最后一个候选被淘汰时 chunk 随引用释放。
   峰值内存由「当前 top-N 候选涉及的 chunk」决定，而不是整个输入。
4. 输入耗尽后 `std::sort` 候选，丢弃前 `offset` 行，按输出 chunk 容量 1024 逐批 emit。
5. 与 Sort 一样消费完全部输入：写算子（MATCH ... SET ... ORDER BY ... LIMIT）的副作用对
   每一行都执行；取消（cancellation）沿用 `cancellable(child)` 包装。

**并发/语义**：Top-N 是单语句内阻塞算子（和 Sort 一样先消费后产出），不引入共享状态。
`ORDER BY` 键相等的行之间顺序 Cypher 不保证；实现采用「严格更优才替换」，同键保留更早
输入的行（现有 Sort 的 `partial_sort` 本身也不稳定，行为等价）。

### 5. DuckDB 参考与差异

参考 DuckDB：

- DuckDB 参考：`src/optimizer/topn_optimizer.cpp`：`LogicalLimit → LOGICAL_PROJECTION* → LOGICAL_ORDER_BY`
  融合为 `LogicalTopN(orders, limit, offset)`，Projection 链移到 TopN 之上；
  `CanOptimize` 在有基数估计时对「limit 很大」回退全排序。
- DuckDB 参考：`src/common/sort/topn_heap.cpp`：`heap_size = limit + offset` 的有界堆；`TopNEntry` 存
  sort key 索引；`Sink` 逐 chunk 评估 key、只 append 入选行；`Reduce()` 在
  `heap_data` 超过阈值时把候选压缩回 `heap.size()` 行；`Finalize()` 排序后顺序 scan，
  offset 在 `InitializeScan` 阶段跳过。

采纳：有界 heap、`limit+offset` 容量、offset 吸收、消费全部输入、EXPLAIN 可见的独立算子。

差异与理由：

| 点 | DuckDB | 本实现 | 理由 |
|---|---|---|---|
| 计划决策 | optimizer rule + `LogicalTopN` | CBO 前 normalization 树重写 + `Sort.top_n` 标注 | 本决策无 CBO 替代项；Cascades 规则跨不过中间 Project 分组，新增 logical variant 会波及全部 visitor |
| 候选载荷 | 入选行拷贝进 `heap_data`，`Reduce` 压缩 | 候选持有源 chunk 的 `shared_ptr`，淘汰即释放 | 本仓库 payload 可能很宽（LDBC c9 的 friends list）；既有 Sort 注释记录过「替换即拷贝宽行」是主要成本。代价是内存按候选涉及的 chunk 计，而不是精确 k 行 |
| 排序键 | 编码为 order-preserving binary sort key | `Value` + `cypherCompareValues` | 编码需复刻 NULL/temporal/list 的 Cypher 序，风险高于收益 |
| 大 limit | 有基数估计时回退全排序 | 恒融合 | 无统计（P3）；既有路径本来就是 partial_sort，不是回归 |
| LIMIT 1 | `TopOne` 标量 min/max 快路径 | 容量 1 的 heap | 后续可加 |
| 动态 filter | Top-N 边界值下推 scan | 无 | 需要跨层 runtime filter descriptor |

### 6. 可观测性与回退

- 逻辑树：`BoundSortOp::top_n` + `Limit/Skip::absorbed_by_top_n`，有 clone/等价性/哈希
  回归；CBO 基数由 `LogPropDeriver::deriveSort` 按窗口截断，Limit/Skip 本身仍会继续截断。
- EXPLAIN：`TopN(keys=[age DESC, name ASC], limit=2)`；带 SKIP 时追加 `skip=N`。
  单测以此证明新路径生效，并断言 `Sort(`/`Limit(` 不再出现。
- `EUGRAPH_TOPN_OFF=1`：关闭 normalization 融合（规划期读环境变量），用于同二进制
  A/B 与回退。
- 测试覆盖：TopN 与回退路径逐行一致（含 NULL key、limit 大于输入、SKIP）；
  `FilterPushdown` 单测覆盖“Filter 不穿过 TopN”。

### 6.1 同二进制 A/B（时间）

一次性 scratch harness（未提交，方法记录于此）：在 `QueryExecutorTest` fixture 里直接插入
100,000 个 `Person`（`name` 字符串、`id`/`age` int64），同一二进制、同一进程内交替执行：

```cypher
MATCH (n:Person) RETURN n.id AS id ORDER BY n.name DESC, id ASC LIMIT 100
```

- 2 次 warmup/路径，随后 9 轮交错（TopN、Sort+Limit 各一次/轮），取 min/p50；
- `EUGRAPH_TOPN_OFF=1` 切换到 Sort+Limit 路径；其余代码/数据/编译选项相同；
- 机器：16 逻辑核，release 构建，测试进程内数据（不涉及网络/磁盘冷缓存）。

| 路径 | min (ms) | p50 (ms) |
|---|---:|---:|
| TopN | 95.99 | 97.51 |
| Sort + Limit（partial_sort） | 137.67 | 139.19 |

EXPLAIN 形状：

```text
TopN 路径:   Project -> TopN(keys=[n.name DESC, n.id ASC], limit=100) -> ProjectionExtract -> NodeByLabelScan
回退路径:    Limit(100) -> Project -> Sort(keys=[n.name DESC, n.id ASC]) -> ProjectionExtract -> NodeByLabelScan
```

约 30% 时间下降（同一轮次内稳定约 42 ms）；内存收益未单独测量（设计上由候选 chunk 决定，
而不是输入行数）。这不是 LDBC 口径的 benchmark，绝对值不作为对外性能承诺。

### 7. 测试

`tests/test_query_executor.cpp`：

- `OrderByLimitUsesTopN`：计划含 `TopN`、无 `Sort(`/`Limit(`，结果正确；
- `OrderByLimitSkipMatchesSortFallback`：SKIP 折叠 + 与 `EUGRAPH_TOPN_OFF` 路径逐行对比；
- `TopNNullKeysAndLargeLimitMatchFallback`：NULLS LAST、limit > 输入；
- `ParameterizedLimitKeepsSortPath`：非常量 LIMIT 回退 Sort；
- `DistinctOrderByLimitKeepsSortPath`：DISTINCT 不融合；
- `OrderByLimitZeroKeepsLimitPath`：LIMIT 0 保留 Limit；
- `TopNDrainsWriteSideEffects`：Top-N 下方写算子对全部输入生效；
- `AggregateOrderByLimitUsesTopN`：聚合 RETURN（Sort 在 Project 之上）的形状也能融合；
- `TopNLimitBoundaryDeferredOutputMatchesFallback`：LIMIT 边界 LateMaterialize 与 TopN 组合。

`tests/test_optimizer.cpp`：

- `TopNFusionTest.AnnotatesConstantLimitAndSkipOnSort`：标注后的形状 + Memo 克隆保留标注；
- `TopNFusionTest.KeepsParameterizedLimitAndDistinctShapes`：回退形状不被改写；
- `TopNFusionTest.SortTopNWindowCapsLogicalCardinality`：CBO 基数被窗口截断；
- `FilterPushdownTest.FilterAboveTopNNotPushed`：Filter 不穿过带窗口的 Sort。

另有既有回归 `SkipWithOrderBy`、`FilterBoundaryDeferredSortKeyKeepsCorrectTopN` 自动覆盖
Top-N 与 LIMIT 边界延迟物化的交互。

### 8. 后续

1. P3 统计落地后加入 DuckDB 式 `CanOptimize`（limit 占子基数比例过大时回退全排序）；
2. ~~Top-N 边界动态 filter 下推~~ **已实现 v1（P9a，Expand + 第一 key，见 §9）**；后续：scan/IndexScan producer、dynamic-only 属性读、c9 order-driven early stop；
3. order-preserving sort-key 编码 + `TopOne` 快路径；
4. 若后续引入独立 logical Top-N 变体（例如为了多算子融合），可把 `BoundSortOp::top_n`
   与 `absorbed_by_top_n` 迁移到该节点；当前 normalization + 标注已把决策留在 optimizer，
   physical 不再判断形状；LIMIT 节点保留也保证 LateMaterialize/Filter 屏障不需要重写。

### 9. P9(a) 运行时边界值下推（v1：Expand + 第一 sort key）

> 状态：2026-12-10，分支 `perf/topn-dynamic-boundary`。设计目标与取舍见
> [roadmap.md](../optimizer/roadmap.md) §3.2；实现只覆盖 c9/c2 形状。

#### 9.1 形状与归属

```text
TopN(first key = vertex.prop, limit=n, offset=k)   ← optimizer/analysis 产事实
  └─ Filter*                                       ← 仅行保持算子
       └─ Expand(dst = 该 vertex, 已有同属性 pushedPredicate)
```

- analysis：`optimizer/analysis/topn_boundary.*` 只产 `TopNBoundaryPlan`（TopN/producer
  指针、dst slot、property、方向、capacity=limit+offset），不选 winner；
- descriptor：`PlanContext.topn_boundary_by_{sort,producer}` 存
  `TopNBoundaryBinding { state, producer_kind }`（keyed by materialized node）；
  physical lowering 查到 binding 后**先校验 producer_kind**，再接线共享状态；
- capability：`TopKBoundaryRequirement`（静态 first key/dir/capacity）→
  `TopKBoundaryCapabilityResult`（typed producer、dst slot、`PropertyAccess`）→
  `shouldEnforce` policy（v1 只接受 `SharedWithPushedPredicate`）；capability 纯结构/
  访问路径，不混成本/policy；
- producer 身份：`TopKBoundaryProducerRef = std::variant<const BoundExpandOp* /*...*/>`；
  plan 存 `sort_node`/`producer_node`/`producer`，`producerKind()` 由 variant 派生，
  不再有 `kind` + 指针两套真相；新增 producer 时 variant 穷尽性会强制补映射；
- 运行时：TopN 在 heap 满后、每个输入 chunk 结束时发布 `heap.front().keys[0]`；
  Expand 在 `applyPushedPredicate` 的属性读之后，丢弃**严格差于**边界的行
  （DESC: `key < boundary`；ASC: `key > boundary`）。等值保留；NULL/无效边界不剪；
- guard/观测：Expand 侧 `TopNBoundaryState::observe` 统计 seen/rejected；seen≥4096 且
  rejected<1% 时关闭比较（结果不变）；PROFILE 的 Expand/TopN details 显示
  `dynamicBoundarySeen/Rejected/Updates/Disabled`。

#### 9.1.1 机制归属：runtime descriptor，不是 Memo rule/cost

> 结论：本方案符合我们 Cascades 实现的 **post-winner analysis / descriptor →
> physical 只消费** 机制；它不是 Memo 的 rule/candidate/cost 选择，v1 也不需要是。

Cascades 的核心是在 Memo/Group/GroupExpr 上探索等价候选、physical properties、
cost/winner。本方案**不改变计划形状、访问路径、join 算法、物化边界**：TopN 和 Expand
已经由 CBO 选定，运行时边界只把“当前第 k 名的第一 key”告诉 producer，剪掉严格更差的行。
没有候选可比较，也就没有 rule/cost 的落点。

| 决策类型 | 本仓库机制 | 例子 |
|---|---|---|
| 计划形状 / 访问路径 / join / 成本 | Memo rules + candidate + cost/winner | R1 VLE 方向；P9a-4 order-driven early stop；换 scan/index |
| winner 之后、不换计划的执行事实 | optimizer/analysis 产 descriptor，physical 只接线 | `expand_strategy`、`chosen_exists_probes`、`chosen_join_attrs`、`top_n`、本方案的 `TopNBoundaryPlan` |
| 数据依赖的运行时值 | 算子间 runtime contract（共享状态） | `TopNBoundaryState` 的 boundary |

- **静态部分**（配对、方向、capacity、资格）在 `optimizer/analysis/topn_boundary.*`；
  physical lowering 只把共享状态接到 TopN/Expand，不在 physical 里判断形状；
- **运行时部分**（第 k 名 key 的值）天然是数据依赖的，无法作为静态 physical property；
  把它建模成 property 反而要额外传递运行时值；
- 剪枝是单向安全的：只剪严格更差；等值保留、NULL/无效边界不剪、capacity=limit+offset，
  结果集合单调不增，不存在“加了 filter 反而选错计划”的问题（只有每行比较开销，见 9.1.2）。

**必须走 rule/cost 的边界**：任何改变访问路径、join、计划形状或成本的改动，例如
P9a-4 的 c9 order-driven early stop（P8 DESC index-ordered scan + 反向 probe/早停）、
为了利用边界而切换 scan/index，必须作为 Memo 的候选 + 成本比较，不能沿用本节的
post-hoc descriptor。只给**已选定的** producer 加运行时过滤（不换计划）才属于 descriptor。

#### 9.1.2 与“教科书式 Cascades”的差距与采用的做法

v1 是保守的第一个落点；下面的差距不是正确性问题，而是**可组合性/成本/维护性**的后续：

| 差距 | 采用的做法 | 落点 |
|---|---|---|
| 资格判断是 `TopN → Filter* → Expand` 的具体形状匹配，加 producer 会堆 `get_if` 分支 | **a2a 已实现（含 A+B，PR #373）**：`TopKBoundaryRequirement` + `TopKBoundaryCapabilityResult`（typed producer、access）+ `shouldEnforce` policy；analysis 只做 requirement 推导、`Filter*` 传播和 descriptor 构造，producer 检查封装在 capability 里；当前 registry 仅 Expand；a2b 已评估 no-go（见下） | P9a-2a（#373 已合并）/ P9a-2b（no-go） |
| 没有成本/收益门槛；边界几乎不剪时仍有每行比较 | **a5 已实现（#373）**：`observe` 采样 seen/rejected，seen≥4096 且 rejected<1% 关闭比较（结果不变）；PROFILE 暴露 `dynamicBoundarySeen/Rejected/Updates/Disabled`；静态成本估计作为可选后续（当前比较开销有界，guard 已兜底） | P9a-5（已完成）/ 可选静态成本 |
| descriptor 按 materialized 逻辑节点指针索引 | **a6 已实现（#373）**：plan 存 typed `producer` + `sort_node`/`producer_node`；`TopNBoundaryBinding` 带 `producer_kind`，lowering 先校验；单测检查 `sort_node`/`producer_node` 身份；analysis/lowering 共用同一 materialized tree 的不变式写入注释。descriptor 集合变大时再迁 plan-level | P9a-6（已完成） |
| 只剪第一 key；第一 key 等值时后续 key 未利用 | 在 guard/cost 之后做复合 key 的字典序边界；等值必须保留 | P9a-7 |
| 依赖同属性 `pushedPredicate`（共享属性读） | 没有静态谓词时先做预算（属性读成本 vs 剪枝收益），再做 dynamic-only；不要默认全开 | P9a-3 |
| 单协程、共享状态无锁 | 引入 per-query 并行前改成锁/原子或 per-driver 状态，并补并发测试 | 与 P9a-5 一起评审 |
| 单一 Expand producer | a2b 评估 no-go：raw scan 不暴露 key，共享 producer（PE/Filter）在 key 物化之后，收益上限 3–12%；raw scan 需 storage key（a2b-2，T2）或 a4；capability 保留给 key-exposing producer / 通用 dynamic-filter | P9a-2b（no-go）/ P9a-2b-2（storage key）/ P9a-8 |

> **a2b 评估（2026-12-11，SF1）**：scan 型 TopN 的 key 读取者是
> `ProjectionExtract`；raw LabelScan/IndexScan 只输出 VertexRef，storage
> `scanVerticesByIndex*` 只返回 VertexId。PE/Filter 边界在 key 物化之后，最多省
> TopN/Filter 的 3–12%，不能省 PE 属性读（79–88%）。因此 **a2b v1 不做**；
> raw scan 需要 storage 暴露 key（a2b-2，T2）或 a4 的有序索引/早停。
> 详细测量见 [roadmap.md](../optimizer/roadmap.md) §3.2 的 a2b 记录。

**推荐的长期形态**（不是现在就要做）：

```text
TopN requirement: {first_key, direction, capacity}
  └─ 沿 row-preserving 算子传播（Filter；Project 若 key 直通）
       └─ producer.canEnforce(requirement) → {producer, dst_slot, property_access}
            └─ shouldEnforce(policy/cost) → topn_boundary plan
                 └─ physical lowering: 校验 producer_kind + 只接线 runtime state
```

- 只给现有计划加运行时过滤的 producer：继续 analysis + descriptor；
- 需要换访问路径/join/早停才能利用边界的：rule + candidate + cost；
- 两种决策不要混在同一个 analysis 里，否则会重演“在 physical 里做计划选择”的越界。

> **a2a + A+B 落地（2026-12-10，本地 stacked 分支 `perf/topk-boundary-capability`）**：
> capability/`shouldEnforce` 分离，producer 用 typed variant，`TopNBoundaryBinding` 校验
> kind；`observe` 加低剪枝率 guard，PROFILE 显示运行时 seen/rejected/updates/disabled。
> 行为保持：optimizer 230/230、executor 762/762，SF1 c9 仍是 20 行、两个
> `dynamicBoundary=creationDate DESC` 标记；PROFILE Expand seen=108,948/rejected=108,895/
> disabled=0，TopN updates=13。c9 ON/OFF 复测 813.4/1083.4ms（−24.9%），c2 27.6/28.2ms
> （噪声内）。

这些待办已按依赖顺序写入 [roadmap.md](../optimizer/roadmap.md) §3.2
（P9a-2a/2b/3/4/5/6/7/8）。v1 的验收不依赖它们：当前 descriptor 不改变计划，
21/21 语义、同机 A/B、EXPLAIN/开关都已覆盖。

#### 9.2 安全边界

- 只比较第一 key；严格差于第 k 名第一 key 的行不可能进入 top-N；
- `capacity = limit + offset`，边界是第 capacity 名；offset 仍由 TopN 丢弃；
- 单协程执行（TopN 与 Expand 不并行），共享状态无锁；若未来 per-query 并行需重评；
- 低剪枝率 guard：seen≥4096 且 rejected<1% 时关闭比较；只影响是否继续比较，不改变结果；
  PROFILE 的 `dynamicBoundaryDisabled=1` 可观测；
- v1 要求 Expand 已有同属性 `pushedPredicate`（属性读本来就在发生），否则不产候选；
- 拒绝：无 `top_n` / `input_ordered` / 非 property key / 中间有 Project/Aggregate/Join/
  VLE / `probe_bound_dst` / 无或 property 不匹配的 pushed predicate / producer 多处消费 /
  写计划；
- `EUGRAPH_TOPN_BOUNDARY_OFF=1` 关闭分析，计划与旧版逐字一致；EXPLAIN 在 TopN 与
  Expand 上显示 `dynamicBoundary=<property> <ASC|DESC>`。

#### 9.3 实测（SF1 `eugraph-data-sf1-fix`，8/4/2048，warm）

| 查询 | OFF（`EUGRAPH_TOPN_BOUNDARY_OFF=1`） | ON | 结果 |
|---|---:|---:|---|
| c9 | 1094.88 / 1100.23 ms | **819.24 / 834.45 ms（−25.2%）** | 20 行一致 |
| c2（同形状，附带获益） | 31.56 ms | 27.74 ms（噪声内） | 20 行一致 |

c9 PROFILE：Expand 输出 **120,248 → 11,353** 行；两个 PE 294 → 28.6 ms；Expand self
810 → 787 ms（**916k 边扫描/属性读不变**，这是 P3/P6/P8 的范围）。21 条 LDBC spot 中只有
c2/c9 出现 `dynamicBoundary`，其余计划逐字不变。

> 重复复测（VLE 目的标签 cache fast path 合入后，同一二进制/数据）：c9 OFF
> **1122.88/1185.40** → ON **816.43/832.84 ms（min/p50 −27.3%/−29.7%）**；
> 两次测量都落在 −25%~−30%，20 行值一致；21 条 LDBC 与 neo4j 仍 **21/21**。
> 该 fast path 是 R1 的 CI 修复：VLE 每边 `co_await hasDstLabels` 在 cache hit 时也会
> 嵌套 coroutine 帧，2k 边 hub 在 ASan 下栈溢出；改为同步 cache 检查，DFS 的
> "是否继续下探"语义不变。


> A+B（capability/policy 分离 + typed identity + guard/观测）复测：c9 OFF
> **1083.41/1093.60** → ON **813.36/826.19 ms（min/p50 −24.9%/−24.5%）**；
> c2 28.17/29.11 → 27.64/28.82 ms（噪声内）；行值仍一致。PROFILE Expand
> `dynamicBoundarySeen=108,948 / Rejected=108,895 / Disabled=0`，TopN
> `dynamicBoundaryUpdates=13`，证明计数/guard 可观测且未误触发。

#### 9.4 测试

- `tests/test_optimizer.cpp`：`TopNBoundaryAnalysisTest.*`（配对/方向/capacity/8 类拒绝）；
- `tests/test_query_executor.cpp`：`TopNBoundaryStateTest.*`（严格差/等值/NULL）、
  `TopNDynamicBoundaryKeepsResultsAndAttaches`（5000 行跨 chunk、SKIP+LIMIT、ties、多 key、
  小输入、EXPLAIN 标记）。


## Index-ordered scan / 流式有序扫描

> 状态：2026-12-13，**已实装并合并**（P8.1 + P8.2 core，PR #368）。
> P8.3 已把本设计中的 chosen-plan 特判替换为 exact required-property +
> `InputReqdProp`/`FindPhysProp` + required-order context，见
> [physical-properties.md](../optimizer/physical-properties.md)。本文件保留 P8.1/P8.2 首切片记录。
>
> 相关代码：`optimizer/framework/{order_key,cbo,chosen_plan,memo,task,physical_expr,cost_model}.*`、
> `optimizer/rules/physical/impl_rules.cpp`（双 Sort 候选）、
> `optimizer/rules/logical/generate_index_scan.cpp`（IS NOT NULL 全扫描）、
> `physical_plan/planner/{chosen_plan_materialization,plan_projection_operators}.cpp`。

### 1. 目标与非目标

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

### 2. 归属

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

#### P8.2：物理属性搜索（core）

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

#### 无范围谓词：`IS NOT NULL` 的全索引扫描

`Filter(prop IS NOT NULL) -> LabelScan` 且 label 上有**单属性 PUBLIC v2 索引**时，
`applyIndexAccessPaths()` 直接把它改写为全索引扫描（无 lower/upper）。索引本身只包含
非空属性行，因此这既是 access path，也是 ORDER BY prop 的顺序 provider；Filter 可以删除。
这是“无范围谓词但有序 LIMIT”的首个安全切片（不需要 required property 或额外的 null 反扫）。
schema `required=true` 且无 Filter 的全索引扫描仍在后续。

#### 2.1 启用证据（确认不是死代码）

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

#### 为什么不是“在 Sort 分组里放一个有序扫描候选”？

Cascades 等价类中，`GroupExpr` 只能引用 child group；如果把 child group 里的
`IndexScan` 直接复制成 Sort 分组的一个候选，会与 child group 中的同一表达式重复，
`Memo::findDuplicate` 会尝试 merge Sort 分组和 child 分组，形成自引用（Sort 引用 child，
merge 后 child 变成自己），`mergeGroups` 的守卫会拒绝。因此顺序必须作为
**physical property + enforcer 候选** 处理，而不是一个简单的 logical candidate。

### 3. 生效条件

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

### 4. 执行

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

### 4.1 同二进制 A/B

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

### 5. 回退

- `EUGRAPH_INDEX_ORDER_OFF=1`：禁止 `extractChosen` 设置 `input_ordered`；测试用它
  做同二进制 A/B；
- 任何条件不满足：保持原 Sort/TopN 路径；
- RBO fallback：没有 `ChosenPlan`，保持原路径。

### 5.1 回归测试

`tests/test_query_executor.cpp`：

- `OrderedIndexScanEliminatesSortForAscLimit`：单列索引 range + ASC + LIMIT，
  计划无 Sort/TopN，结果正确；
- `OrderedIndexScanKeepsSkipWindow`：SKIP 仍生效；
- `OrderedIndexScanEqualityPrefixSuffix`：复合索引 `(age,name)`、`age = 10 ORDER BY name`；
- `OrderedIndexScanFallsBackWhenOrderDoesNotMatch`：DESC、不同 key、多 key、
  slot 不一致（`a.age` vs `b.age`）都回退 Sort/TopN；
- `OrderedIndexScanSwitchFallsBackToSort`：`EUGRAPH_INDEX_ORDER_OFF=1` 回退且逐行一致；
- `OrderedIndexScanKeepsRboFallback`：RBO 没有 ChosenPlan，保持 Sort/TopN。

### 6. 未完成项（明确记录）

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
