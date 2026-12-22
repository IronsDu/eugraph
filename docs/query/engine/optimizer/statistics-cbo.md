# 统计信息与 Join CBO

> 状态：设计（分阶段实现）。
> 本文内容：统计信息与 Join CBO 统一设计。

## 统计信息与 Join CBO 统一设计

> 任意 schema 上用统计和代价选计划；禁止按查询文本/query id/label 名/关系名分支。

### 1. 目标与非目标

**目标**

- 统计信息与用户数据**同事务**持久化（stats journal），避免“数据提交了、统计丢了”；
- 事务本地 `StatsDelta`，提交后合并；并发合并不丢更新；
- 统计快照不可变，规划器无锁读取；缺失/过期时 fail-safe 回退；
- Cascades CBO 能产生并比较 `HashJoin`、`IndexJoin`、`NestedLoop`、`CrossProduct` 候选；
- 逻辑计划不出现 `BoundHashJoinOp`；join 算法属于物理选择；
- 最终用同二进制 A/B 验证性能，结果行必须一致。

**非目标**

- 不保证统计精确实时；允许近似/采样/过期，但必须显式标记；
- 不在本阶段做分布式/多实例统计租约；
- 不做按 benchmark 名字特化的规则。

### 2. 统计模型

#### 2.1 快照

```cpp
struct GraphStatsSnapshot {
    uint64_t epoch = 0;             // 统计发布代数
    uint64_t applied_journal_seq = 0;
    bool approximate = true;

    std::unordered_map<LabelId, LabelStats> labels;
    std::unordered_map<EdgeLabelId, EdgeLabelStats> edge_labels;
    std::unordered_map<uint32_t, IndexStats> indexes;
};

struct LabelStats {
    int64_t vertices = 0;
    std::unordered_map<uint16_t, PropertyStats> properties; // null count / NDV / histogram
};

struct EdgeLabelStats {
    int64_t edges = 0;
    double avg_out_degree = 0;
};

struct IndexStats {
    int64_t rows = 0;
    int64_t null_keys = 0;
    bool ready = false;
};
```

- 统计是 **advisory**：CBO 只用它做估算，不参与提交/回滚判定；
- 统计更新不递增 `schema_generation`；
- 快照用 `shared_ptr<const GraphStatsSnapshot>` 发布；旧快照由引用计数保活。

#### 2.2 事务 delta

```cpp
struct StatsDelta {
    std::unordered_map<LabelId, int64_t> vertex_delta;
    std::unordered_map<EdgeLabelId, int64_t> edge_delta;
    std::unordered_map<uint32_t, int64_t> index_delta;
    // 可选：property null/存在计数、小 HLL 摘要
};
```

- 写路径只改事务本地 delta；不在热路径做全局 read-modify-write；
- `commit` 成功才合并；`rollback/close` 丢弃；
- 批量写按 chunk 提交，delta 可合并。

### 3. Stats journal（同事务）

#### 3.1 表

在 **数据 DB** 建 `table:stats_journal`：

```text
key   = BE64(seq)
value = {version, StatsDelta, txn_id?}
```

- 与用户数据在**同一个 WiredTiger 事务**写入；
- 统计写入失败 ⇒ 整个数据事务失败，不允许“数据提交、统计半写”；
- 提交后把 delta 合并到内存 `GraphStatsStore`；
- journal 在 stats checkpoint 时压缩；snapshot 与 journal 删除在同一 WT
  transaction 中提交（见 §3.4）。

#### 3.2 提交顺序

```text
1. 用户数据写入（同一 WT session/txn）
2. 若 stats_delta 非空：写 stats_journal row（同一 txn）
3. commit_transaction
4. 成功：StatsStore::applyCommitted(delta, seq)
5. 失败：事务回滚，journal 和数据都不生效
```

**不要**在 commit 前合并内存统计；失败会产生假统计。

#### 3.3 Checkpoint / 压缩

每个图默认每 60s 执行一次 stats checkpoint：

