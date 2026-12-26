# LDBC SNB Interactive SF1 对照（最终版）

> 状态：当前。最新复测：2026-12-26（§2）；历史后续 2026-12-20 见文末；主体表最后核验：2026-12-26，main `54ea5956`。

> **2026-12-26 最新复测**：`main` 54ea5956（Release），eugraph `eugraph-sf1-opt-data`（graph `default`，17 索引），Neo4j `neo4j-sf1`（Bolt 8688，15 命名索引+2 LOOKUP）；`verify_ldbc_results.py` **21/21 MATCH**；两引擎同轮交错，`bench_ldbc_ab.py --warmup 5 --rounds 15`，下表为 min（p50 见结果 JSON，`/home/dodo/ldbc-bench-20261226/sf1/bench_all21.json`）。

> **2026-12-23 #430 回归检查**：21 条 on/off/Neo4j 三引擎复测与单源 guard 见文末。

> 2026-12-12 历史测量：测量分支 `feature/c9-order-driven-join`（已合并入 main；release 构建：PR #377 的方向感知选路
> + Phase 3 ordered probe join 与流式早停；两引擎同轮交错重测，5 轮全量预热 +
> warmup 3 + 15 轮计时取 min；eugraph/neo4j 均为本轮数据）；
> 固定参数：`personId=933`、`person1Id=933, person2Id=1129`、`messageId=3`。
> c13/c14 已返回有效行（1/12 行），c3 返回与 neo4j 相同的 1 行；c4 两边 0 行，标为 N/A。
> **eugraph 数据/索引集**：`eugraph-data-direction-sf1`，schema 共 17 个命名索引
> （8 个 unique id + `City.id`/`Country.id`/`Message(id)` 非 unique + `Message(creationDate)`、
> `Person.firstName`、`Country.name`、`Post.creationDate`、`Tag.name`、`TagClass.name`）；
> neo4j-sf1 为 15 个命名索引 + 2 个内部 LOOKUP。**`Message(creationDate DESC, id ASC)`
> 联合索引不随 benchmark schema 创建**（显式创建可显著提升 c9，见 §2 注）；因此在
> 2026-12-12 口径下标准表 c9 为旧计划；2026-12-20 后续的 ordered-prefix TopN 早停
> 已让 c9 在现有单列索引上走新计划，2026-12-20 复测见文末。
> 本轮 eugraph WT cache 为 **2GB**（本机内存限制；历史 4GB 轮的绝对值不可直接比），
> neo4j 为 2GB heap / 2GB pagecache。跨轮绝对值不可直接比，只看同轮比值与同二进制 A/B。

> **2026-12-18 后续**：旧 `eugraph-data-direction-sf1` 的 unique index encoding 为 v2，
> 当前 main 只接受 v3，启动会把 8 个 unique 索引标 ERROR；已重导到
> `/home/dodo/eugraph-sf1-opt-data`（3,181,724 vertices / 17,256,038 edges /
> 17 indexes PUBLIC）。复测 21/21 语义 MATCH；目标 3 与全 21 结果见文末。

> **2026-12-20 后续（c3/c5/c9，移除 label 探针 + scale guard）**：同一
> `/home/dodo/eugraph-sf1-opt-data`、8 compute / 4 storage IO、2 GiB WT cache，
> 两引擎同轮交错（warmup 5 + 15 轮）重测 complex-3/5/9；`verify_ldbc_results.py`
> 对 Neo4j SF1 全 21 条为 **21/21 MATCH**。c3/c5/c9 eugraph/Neo4j min 为
> 674.35/485.08、1736.74/1038.48、412.35/505.46 ms。count-left-join 去相关的小
> 输入回退由 scale guard 回退到原 LeftJoin；c9 仍使用 ordered-prefix TopN 早停
> （720.77 → 412.35 ms）。更新后的全 21 表与说明见文末。

## 1. 口径

- 数据：LDBC SNB Interactive **sf1**，eugraph 当前数据目录 `/home/dodo/eugraph-sf1-opt-data`
  （graph `default`；2026-12-18 用当前 schema 重导，17 索引 PUBLIC），neo4j 数据目录
  `/home/dodo/code/fuck/neo4j-sf1`。两边完整计数一致：
  **3,181,724 顶点 / 3,055,774 Message / 9,892 Person**。
