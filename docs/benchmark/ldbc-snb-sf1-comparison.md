# LDBC SNB Interactive SF1 对照（最终版）

> 最新测量：2026-12-04（`perf/correlated-demand-scope` release 构建）。**本轮只更新
> complex-5 行**：该改动只影响含 correlated join（LeftJoin/SemiJoin/Apply）的计划，
> c3/c9 等其余行未重测，保留 2026-12-04 P1 轮值，跨轮绝对值不可逐项比较。
> warmup 3 + 5 轮计时取 min；neo4j 列为 2026-11-25 同机数据，跨轮比值仅供参考）；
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
> 本轮 eugraph 数据来自 `perf/c14-shared-prefix-fork`（在 2026-12-01 基础上加入
> c14 shared-prefix fork + endpoint-id hoisting）；c14 相对 2026-11-29 的 863.10 ms
> 降到 376.30 ms（同数据集、同参数；同二进制 A/B 见文末两节）。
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
- 测量：2026-12-03（eugraph 侧，同机；neo4j 列为 2026-11-25 同机数据）；
  **3 轮 warmup + 5 轮计时**，取 min；客户端为官方 Bolt driver。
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
| complex-1 | 29.14 | 15.50 | 🟡 慢 1.88× |
| complex-2 | 36.01 | 15.70 | 🟡 慢 2.29× |
| complex-3 | 1489.00 | 460.80 | 🟠 慢 3.23× |
| complex-4 | 46.34 | 16.50 | ⚪ N/A（两边 0 行） |
| complex-5 | 1961.00 | 1168.20 | 🟡 慢 1.68× |
| complex-6 | 11.55 | 427.80 | 🟢 快 37.03× |
| complex-7 | 3.50 | 2.80 | 🟡 慢 1.25× |
| complex-8 | 2.16 | 2.90 | 🟢 快 1.34× |
| complex-9 | 1579.34 | 531.60 | 🟡 慢 2.97× |
| complex-10 | 248.53 | 144.80 | 🟡 慢 1.72× |
| complex-11 | 40.47 | 18.70 | 🟡 慢 2.16× |
| complex-12 | 160.17 | 197.70 | 🟢 快 1.23×* |
| complex-13 | 0.99 | 2.30 | 🟢 快 2.31× |
| complex-14 | 398.71 | 308.70 | 🟡 慢 1.29× |
| short-1 | 0.71 | 1.70 | 🟢 快 2.41× |
| short-2 | 2.08 | 2.70 | 🟢 快 1.30× |
| short-3 | 0.83 | 1.70 | 🟢 快 2.04× |
| short-4 | 0.55 | 1.40 | 🟢 快 2.55× |
| short-5 | 0.61 | 1.50 | 🟢 快 2.47× |
| short-6 | 0.77 | 2.10 | 🟢 快 2.74× |
| short-7 | 0.84 | 1.50 | 🟢 快 1.78× |

**速度图例**（neo4j 列为 2026-11-25 同机数据，按 eugraph/neo4j 耗时比值）：

| 图标 | 含义 |
|---|---|
| 🟢 | eugraph 更快（>1×） |
| 🟡 | neo4j 更快，慢 1–3× |
| 🟠 | neo4j 更快，慢 3–5× |
| 🔴 | neo4j 更快，慢 5–10× |
| 🔴🔴 | neo4j 更快，慢 10× 以上 |

> **2026-12-03 复测说明：**
> - **c14** 从 2026-11-29 的 863.10 ms 降到 **376.30 ms**（−56.4%），12 行逐行一致；
>   来源是 shared-prefix fork（规则化共享前缀）与 endpoint-id hoisting（端点 id 每 r
>   计算一次）；同二进制 A/B 与设计见文末两节及
>   [pattern-comprehension-shared-prefix-design](../query/engine/pattern-comprehension-shared-prefix-design.md) §14。
> - **c12** 从 2026-11-29 的 335.10 ms 降到 **164.69 ms（min）/ 166.31（median）**（−51%），
>   4 行值不变；来源是 index-anchored OR split（`UnionAll(idx_Tag_name 正向 VLE ∪
>   idx_TagClass_name 反向 VLE)`）。同数据 `sf1` 图上 baseline `30fb8c91` 同机复查为
>   403.81 ms，降幅 −59%。`*` 表示 neo4j 列为 2026-11-25 旧值，1.20× 仅作跨轮参考。
> - 其余条目相对 2026-11-29 的波动（c9 +10.4%、c3 +3.5%、c5 +2.4%、c4 +12.4%）
>   主要来自机器状态，不作回归结论；c1/c2/c7/c8/c10/c11/c13 基本持平。
> - 21 条查询均执行成功，行数与 neo4j 一致（c4 两边 0 行，N/A）；
>   c9 的 20 行已与独立路径逐行核验一致（历史注记保留）；c6 为 10 行 / 10.20 ms；
>   short-6 为 1 行 / 0.80 ms（修复前 3,055,774 行 / 84 s 的错误结果不可比）。