```text
1. 读旧 snapshot（绝对基线），扫描 journal 中 seq > snapshot.applied_seq 的行
   （此阶段持 stats checkpoint 的 unique lock）
2. 扫描结果固定后释放 unique lock
3. 在独立 WT transaction 中：
   - 写新 snapshot（绝对 counts + applied_seq）
   - 删除 seq <= applied_seq 的 journal 行
4. commit；失败则回滚，journal 不删除；下一次 checkpoint 重试
```

提交路径（journal write + data commit + stats apply）持有 stats checkpoint
的 shared lock（到 apply 结束）；checkpoint 只在 scan 期间持 unique lock，
因此 scan 期间不会出现“已分配 seq、尚未提交”的 journal 行。扫描结果固定后
就释放 unique lock；之后新提交的 journal seq 必然大于本次 `applied_seq`，
不会被本次删除误伤。checkpoint 调用之间另由互斥量串行化。

> 这是为了修复 SF30 导入时暴露的死锁：WT commit 的 eviction assist 可能等待
> 未提交的写入事务，而写入事务在 commit 处等待同一条 checkpoint shared lock。
> 若 unique lock 覆盖整个 snapshot 写 + commit，checkpoint 会持锁等待写入，
> 写入又等锁，形成循环；现在 unique lock 只覆盖 scan。

#### 3.4 崩溃恢复

- 数据+journal 原子提交；崩溃不会出现“数据有、journal 无”；
- 启动：
  1. 读取 stats snapshot（若有）；
  2. 重放 `applied_journal_seq` 之后的 journal；
  3. 若无 snapshot 或 journal 不完整：标记 `UNKNOWN`，从数据重建；
- journal entry 有唯一 seq；重放由 snapshot offset 保证幂等，不从旧内存继续。

### 4. 内存合并与并发

#### 4.1 槽位

- LabelId/EdgeLabelId/index_id 只追加，不复用；
- `GraphStatsStore` 用 append-only 槽位（分块数组/deque）；
- 新槽位用生命周期锁创建；之后读路径无锁。

#### 4.2 合并

- 单计数器：`std::atomic<int64_t>::fetch_add`；
- 一组计数器/直方图桶：per-label/edge/index **分片锁**，整组 `+=`；
- 多分片按 ID 升序加锁，避免死锁；
- 不跨 WT commit/IO 持统计锁；
- 全局发布锁只保护 snapshot 指针交换，不保护增量合并。

#### 4.3 快照

- 发布新快照时，按固定顺序读槽位/加短锁复制；
- 规划器只持 `shared_ptr<const GraphStatsSnapshot>`，不阻塞写；
- 统计允许跨计数器轻微不一致；若需要严格一致，使用 stats epoch/seqlock。

### 5. 重建

全量重建不能 `counts[id] = scanned` 覆盖并发写。

采用 baseline + delta：

```text
1. 记录 epoch E，取稳定数据快照；
2. 扫描 baseline；
3. E 期间写入已在 journal/delta；
4. 发布 baseline + delta_E，切换 E+1；
5. 压缩 journal 到 snapshot_seq。
```

若重建失败：保留旧快照并标 `STALE`；不发布半成品。

### 6. CBO 集成

#### 6.1 逻辑 Join 条件（不是 BoundHashJoin）

给 `BoundBinaryJoinOp` 增加**逻辑谓词**：

```cpp
std::vector<BoundExpression> join_conditions;
```

- 连续 Filter 链上的可下推等值谓词规范化到 join_conditions（binder 在 Expand 下可能把同一 WHERE 拆成嵌套 Filter，链上等值 conjunct 都归属同一 join descriptor）；
- 残差 Filter 保留；
- 这是语义/条件，不是 HashJoin 算法。

#### 6.2 物理候选

Cascades memo 中产生：

- `ImplHashJoinRule`：有至少一个左右可解析等值 key，构建预算内；
- `ImplIndexJoinRule`：目标侧有可用索引，反向 Expand + Join 更便宜；
- `ImplNestedLoopRule` / `ImplCrossProductRule`：兜底；
- 每条规则返回等价候选，`CostModel` 比较。

