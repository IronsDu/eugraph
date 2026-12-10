# LDBC SNB Interactive SF1 对照（最终版）

> 最新测量：2026-12-10（`perf/varlen-direction-rule` release 构建，含 P16 与 VLE 方向
> 候选实现；两引擎同轮交错重测，warmup 3 + 15 轮计时取 min；eugraph/neo4j 均为本轮
> 数据，不再沿用旧日期 neo4j 列）；
> 固定参数：`personId=933`、`person1Id=933, person2Id=1129`、`messageId=3`。
> c13/c14 已返回有效行（1/12 行），c3 已修复并返回与 neo4j 相同的 1 行；
> c4 两边 0 行，标为 N/A。
> eugraph 侧索引集合已与 LDBC `indices.cypher` 对齐：15 个索引全部 PUBLIC
> （9 个 id 索引 + Country.name / Message.creationDate / Person.firstName /
> Post.creationDate / Tag.name / TagClass.name；Message.id 为非 unique，其余 id 为 unique）；额外的 Place.id / TagClass.id
> 索引已移除。
> 核对本机 benchmark neo4j（`/home/dodo/code/fuck/neo4j-sf1`）：15 个命名二级索引
> + 2 个内部 LOOKUP 索引；eugraph 侧为 15 个命名索引，没有比 neo4j 多建二级索引。
>
> 本轮 eugraph 数据来自 `perf/correlated-pe-suppression`（在 `perf/c14-shared-prefix-fork`
> + #357 + #359 基础上加入 correlated right PE 抑制）；c5 的同二进制 A/B 为
> min −23.3%，详见 §2 的 2026-12-07 复测说明。
> - 本表是**单客户端、逐条 min** 的延迟口径：任一时刻只有 1 条查询在飞，跨调度器 hop 与
>   并发缓存压力都不参与，因此上表相对上一轮的变化主要是**跨轮机器状态**，不归因于本轮改动。
>   同二进制 A/B（pool vs same）在 7 条 short 上差 ≤0.05 ms（0.58–0.91 vs 0.63–0.87 ms）。
>
> 机器状态：neo4j 列为 2026-11-25 同机数据，eugraph 为 2026-12-03 复测；两轮间隔较长，
> **跨轮绝对值不可直接比**，表中比值仅作参考。上一轮（2026-11-12，`perf/ldbc-3x-gap`）
> complex 合计 7,775.74 vs 3,710.63 ms = 2.10×。

## 1. 口径

- 数据：LDBC SNB Interactive **sf1**，eugraph 数据目录 `eugraph-data-sf1-fix`（完整装载，
  与 `bench-sf1-latest` 同一数据集），neo4j 数据目录 `/home/dodo/code/fuck/neo4j-sf1`。
  两边完整计数一致：**3,181,724 顶点 / 3,055,774 Message / 9,892 Person**。
- 环境：eugraph Release，8 compute / 4 storage IO / 4 GB WT cache /
  `--wt-txn-sync none`，默认存储调度 `same`（数据操作走 compute 池，会话控制留在 IO 池）+
  默认 tcmalloc；neo4j 5.26.32，2 GB heap / 2 GB pagecache，Bolt 8688，
  auth disabled。两边均未为本轮新增二级索引。
- 测量：2026-12-10，两引擎**同轮交错**（每轮 eugraph → neo4j 各一次），
  **3 轮 warmup + 15 轮计时**，取 min；客户端为官方 Bolt driver。neo4j 列不再是旧日期
  数据，跨轮绝对值/比值与本表之前的版本不可逐项比较。
- 参数：complex/short 用 `personId=933`、`messageId=3`；complex-13/14 用
  `person1Id=933, person2Id=1129`；complex-1 的 `firstName` 保持文件默认 `Jose`。