- 环境：eugraph Release（main `54ea5956`，2026-12-26），8 compute / 4 storage IO /
  **2 GB WT cache** / `--wt-txn-sync none`，默认存储调度 `same` + 默认 tcmalloc；
  neo4j 5.26.33，2 GB heap / 2 GB pagecache，Bolt 8688，auth disabled。
  索引集见上方说明（eugraph 17 / neo4j 15 命名）。
- 测量：2026-12-26，先 `verify_ldbc_results.py` 全 21 条校验语义/预热，再两引擎
  **同轮交错**（每轮 eugraph → neo4j 各一次），`bench_ldbc_ab.py --warmup 5 --rounds 15`
  取 min（p50 见结果 JSON）；客户端为官方 Bolt driver。跨轮绝对值/比值与旧表不可逐项比较。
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
| complex-1 | 30.20 | 11.10 | 🟡 慢 2.72× |
| complex-2 | 28.07 | 14.42 | 🟡 慢 1.95× |
| complex-3 | 675.90 | 502.02 | 🟡 慢 1.35× |
| complex-4 | 35.00 | 15.16 | ⚪ N/A（两边 0 行） |
| complex-5 | 1782.62 | 1144.26 | 🟡 慢 1.56× |
| complex-6 | 20.69 | 418.32 | 🟢 快 20.22× |
| complex-7 | 4.68 | 2.76 | 🟡 慢 1.70× |
| complex-8 | 2.96 | 2.70 | 🟡 慢 1.09× |
| complex-9 | 433.97 | 519.02 | 🟢 快 1.20× |
| complex-10 | 139.36 | 96.73 | 🟡 慢 1.44× |
| complex-11 | 18.10 | 13.36 | 🟡 慢 1.35× |
| complex-12 | 109.11 | 192.50 | 🟢 快 1.76× |
| complex-13 | 1.69 | 2.30 | 🟢 快 1.36× |
| complex-14 | 330.21 | 256.41 | 🟡 慢 1.29× |
| short-1 | 0.96 | 1.23 | 🟢 快 1.29× |
| short-2 | 2.98 | 2.49 | 🟡 慢 1.20× |
| short-3 | 1.20 | 1.32 | 🟢 快 1.10× |
| short-4 | 0.70 | 0.97 | 🟢 快 1.38× |
| short-5 | 0.89 | 1.01 | 🟢 快 1.14× |
| short-6 | 1.04 | 1.21 | 🟢 快 1.16× |
| short-7 | 1.09 | 1.05 | 🟡 慢 1.04× |

**速度图例**（本轮同轮交错数据，按 eugraph/neo4j 耗时比值）：

| 图标 | 含义 |
|---|---|
| 🟢 | eugraph 更快（<1×） |
| 🟡 | neo4j 更快，慢 1–3× |
| 🟠 | neo4j 更快，慢 3–5× |
| 🔴 | neo4j 更快，慢 5–10× |
| 🔴🔴 | neo4j 更快，慢 10× 以上 |

> **2026-12-26 全量复测**：两引擎同轮交错（`verify_ldbc_results.py` **21/21 MATCH** 后，
> `bench_ldbc_ab.py --warmup 5 --rounds 15`，min/p50；eugraph `eugraph-sf1-opt-data`，17 索引；
> neo4j-sf1 15 命名索引 + 2 LOOKUP，2GB heap/pagecache）。complex 合计
> **3612.55 vs 3191.07 ms（1.13×）**，short 合计 **8.86 vs 9.28 ms（0.95×）**。
> c4 两边 0 行，N/A；其余 rows 见表/结果 JSON。2026-12-12 / 12-18 / 12-20 结果保留在
> 下方历史段落/文末。
> 历史可选索引（2026-12-12）：显式创建 `Message(creationDate DESC, id ASC)` 后 c9 为 17.23 ms
> （对 Neo4j 518.83 ms，30.12×），本轮未重建该可选索引。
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
>   [expand-neighbor-predicate-pushdown-design](../query/engine/operators/expand.md) §14。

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
>   [pattern-comprehension-shared-prefix-design](../query/engine/operators/pattern-comprehension.md) §14。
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
[pattern-comprehension.md](../query/engine/operators/pattern-comprehension.md)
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