#### 6.3 ChosenPlan 保留算法

`ChosenPlan.tag` 必须一路保留到物理 lowering：

- HashJoin tag → 构造 `HashJoinPhysicalOp`；
- IndexJoin tag → IndexScan + Expand + Join；
- Enricher 仍按现有逻辑；
- 不允许在 logical plan 上挂“物理算法 hint”。

#### 6.4 统计缺失

规划器状态：

```text
UNKNOWN / BUILDING / STALE / APPROX / READY
```

- `UNKNOWN/BUILDING/STALE`：不产生依赖统计的 HashJoin/IndexJoin 候选，保留安全计划；
- `APPROX/READY`：允许代价比较，并记录 confidence/age 到 EXPLAIN。

### 7. 分阶段交付

#### 阶段一：StatsStore + StatsDelta + journal 表（基础已实现）

- ✅ `GraphStatsStore` / `GraphStatsSnapshot`（原子槽位、不可变快照）；
- ✅ `GraphSession` stats delta；
- ✅ 顶点/边写路径计数 hook（现有 label 去重）；
- ✅ 同事务 `table:stats_journal` 写入，commit 后合并、rollback 丢弃；
- ✅ 启动重放 journal（无 snapshot；旧数据可能未被 journal 覆盖）；
- ✅ 单测：并发计数、正负 delta、快照不可变、journal/rollback；
- ✅ snapshot 表、journal replay offset、journal 压缩；
- ✅ CBO 读取内存 snapshot（label/edge 统计）；
- ⏳ 尚未做：旧数据全量重建/ANALYZE、NDV/直方图/索引统计。

#### 阶段二：崩溃恢复/重建

- ✅ snapshot 持久化 + journal offset；
- ✅ 启动重放；
- ✅ checkpoint：snapshot + journal 压缩同一事务；
- ⏳ `UNKNOWN→READY` 状态；
- ✅ journal 压缩后 close/reopen，load snapshot + replay 的完整重启测试；
- ⏳ kill-after-commit / checkpoint 崩溃窗口测试。

#### 阶段三：CBO HashJoin 候选（基础版已实现）

- ✅ 逻辑 `join_conditions`（Filter 原谓词保留，作为语义兜底）；
- ✅ `ImplHashJoinRule` + HashJoin cost；
- ✅ ChosenPlan join tag + physical lowering；
- ✅ equi-join 同时有 HashJoin/CrossProduct 候选；CBO 按 local cost + 输入代价比较
  （修复了 any-property winner 漏加 local cost 导致两个算法打平的问题）；
- ✅ 1×3 选 CrossProduct、2×20 选 HashJoin 有单测；
- ⏳ NestedLoop/IndexJoin 候选未接；physical planner 仍保留 HashJoin 代价/预算门禁。

#### 阶段四：通用 Join 规则

- ✅ 通用 destination-index join：Filter(Expand) 的 dst 属性索引 → IndexScan(dst)
  → 反向 Expand → HashJoin；条件/索引全部来自 catalog/predicate，无 label 名；
- ✅ 多跳 destination-index 链：Filter + 连续固定单边 Expand 链 → 最外层 dst 索引
  → 反向展开整条链 → 与链底部 source 子树 HashJoin；索引按 Expand 的目标 label
  集合解析（兼容 Comment/Post 的 Message 索引），identity Project 可穿透；
- ✅ 动态目标索引：`target.prop = column` 时，先对 key 去重，再用
  IndexScanValues/Apply 驱动反向链；source 子树直接重执行（不缓存）；
  `EUGRAPH_DISABLE_DYNAMIC_CHAIN=1` 可回退；
- ✅ `ImplIndexJoinRule`：Filter(Expand chain) 生成 IndexJoin 物理候选，
  CostModel 使用专门 tag；命中形状时 physical planner 只做 lowering，未命中
  自动回退普通 Filter；当前是 access-path candidate 的第一步，逻辑
  IndexJoin 候选/残差谓词尚未拆出；