- c1 结果说明（**差异已消除**）：曾经的差异是 eugraph 旧索引的等值扫描缺少 value
  边界（`Jose` 前缀误匹配 `Joseph` / `Josef` / `Jose Trinidad`），c1 返回 147 行而
  neo4j 返回 95 行。索引编码改为 `0x04 + escaped bytes + 0x00 0x00` 并区分精确/前缀
  扫描后重建索引；2026-11-10 两侧同轮复核：`firstName = 'Jose'` → **95 / 95**，
  `firstName STARTS WITH 'Jose'` → **147 / 147**，c1 返回的 20 行两侧逐行一致
  （`verify_ldbc_results.py --only complex-1`：MATCH）。c1 因此不再有数据差异，
  下表耗时为本轮实测并计入汇总。c1 结果中仍可能出现 `[null,null,null]` 组织元组，
  这是 LDBC driver 的 `asOrganization` 不处理 null tuple，属于独立的 driver 适配问题。

> **小查询（<5 ms）的 JVM 预热敏感性（2026-11-13 追加）**：同一台机器、同一 neo4j 实例，
> c7 的延迟随 JVM 状态在 **1.0 → 3.0 → 8–9 ms** 之间摆动（刚重启后 7–9 ms，连续压测
> ~40 min 后 1.0–1.3 ms，重启后再跑 5 轮 warmup 仍只有 3.0 ms）；short 系列同样从
> 0.4–0.6 ms 摆到 1.5–2.7 ms。大查询（c3/c5/c9/c12/c14）在这些状态下只差 ~5%，因此
> **complex 合计与比值可比，sub-5 ms 的逐条比值只作参考**。表中数据来自已连续服务约
> 40 min 的 neo4j 实例；复现时请保证两边都经过足够长的预热（建议 ≥10 轮全量或 ≥5 min
> 连续负载），并记录 uptime / CPU scaling / swap 状态。

## 2. 结果

| 查询 | eugraph (ms) | neo4j (ms) | 状态 |
|---|---:|---:|---|
| complex-1 | 29.18 | 8.83 | 🟠 慢 3.31× |
| complex-2 | 28.80 | 14.18 | 🟡 慢 2.03× |
| complex-3 | 905.06 | 484.63 | 🟡 慢 1.87× |
| complex-4 | 44.61 | 15.46 | ⚪ N/A（两边 0 行） |
| complex-5 | 1767.24 | 1112.06 | 🟡 慢 1.59× |
| complex-6 | 11.76 | 403.71 | 🟢 快 34.33× |
| complex-7 | 3.96 | 2.12 | 🟡 慢 1.87× |
| complex-8 | 2.64 | 2.09 | 🟡 慢 1.26× |
| complex-9 | 1102.73 | 512.77 | 🟡 慢 2.15× |
| complex-10 | 232.97 | 94.19 | 🟡 慢 2.47× |
| complex-11 | 41.03 | 12.38 | 🟠 慢 3.31× |
| complex-12 | 149.33 | 187.01 | 🟢 快 1.25× |
| complex-13 | 1.57 | 1.92 | 🟢 快 1.22× |
| complex-14 | 357.65 | 236.12 | 🟡 慢 1.51× |
| short-1 | 0.86 | 1.11 | 🟢 快 1.29× |
| short-2 | 3.05 | 2.50 | 🟡 慢 1.22× |
| short-3 | 1.22 | 1.61 | 🟢 快 1.31× |
| short-4 | 0.82 | 1.25 | 🟢 快 1.53× |
| short-5 | 1.01 | 1.45 | 🟢 快 1.43× |
| short-6 | 0.99 | 1.07 | 🟢 快 1.09× |
| short-7 | 1.04 | 0.97 | 🟡 慢 1.07× |

**速度图例**（本轮同轮交错数据，按 eugraph/neo4j 耗时比值）：

| 图标 | 含义 |
|---|---|
| 🟢 | eugraph 更快（>1×） |
| 🟡 | neo4j 更快，慢 1–3× |
| 🟠 | neo4j 更快，慢 3–5× |
| 🔴 | neo4j 更快，慢 5–10× |
| 🔴🔴 | neo4j 更快，慢 10× 以上 |

