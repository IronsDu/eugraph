# PatternComprehension shared-prefix fork

> 状态：当前（合并文档）。最后核验：2026-12-13，main `07c82af9`。
> 本页由该主题此前的多篇设计记录合并而成；历史推导见 Git 历史与相关 PR。
> 各节保留原设计记录的日期/状态；当前状态以页首“当前”与代码为准。
> 本页内容：共享前缀 fork 设计。


## 共享前缀 fork 设计

Status: **2026-12-02 已实现（optimizer 候选 + fork IR + physical lowering）**；c14 SF1
同机 A/B 与 ≤600 ms 目标仍待 Phase 3 测量（见 §13）。本文是 c14（LDBC complex-14）性能
优化的实施依据，替代“恢复历史短 anchor fork”的方案。历史背景见
历史记录（Git 历史）、
[Issue #338](https://github.com/IronsDu/eugraph/issues/338)。

### 1. 结论

c14 的两个 pattern comprehension 的 right sub-plan 并不只共享
`a <-[:HAS_CREATOR]- comment`；它们共享到 `comment -[:REPLY_OF]-> target`、
`target -[:HAS_CREATOR]-> b` 和端点 `Filter` 之后，差异只剩 target label（Post/Comment）
和常量权重（1.0/0.5）。

因此正确修法是：

- **optimizer/rules/logical** 产出 shared-prefix fork 候选；
- 新增纯结构性的 `BoundPatternComprehensionForkOp`（逻辑 IR 类型，binder 不创建）；
- **physical_plan** 只按 ChosenPlan 实例化 fork，执行 anchor 一次、branch replay；
- **不修改 binder、不新增 slot、不使用 SlotAllocator、不做 post-CBO 重写、不做缓存、不做查询特判。**

共享范围从历史短 anchor（约 110 ms）扩大到端点 Filter 和两条 Expand 之后，是达到
c14 ≤ 600 ms 的必要条件。

### 2. 证据（2026-12-02，main `101f117d`，SF1）

同机 release，SF1 reflink 副本，`compute-threads=8 / storage-io-threads=4 /
wt-cache-size-mb=4096 / wt-txn-sync=none`；warmup 3 + 5 次 × 3 轮：

| 指标 | 值 |
|---|---:|
| c14 min | **859.4 ms** |
| c14 median | **874.8 ms** |
| 结果 | 12 行 |
| neo4j 同轮参考 | 308.7 ms（约 2.8×） |

PROFILE self time（两个 branch 合计）：

| 部分 | self time | 说明 |
|---|---:|---|
| `Filter`（端点谓词） | **295 ms** | 每个候选行重复求值 `startNode(r).id` / `endNode(r).id` |
| `ProjectionExtract` | 162 ms | 逐行属性读（`a.id`/`b.id`/labels） |
| Expand `comment → REPLY_OF target` | 207 ms | 两 branch 各做一遍 |
| Expand `target → b` | 71 ms | 两 branch 各做一遍 |
| Expand `a ← HAS_CREATOR - comment` | 78 ms | 两 branch 各做一遍 |
| `allShortestPaths` | 29 ms | 只做一次 |

结论：

1. 历史短 anchor fork 只覆盖最后 78 ms 中的一半左右，**理论上限约 110 ms**，单独做不够；
2. 真正的重复是 **Filter + 两条 Expand + b 的属性读**；
3. 把这些都放进共享 anchor 后，branch 只剩 label filter、权重和 collect。

### 3. 目标与非目标

#### 目标

- c14 ≤ **~600 ms**（同机、warmup ≥3、≥5 轮 min），12 行结果逐行不变；
- shared-prefix 是 **optimizer 候选**，由 CBO 选择；不改变未匹配计划的形状；
- 规则只做结构等价匹配，不做 query id / label 名 / 关系名特判；
- 不引入 physical 层计划重写。

#### 非目标

- 不做 endpoint-id hoisting（endpoint constant CSE）；如果本设计仍达不到目标，另立设计；
- 不把 `SlotAllocator` 引入 optimizer rules；不新增 slot；
- 不改写 c14 查询文本、期望值、索引或数据；
- 不做跨语句/跨算子缓存；
- 不优化存储布局/单次点读（后续 P6/存储项）。

### 4. 计划形状

c14 当前逻辑形状（简化）：

```text
Apply_weight2
  left: Apply_weight1
          left: base plan（path/rels）
          right: Aggregate(collect)
                   Apply_inner_weight1
                     left: Unwind(rels)
                     right: shared pattern ... target label = Post
  right: Aggregate(collect)
           Apply_inner_weight2
             left: Unwind(rels)
             right: shared pattern ... target label = Comment
```

shared-prefix fork 把它变成：

```text
BoundPatternComprehensionForkOp
  left: base plan（含 r / rels）
  anchor: Unwind(r)
          → CorrelatedVertexProbe(a by r endpoints)
          → a ←[:HAS_CREATOR]- comment
          → comment -[:REPLY_OF]-> target（label 并集/不带 dst label）
          → target -[:HAS_CREATOR]-> b
          → 端点 Filter（a/b 与 r 端点关系）
  branches:
    branch[0]: Filter(target.label == Post)    → Project(1.0) → Aggregate(collect)
    branch[1]: Filter(target.label == Comment) → Project(0.5) → Aggregate(collect)
  outputs: 原 weight1/weight2 的 list slot/type，顺序不变
```

#### 4.1 Fork 契约

- `left` 一次；
- `anchor` 每个 left row/batch 执行一次，结果 spool；
- `branches[i]` 从 spool replay，输出一个 list 列；
- 左行顺序/数量不变；空匹配输出空 list；
- 输出 slot 复用原 Apply 的 list slot，**不新分配 slot**；
- branch 顺序与 `outputs` 一致；
- list 元素顺序必须与原两段 Apply 一致（见 §8 测试）。

#### 4.2 anchor/branch 的边界

- anchor 包含**所有两分支语义相同的部分**：Unwind、probe、`a←comment`、
  `comment→target`（label 并集）、`target→b`、端点 Filter、edge uniqueness；
- branch 只允许包含：
  - target label 过滤；
  - 常量权重 Project；
  - 该 branch 的 `collect` 聚合；
- 如果 branch 还含其他差异（额外 Filter、不同 Expand、不同表达式），规则**不产出候选**。

### 5. 规则：检测与等价性

位置：`src/query/optimizer/rules/logical/pattern_comprehension_shared_prefix.cpp`。

#### 5.1 匹配 side

复用历史 `describeSide` 的形态（见
`git show 8c0306fb^:src/query/optimizer/post_cbo/pattern_comprehension_anchor_share.cpp`）：

- 一个 side = `outer Apply`（right 是 keys=0 的 `collect` Aggregate）+ 该 Aggregate
  下的 `inner Apply`（right 是相关 pattern 树）；
- 两侧 `inner Apply` 的 correlation sources 相同（left slot/name/顺序）；
- 外侧 Apply 的 right 不引用另一侧 Apply 的输出列（只依赖 correlation 的 `r`）；
- 都是只读、无 write；
- 不是 `existence_only` / `size_only_output` 等特殊语义；
- 输出 list slot/type 可一一对应。

#### 5.2 归一化 label 特化

两个 inner right 的直接差异是：

```text
Expand(comment -[:REPLY_OF]-> target, dstLabels={Post})
Expand(comment -[:REPLY_OF]-> target, dstLabels={Comment})
```

规则内部先做等价归一化再比较：

```text
Expand(dstLabels={L})  ≈  Expand(dstLabels=union/all) + Filter(label(target) ∈ L)
```

只有以下条件全部满足才继续：

- 除该 label 约束外，两个 right 的算子序列、slot、表达式、edge uniqueness 完全一致；
- 两个 label 集合可枚举，且 branch filter 可以无歧义构造；
- 共享 prefix 到 `b` 和端点 Filter 之后，branch 只剩 label/权重/collect；
- label 并集不会引入 branch 无法过滤掉的**额外语义**（额外行允许，但必须能被 branch
  filter 丢弃；成本不因此失控）；
- 不存在 target label 之外的 branch 差异。

任何不确定/不支持的算子（IndexJoin 左子树、Call、write、existence-only 等）
→ 不产出候选，保留原计划。

#### 5.3 共享 anchor 的构造

- `Expand` 的 target label 约束改为并集（或去掉 dst label 限制，由 branch filter 收窄）；
- 保留 `edge_uniqueness`、端点 Filter（共享后只执行一次）；
- `target→b` 仍在 anchor 中；
- branch 的 label filter 用 target 变量构造，不新建 slot；
- branch 的权重常量和 collect 用原 branch 的表达式/slot。

#### 5.4 不产出候选的反例

- target label 不同但还有另一个 Expand/Filter 不同；
- 两个 correlation 顺序/left slot 不同；
- outer Apply 的 right 引用了 inner Apply 的输出；
- existence-only/size-only/写入/Union 分支；
- 无法证明 label 并集只增加可被 branch 丢弃的行。

#### 5.5 CBO

- 新增 `PhysicalOpTag::PatternComprehensionFork`；
- `ImplPatternComprehensionForkRule`（`rules/physical`）产出 tag；
- cost = `left` 一次 + `anchor` 一次/批 + `Σ branches` replay；
- 与两个 Apply 的 `2 × anchor + branches` 比较；
- 规则产出候选，CBO 选择；没有统计时用结构守卫 + 保守成本；
- 不允许在 lowering 里强制 fork。

### 6. 物理执行

位置：`src/query/physical_plan/operator/pattern_comprehension_fork_physical_op.{hpp,cpp}`。

- 遍历 `left`，按 batch 切分；
- 每个 batch 执行一次 `anchor`（anchor 是相关子计划，leaf 为 `CorrelatedSource`），
  结果归一化后 spool；
- 每个 branch 从 spool replay，执行 label filter/权重/collect，输出 list 列；
- batch size/spool 上限是执行细节；超预算 fail-fast/回退，不允许静默改变结果；
- 输出布局：left 列 + 每个 branch 一个 list 列，slot 来自 fork outputs；
- EXPLAIN 显示 `PatternComprehensionFork` 及 `branches=N`，不暴露内部缓存细节。

### 7. PE / extraction / explain 职责

- `plan_walk` / `requirement_collection` / `source_types` / PE 遍历 fork 的
  `left`、`anchor`、`branches`；不判断是否共享；
- fork outputs 的 list 类型/slot 由 IR 契约给出，extraction 只推导列；
- explain 只读计划结构；
- physical 不重新推导 label/成本/形状。

### 8. 模块边界与文件清单

| 产物 | 位置 | 归属 | 禁止 |
|---|---|---|---|
| `BoundPatternComprehensionForkOp` | `src/query/planner/logical_plan/operator/bound_pattern_comprehension_fork_op.hpp` | 逻辑 IR 类型（binder 不创建） | 在 binder 产生 fork |
| variant 注册 | `bound_logical_plan_fwd.hpp`（追加末尾） | IR 注册 | 插入中间导致 OptNodeType 位移 |
| 规则 | `src/query/optimizer/rules/logical/pattern_comprehension_shared_prefix.{hpp,cpp}` | optimizer/rules/logical | 在 extraction/physical 里检测 |
| tag/cost/Impl | `optimizer/framework/cost_model.*`、`rules/physical/impl_rules.*` | optimizer | 在 lowering 选 winner |
| memo/clone/hash/equal/child | `optimizer/framework/*` | framework | 写策略 |
| PE/requirements | `optimizer/extraction/*` | extraction | 决定共享 |
| fork physical | `src/query/physical_plan/operator/pattern_comprehension_fork_physical_op.*` | physical | 重新判断形状 |
| lowering | `physical_plan/planner/plan_*` | physical | 只在 `get_if<ForkOp>` 后实例化 |
| EXPLAIN | `physical_plan/explain/*` | explain | 改变计划 |

硬边界：

- binder 不改；
- 不把 SlotAllocator 传给 optimizer rules；
- 不恢复 `optimizer/post_cbo/`；
- 不在 physical 里匹配两个 `PatternComprehensionApply`；
- 不按查询文本/id/label 名进入 fork。

### 9. 实施顺序

#### Phase 0（只读，半天）

- 用 SF1 reflink 副本复测 c14 基线（当前 859.4/874.8 ms，12 行）；
- 用 PROFILE 记录 §2 的 self time；
- 确认 `main` 上两个 side 形状与 historical `describeSide` 一致。

#### Phase 1（IR + 规则 + 成本，2–3 天）

- 新增 fork op、variant 末尾、memo clone/hash/equal/child walker；
- 实现规则 + Impl tag + cost；
- 单测：
  - c14 形态产生 fork；
  - 前缀不同/写入/existence-only/outer 引用 inner → 不产生；
  - clone 不丢 anchor/branches/correlation/outputs；
  - fork 输出 slot 与两 Apply 一致。

#### Phase 2（physical + PE/explain，2–3 天）

- fork physical、spool/replay、输出布局；
- extraction 遍历、PE 列、EXPLAIN；
- 单测：结果逐行一致、空 list、list 顺序、batch 边界、spool 上限回退。

#### Phase 3（性能与回归，1–2 天）

- SF1 同机交错 A/B（main vs 分支，warmup 3 + 5 轮 min），c14 ≤600ms、12 行不变；
- 29 条 EXPLAIN：c14 出现 fork，其余 28 条逐字不变；
- `optimizer_tests`、`query_executor_tests`、ctest、受影响 TCK 子集、check-format；
- 更新本文状态、`roadmap.md` R3、benchmark 表。

基线测试数（main `101f117d`）：optimizer 188/188、query_executor 703/703、
ctest 1750（1749 passed + 1 skipped）；新增测试后数量会增加。

### 10. 验收与回退

- c14 ≤ ~600ms，12 行逐行一致；
- 不引入 post-CBO；不新增 slot；binder 无 diff；
- 28 条非 c14 EXPLAIN 0 diff；
- 规则负例不改变原计划；
- CBO 不选 fork 时行为与当前完全一致（fallback）；
- 若性能不达标：保留规则/cost 证据，先分析 anchor 长度/分支 replay 成本，**不要**在同一 PR 里
  加 binder hoisting 或 physical 特判。

### 11. 已知风险

- **label 并集引入额外行**：必须由 branch filter 全部丢弃；如果额外行占比高，成本可能反超，
  CBO 应不选；
- **list 顺序**：anchor 共享后 branch collect 的行顺序必须与原两段 Apply 一致；
- **spool 内存**：每个 left batch 的 anchor 行数需要预算，超限回退；
- **variant 扩散**：新 IR 类型要接 memo/clone/hash/equal/child walker/PE/explain；
- **规则漏判**：宁可少产出候选，不能产出不等价计划。

### 12. 新会话入口

新会话请先读：

1. `AGENTS.md` §0.2.1 / §5.1.1–§5.1.4 / §5.3 / §5.8；
2. 本文；
3. `Git 历史`（历史与删除原因）；
4. 历史实现（仅参考，不恢复 post-CBO）：
   - `git show 8c0306fb^:src/query/planner/logical_plan/operator/bound_pattern_comprehension_fork_op.hpp`
   - `git show 8c0306fb^:src/query/physical_plan/operator/pattern_comprehension_fork_physical_op.{hpp,cpp}`
   - `git show 8c0306fb^:src/query/optimizer/post_cbo/pattern_comprehension_anchor_share.cpp`

第一轮先给 5 行归属声明 + 文件级计划，再开始实现；不要先恢复短 anchor fork，也不要在
binder/physical 里临时特判。

### 13. 实现记录（2026-12-02）

#### 13.1 落地范围

| 产物 | 位置 |
|---|---|
| `BoundPatternComprehensionForkOp` | `src/query/planner/logical_plan/operator/bound_pattern_comprehension_fork_op.hpp`（variant 末尾追加） |
| 逻辑规则 | `src/query/optimizer/rules/logical/pattern_comprehension_shared_prefix.{hpp,cpp}` |
| Impl tag / cost | `rules/physical/impl_rules.{hpp,cpp}`（`ImplPatternComprehensionForkRule`）、`framework/cost_model.{hpp,cpp}`（`PatternComprehensionFork`） |
| memo/clone/hash/equal/child | `framework/memo.cpp`（N-child `copyIn`/`copyOut`/clone）、`operator_eq.cpp`、`operator_hash.cpp`、`log_prop.cpp`、`opt_rule.{hpp,cpp}` |
| analysis/extraction | `logical_plan_walk.hpp`、`plan_walk.hpp`、`requirement_collector.cpp`、`requirement_collection.cpp`、`slot_refs.cpp`、`plan_refs.cpp`、`expand_strategy.cpp`、`materialization_boundary.cpp` |
| physical | `physical_plan/operator/pattern_comprehension_fork_physical_op.{hpp,cpp}`、`correlated_source_physical_op.*`（spool replay）、`chosen_plan_materialization.cpp`、`plan_projection_operators.cpp` |

规则以 `QueryOptimizer::optimize` 注入的 `FunctionRegistry` 解析 `labels(vertex)`
（不伪造 `FunctionDef`）；fork 候选插入外层 Apply 所在 group，由 CBO 与两段 Apply
比较；physical 只在 `get_if<ForkOp>` 后实例化。

#### 13.2 与设计文字的差异（实现裁决）

1. **共享 Expand 的 dst label 不是并集，而是清空**（§5.3 允许的第二种写法）。
   `BoundExpandOp::dst_label_ids` 是 **AND** 语义（`ExpandPhysicalOp::filterDstLabels`
   要求全部命中），写并集等于要求目标同时具备 Post 与 Comment。实现改为清空该约束，
   由 branch 的 `IN(label, labels(target))` 精确收窄；c14 的 REPLY_OF 目标本就只有
   Post/Comment，不产生额外行。
2. **branch label filter 需要一个 labels 列**：`labels(target)` 由 extraction 在共享
   anchor 的 REPLY_OF Expand 上追加 `LoadVertexLabels` PE 列（内部 slot）。
   fork 自身不分配 slot：输出复用原 inner Apply 的 list slot（§4.1）。
3. **Apply 右侧需求抑制的例外**：`requirement_collection.collectOpReqs` 对
   `PatternComprehensionApply` 右侧整体跳过（避免把 outer 变量标成 whole-object）。
   merged Apply 的右侧含 fork 时，branch 的 `labels(target)` 是真实需求，因此只在
   “右侧子树包含 fork”时继续遍历右侧；其余计划行为不变。
4. **pre-rename 比较顺序**：inner correlation 引用每个 comprehension 自己的 UNWIND
   变量，必须先做 name/slot/scope/column_index 归一化再比较（历史 post-CBO 代码的
   顺序）。column_index 是 binder 的 scope 工件，归一化到 canonical 侧；physical
   lowering 仍按 SlotId 重新解析。
5. **branch labels PE 在 anchor 端点 Filter 之后物化**：`labels(target)` 的 PE 列原本
   在共享 REPLY_OF Expand 处物化（位于端点 Filter 之前，152,440 行），实测 158 ms；
   但消费它的 branch label filter 只处理 Filter 之后的 426 行。实现让
   `computeMaterializationBoundaries` 对 fork 的 anchor/branches 按“非 PC Apply 右侧”
   处理（`pc_statement=false`），使现有 Filter 边界机制把 labels PE 推到锚点顶部：
   该 PE 变为 426 行 / 2.3 ms，c14 min 从 834.3 → **637.6 ms**。
6. **诊断开关**：`EUGRAPH_SHARED_PREFIX_OFF=1` 关闭候选（同二进制 A/B）；
   `EUGRAPH_FORK_SPOOL_MAX_ROWS`（默认 8M）限制单 batch anchor spool，超限 fail-fast。

#### 13.3 规则守卫（不产出候选 → 原计划不变）

- 两侧都必须是 `outer Apply(keys=[] collect) → inner Apply(batch collect) →
  Project(literal weight, batch key) → pattern` 形态；`existence_only` /
  `size_only_output` / 外层 batching / 多输出一律不匹配；
- outer correlation、inner correlation sources、inner batch key 必须一致；
- 归一化后两个 inner driving 子计划（UNWIND）与 inner collect 完全一致；
- pattern 树除**恰好一个** Expand 的 `dst_label_ids` 外必须完全一致；
- 权重 Project 的 literal 只在各 branch 内保留（值可不同），alias/result type 必须
  一致；batch Project item 必须完全一致；
- 两侧 destination label 必须能解析为目录中的名字，`labels(Vertex)` 必须可解析。

#### 13.4 验证

- `optimizer_tests`：189/189（含新增 `MemoTest.PatternComprehensionForkCopyInCopyOut`：
  N-child copyIn/copyOut 恢复 left/anchor/branches 与 descriptor；clone 保留
  outputs/batch，子计划走 memo child groups）。
- `query_executor_tests`：**708/708**（2m09s）。新增：
  - `PatternComprehensionTwoWeightsOverOnePathPrefix`（既有 c14 形态，现在断言
    EXPLAIN 出现 `PatternComprehensionFork(branches=2)`，且共享 REPLY_OF Expand
    不再保留 `dstLabels`；结果 1.0/0.5 不变）；
  - `PatternComprehensionSharedPrefixKeepsListOrder`（2 条路径关系 + 顺序敏感的
    `reduce(w*10+v)`：weight1=[1,0]→10、weight2=[0,1]→1，验证 fork 的 branch 行
    按 batch key 回到正确 left row）；
  - `PatternComprehensionSharedPrefixEmptyBranch`（branch 无匹配 → 空 list，结果 0.0/0.5）；
  - `PatternComprehensionSharedPrefixRejectsOtherDiffs`（第二个 comprehension 多一个
    WHERE 合取 → 规则不产出候选，EXPLAIN 无 fork，结果不变）；
  - `PatternComprehensionForkPhysicalTest.BatchBoundaryAndSpoolReplay`（600 left rows
    跨 256-row batch：anchor 执行 3 次，600 行按 batch key 各回原位）；
  - `PatternComprehensionForkPhysicalTest.SpoolBudgetFailsFast`
    （`EUGRAPH_FORK_SPOOL_MAX_ROWS=1` → 明确报错，不静默改结果）。
- 受影响 TCK 子集（reduce / exists-projection / exists-nested /
  correlated-endpoint-and-size-list-regressions / path）：**36 scenarios / 189 steps 全过**，
  含 “Pattern comprehension in a reduce body is evaluated per element” 与
  “multiple correlated pattern comprehensions in one reduce body”。
- RBO fallback：`EUGRAPH_OPTIMIZER_FORCE_RBO=1` 下同一查询通过 `planBound` 正常返回；
  fork 作为 CBO-only candidate 在纯 RBO 选择中被跳过（`Memo::copyOut`），
  “not chosen” 时保持 binder 计划。
- 同二进制 A/B 开关：`EUGRAPH_SHARED_PREFIX_OFF=1` 关闭候选（诊断用，不改变语义）。

#### 13.5 性能（SF1，2026-12-02）

同机 release、`eugraph-data-sf1`（graph `sf1`）、
`compute-threads=8 / storage-io-threads=4 / wt-cache-size-mb=4096 / wt-txn-sync=none`；
c14 person1Id=933/person2Id=1129，3 轮交错，每轮 warmup 3 + iters 5（ms）：

| 轮次 | fork ON min / median | fork OFF min / median |
|---|---|---|
| 1 | 641.9 / 649.8 | 876.2 / 891.2 |
| 2 | 637.6 / 651.9 | 861.5 / 883.1 |
| 3 | 650.8 / 654.2 | 892.7 / 897.7 |
| **min** | **637.6** | **861.5** |

**增益 −223.9 ms（约 −26% min）；12 行结果与 OFF 逐行完全一致**（`json` 对比相等）。
仍比 ≤600 ms 目标高 37.6 ms（6.3%）。

PROFILE（fork ON + labels 延迟物化，execution 647.5 ms；fork 子树 601.3 ms）：

| 部分 | self | 说明 |
|---|---:|---|
| `a ←[:HAS_CREATOR]- comment` Expand | 41.5 | 旧计划两段合计 ~82；真实重复已消除 |
| `comment -[:REPLY_OF]-> target` Expand | 77.2 | 旧计划两段合计 ~208（各扫一遍 REPLY_OF 边 + label 过滤）；现在只扫一遍 |
| target labels PE（延迟后） | **2.3** | 426 行 / 340 次 label fetch；延迟前为 158 ms（152,440 行） |
| `target -[:HAS_CREATOR]-> b` Expand | 68.2 | 旧两段合计 ~70；目标集合按 label 互斥，非重复工作 |
| `b` 属性 PE | 136.9 | 旧两段合计 ~148；同上 |
| 端点 Filter | 263.9 | prefetch 1,219,520 次 = 旧两段 604,832 + 614,688，**总量完全相同** |
| branch replay + collect | ~1.7 | spool/replay 本身很便宜 |

**归因（关键）**：

1. 两个 branch 的目标集合按 label **互斥**（Post vs Comment），因此端点 Filter /
   `target→b` / `b` PE 的总行数本来就是两段之和：共享前缀不会减少它们的总工作量。
   PROFILE 交叉验证：端点 Filter 的 prefetch 总数两方案都是 1,219,520；b PE 行数
   都是 152,440。
2. 真正被消除的重复只有 label split 之前的 `a←comment` 展开与 REPLY_OF 边扫描
   （合计约 170 ms）；labels PE 若在 Filter 前物化会抵消掉它（158 ms）——这是实现
   中修正的边界决策。
3. 修正后净收益约 240 ms（888 → 647），与 A/B 的 −224 ms 一致。
4. 剩余 647 ms 中端点 Filter 264 ms（41%）最大，其成本是逐行 `startNode(r).id` /
   `endNode(r).id` 的动态属性 prefetch。设计 §3 明确把 endpoint-id hoisting 列为
   non-goal；要达到 ≤600 ms 需要另立设计（预计可再降 150–200 ms）。

**计划不变量**：ON/OFF 对 29 个 LDBC interactive 查询做 EXPLAIN 逐字对比，只有
`interactive-complex-14` 不同；`PatternComprehensionFork` 只出现在 c14 的计划里。

> §14 在其上追加 endpoint-id hoisting，c14 最终 ~390 ms（≤600 ms 目标达成）。

### 14. 后续实现：endpoint-id hoisting（2026-12-03）

§13.5 显示共享前缀完成后仍有 637.6 ms，其中端点 Filter 占 **264 ms**（152,440 行 ×
1,219,520 次 `startNode(r).id` / `endNode(r).id` 动态属性求值）。§3 曾把它列为
non-goal；后续按框架职责拆成三步实现，c14 降到 **~378 ms**。

#### 14.1 归属（analysis → extraction → lowering，均为 CBO 之后）

| 步骤 | 模块 | 职责 | 产物 |
|---|---|---|---|
| 发现 | `optimizer/analysis/endpoint_hoist` | 只读事实：driving UNWIND、pattern source、endpoint 表达式、paired 类型；不发 slot、不改计划 | `EndpointHoistFact` |
| 分配 | `optimizer/extraction/endpoint_hoist_plan` | 决定是否启用（`EUGRAPH_ENDPOINT_HOIST_OFF`）、分配两个 **internal slot**、命名列 | `EndpointHoistPlan` |
| 落地 | `query/lowering/endpoint_hoist_lowering` | 纯机械改写：driving UNWIND 上加 Project、补 correlation/pattern source、改写端点谓词、注册内部列名 | 修改后的逻辑树 |

- **在 CBO 选定计划之后执行**（`planChosen`/`planBound` 的 extraction 阶段，早于
  requirement collection）：fork 规则完全看不到 hoist，只做共享前缀结构匹配；两条
  执行路径（fork / 两段 Apply）统一由 extraction/lowering 处理。
- **位置**：Project 加在 **driving UNWIND 之上**（Apply 的 left；fork 后即 fork.left），
  **不能**加在 anchor 内部（CorrelatedSource 与 vertex probe 之间）：实测该位置会破坏
  probe/materialization 布局，hoist 列取不到已物化的 r，c14 返回 0 权重（本次实现中
  的失败尝试，历史 post-CBO 注释也记录过同样约束）。
- **列身份**：内部 slot 由 extraction 的 `SlotAllocator` 分配；lowering 把内部列名注册进
  它自己拥有的 `var_slots`（PE 布局按名重建时保持 SlotId）。optimizer 不再接收
  `SlotAllocator`/`var_slots`，binder/user slot 模型不变。
- **相关性**：把两个 id 追加到容器的 `correlation`（在 batch key 之前），并在 pattern 的
  `CorrelatedSource` 变量中插入两列；端点 Filter 的 `startNode(r).id`/`endNode(r).id`
  改写为指向这两列的 ColumnRef。
- **类型**：动态 `.id` 绑定为 ANY；用谓词另一侧（如 `a.id`）的静态类型（INT64）
  作为 hoist 列和表达式的类型，保证走 typed comparison kernel（ANY 列比较会静默失配）。

#### 14.2 守卫与回退

- 仅当 Apply `batch_enabled` / Fork、driving 是 `Unwind(CorrelatedSource)`、pattern 中
  存在 `startNode(r).id`/`endNode(r).id` 的**成对**比较、且另一侧有具体类型时才生效；
- 两侧 stacked comprehension 是两条独立事实，各自分配内部列（无需跨侧共享 slot）；
- `EUGRAPH_ENDPOINT_HOIST_OFF=1` 在 extraction 决策处关闭（同二进制 A/B 诊断）；
- 每一步都按节点地址/形状做 fail-safe 检查：计划在 extraction 后未变、driving/psttern
  source 对不上时跳过。

#### 14.3 性能（SF1，2026-12-03，warmup 3 + iters 5，同二进制）

| 配置 | min / median (ms) |
|---|---|
| fork + hoist（默认） | **377.9 / 380.0**（原型期 396.6 / 404.2；重复复测 388–394） |
| fork only（`HOIST_OFF`） | 613.7 / 623.1 |
| hoist only（`PREFIX_OFF`） | 609.2 / 615.5 |
| 两者都关（基线） | 842.7 / 849.2 |

- 两个机制各自约 −220 ms，合计 **−465 ms（约 −55%）**；
- 12 行结果与基线逐行一致；≤600 ms 目标达成；
- 端点 Filter self 从 264 ms 降到 ~25 ms，hoist Project 本身约 2 ms；
- 29 个 LDBC interactive 查询 EXPLAIN 对比（hoist ON/OFF）：只有 c14 的计划变化。

#### 14.4 验证

- `query_executor_tests` **708/708**、`optimizer_tests` **189/189**（含 c14 fixture：
  声明 Person.id 后走 hoist 路径，断言 EXPLAIN 有 `hoist_start_id` 列、fork 选中、
  结果 1.0/0.5）；
- c14 SF1 行值逐行对比（CBO 路径与强制 RBO 路径都与基线一致）；
- 实现过程中失败尝试的教训：hoist 必须落在 driving pipeline，进 anchor 会破坏
  probe/物化布局。
