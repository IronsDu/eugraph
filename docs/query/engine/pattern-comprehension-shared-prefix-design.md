# Pattern comprehension shared-prefix fork（c14 规则化设计）

Status: **2026-12-02 design draft**，未实现。本文是 c14（LDBC complex-14）性能优化的
实施依据，替代“恢复历史短 anchor fork”的方案。历史背景见
[pattern-comprehension-anchor-sharing.md](pattern-comprehension-anchor-sharing.md)、
[Issue #338](https://github.com/IronsDu/eugraph/issues/338)。

## 1. 结论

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

## 2. 证据（2026-12-02，main `101f117d`，SF1）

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

## 3. 目标与非目标

### 目标

- c14 ≤ **~600 ms**（同机、warmup ≥3、≥5 轮 min），12 行结果逐行不变；
- shared-prefix 是 **optimizer 候选**，由 CBO 选择；不改变未匹配计划的形状；
- 规则只做结构等价匹配，不做 query id / label 名 / 关系名特判；
- 不引入 physical 层计划重写。

### 非目标

- 不做 endpoint-id hoisting（endpoint constant CSE）；如果本设计仍达不到目标，另立设计；
- 不把 `SlotAllocator` 引入 optimizer rules；不新增 slot；
- 不改写 c14 查询文本、期望值、索引或数据；
- 不做跨语句/跨算子缓存；
- 不优化存储布局/单次点读（后续 P6/存储项）。

## 4. 计划形状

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

### 4.1 Fork 契约

- `left` 一次；
- `anchor` 每个 left row/batch 执行一次，结果 spool；
- `branches[i]` 从 spool replay，输出一个 list 列；
- 左行顺序/数量不变；空匹配输出空 list；
- 输出 slot 复用原 Apply 的 list slot，**不新分配 slot**；
- branch 顺序与 `outputs` 一致；
- list 元素顺序必须与原两段 Apply 一致（见 §8 测试）。

### 4.2 anchor/branch 的边界

- anchor 包含**所有两分支语义相同的部分**：Unwind、probe、`a←comment`、
  `comment→target`（label 并集）、`target→b`、端点 Filter、edge uniqueness；
- branch 只允许包含：
  - target label 过滤；
  - 常量权重 Project；
  - 该 branch 的 `collect` 聚合；
- 如果 branch 还含其他差异（额外 Filter、不同 Expand、不同表达式），规则**不产出候选**。

## 5. 规则：检测与等价性

位置：`src/query/optimizer/rules/logical/pattern_comprehension_shared_prefix.cpp`。

### 5.1 匹配 side

复用历史 `describeSide` 的形态（见
`git show 8c0306fb^:src/query/optimizer/post_cbo/pattern_comprehension_anchor_share.cpp`）：

- 一个 side = `outer Apply`（right 是 keys=0 的 `collect` Aggregate）+ 该 Aggregate
  下的 `inner Apply`（right 是相关 pattern 树）；
- 两侧 `inner Apply` 的 correlation sources 相同（left slot/name/顺序）；
- 外侧 Apply 的 right 不引用另一侧 Apply 的输出列（只依赖 correlation 的 `r`）；
- 都是只读、无 write；
- 不是 `existence_only` / `size_only_output` 等特殊语义；
- 输出 list slot/type 可一一对应。

### 5.2 归一化 label 特化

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

### 5.3 共享 anchor 的构造

- `Expand` 的 target label 约束改为并集（或去掉 dst label 限制，由 branch filter 收窄）；
- 保留 `edge_uniqueness`、端点 Filter（共享后只执行一次）；
- `target→b` 仍在 anchor 中；
- branch 的 label filter 用 target 变量构造，不新建 slot；
- branch 的权重常量和 collect 用原 branch 的表达式/slot。

### 5.4 不产出候选的反例

- target label 不同但还有另一个 Expand/Filter 不同；
- 两个 correlation 顺序/left slot 不同；
- outer Apply 的 right 引用了 inner Apply 的输出；
- existence-only/size-only/写入/Union 分支；
- 无法证明 label 并集只增加可被 branch 丢弃的行。

### 5.5 CBO

- 新增 `PhysicalOpTag::PatternComprehensionFork`；
- `ImplPatternComprehensionForkRule`（`rules/physical`）产出 tag；
- cost = `left` 一次 + `anchor` 一次/批 + `Σ branches` replay；
- 与两个 Apply 的 `2 × anchor + branches` 比较；
- 规则产出候选，CBO 选择；没有统计时用结构守卫 + 保守成本；
- 不允许在 lowering 里强制 fork。

## 6. 物理执行

位置：`src/query/physical_plan/operator/pattern_comprehension_fork_physical_op.{hpp,cpp}`。

- 遍历 `left`，按 batch 切分；
- 每个 batch 执行一次 `anchor`（anchor 是相关子计划，leaf 为 `CorrelatedSource`），
  结果归一化后 spool；
- 每个 branch 从 spool replay，执行 label filter/权重/collect，输出 list 列；
- batch size/spool 上限是执行细节；超预算 fail-fast/回退，不允许静默改变结果；
- 输出布局：left 列 + 每个 branch 一个 list 列，slot 来自 fork outputs；
- EXPLAIN 显示 `PatternComprehensionFork` 及 `branches=N`，不暴露内部缓存细节。

## 7. PE / extraction / explain 职责

- `plan_walk` / `requirement_collection` / `source_types` / PE 遍历 fork 的
  `left`、`anchor`、`branches`；不判断是否共享；
- fork outputs 的 list 类型/slot 由 IR 契约给出，extraction 只推导列；
- explain 只读计划结构；
- physical 不重新推导 label/成本/形状。

## 8. 模块边界与文件清单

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

## 9. 实施顺序

### Phase 0（只读，半天）

- 用 SF1 reflink 副本复测 c14 基线（当前 859.4/874.8 ms，12 行）；
- 用 PROFILE 记录 §2 的 self time；
- 确认 `main` 上两个 side 形状与 historical `describeSide` 一致。

### Phase 1（IR + 规则 + 成本，2–3 天）

- 新增 fork op、variant 末尾、memo clone/hash/equal/child walker；
- 实现规则 + Impl tag + cost；
- 单测：
  - c14 形态产生 fork；
  - 前缀不同/写入/existence-only/outer 引用 inner → 不产生；
  - clone 不丢 anchor/branches/correlation/outputs；
  - fork 输出 slot 与两 Apply 一致。

### Phase 2（physical + PE/explain，2–3 天）

- fork physical、spool/replay、输出布局；
- extraction 遍历、PE 列、EXPLAIN；
- 单测：结果逐行一致、空 list、list 顺序、batch 边界、spool 上限回退。

### Phase 3（性能与回归，1–2 天）

- SF1 同机交错 A/B（main vs 分支，warmup 3 + 5 轮 min），c14 ≤600ms、12 行不变；
- 29 条 EXPLAIN：c14 出现 fork，其余 28 条逐字不变；
- `optimizer_tests`、`query_executor_tests`、ctest、受影响 TCK 子集、check-format；
- 更新本文状态、`optimizer-next-steps.md` R3、benchmark 表。

基线测试数（main `101f117d`）：optimizer 188/188、query_executor 703/703、
ctest 1750（1749 passed + 1 skipped）；新增测试后数量会增加。

## 10. 验收与回退

- c14 ≤ ~600ms，12 行逐行一致；
- 不引入 post-CBO；不新增 slot；binder 无 diff；
- 28 条非 c14 EXPLAIN 0 diff；
- 规则负例不改变原计划；
- CBO 不选 fork 时行为与当前完全一致（fallback）；
- 若性能不达标：保留规则/cost 证据，先分析 anchor 长度/分支 replay 成本，**不要**在同一 PR 里
  加 binder hoisting 或 physical 特判。

## 11. 已知风险

- **label 并集引入额外行**：必须由 branch filter 全部丢弃；如果额外行占比高，成本可能反超，
  CBO 应不选；
- **list 顺序**：anchor 共享后 branch collect 的行顺序必须与原两段 Apply 一致；
- **spool 内存**：每个 left batch 的 anchor 行数需要预算，超限回退；
- **variant 扩散**：新 IR 类型要接 memo/clone/hash/equal/child walker/PE/explain；
- **规则漏判**：宁可少产出候选，不能产出不等价计划。

## 12. 新会话入口

新会话请先读：

1. `AGENTS.md` §0.2.1 / §5.1.1–§5.1.4 / §5.3 / §5.8；
2. 本文；
3. `docs/query/engine/pattern-comprehension-anchor-sharing.md`（历史与删除原因）；
4. 历史实现（仅参考，不恢复 post-CBO）：
   - `git show 8c0306fb^:src/query/planner/logical_plan/operator/bound_pattern_comprehension_fork_op.hpp`
   - `git show 8c0306fb^:src/query/physical_plan/operator/pattern_comprehension_fork_physical_op.{hpp,cpp}`
   - `git show 8c0306fb^:src/query/optimizer/post_cbo/pattern_comprehension_anchor_share.cpp`

第一轮先给 5 行归属声明 + 文件级计划，再开始实现；不要先恢复短 anchor fork，也不要在
binder/physical 里临时特判。
