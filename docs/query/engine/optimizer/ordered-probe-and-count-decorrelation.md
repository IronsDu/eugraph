# Ordered-probe join 与 count-left-join 去相关

> 状态：当前实现记录（2026-12-20，含小输入 scale guard，已移除 property-bounds sidecar）。
> 目标：为 LDBC complex-9 的有序消息流与 complex-5 的
> `OPTIONAL MATCH ... count(post)` 提供通用计划候选；不引入派生 label 或边端点
> label 推断，也不按 query id / query text 特判。

## 1. 归属与整体边界

| 决策 | 归属 | 产物 |
|---|---|---|
| 有序索引 probe 候选、反向扫描/强制 probe 流式 | `optimizer/rules/logical/generate_ordered_probe.cpp` | `BoundIndexProbeJoinOp`（含 `reverse_scan` / `require_probe_stream`） |
| TopN prefix 早停策略 | optimizer 的 `Sort` physical candidate + descriptor | `PhysicalExpr.sort_prefix_streaming`、`BoundSortOp.ordered_probe_verified` |
| count-left-join 去相关 | `optimizer/rules/logical/decorrelate_left_join_count.cpp` | `BoundBinaryJoinOp` 的 `allow_build_spill` + Union 候选 |
| 成本估算 | `optimizer/analysis` / `optimizer/framework` | NDV、复合等值 join 选择率、相关 LeftJoin 重执行代价 |
| 执行 | `physical_plan` | 只消费 descriptor；不重新判断形状/标签/成本 |

本实现**不启用** `EUGRAPH_DERIVED_LABEL_PROBE` 或任何 derived-label / edge-endpoint
label 推理；也不读取 schema-relations `derived` / `edges`，并且不使用/不加载
import-time property bounds。索引范围选择率使用固定的保守常量。

## 2. count-left-join 去相关

### 2.1 匹配形状

```text
Aggregate(forum, count(post))
└─ LeftJoin(
     L = Aggregate(forum, collect(friend) AS friends)
         └─ membership 流 ...
     R = Filter(friend IN friends)
         └─ Filter(__edge_unique)
            └─ Expand(post -> friend)   // HAS_CREATOR
               └─ Expand(forum -> post) // CONTAINER_OF
                  └─ CorrelatedSource(forum, friends)
   )
```

规则要求 L 是唯一的 `Aggregate`，右支是唯一的两段 Expand + 两个 Filter +
CorrelatedSource；任何形状不唯一/多变量的情况直接拒绝。规则由
`DecorrelateLeftJoinCountRule`（`OptNodeType::Aggregate`）注册，开关
`EUGRAPH_DECORRELATE_COUNT_LEFT_JOIN_OFF`。

### 2.2 重写

上述形状的右支为每个 forum 重扫相关的 friend 消息。改写为：

```text
Aggregate(forum, count(post))
└─ UnionAll(
     Project(forum, post)
     └─ HashJoin(forum, friend) // build left
        ├─ DistinctMembership(forum, friend)
        └─ FriendPosts(friend, forum, post) // 反向 HAS_CREATOR + CONTAINER_OF
     Project(forum, null post)
     └─ DistinctForum(membership)
   )
```

- `DistinctMembership` 直接读取左 pipeline 的 membership feed，而不是从
  `L.friends` 重新 `Unwind`；`FriendPosts` 的 friend 集合直接读取原 pipeline 的
  原始 DISTINCT friend 输入，不重复 membership 扫描。
- 零匹配分支用 membership 的 distinct forum 生成一行 null post；`count(null)`
  保持不变。
- `FriendPosts` 不按 endpoint label 过滤；先反向 `HAS_CREATOR` 得到
  friend 的消息，再反向 `CONTAINER_OF` 只保留 forum 消息，语义与原始路径等价。
- 两个 join key 使用内部私有 slot/唯一 copy 名称，避免左右 side 的变量名/slot
  冲突导致 lowering 解析到同一列。
- `allow_build_spill` 由 optimizer rule 产生，lowering 只转发：membership build
  侧超过全局 fail-fast row budget 时，允许 HashJoin 走 query memory / spill，
  而不是在 `max_build_rows` 处失败。其他 HashJoin 仍受
  `EUGRAPH_HASH_JOIN_MAX_BUILD_ROWS` 约束。