- ✅ 只读 Cross/Inner join commute（写计划/pattern comprehension 走保守边界，
  暂不交换）；
- ✅ 只读 join associativity：Join(Join(A,B),C) → Join(A,Join(B,C))（同一 safe 边界）；
- ⏳ 统计驱动的选择性 join reorder（当前只有 commute/associate 候选）；
- ⏳ SemiJoin/IndexProbe 规则化；
- ⏳ 共享锚点；
- ⏳ 统计 confidence 驱动。

#### 阶段五：性能验证（合成基线已完成，LDBC 待做）

- 同二进制、同数据、交错 A/B；
- 结果行一致（全量/哈希）；
- 记录 min/p50，注明轮数/warmup/机器状态；
- 覆盖：小表/大表、选择性高低、索引/无索引、null/重复、LEFT/SEMI；
- **不按查询文本/label 名开关优化**；LDBC 只是 workload 之一。

### 7.5 旧数据与重建决策

- 统计是 advisory：旧图没有 journal/snapshot 时**不强制全量重建**；
- label 计数以 schema 为 baseline，只覆盖 stats 明确拥有的 label（防止部分 stats 把旧 label 估成 0）；
- edge/NDV/索引统计缺失时标记 UNKNOWN/APPROX，CBO 保守回退；
- 全量重建仅用于显式 `ANALYZE`、批量导入绕过 hook、或需要 edge/分布统计的旧图；
- journal 压缩已落地：checkpoint 从旧 snapshot + journal 重建绝对基线，
  同一 WT transaction 写 snapshot 并删除已覆盖 journal。

### 8. 禁止事项

- 不允许用 `labelNameToId("Tag"/"Message")` 或 `edge_name=="HAS_CREATOR"` 产生计划；
- 不允许只优化单个 benchmark 查询；
- 不允许统计更新丢失后靠“再扫一遍但覆盖”修复；
- 不允许把统计写入放在 commit 之后单独事务（除非明确降级为近似且可重建）；
- 不允许用测试/基准期望值反向“证明”优化有效。

### 9. 风险

- journal 写放大：只记必要 delta，批量合并，snapshot 后压缩；
- 统计锁竞争：分片锁/原子，不长持；
- ChosenPlan physical tag 传递是跨层改动，需单独评审；
- 统计 stale 导致计划差：confidence/age + fallback，而不是错误结果。

### 10. HashJoin 合成 A/B 基线

命令（同一二进制、同一数据、交错 warmup + 7 轮）：

```bash
EUGRAPH_TEST_DATA_DIR=/home/dodo/.cache/eugraph-bench \
EUGRAPH_BENCH_N=1000 ./build/release/bench_hash_join
```

合成基线结果（本机，Person/City 等值 join，结果行数一致）：

```text
n=1000 runs=7
hashjoin min=3.21956ms p50=3.27782ms max=3.8148ms
cross    min=189.077ms p50=190.62ms  max=192.163ms
```

- `cross` 通过 `EUGRAPH_HASH_JOIN_MAX_BUILD_ROWS=0` 强制回退；
- benchmark 在每次测量前检查 `EXPLAIN` 确实出现/不出现 HashJoin，防止“计时了别的计划”；
- 这是合成基线，不是 LDBC 最终结论；LDBC/SF1 语义+性能对照仍需按 §阶段 5 执行。

### 11. LDBC SF1 spot check

同一 SF1 数据、`eugraph-server`、4 compute / 4 IO / 1GB WT cache、`--wt-txn-sync none`，
`database=sf1`，固定真实 `personId=933`、`tagName=Hamid_Karzai`，2 warmup + 5 iters：

```text
c6  rows=10  min=1852.51ms p50=1862.11ms
c9  rows=20  min=1491.11ms  p50=1520.54ms
```