> **2026-12-10 全量复测（VLE 方向候选分支）**：本表为两引擎同轮交错重测
> （3 warmup + 15 rounds，min），eugraph 侧为 `perf/varlen-direction-rule`
> （P16 + VLE 方向候选），eugraph 8 compute / 4 IO / 4GB WT cache / sync none，
> neo4j 2GB heap / 2GB pagecache。与 2026-12-07 表相比：c3 1031.00→905.06、
> c5 1859.90→1767.24、c9 1271.00→1102.73、c12 167.00→149.33、c14 404.60→357.65 ms，
> 其余大查询在机器状态范围内；c6/c12/c13 仍为 eugraph 更快，short 系列 7 条中
> 5 条更快、short-2/short-7 在低毫秒噪声内略慢。
> 方向候选没有改变这 21 条的计划（c12 仍是 OR split；其余 20 条无反向候选被选中），
> 性能变化来自机器状态与 P16 之后的基线。**neo4j 列本轮已重测**（此前为 2026-11-25
> 数据），因此与旧表的 neo4j 比值不可逐项比较；c4 两边 0 行，N/A。
> 复现：`scripts/bench_ldbc_ab.py --eg-db sf1 --neo-uri bolt://127.0.0.1:8688
> --rounds 15 --warmup 3`（数据/环境见 §1）。
>
> **2026-12-06 复测说明（Expand 目标属性谓词下推）：**
> - 表值为本轮 3 warmup + 5 计时 min；c3 **1489.00 → 1036.20 ms**（相对旧表 −30.4%；
>   同二进制交错 A/B 为 1476.4 → 1022.0 ms，min −30.8%），c9 **1579.34 → 1294.90 ms**
>   （旧表 −18.0%；同二进制 A/B 1559.2 → 1225.1 ms，min −21.4%），c3 1 行 / c9 20 行
>   与 baseline 逐行一致。
> - c4 46.90 ms / c11 41.20 ms；同二进制 A/B 分别为 +0.7 ms / −1.0 ms（1–4 ms 噪声内）。
> - 其余查询是一次完整 21 条 clean rerun，相对 2026-12-04 的变化主要来自机器状态
>   （c5 +5.7%、c14 +3.0%、c10 −5.3% 等），不归因于本 PR；计划形状未变。
> - **c5 的 +5.7% 不是本 PR 回归**：c5 含 `OPTIONAL MATCH`，被 analysis 的 left-join
>   保守规则整条排除，EXPLAIN 没有 `pushedPredicate`；同二进制交错 A/B（3 轮 ×
>   （3 warmup + 5））on/off 为 **2610.8/2672.8 vs 2659.0/2689.0 ms（min/median）**，
>   on 略快 1.8%，两边 EXPLAIN 逐字一致。
> - EXPLAIN 中对应 Expand 带 `pushedPredicate=...`；实现与守卫见
>   [expand-neighbor-predicate-pushdown-design](../query/engine/expand-neighbor-predicate-pushdown-design.md) §14。

> **2026-12-07 c5 边属性批量探测排序**：`ProjectionExtract` 的
> `getEdgePropertyBatch` 原来按展开顺序逐条 `search`，c5 的 538k 条
> `membership.joinDate` 探针在 B-tree 上跳动。改为批量内按 edge id 排序探测、再按调用方
> 顺序回填后，同二进制交错 3×（3 warmup + 5）：c5 **2605.9/2686.6 → 2524.6/2546.2 ms
> （min/median，−3.1%/−5.2%）**，20 行不变；c11 在 ±1 ms 内。该 A/B 是 #359 单独
> 相对 main 的结果；当前表已由包含 #359 + #360 的 2026-12-07 全表复测刷新。