### 2.3 相关 LeftJoin 的成本

原右侧在 CBO 中是一份 per-left-row 代价，不能只按一次执行计价。`task.cpp` 对
右子树含 `CorrelatedSource` 的 `LeftJoin` 候选把右 child 成本乘以左输入行数，
从而让去相关候选和原 LeftJoin 候选在可比的成本尺度上竞争。该修正本身不改变
执行语义。

## 3. ordered-probe join 与 prefix TopN（complex-9）

### 3.1 规则

`GenerateOrderedProbeJoinRule` 在以下形状生成候选：

- 顶层有 `Sort/TopN` 且存在 top-N window；
- Sort 的排序键来自一个 Filter-over-Expand 的顶点属性；
- 目标 label 有可提供排序前缀的索引；若顺序与索引 accessor 方向相反，生成
  `reverse_scan`；
- 目标变量有显式 label（不使用推断 label）。

候选把 probe 侧改为：

```text
Expand(src=message, dst=probe_source, HAS_CREATOR)
└─ ProjectionExtract(load=[message.creationDate, message.id])
   └─ IndexScan(message, range, reverse=true, index=idx_Message_creationDate)
```

并标记 `require_probe_stream`，强制 join 选择“probe 侧流式、build 侧物化”的
方向。这样 TopN 可以在 prefix 顺序满足时提前停止，而不必扫完整个 range。
`ImplSortRule` 为该 sort group 发出 `sort_prefix_streaming` 候选；
`TopNPhysicalOp` 在已有满堆且首键已劣于堆顶时停止读取（`orderedPrefix=1`、
`orderedPrefixStopped=1`）。

### 3.2 anchor 裁剪

旧计划在 join 的 anchor 侧携带完整的 friend list，导致 HashJoin build 侧
payload 过大。`GenerateOrderedProbeJoinRule` 在祖先 Project/Sort 不使用该 list
时，在 Unwind 之上插入只保留 join-key friend 的 Project；build 侧因此从
“friend 行 × 大 list”降为“friend 行”。这是纯粹的形状/投影优化，不依赖
label 推断。

## 4. 小输入 scale guard

两个候选都依赖一次全局扫描/索引 setup；在输入很小时，原计划（动态边界 TopN 或
原 LeftJoin）更快。规则在生成候选前检查是否达到
`optimizer::kMinLargeInputRows`（`optimizer/framework/log_prop.hpp`，默认
**131,072** 行，约为执行器默认算子输出 chunk）：

- count-left-join 去相关：左输入 `L`（按 forum 分组的 Aggregate）的 LogProp 基数
  必须达到门槛；
- ordered-probe：Sort 输入（Filter-over-Expand）的 LogProp 基数必须达到门槛。

低于门槛时不生成候选，保留原计划；不做 query id / 数据集特判。该 guard 与
`EUGRAPH_ORDERED_PROBE_OFF` / `EUGRAPH_DECORRELATE_COUNT_LEFT_JOIN_OFF` 独立：
关闭相应开关仍会完全禁用候选。2026-12-20 验证中，SF0.1 c9/c5 与 SF1 c5 回退到原
计划；SF1 c9 与 SF30 c5/c9 仍使用新计划。