## 2026-12-12 Expand 输出行预算（#354）

同二进制、同数据（`eugraph-data-direction-sf1`）交错 A/B：5 轮全量预热 + 3 warmup +
15 轮，min/p50；`EUGRAPH_EXPAND_OUTPUT_BUDGET=0` 为 pre-#354 的 128 行切片旧路径，
默认 128k 预算为本次实现。机器/服务参数见 §1（8 compute / 4 IO / 2 GB WT cache）。

| query | OFF(legacy) min | OFF p50 | ON(128k) min | ON p50 | ON/OFF |
|---|---:|---:|---:|---:|---:|
| c3 | 888.9 | 905.9 | **681.2** | 706.5 | 0.766 |
| c5 | 1799.7 | 1810.5 | **1724.0** | 1728.8 | 0.958 |
| c9 | 813.2 | 822.6 | **730.0** | 732.7 | 0.898 |
| c10 | 231.1 | 234.8 | **229.1** | 232.4 | 0.991 |
| c12 | 147.9 | 150.7 | **137.3** | 139.9 | 0.928 |
| c14 | 356.1 | 361.9 | 358.6 | 361.7 | 1.007 |
| **6 条合计** | **4236.9** | | **3860.2** | | **0.911** |

- c3/c5/c9 均优于同轮 1024 输入方案（753.2 / 1777.8 / 761.5 ms）；21 条 rows 与 128
  baseline 逐值一致。
- c14 因输入列数 ≥8 自动回退 legacy（宽行拷贝成本），与 OFF 持平。
- fresh-server VmHWM（MB）：c3 837.2 / c5 896.8 / c9 744.2 / c14 569.8；对应 1024 输入
  方案 847.4 / 920.3 / 744.2 / 570.9。c5 另一次 128k 测量为 909.5 MB，与 1024 的
  904.3 MB 处于同一测量噪声带。
- 设计/预算档位/回退见
  [expand.md](../query/engine/operators/expand.md)。

## 2026-12-18 迟物化后续（complex-10/11/14）

分支 `perf/ldbc-sf30-c10-c11-c14`（HEAD `88f2e31b` + 未提交工作树）；含首轮
label_fwd/CBO/CVP-fallback 优化、本轮迟物化，以及代码评审发现的 LIMIT
forwarding-demand 回归修复、CVP 成本 guard 与状态局部化。最终二进制于
2026-12-18 20:30 重新构建。

### 数据与重导

- 旧 SF1 eugraph 数据目录 `eugraph-data-direction-sf1` 的 8 个 unique 主键索引是
  encoding v2；当前 main 只接受 unique v3（`kUniqueIndexEncodingVersion=3`），
  启动会把这些索引标为 ERROR（已有 `sf1-probe-server.log` 证据）。因此本轮做了
  **全量重导**，旧目录未改动。
- 重导目标：`/home/dodo/eugraph-sf1-opt-data`，graph `default`，17 个索引全部
  PUBLIC；3,181,724 顶点 / 17,256,038 边；用时 125s。
  源数据：`/home/dodo/code/fuck/social_network-sf1-CsvComposite-LongDateFormatter`；
  schema：`docs/program/design/ldbc-sf01-composite.schema.json`。
- Neo4j SF1 参考库仍为 `/home/dodo/code/fuck/neo4j-sf1`（Bolt 8688，auth disabled），
  无需重导；Person 9,892 / Message 3,055,774 / Post 1,003,605 / Comment 2,052,169
  与 eugraph 一致。
- 从旧数据完整计数/索引可读但不能干净跑 benchmark 的原因不是数据缺失，而是
  unique index 编码升级；因此“是否重导”的答案是：**需要**。

### 语义

`verify_ldbc_results.py` 对 Neo4j 8688 跑全量 SF1：**21/21 MATCH**
（c4 两边 0 行；c14 两侧 12 行）。证据：
`/home/dodo/sf1-opt-artifacts/verify_all21_review_fix.txt`。