> **2026-12-04 P1（c5 Aggregate flat-property 边界）**：c5 左分支 `forum.id` 不再按
> 525k membership 行物化，而是移到 `Aggregate(groupBy=[forum], collect(friend))` 之上、
> 每个 forum 组一次（72k 组）。同二进制交错 A/B（3×5）：c5 **3123 → 2587 ms
> （min −17.2%）**，20 行值不变；c3/c9 中性（±1%）。表值来自本轮 3+5 clean run。
>
> **2026-12-04 correlated right sub-plan demand scope（c5 右分支）**：LeftJoin 右侧
> correlated 子计划不再为外层输出列（`forum.title/id`）做逐行 `ProjectionExtract`；
> c5 右分支 832,748 行 × 2 列的 0.5s 物化消失，改由 join 之上的现有边界物化。
> 同二进制交错 A/B（3×5，`EUGRAPH_CORRELATED_SCOPE_OFF=1`）：OFF min 2609.8 /
> med 2639.7 → ON min **1961.0** / med 1993.3（**min −24.9%**，逐轮配对 −574/−767/−637 ms）；
> c3、c9 计划都不含 correlated join，代码路径不进入，A/B 中性（min −0.3% / −1.9%，
> 属噪声）；21 条查询行值逐条一致（c5 20 行）。**表内只更新 c5 行（本轮 ON 的 3 轮
> 最小值）；c3/c9 行保留 P1 轮值，不把跨轮机器波动记作本改动的效果。**

**汇总（min 求和，2026-12-04 eugraph vs 2026-11-25 neo4j，跨轮比值仅供参考）：**

- Complex 可比较 13 条（剔除 c4 两边 0 行）：**5,960.59 ms vs 3,297.50 ms = 1.81×**
- Short 7 条：**6.39 ms vs 12.60 ms = 0.51×**（eugraph 更快；亚毫秒逐条受噪声主导）
- 全部 20 条有效样本（剔除 c4）：**5,966.98 ms vs 3,310.10 ms = 1.80×**

## 3. 结论（2026-12-04 最新）

- **总览**：complex 13 条合计 **5,960.59 vs 3,297.50 ms = 1.81×**（neo4j 为 2026-11-25
  同机数据，跨轮仅作参考）；short 7 条 **6.39 vs 12.60 ms = 0.51×**。
- **c6** 11.55 ms vs 427.80 ms（快 **37.04×**）：动态 destination-index key stream + reverse chain。
- **c3** 1 行，1489.00 vs 460.80 ms（3.23×）；链式范围谓词合并修复后两边结果一致。
- **c9** 1579.34 ms（2.97×）；20 行结果已与独立路径逐行核验（历史注记保留）。
- **c12** 4 行，**160.17** vs 197.70 ms（1.23×，跨轮参考）；相对 2026-11-29 的
  335.10 ms 降低 **52%**（同数据 `sf1` 图；baseline `30fb8c91` 复查 403.81 ms），
  来自 index-anchored OR split；行值 4/4 与 baseline 一致。
- **c14** 12 行，**398.71** vs 308.70 ms（1.29×）；相对 2026-11-29 的 863.10 ms 降低
  **53.8%**，来自 shared-prefix fork + endpoint-id hoisting（12 行一致；A/B 见文末两节）。
- **c4** 0 行（两边一致，N/A）；46.34 ms 中约 21 ms 仍是逐顶点标签点读（见 §4）。
- **short 系列**：7 条合计 6.39 vs 12.60 ms（0.51×），逐条绝对差 0.1–1.0 ms，受亚毫秒噪声主导。
- **c5** 20 行，**1961.00** vs 1168.20 ms（1.68×）；相对 P1 后的 2565.55 ms 再降
  **23.6%**，来自 correlated right sub-plan 需求作用域（右分支不再物化外层输出列）。
- **主要缺口**（按本轮比值）：c3 3.23×、c9 2.97×、c2 2.29×、c11 2.16×、c1 1.88×、
  c5 1.68×、c14 1.29×。c12 为 1.23×（跨轮参考）。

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