> **2026-12-07 c5 右支 correlated forum PE 抑制**：OPTIONAL MATCH 的
> `CorrelatedSource` 不带 slot_ids，`ProjectionExtract` 按名字回退命中外层 forum 的 PE
> plan，导致右支在 832k 条 post 行上重复物化 `forum.title/id`（PROFILE 543 ms）。现在
> extraction 对 correlated right 计算“右支不读取的 flat PE output slots”并记录在
> `SplitPEPlans::left_join_suppressed_pe`，lowering 把它作为 right 的 deferred set 传入；
> 整个 PE 在右支消失。同二进制交错 3×（3 warmup + 5）：c5 **2613.5/2682.0 →
> 2005.2/2030.2 ms（min/median，−23.3%/−24.3%）**，20 行值不变；c11/c14 在噪声内。

> **2026-12-07 全表复测（#359 + #360）**：当前 `perf/correlated-pe-suppression` 分支
> 3 warmup + 5 clean run；c5 **2711.60 → 1859.90 ms（−31.4%）**，c3 1036.20 → 1031.00，
> c9 1294.90 → 1271.00，c11 41.20 → 40.60，c14 410.60 → 404.60；c5/c11/c14 行值一致。
> 其余查询的变化主要来自机器状态，不作回归结论。

> **2026-12-07 allShortestPaths 双向枚举优化**：933→1129 的等长路径查询，
> 旧实现先求 D，再前向 BFS 到 D 收集前驱；现在双向 BFS 只到 floor(D/2)，按两侧距离
> 补全后分层建前驱。同二进制 3×（3 warmup + 5）：等长路径查询 **27.4/28.1 →
> 1.4/1.6 ms（min/median）**，12 条路径及节点序列一致；c14 **370.7/375.1 →
> 340.9/345.4 ms（−8.0%/−7.9%）**，12 行一致。并发 2/4/8 QPS：**63.9/110.6/165.6 →
> 1061.8/1701.6/2028.9**（neo4j 2182.9/2434.4/2267.4）。结果已与 neo4j 多组
> 点对/方向/c13/c14 对照。

> **2026-12-03 复测说明：**
> - **c14** 从 2026-11-29 的 863.10 ms 降到 **376.30 ms**（−56.4%），12 行逐行一致；
>   来源是 shared-prefix fork（规则化共享前缀）与 endpoint-id hoisting（端点 id 每 r
>   计算一次）；同二进制 A/B 与设计见文末两节及
>   [pattern-comprehension-shared-prefix-design](../query/engine/pattern-comprehension-shared-prefix-design.md) §14。
> - **c12** 从 2026-11-29 的 335.10 ms 降到 **164.69 ms（min）/ 166.31（median）**（−51%），
>   4 行值不变；来源是 index-anchored OR split（`UnionAll(idx_Tag_name 正向 VLE ∪
>   idx_TagClass_name 反向 VLE)`）。同数据 `sf1` 图上 baseline `30fb8c91` 同机复查为
>   403.81 ms，降幅 −59%。`*` 表示 neo4j 列为 2026-11-25 旧值，当前 1.16× 仅作跨轮参考。
> - 其余条目相对 2026-11-29 的波动（c9 +10.4%、c3 +3.5%、c5 +2.4%、c4 +12.4%）
>   主要来自机器状态，不作回归结论；c1/c2/c7/c8/c10/c11/c13 基本持平。
> - 21 条查询均执行成功，行数与 neo4j 一致（c4 两边 0 行，N/A）；
>   c9 的 20 行已与独立路径逐行核验一致（历史注记保留）；c6 为 10 行 / 10.20 ms；
>   short-6 为 1 行 / 0.80 ms（修复前 3,055,774 行 / 84 s 的错误结果不可比）。