结论：**通用规则尚未补回旧硬编码计划的性能**。历史上 c6 专用重排在 SF1 约 45.7ms
（见 `docs/benchmark/ldbc-snb-sf1-comparison.md`）；移除硬编码后当前 c6 约 1.86s。
这说明只读 commute/associate 只是搜索空间的一小步，还缺选择性驱动的 anchor/join order、
semi-join/decorrelation 和 destination-index 的 CBO 决策。当前不能把“移除硬编码”宣称为
性能等价完成。

### 12. 被否证的尝试：Filter(Cross/InnerJoin) 按变量下推

2026-11-21 尝试在 memo 前把 Filter(Cross/InnerJoin) 的 conjunct 按变量归属
下推到左右子树，以修复 SF1 c6 中 person/tag 谓词晚过滤的问题。

实现后 `optimizer_tests` 的 `EnricherE2ETest.MultiVariableJoinProducesChosenPlan`
在 `Memo::findDuplicate → hashBoundLogicalOperator → hashBoundType` 段错误。
已回退，没有保留半接线代码。下一轮若要再做，必须先定位 predicate clone/move
后的 BoundType/dangling 问题，并补 memcheck 覆盖；不能直接把该 pass 重新挂上。

#### 12.1 第二次尝试

- 将 `op = std::move(filter.child)` 改为先落本地 `BoundLogicalOperator moved` 再赋给
  variant，修掉了 BoundFilterOp 析构段错误；
- 保守版 join filter 复制下推 + source-only Filter 下推 VLE/Expand 后，
  query 681/681、optimizer 128/128 通过；
- 但 SF1 c6 仍约 1.9s，EXPLAIN 显示 Filter 位于 `ProjectionExtract` 之上，
  VLE 上方仍有 Projection/PE 边界，source 谓词没有真正进入 VLE 的 child；
- 需要支持“Filter 穿过 Projection/PE 且保持 slot/别名”的规则，不能只推 VLE/Expand。
  该版本已回退，未保留仅增加冗余 Filter 而无收益的规则。

#### 12.2 Filter(Project) 安全下推（已并入 FilterPushdownRule）

`FilterPushdownRule` 现在处理 Project：只有 Filter 引用的名字都能在 Project item 中找到
“简单列/变量”别名时，才替换别名并把 Filter 推到 Project 下方；否则不动。
Filter(VarLenExpand) 的 source-only 下推也由同一个规则完成，不再有独立 pre-pass。

验证：query 681/681、optimizer 129/129。

SF1 c6 仍未改善（约 1.9s）。物理 EXPLAIN 的 Filter 位于 ProjectionExtract 之上，
说明瓶颈不只在逻辑 Project；下一步需要处理 PE 边界或从 anchor/join order 侧解决。

#### 12.3 Cartesian Filter 删除式下推（回退）

尝试对无 equi 条件的 Cross/Inner join，把单侧 conjunct 下推并从原 Filter 删除
（residual 保留）。query 681/681 通过，但 `EnricherE2ETest.MultiVariableJoinProducesChosenPlan`
的 `optimize()` 返回值变为 null：删除 Filter 后该组没有 CBO winner。说明该 rewrite 与
Enricher/physical property 需求还没接好。已回退；下一步需要为下推后的组补 winner/
property 需求，而不是直接删除 Filter。

#### 12.4 Filter(Project) 放宽到 property/表达式别名（无 c6 收益）

允许 Project item 的任意表达式作为别名替换目标（Project 不改变行数），
query 681/681、optimizer 129/129 通过。SF1 c6 仍约 1.98s、c9 约 1.59s；
说明 c6 的 Filter 并不在逻辑 Project 上，或者物理 PE 边界才是实际成本所在。

#### 6.5 edge 统计进入 CBO

- `QueryExecutor` 把 `GraphStatsSnapshot.edge_labels` 的 edge_count/avg_out_degree 注入 Catalog；
- `LogPropDeriver::deriveExpand/VarLenExpand` 在 avg_out_degree 为 0 时用
  `edge_count / source label vertex count` 估算，缺失才回退默认度数；