> **已知未解（SF10，issue [#403](https://github.com/IronsDu/eugraph/issues/403)）**：
> SF10 complex-5 的左输入实际为 469,298 个 forum；当前 guard 的 CBO 估计仍
> 放行该候选，计划使用去相关 Union 后反而比原 LeftJoin 慢约 4.1×（256.6s vs
> 62.5s）；Neo4j 为 55.6s。
> 该门槛只解决了 SF0.1/SF1 的小输入回退，SF10 需要更强的成本/收益判断或更高的
> 校准门槛。全 21 条结果见
> [SF10 报告](../../../benchmark/ldbc-snb-sf10-comparison.md)。

## 5. CBO 支持

保留的通用估计改进：

- NDV 传播：`ColumnInfo.ndv` 经 Project/Distinct/Aggregate collect/Unwind 传播；
  Distinct 优先使用输入 NDV 作为上界；
- Aggregate group-key 的 label/NDV 基数（显式 label）；Unwind 使用 list length；
- 多键等值 join：使用复合键基数而不是 10% 平坦选择率；
- 上述相关 LeftJoin 重执行代价。

第二组估计开关 `EUGRAPH_CBO_V2_OFF=1` 可关闭这些第二轮修正；更早的估计基线由
`EUGRAPH_CBO_STATS_FIX_OFF=1` 控制。只影响计划/基数，结果不变。

> **2026-12-20 移除 import-time property bounds**：原 loader → sidecar → GraphManager →
> Catalog → LogProp 的属性范围统计已全部移除。原因是它只在 import 时生成，后续写入
> 会陈旧且没有失效/刷新路径，而且当前只有 `vertexPropertyRange` 有 CBO 消费者、
> 边属性范围无消费者。移除后索引范围选择率回到固定 10%。同条件的相关查询复核
> （SF30/SF10 的 c2/c3/c5/c9）计划完全一致（c9 仍为 ordered prefix，c5 仍为
> UnionAll）；c9 同数据旧/新二进制复测为 SF10 791.7→800.3ms、SF30
> 859.5→870.1ms（min，约 1% 噪声；SF30 为 warmup 3 + iters 10，SF10 为
> warmup 1 + iters 2）。未观察到该统计在 LDBC 读查询上的可测收益，
> 因此本次未创建运行时统计 issue。

## 6. 验证与性能

- 单测：`optimizer_tests` **262/262**（含 scale guard 正/反向用例）；
  `query_executor_tests` **819/819**；`metadata_tests` **20/20**；
  `loader_integration_tests` **62/62**（2026-12-20，移除属性范围 sidecar 后）。
- 语义：SF1 与 SF0.1 全 21 条对 Neo4j **21/21 MATCH**；SF30 全 21 条 rows
  与 baseline 一致（c9 逐行一致）。
- SF30（eugraph-only，warmup 1 + 2 轮）：c3 **66,830.40 ms**、c5
  **256,866.70 ms**、c9 **941.80 ms**；scale guard 后 c5/c9 计划不变，见
  [SF30 报告](../../../benchmark/ldbc-snb-sf30-comparison.md) §8。
- SF1（两引擎同轮，warmup 5 + 15 轮，scale guard 后）：c3 674.35 / 485.08 ms、
  c5 **1736.74 / 1038.48 ms**、c9 **412.35 / 505.46 ms**（eugraph / Neo4j）；
  c5 回到 2026-12-18 的 1732.72 ms 水平，c9 由 720.77 降至 412.35 ms；见
  [SF1 报告](../../../benchmark/ldbc-snb-sf1-comparison.md)。
- SF0.1（两引擎同轮，warmup 5 + 15 轮，scale guard 后；v3 重导数据）：c5
  **146.68 ms**、c9 **45.51 ms**，回到 151.13 / 47.14 ms 基线；语义
  21/21 MATCH。
- SF10（两引擎同轮，warmup 1 + 2 轮，scale guard 后；2026-12-20）：
  语义 21/21 MATCH；complex-3 43,557.67 ms、c9 3,191.31 ms 等保持优势，
  但 complex-5 的 256,581.07 ms 回退由 [#403](https://github.com/IronsDu/eugraph/issues/403)
  跟踪；见 [SF10 报告](../../../benchmark/ldbc-snb-sf10-comparison.md)。
- **排查记录**：未加 guard 时 SF1 c5 曾回退到 2829.39 ms、SF0.1 c9 曾回退到
  82.92 ms。分别关闭相关 LeftJoin 成本修正或 prefix TopN 成本缩放并不能改变
  计划选择（只改变代价数值），因此需要规则级小输入门槛；guard 已验证不会关闭
  SF30 c5/c9 与 SF1 c9。
## 7. 开关与回退

| 开关 | 作用 |
|---|---|
| `EUGRAPH_ORDERED_PROBE_OFF=1` | 关闭 ordered-probe 候选 |
| `EUGRAPH_DECORRELATE_COUNT_LEFT_JOIN_OFF=1` | 关闭 count-left-join 去相关候选 |
| `EUGRAPH_CBO_V2_OFF=1` | 关闭第二轮估计修正 |
| `EUGRAPH_HASH_JOIN_MAX_BUILD_ROWS` | 通用 HashJoin build 行数上限；去相关候选可用 descriptor 绕过该上限并 spill |