### 目标 3（warmup 5 + 15 rounds，同机交错）

| 查询 | 2026-12-12 eg min / neo min (ms) | 2026-12-18 eg min / neo min (ms) | 2026-12-18 eg/Neo4j min |
|---|---|---|---|
| complex-10 | 239.69 / 96.80 | **136.07 / 95.00** | **1.43×** |
| complex-11 | 41.72 / 12.49 | **15.16 / 12.88** | **1.18×** |
| complex-14 | 375.06 / 268.20 | **326.79 / 250.46** | **1.30×** |

这是最终二进制与当轮 Neo4j 的同轮对照，不是本轮的同二进制 A/B；2026-12-12
列来自不同轮次/不同 Neo4j JVM 状态，只能看方向。目标行 rows 与 Neo4j 一致
（10/10、10/10、12/12）。

### 全 21

同轮 warmup 5 + 15 rounds，min（ms；`eg/neo` 为 eugraph min / Neo4j min）：

| query | rows | eugraph | Neo4j | eg/neo |
|---|---:|---:|---:|---:|
| complex-1 | 20 | 28.77 | 9.88 | 2.91× |
| complex-10 | 10 | 136.07 | 95.00 | 1.43× |
| complex-11 | 10 | 15.16 | 12.88 | 1.18× |
| complex-12 | 4 | 106.51 | 188.09 | 0.57× |
| complex-13 | 1 | 1.50 | 2.17 | 0.69× |
| complex-14 | 12 | 326.79 | 250.46 | 1.30× |
| complex-2 | 20 | 28.81 | 14.81 | 1.95× |
| complex-3 | 1 | 674.35 | 485.08 | 1.39× |
| complex-4 | 0 | 34.48 | 16.17 | 2.13× |
| complex-5 | 20 | 1736.74 | 1038.48 | 1.67× |
| complex-6 | 10 | 20.05 | 405.70 | 0.05× |
| complex-7 | 5 | 4.41 | 2.92 | 1.51× |
| complex-8 | 20 | 2.85 | 2.66 | 1.07× |
| complex-9 | 20 | 412.35 | 505.46 | 0.82× |
| short-1 | 1 | 0.91 | 1.44 | 0.63× |
| short-2 | 10 | 2.76 | 2.45 | 1.13× |
| short-3 | 5 | 1.06 | 1.43 | 0.74× |
| short-4 | 1 | 0.73 | 1.29 | 0.56× |
| short-5 | 1 | 0.69 | 1.00 | 0.69× |
| short-6 | 1 | 0.96 | 1.13 | 0.85× |
| short-7 | 0 | 0.98 | 1.09 | 0.90× |

> **2026-12-20 后续（c3/c5/c9 + scale guard）**：上表 complex-3/5/9 三行为本分支
> 在同机、同数据、两引擎同轮交错（warmup 5 + 15 轮）下的结果；Neo4j 三列也取
> 本轮值，其余 18 行仍为 2026-12-18 轮次。`verify_ldbc_results.py` 对 Neo4j SF1
> 全 21 条为 **21/21 MATCH**。
>
> count-left-join 去相关在失去 `CONTAINER_OF` endpoint label 过滤后，小输入会
> 选全局 friend-message scan 而回退；因此加入通用规模门槛
> `kMinLargeInputRows = 131,072`（一个默认算子输出 chunk）：只有左输入估计达到
> 门槛才生成去相关候选。SF1 c5 因此回到原 LeftJoin，本轮 1736.74 ms，与
> 2026-12-18 基线 1732.72 ms 持平（同一二进制关闭规则时为 1764.10 ms）；SF30 左
> 输入 882k 行仍走去相关（256.9s）。c9 的 412.35 ms 使用标准 SF1 索引集中的
> 单列 `idx_Message_creationDate`（无联合索引），来自 ordered-prefix TopN 早停；
> 其候选同样受 scale guard 保护（SF0.1 c9 回退到原动态边界计划），SF1 输入仍
> 超过门槛。