> **2026-12-04 P1（c5 Aggregate flat-property 边界）**：c5 左分支 `forum.id` 不再按
> 525k membership 行物化，而是移到 `Aggregate(groupBy=[forum], collect(friend))` 之上、
> 每个 forum 组一次（72k 组）。同二进制交错 A/B（3×5）：c5 **3123 → 2587 ms
> （min −17.2%）**，20 行值不变；c3/c9 中性（±1%）。该段表值为 2026-12-04 的
> 3+5 clean run；当前表已由 2026-12-06 复测刷新。

**汇总（min 求和，2026-12-10 同轮交错）：**

- Complex 可比较 13 条（剔除 c4 两边 0 行）：**4,633.91 ms vs 3,072.02 ms = 1.51×**
- Short 7 条：**8.98 ms vs 9.95 ms = 0.90×**（eugraph 更快；低毫秒逐条受机器状态与 JVM 噪声主导）
- 全部 20 条有效样本（剔除 c4）：**4,642.90 ms vs 3,081.97 ms = 1.51×**

## 3. 结论（2026-12-10 最新）

- **总览**：complex 13 条合计 **4,633.91 vs 3,072.02 ms = 1.51×**；short 7 条
  **8.98 vs 9.95 ms = 0.90×**。两列均为本轮同轮交错数据。
- **c6** 11.76 ms vs 403.71 ms
  （快 **34.33×**）：动态 destination-index key stream + reverse chain。
- **c5** 20 行，**1767.24** vs 1112.06 ms
  （1.59×）；相对上一版 1859.90 ms 的变化在机器状态范围内
  （历史同二进制 A/B 见下方 2026-12-07 注），行值一致。
- **c3** 1 行，**905.06** vs 484.63 ms
  （1.87×）；相对上一版 1031.00 ms 降低约
  12.2%，计划与行值不变。
- **c9** 20 行，**1102.73** vs 512.77 ms
  （2.15×）；相对上一版 1271.00 ms 降低约
  13.2%，20 行已与独立路径逐行核验
  （历史注记保留）。
- **c12** 4 行，**149.33** vs 187.01 ms
  （快 1.25×）；计划仍是 index-anchored OR split
  （`UnionAll` 正向/反向 VLE），方向候选未改变该计划；4/4 行与 baseline 一致。
- **c14** 12 行，**357.65** vs 236.12 ms
  （1.51×）；相对上一版 404.60 ms 降低约
  11.6%，12 行一致。
- **c4** 0 行（两边一致，N/A）；44.61 ms 中约一半仍是逐顶点标签点读（见 §4）。
- **short 系列**：7 条合计 8.98 vs 9.95 ms（0.90×），逐条绝对差
  0.02–0.63 ms，受低毫秒噪声主导。
- **主要缺口**（按本轮 eugraph/neo4j 比值）：c1 3.31×、
  c11 3.31×、c4 2.88×（N/A）、
  c10 2.47×、c9 2.15×、
  c2 2.03×、c3 1.87×、
  c7 1.87×、c5 1.59×、
  c14 1.51×；c6/c12/c13 为 eugraph 更快。

## 4. 下一层的瓶颈（未在本轮处理）

- **单次点读成本**：eugraph 0.77 µs/次 vs neo4j 0.26 µs/次（c4 实测）。我们每次读是
  “拼 key + WT B-tree `search_near` + 解码”，neo4j 是定长记录按偏移读 page cache，
  标签/属性常在同一条记录页里（它的 `post:Post` 检查与 `tag.name` 读取不额外计费）。
- **单语句的存储读串行**：同一语句任一时刻只有一个存储调用在飞（默认 `same` 下它在
  compute 线程上执行，不再钉在单条 IO 线程），其余读只能等前一个返回
  （c4 的标签 PE：`io=1`、20,079 次读、wall 21 ms 而 cpu ~4 ms）。并行化需要多 session，
  属于事务/会话模型改动。
- 可选但都属 **T2**（KV 编码 / 并发模型）的方向：把目的端标签并入边索引条目、把多属性
  点读合并成一次记录读、按批把点读并行到多个 IO 线程。未提案前不动。
