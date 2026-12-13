# PatternComprehension / EXISTS 锚点标签扫描

> **2026-11-03 更新**：顶点摘要、批量 SemiJoin/无向 Expand、`dst_bound` 精确 seek 等已落地；
> 最新同机全量数据见 [ldbc-snb-sf0.1-comparison.md](../../benchmark/ldbc-snb-sf0.1-comparison.md) §2。
> 本文保留当时的定位与推理，作为历史记录；绝对值不要按本文引用。

## 问题

complex-14 的 pattern comprehension：

```cypher
[(a:Person)<-[:HAS_CREATOR]-(:Comment)-[:REPLY_OF]->(:Post)-[:HAS_CREATOR]->(b:Person) ...]
```

eugraph 的计划从 `AllNodeScan(variable=a)` 开始，而不是 `LabelScan(a:Person)`。
结果是每个 pattern comprehension / 每个 path relationship 都要扫全图 327k 顶点，
sf0.1 complex-14 约 **80.5s**；Neo4j 同查询约 **20.9ms**。

## 根因

`bindExistsSubPlan` 为非相关锚点直接构造了：

```cpp
BoundScanOp scan;
scan.variable = start_var_name;
source_op = std::move(scan);
```

随后 `bindMatch` 看到 start 变量已经绑定，只把 `a:Person` 作为 **post-scan label filter**，
于是物理计划是 `AllNodeScan + Filter`，而不是 `LabelScan`。

这不是存储问题，也不是 `LabelScan` 本身的问题，而是 EXISTS/PatternComprehension 的
anchor source 构造路径绕过了 `bindNodePattern` 的标签解析。

## 改动

在构造 anchor source 时解析 start node 的标签：

```text
first_node.labels -> catalog_.labelNameToId
-> BoundLabelScanOp(label_ids, label_names)
```

没有标签时才回退 `BoundScanOp`；相关锚点仍走原有的 CorrelatedSource 路径。

代码：`src/query/planner/binder/bind_match.cpp`。

## 结果

complex-14（person1Id=933, person2Id=1129，sf0.1，同一数据/机器）：

| 版本 | 时间 | 行数 |
|---|---:|---:|
| 改前 AllNodeScan | 80.5s | 4 |
| 改后 LabelScan(Person) | **56.5s** | 4 |

`EXPLAIN` 已从 `AllNodeScan(a)` 变为 `LabelScan(variable=a, labels=Person)`。

## 后续：anchor 谓词强化

LabelScan 只把 anchor 从 327k 降到 1,528；每个 path relationship 仍要展开全部
Comment/Post 邻域，56.5s 仍不可接受。

在 `bindExistsSubPlan` 中从 WHERE 提取隐含的 anchor 条件：

```cypher
(a.id = startNode(r).id AND ...) OR (a.id = endNode(r).id AND ...)
=> a.id = startNode(r).id OR a.id = endNode(r).id
```

把该条件作为额外 Filter 放在 pattern 子计划上。`FilterPushdown` 会把它压到
`CrossProduct` 边界（LabelScan 之后、第一次 Expand 之前），从而只让路径端点的 Person
进入后续展开。

注意 AST 中 `startNode(r).id` 是 `PropertyAccess(FunctionCall)`，且 WHERE 外层可能有
`ParenExpr`；提取器必须同时识别这两层，否则会静默提取失败。

### 最终结果

| 版本 | 时间 | 行数 |
|---|---:|---:|
| AllNodeScan | 80.5s | 4 |
| LabelScan | 56.5s | 4 |
| LabelScan + anchor 谓词强化 | **0.81s**（3 轮 min；首测 1.17s） | 4 |

仍慢于 Neo4j 20.9ms，但已从分钟级降到秒级。后续可继续做运行时 index seek
或 PC 去相关，逼近 Neo4j。

## 验证

- `query_executor_tests`：584/584
- 全量 ctest：1304/1304（含 TCK）

## 后续：锚点探测（2026-10-25）

LabelScan + 端点谓词仍会在每个 `r` 上重复扫描 1,528 个 Person（c14 共约 24 次）。
把 PC 右子计划的 `CrossProduct(CorrelatedSource(r), LabelScan(Person))` 替换为
`CorrelatedVertexProbe`：

- 第一次执行时把 Person 锚点物化为 `VertexId -> row` 映射；
- 每个 `r` 只按边的 `startNode` / `endNode` 探测端点，不再展开全部 Person；
- 原有锚点/语义 Filter 保留在 Probe 之上做校验。

结果（sf0.1，person1Id=933，person2Id=1129）：**835 ms → 295 ms**，4 行 pathWeight 不变；
最新全量 A/B 为 **119.5 ms**（neo4j 18.1 ms，4 行一致；批量顶点读取后）。
剩余成本是 24 次 PC 的实际 Comment/Post 展开，约 290 ms。

## 2026-10-25 后续评估

- 批量前约 291 ms 中约 280 ms 是两个 PC 对 12 条 `r` 的实际 Comment/Post 展开；
  `allShortestPaths` 约 9 ms，锚点探测已不是瓶颈。
- `dst_labels` 已验证存在（Comment/Post/Person），因此“提前按标签裁剪展开”没有额外收益。
- 纯安全的小改动（合并相邻 Filter、reserve、PC 端点 pair 缓存）预计只有个位数百分比。
- 有意义的下一步是 **受守卫的 PC 共同前缀融合**（结构完全匹配才共享，否则回退）或
  **IN/OUT 邻接存储**；前者需全量 TCK 验证，后者另开存储分支。