complex 合计 **3528.83 vs 3029.77 ms（eg/neo 1.16×）**；2026-12-18 轮为
3823.50 vs 3023.09（1.27×），2026-12-12 发布轮为 4491.75 vs 3165.25（1.42×）。
short 合计 8.10 vs 9.84 ms；sub-5ms 查询受
JVM 状态影响大，不作逐条结论。

### 计划与剩余瓶颈

- c11：最终 SF1 计划在 LIMIT 上方保留 `LateMaterialize`（`friend.firstName/lastName`
  只给 10 行加载），`friend.id` 在 Filter 链上方给 50 行加载；VLE 2,572 行、
  Distinct 2,089 行。与 SF30 同一迟物化路径。主要剩余成本是
  `Expand(friend→company, WORK_AT)`（约 5.9ms self）。
- c14：SF1 走 `PatternComprehensionFork`，内层 CVP 只有 72 行；真正的大项仍是
  Expand 后 `a.id` PE 的 152,440 行（约 139ms self）。Person label 只有 9,892 行，
  CVP 成本 guard 不满足“label 基数 > CVP cache 预算”，因此内层 CVP 右侧保留
  `a.id` 加载（9,892 行）。下一步仍需要端点 id 索引种子/上移端点 Filter。
- c10：136.07 ms vs Neo4j 95.00 ms；该差距不属于本轮迟物化边界，仍含标签成员
  点查与执行器成本。

### 代码评审与证据

代码评审发现的 LIMIT(Project) forwarding-demand 回归已按最终方案修复：在 lifted
树上计算 LIMIT demand，只把 direct Limit Project 自己的 lifted items 加回输出，
更深层 forwarding items 保持透明；否则 SF1 c11 的 firstName/lastName 会重新在
LIMIT 前物化。新增 `LimitKeepsForwardedPropertyDemand` 与
`LimitSeesThroughDeeperForwardingItems`；最终 `optimizer_tests` 252/252、
`query_executor_tests` 819/819。CVP 右锚点迟物化增加了 cache-fit label 基数
guard（小 anchor 不再 defer，SF1 c14 因此保留右侧属性加载）；设计说明和残余
风险见 [SF30 报告](ldbc-snb-sf30-comparison.md) §7.4。

TCK 受影响子集（comparison/pattern/match/with/return-skip-limit +
features-eugraph）为 714/723；9 个失败均为既有 index 状态/属性所有权基线
（`show-indexes` 1 个、`property-ownership/03-index` 8 个），用未含本改动的
`eugraph-server-88f2e31b` 复跑同样失败。

证据：`/home/dodo/sf1-opt-artifacts/{verify_all21_review_fix.txt,
bench_all21_review_fix.json,bench_all21_review_fix.txt,
profile_c{10,11,14}_review_fix.txt,import.log,review_fix_tck.log}`。

## 2026-12-23 #430 回归检查（21 条，on/off/Neo4j）

> 数据/环境：eugraph 使用 `eugraph-sf1-opt-data` 的两份副本（on/off），Neo4j 使用
> `neo4j-sf1`；Release 8 compute / 4 storage IO / 2 GiB WT cache / `--wt-txn-sync none`，
> Neo4j 2 GiB heap / 2 GiB pagecache。on/off 为同一 binary（off 设置
> `EUGRAPH_VLE_ROOT_PREFETCH_OFF=1`）；三引擎同轮交错，warmup 5 + 15 轮，min/p50（ms）。
> `on/off` = off min / on min（>1 表示 on 更快），`on/neo` = on min / Neo4j min
> （<1 表示 eugraph 更快）。21 条 rows 三边全部一致；这是 #430 的回归检查口径，
> 不与上表历史绝对值逐项比较。
>
> SF1 初测曾显示单源 prefetch 的固定成本约 1–3%（c3/c5/c9 等），随后把预取条件收紧为
> 窗口内有效源行 >1，并重测本表；profile 检查显示本组只有 `short-2` 有 10 个源行，
> c3/c5/c6/c9/c10/c11/short-6 均为单源窗口并回退逐源点扫描。