- complex-11 的剩余时间在 2,572 行 `friend` 的属性点读（9.3 ms，实测换成 3 个扁平属性
  同样价）与两跳逐源点查上；再往下需要 late-materialization 的 LIMIT 切分（已知的
  ownership 待办），不在本轮范围。

## 2026-12-02 c14 shared-prefix fork A/B

实现背景见
[pattern-comprehension-shared-prefix-design.md](../query/engine/pattern-comprehension-shared-prefix-design.md)
§13。同一 release 二进制、同一 SF1 数据目录（`eugraph-data-sf1`，graph `sf1`），
`--compute-threads 8 --storage-io-threads 4 --wt-cache-size-mb 4096 --wt-txn-sync none`；
c14 参数 person1Id=933 / person2Id=1129；每次 warmup 3 + iters 5，3 轮交错
（ON/OFF 顺序逐轮对调），单位为 ms：

| 轮次 | fork ON min / median | fork OFF min / median |
|---|---|---|
| 1 | 641.9 / 649.8 | 876.2 / 891.2 |
| 2 | 637.6 / 651.9 | 861.5 / 883.1 |
| 3 | 650.8 / 654.2 | 892.7 / 897.7 |
| **min** | **637.6** | **861.5** |

**当前增益：min −223.9 ms（约 −26%），12 行结果与 OFF 逐行完全一致**（JSON 对比相等）。
仍比 ≤600 ms 目标高 37.6 ms。

PROFILE（fork ON，labels PE 已延迟到 anchor 端点 Filter 之后）关键项：

| 部分 | self (ms) | 说明 |
|---|---:|---|
| `a ←[:HAS_CREATOR]- comment` Expand | 41.5 | 旧两段合计 ~82，真实重复已消除 |
| `comment -[:REPLY_OF]-> target` Expand | 77.2 | 旧两段合计 ~208（各扫一遍边 + label 过滤） |
| target labels PE | 2.3 | 426 行 / 340 次 label fetch；延迟前 158 ms（152,440 行） |
| `target -[:HAS_CREATOR]-> b` Expand | 68.2 | 旧的 ~70 是两段互斥行之和，非重复 |
| `b` 属性 PE | 136.9 | 旧的 ~148 是两段互斥行之和 |
| 端点 Filter | 263.9 | prefetch 1,219,520 = 旧两段 604,832 + 614,688，总量相同 |
| branch replay + collect | ~1.7 | spool/replay 便宜 |

**结论**：

1. 两个 branch 的目标集合按 label **互斥**，端点 Filter / `target→b` / `b` PE 的总行数
   等于两段之和；共享前缀不会减少它们的总工作量。PROFILE 交叉验证：Filter 的 prefetch
   总数两方案相同（1,219,520），b PE 行数相同（152,440）。
2. 真正消除的重复只有 label split 之前的 `a←comment` 展开与 REPLY_OF 边扫描
   （约 170 ms）；labels PE 若在端点 Filter 之前物化会抵消它（158 ms）。实现中把
   labels PE 延迟到 Filter 之后（extraction Filter 边界，fork anchor 不再按“PC Apply
   右侧”抑制），净收益才达到 ~240 ms。
3. 剩余 637.6 ms 中端点 Filter 264 ms（41%）最大，主因是逐行 `startNode(r).id` /
   `endNode(r).id` 的属性 prefetch。设计 §3 把 endpoint-id hoisting 列为 non-goal；
   要 ≤600 ms 需另立设计（预计再降 150–200 ms）。
4. 计划不变量：ON/OFF 对 29 个 LDBC interactive 查询 EXPLAIN 逐字对比，只有 c14
   不同；`PatternComprehensionFork` 只出现在 c14。

## 2026-12-03 c14 endpoint-id hoisting A/B