- 修正原实现：未知度数先被默认值填成 10，导致统计永远不生效；
- 单测：100 source vertices + 500 edges → Expand cardinality 500（5×）。

#### 6.6 标签感知选择性、唯一索引与目的基数上限（2026-12）

SF30 c11 的旧计划在 `Filter(country.name=…)-Expand(company→country)` 上选了
`IndexProbeJoin`：Country.name 的 IndexScan 反向 Expand 87M 级 `IS_LOCATED_IN`
得到 683,065 行，再 HashJoin。核查后发现的是几个**通用**估计缺陷，而不是 c11/Country
的特判：

1. **唯一索引等值选择性**：`estimatePropertyRefSelectivity` 现在结合输入列的
   `label_ids` 缩小 bind-time property candidates；对 PUBLIC、单 accessor 的
   unique vertex index 的完整等值，按 `1/|label|`（至少 1 行）计算。vertex index
   的 key 列存在 `accessors` 而非 `prop_ids`，因此新增
   `Catalog::hasIndexOnProperty` / `hasUniqueIndexOnProperty`；旧的
   `Catalog::hasIndex(prop_id)` 保持原语义，只用于 legacy/A-B 路径。
   `deriveCandidateCardinality` 的 IndexScan 等值 leaf 同样识别唯一等值；
   非唯一索引/范围仍用 `kIndexedSelectivity` / `kIndexRangeSelectivity`。
2. **label 传播**：`deriveExpand` 和 `deriveVarLenExpand` 的 forward 分支设置
   `dstCol.label_ids`；`deriveProject` 对简单变量/列别名传播 `label_ids`。
   后续 `estimateAvgOutDegree`、属性选择性和父 Expand 不再丢失 source/dst 约束。
3. **IndexProbe 反查度数**：`avg_out_degree==0` 但 edge_count 已知时，用
   `sum(edge_count) / target label vertex count`；否则才回退旧的 1.0。
4. **Expand 目的基数上限**：有真实 edge 统计时，forward Expand 的输出基数
   不超过目的 label 顶点数（例如 Company→Country ≤ 111）。该上限只在有 edge
   统计时启用；没有 edge 统计的旧 probe-cascade 单测保持原行为，避免把默认度数
   也误当成可截断的真实统计。

这些估计只影响 CBO 候选代价/基数；`deriveLabelScan` 的 group LogProp 仍保持
plan-independent 的标签基数，access-path 专属选择性放在 candidate cardinality，
避免 `cost_model` 的 IndexScan 代价与 group LP 重复折扣。
同二进制 A/B：`EUGRAPH_CBO_STATS_FIX_OFF=1` 恢复旧估计，结果不变、只影响计划。
回归单测：`LogPropTest.LabelAwareUniqueEqualityAndIndexScanCardinality`、
`LogPropTest.LabelIdsPropagateThroughExpandVarLenAndProject`、
`LogPropTest.ExpandDestinationCapRequiresEdgeStatistics`、
`LogPropTest.IndexProbeReverseDegreeUsesEdgeCount`、
`IndexProbeCascadeTest.ForwardWinsWithEdgeStatsAndDestinationCap`（同时保留
`ChoosesProbeJoinForLabelledDestination` 的无统计行为）。
SF30 c11 实测与 Neo4j 计划对照见
[ldbc-snb-sf30-comparison.md](../../../benchmark/ldbc-snb-sf30-comparison.md)。

#### 6.7 Expand 输入侧邻接访问成本（#408）

`CostModel` 的 `Expand` local cost 原先只等于输出基数，因而从大标签驱动、
每行都做一次邻接访问的链会被严重低估。现在 `Expand` 的成本为
`output_card + input_card * 5`；系数对应实测 WT `search_near`（约 0.4–0.6 µs）
与标签/行扫描（约 0.1 µs/行）的比例量级，并保持保守。该通用成本项用于让
固定链目的端锚定候选与 binder 原方向被 CBO 公平比较；不改变结果，也不替代
`#415` 的 endpoint-label 统计（后者仍是更精确的度数事实来源）。