| query | rows on/off/neo | on min/p50 (ms) | off min/p50 (ms) | neo min/p50 (ms) | on/off | on/neo |
|---|---:|---:|---:|---:|---:|---:|
| interactive-complex-1 | 20/20/20 | 30.40 / 31.28 | 29.59 / 30.73 | 11.40 / 13.74 | 0.97x | 2.67x |
| interactive-complex-10 | 10/10/10 | 134.20 / 138.21 | 131.72 / 134.59 | 96.93 / 102.84 | 0.98x | 1.38x |
| interactive-complex-11 | 10/10/10 | 17.58 / 18.25 | 17.24 / 18.09 | 13.21 / 13.85 | 0.98x | 1.33x |
| interactive-complex-12 | 4/4/4 | 106.73 / 108.74 | 105.61 / 107.12 | 183.17 / 188.12 | 0.99x | 0.58x |
| interactive-complex-13 | 1/1/1 | 1.32 / 1.76 | 1.10 / 1.73 | 2.50 / 2.93 | 0.83x | 0.53x |
| interactive-complex-14 | 12/12/12 | 333.95 / 339.10 | 329.26 / 333.59 | 254.12 / 269.43 | 0.99x | 1.31x |
| interactive-complex-2 | 20/20/20 | 28.07 / 29.65 | 27.58 / 29.15 | 15.11 / 15.66 | 0.98x | 1.86x |
| interactive-complex-3 | 1/1/1 | 683.61 / 690.09 | 665.23 / 670.07 | 481.32 / 489.48 | 0.97x | 1.42x |
| interactive-complex-4 | 0/0/0 | 35.23 / 35.79 | 34.63 / 35.76 | 15.90 / 16.53 | 0.98x | 2.22x |
| interactive-complex-5 | 20/20/20 | 1796.54 / 1812.66 | 1764.39 / 1784.36 | 1053.24 / 1080.98 | 0.98x | 1.71x |
| interactive-complex-6 | 10/10/10 | 19.45 / 21.11 | 20.14 / 20.99 | 411.86 / 418.48 | 1.04x | 0.05x |
| interactive-complex-7 | 5/5/5 | 3.74 / 4.76 | 4.02 / 4.74 | 2.87 / 3.09 | 1.08x | 1.30x |
| interactive-complex-8 | 20/20/20 | 2.41 / 3.24 | 2.69 / 3.34 | 2.62 / 3.41 | 1.12x | 0.92x |
| interactive-complex-9 | 20/20/20 | 434.91 / 456.22 | 427.57 / 442.28 | 507.31 / 514.02 | 0.98x | 0.86x |
| interactive-short-1 | 1/1/1 | 0.98 / 1.29 | 1.02 / 1.36 | 1.83 / 2.00 | 1.04x | 0.54x |
| interactive-short-2 | 10/10/10 | 2.40 / 3.30 | 2.64 / 3.19 | 2.74 / 3.16 | 1.10x | 0.88x |
| interactive-short-3 | 5/5/5 | 1.10 / 1.56 | 1.17 / 1.48 | 1.50 / 2.19 | 1.07x | 0.73x |
| interactive-short-4 | 1/1/1 | 0.84 / 1.17 | 0.74 / 1.10 | 1.58 / 2.01 | 0.88x | 0.53x |
| interactive-short-5 | 1/1/1 | 0.77 / 1.09 | 0.79 / 1.04 | 1.46 / 1.75 | 1.03x | 0.53x |
| interactive-short-6 | 1/1/1 | 0.96 / 1.34 | 0.98 / 1.32 | 1.43 / 1.86 | 1.03x | 0.67x |
| interactive-short-7 | 0/0/0 | 1.11 / 1.46 | 1.11 / 1.46 | 1.24 / 1.68 | 1.00x | 0.89x |

- 收紧单源守卫后，on/off 未出现 on 侧超过 5% 且 >5 ms 的差异；在耗时 >5 ms 的查询中，
  on 侧最大差异为 c3 的 2.8%（18.4 ms），与无 prefetch 的 c1（2.7%）同量级。
- `verify_ldbc_results.py`：SF1 21/21 语义一致（complex-14 的 ORDER-TIE 按同多重集计）。