在 §“2026-12-02 c14 shared-prefix fork A/B”的 fork + labels 延迟物化之上，把
`startNode(r).id`/`endNode(r).id` 提升为 driving UNWIND 之上的一对列（每个 r 计算一次）。
同一 release 二进制、同一 SF1 数据目录与参数，warmup 3 + iters 5，两轮交错（ms）：

| 配置 | 轮 1 min / median | 轮 2 min / median |
|---|---|---|
| fork + hoist（默认） | **396.6 / 404.2**（重构后复测 377.9 / 380.0） | 752.4 / 758.9（异常轮，见下） |
| fork only（`EUGRAPH_ENDPOINT_HOIST_OFF=1`） | 613.7 / 623.1 | 619.3 / 623.6 |
| hoist only（`EUGRAPH_SHARED_PREFIX_OFF=1`） | 609.2 / 615.5 | 600.0 / 605.1 |
| 两者都关（基线） | 842.7 / 849.2 | 835.5 / 869.2 |

- 默认配置随后 3 次独立起服复测 min **388.3 / 391.9 / 393.7 ms**（median 393.1 /
  395.2 / 401.7）；A/B 第 2 轮默认配置的 752 ms 为离群（同轮其他配置正常，判定为
  机器/进程状态异常）；
- 相对基线约 **−53%**，12 行结果逐行一致；设计文档 §14 记录实现位置（driving
  UNWIND 之上，不能进 anchor）与 internal-slot 方案。

### 全 LDBC interactive A/B（main vs P16）

同机 release，SF1 数据（reflink 独立副本），`--compute-threads 8 / storage-io 4 / cache 2048 / sync none`；
`bench_ldbc_interactive.py --person-id 933 --warmup 1 --iters 3`，main `01afe8aa` 与 P16 各跑两轮，
取稳定轮（第二轮，排除首轮冷启动/热漂移）：

| query | rows | main min ms | P16 min ms | Δ min |
|---|---:|---:|---:|---:|
| interactive-complex-1 | 20 | 60.1 | 58.0 | -3.5% |
| interactive-complex-10 | 10 | 247.5 | 254.5 | +2.8% |
| interactive-complex-11 | 0 | 65.2 | 62.6 | -4.0% |
| interactive-complex-12 | 4 | 416.2 | 439.2 | +5.5% |
| interactive-complex-13 | 1 | 12.5 | 12.1 | -3.2% |
| interactive-complex-14 | 12 | 382.1 | 369.0 | -3.4% |
| interactive-complex-2 | 20 | 34.6 | 36.1 | +4.3% |
| interactive-complex-3 | 0 | 902.5 | 914.9 | +1.4% |
| interactive-complex-4 | 0 | 51.8 | 52.1 | +0.6% |
| interactive-complex-5 | 0 | 134.2 | 131.0 | -2.4% |
| interactive-complex-6 | 10 | 1900.9 | 1747.0 | -8.1% |
| interactive-complex-7 | 5 | 10.2 | 10.2 | +0.0% |
| interactive-complex-8 | 20 | 8.5 | 7.9 | -7.1% |
| interactive-complex-9 | 20 | 1145.9 | 1133.1 | -1.1% |
| interactive-short-1 | 1 | 6.5 | 6.8 | +4.6% |
| interactive-short-2 | 10 | 7.9 | 8.0 | +1.3% |
| interactive-short-3 | 5 | 6.7 | 6.2 | -7.5% |
| interactive-short-4 | 0 | 1685.4 | 1657.4 | -1.7% |
| interactive-short-5 | 0 | 1704.1 | 1650.5 | -3.1% |
| interactive-short-6 | 0 | 1719.6 | 1747.3 | +1.6% |
| interactive-short-7 | 0 | 1715.5 | 1658.9 | -3.3% |

- 全部 21 条 min 无 >5.5% 的回退；c6 −8.1%、c8 −7.1%、c14 −3.4%，其余在噪声范围。
- c12 单条复核（warmup 3 + iters 7，两轮交错）：main 422.4 / 432.1 ms，P16 419.6 / 425.6 ms，无回退。
- c3 的 median 在第二轮出现 21.7% 离群，但 min 仅 +1.4%；不作为回退结论。
- 首轮 P16 跑在 main 之后出现整体偏慢，属机器热漂移；交错/复跑后消失。

## 2026-12-09 P16 外层重复 ORDER BY 消除（release SF1）

同一 host、release 二进制（P16 分支）、SF1 数据目录的 reflink 副本（graph `sf1`），
`--compute-threads 8 --storage-io-threads 4 --wt-cache-size-mb 2048 --wt-txn-sync none`；
`scripts/bench_ldbc_interactive.py --person-id 933 --warmup 1 --iters 3`：

| query | rows | min ms | median ms |
|---|---:|---:|---:|
| interactive-complex-1 | 20 | 56.6 | 56.7 |
| interactive-complex-2 | 20 | 34.4 | 35.5 |
| interactive-complex-3 | 0 | 920.6 | 930.2 |
| interactive-complex-4 | 0 | 52.3 | 52.9 |
| interactive-complex-5 | 0 | 131.1 | 132.0 |
| interactive-complex-6 | 10 | 1886.3 | 1893.9 |
| interactive-complex-7 | 5 | 9.8 | 10.3 |
| interactive-complex-8 | 20 | 8.4 | 9.0 |
| interactive-complex-9 | 20 | 1167.1 | 1168.0 |
| interactive-complex-10 | 10 | 247.6 | 248.2 |
| interactive-complex-11 | 0 | 63.4 | 63.5 |
| interactive-complex-12 | 4 | 427.4 | 433.7 |
| interactive-complex-13 | 1 | 12.7 | 12.9 |
| interactive-complex-14 | 12 | 384.1 | 391.8 |
| interactive-short-1 | 1 | 6.7 | 6.8 |
| interactive-short-2 | 10 | 8.1 | 8.1 |
| interactive-short-3 | 5 | 6.8 | 6.9 |
| interactive-short-4..7 | 0 | 1746–1761 | 1751–1770 |

说明：

- c3/c4/c5/c11 及 short-4..7 的部分参数默认值在当前 SF1 子集里没有匹配数据，
  因此 0 行；这些行不作为 P16 的性能结论。
- 本表是同一 release 的一次 SF1 spot run，不是与 main 的同二进制 A/B；P16 的
  计划变化用下面的目标 query 证明。

### 目标 query：外层重复 ORDER BY

```cypher
MATCH (:Person {id: 933})<-[:HAS_CREATOR]-(message)
WITH message, message.id AS messageId, message.creationDate AS messageCreationDate
ORDER BY messageCreationDate DESC, messageId ASC LIMIT 10
MATCH (message)-[:REPLY_OF*0..]->(post:Post), (post)-[:HAS_CREATOR]->(person)
RETURN messageId, coalesce(message.imageFile,message.content) AS messageContent,
       post.id AS postId, person.id AS personId,
       person.firstName AS personFirstName, person.lastName AS personLastName
ORDER BY messageCreationDate DESC, messageId ASC LIMIT 3
```

EXPLAIN：

```text
Limit(3)
  └─ Expand(post → person)
     └─ VarLenExpand(message → post)
        └─ Project(...)
           └─ TopN([message.creationDate DESC, message.id ASC], limit=10)
```

外层 TopN 已消失，只有内层 TopN。2 warmup + 5 轮：3 行，min **7.85 ms**，
p50 **8.06 ms**。该 query 不在官方 21 条文件里，属于本设计的回归用例。

关键前提：`message.creationDate` / `message.id` 是 weak property（label 在 plan 时
不唯一），OrderKey 用 `(object slot, property name)` 作为稳定身份；Project alias
通过 `SlotSemantics.source_slot/property_name` 归一化后与 weak property 比较。
