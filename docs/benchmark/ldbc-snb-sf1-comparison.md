# LDBC SNB Interactive SF1 对照（最终版）

> 最新测量：2026-11-29（`refactor/index-access-path-optimizer` release 构建，warmup 3 +
> 5 轮计时取 min；neo4j 列为 2026-11-25 同轮数据，跨轮比值仅供参考）；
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
> 本轮 eugraph 数据来自 `refactor/index-access-path-optimizer`（访问路径/规则归位 +
> 正确性/性能修复）；同机 main 基线对比见 §3 与下表说明。
> - 本表是**单客户端、逐条 min** 的延迟口径：任一时刻只有 1 条查询在飞，跨调度器 hop 与
>   并发缓存压力都不参与，因此上表相对上一轮的变化主要是**跨轮机器状态**，不归因于本轮改动。
>   同二进制 A/B（pool vs same）在 7 条 short 上差 ≤0.05 ms（0.58–0.91 vs 0.63–0.87 ms）。
>
> 机器状态：本轮 CPU 频率与负载与上一轮不同（neo4j 的 short min 从 0.86–0.96 ms 降到
> 0.37–0.46 ms、c7 从 3.6 ms 降到 1.1–1.5 ms，eugraph 同向变快），因此**跨轮绝对值不可直接比**；
> 下表的比值是同轮测得的。上一轮（2026-11-12，`perf/ldbc-3x-gap`）complex 合计
> 7,775.74 vs 3,710.63 ms = 2.10×。

## 1. 口径

- 数据：LDBC SNB Interactive **sf1**，eugraph 数据目录 `eugraph-data-sf1-fix`（完整装载，
  与 `bench-sf1-latest` 同一数据集），neo4j 数据目录 `/home/dodo/code/fuck/neo4j-sf1`。
  两边完整计数一致：**3,181,724 顶点 / 3,055,774 Message / 9,892 Person**。
- 环境：eugraph Release，8 compute / 4 storage IO / 4 GB WT cache /
  `--wt-txn-sync none`，默认存储调度 `same`（数据操作走 compute 池，会话控制留在 IO 池）+
  默认 tcmalloc；neo4j 5.26.32，2 GB heap / 2 GB pagecache，Bolt 8688，
  auth disabled。两边均未为本轮新增二级索引。
- 测量：2026-11-29（eugraph 侧，同机；neo4j 列为 2026-11-25 同轮数据）；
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
| complex-1 | 29.90 | 15.50 | 🟡 慢 1.93× |
| complex-2 | 34.40 | 15.70 | 🟡 慢 2.19× |
| complex-3 | 1450.50 | 460.80 | 🟠 慢 3.15× |
| complex-4 | 41.90 | 16.50 | ⚪ N/A（两边 0 行） |
| complex-5 | 2369.30 | 1168.20 | 🟡 慢 2.03× |
| complex-6 | 9.20 | 427.80 | 🟢 快 46.50× |
| complex-7 | 3.10 | 2.80 | 🟡 慢 1.11× |
| complex-8 | 2.10 | 2.90 | 🟢 快 1.38× |
| complex-9 | 1438.20 | 531.60 | 🟡 慢 2.71× |
| complex-10 | 217.20 | 144.80 | 🟡 慢 1.50× |
| complex-11 | 38.00 | 18.70 | 🟡 慢 2.03× |
| complex-12 | 371.40 | 197.70 | 🟡 慢 1.88× |
| complex-13 | 1.30 | 2.30 | 🟢 快 1.77× |
| complex-14 | 863.10 | 308.70 | 🟡 慢 2.80× |
| short-1 | 0.80 | 1.70 | 🟢 快 2.12× |
| short-2 | 1.90 | 2.70 | 🟢 快 1.42× |
| short-3 | 0.80 | 1.70 | 🟢 快 2.12× |
| short-4 | 0.60 | 1.40 | 🟢 快 2.33× |
| short-5 | 0.60 | 1.50 | 🟢 快 2.50× |
| short-6 | 0.80 | 2.10 | 🟢 快 2.62× |
| short-7 | 0.80 | 1.50 | 🟢 快 1.88× |

**速度图例**（同轮 neo4j 为参照，按 eugraph/neo4j 耗时比值）：

| 图标 | 含义 |
|---|---|
| 🟢 | eugraph 更快（>1×） |
| 🟡 | neo4j 更快，慢 1–3× |
| 🟠 | neo4j 更快，慢 3–5× |
| 🔴 | neo4j 更快，慢 5–10× |
| 🔴🔴 | neo4j 更快，慢 10× 以上 |

> **2026-11-29 复测说明：**
> - 与同机 main 基线（warmup 2 + iters 3）相比，除 c9/c14 外全部持平或更快：c4 **46.9 → 41.9 ms**
>   （`need_entire` 只在查询输出链声明，不再为中间 `WITH` 转发物化整顶点）、c1 30.3 → 29.9、
>   c10 224.3 → 217.2、c2 37.9 → 34.4、c3 1547.3 → 1450.5、c5 2562.4 → 2369.3、
>   c6 11.5 → 9.2、c12 404.7 → 371.4；short 全部持平或更快。
> - **c9** 的 20 行已与独立路径逐行核验一致（2089 个 friend、120,248 条候选消息排序）；
>   main 的 20 行与同一独立路径**全部不符**（错误结果），其 1008.3 ms 不可作为基线。
> - **c14** 的 12 行结果与 main 逐行一致，863.1 vs 586.7 ms 是真实回退（P4 删除 shared-anchor
>   fork 重写），已记入 [Issue #338](https://github.com/IronsDu/eugraph/issues/338) 待规则化。
> - short-6 为 1 行 / 0.80 ms（修复前 3,055,774 行 / 84 s，属错误结果，不可比）。

**汇总（min 求和，2026-11-29 eugraph vs 2026-11-25 neo4j，跨轮比值仅供参考）：**

- Complex 可比较 13 条（剔除 c4 两边 0 行）：**6,827.70 ms vs 3,297.50 ms = 2.07×**
- Short 7 条：**6.30 ms vs 12.60 ms = 0.50×**（eugraph 更快；亚毫秒逐条受噪声主导）
- 全部 20 条有效样本（剔除 c4）：**6,834.00 ms vs 3,310.10 ms = 2.06×**

## 3. 结论（2026-11-29 复测）

- **同机 main 基线**：除 c9（语义修复）与 c14（已知回退，Issue #338）外全部持平或更快；
  complex 13 条合计 **6,827.70 vs 3,297.50 ms = 2.07×**（neo4j 为 2026-11-25 同轮数据）。
- **c6** 9.20 ms vs 427.80 ms（快 **46.50×**）：动态 destination-index key stream + reverse chain。
- **c3** 1 行，1450.50 vs 460.80 ms（3.15×）；链式范围谓词合并修复后两边结果一致。
- **c9** 1438.20 ms；20 行结果已与独立路径逐行核验（main 的 20 行全部不符，不能作基线）。
- **c14** 12 行，863.10 vs 308.70 ms（2.80×）；相对同机 main 586.70 ms 是 1.47× 回退，
  原因与规则化修法见 [Issue #338](https://github.com/IronsDu/eugraph/issues/338)。
- **c4** 0 行（两边一致，N/A）；41.90 ms 中约 21 ms 仍是逐顶点标签点读（见 §4）。
- **short 系列**：7 条合计 6.30 vs 12.60 ms（0.50×），逐条绝对差 0.1–0.4 ms，受亚毫秒噪声主导。
- **主要缺口**（按本轮比值）：c3 3.15×、c14 2.80×、c9 2.71×、c2 2.19×、c5/c11 2.03×、
  c1 1.93×、c12 1.88×。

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

## 5. 2026-12-01 复测（`refactor/slot-ownership`，release）

> 目的：planner 拆分 / V2–V5 归位 / binder↔optimizer 解耦 / UNION slot 修复后，
> 复核 SF1 当前性能与 21 条读查询的 neo4j 逐行一致性。
> 口径：同机交错 A/B（`bench_ldbc_ab.py --eg-db sf1 --neo-uri bolt://127.0.0.1:8688`），
> 2 轮 warmup + 5 轮计时取 min/p50；参数 `personId=933`、`person1Id=933`、
> `person2Id=1129`、`messageId=3`。
> 环境：AMD Ryzen 7 5825U / 16 threads；eugraph Release 8 compute / 4 storage IO /
> 4 thrift / 4 GB WT cache / `--wt-txn-sync none`；neo4j 5.26.33，2 GB heap /
> 2 GB pagecache，Bolt 8688，auth disabled。数据：`eugraph-data-sf1-fix` 与
> `/home/dodo/code/fuck/neo4j-sf1`，双方均为 **3,181,724 顶点 / 3,055,774 Message /
> 9,892 Person**。
> 机器状态：运行中 load average ~2.2，available ~3 GB（两引擎同时常驻），swap ~2 GB used，
> CPU scaling ~3.2 GHz；跨轮绝对值不可与 §2（2026-11-29）直接比较。

| query | rows eg/neo | eg min | eg p50 | neo min | neo p50 | 状态 |
|---|---:|---:|---:|---:|---:|---|
| complex-1 | 20/20 | 31.17 | 32.17 | 10.45 | 12.62 | 🟡 慢 2.98× |
| complex-2 | 20/20 | 37.57 | 39.13 | 15.64 | 16.22 | 🟡 慢 2.40× |
| complex-3 | 1/1 | 1652.45 | 1666.89 | 509.40 | 509.81 | 🟠 慢 3.24× |
| complex-4 | 0/0 | 47.50 | 47.98 | 16.63 | 17.20 | 🟡 慢 2.86×（两边 0 行，N/A） |
| complex-5 | 20/20 | 2661.67 | 2755.07 | 1099.38 | 1137.74 | 🟡 慢 2.42× |
| complex-6 | 10/10 | 12.44 | 12.94 | 449.82 | 452.44 | 🟢 快 36.15× |
| complex-7 | 5/5 | 5.00 | 5.16 | 3.50 | 4.27 | 🟡 慢 1.43× |
| complex-8 | 20/20 | 3.38 | 3.51 | 3.73 | 4.50 | 🟢 快 1.10× |
| complex-9 | 20/20 | 1626.86 | 1653.28 | 532.46 | 538.38 | 🟠 慢 3.06× |
| complex-10 | 10/10 | 245.94 | 258.64 | 98.57 | 112.18 | 🟡 慢 2.50× |
| complex-11 | 10/10 | 44.35 | 45.08 | 13.44 | 14.33 | 🟠 慢 3.30× |
| complex-12 | 4/4 | 379.24 | 395.77 | 201.61 | 202.67 | 🟡 慢 1.88× |
| complex-13 | 1/1 | 2.11 | 2.49 | 4.45 | 5.41 | 🟢 快 2.11× |
| complex-14 | 12/12 | 890.09 | 897.55 | 283.23 | 285.39 | 🟠 慢 3.14× |
| short-1 | 1/1 | 1.14 | 1.32 | 1.82 | 2.12 | 🟢 快 1.60× |
| short-2 | 10/10 | 3.02 | 3.61 | 3.18 | 3.59 | 🟢 快 1.05× |
| short-3 | 5/5 | 1.44 | 1.54 | 2.58 | 2.83 | 🟢 快 1.79× |
| short-4 | 1/1 | 0.87 | 1.21 | 1.62 | 1.72 | 🟢 快 1.87× |
| short-5 | 1/1 | 0.90 | 1.07 | 1.77 | 2.02 | 🟢 快 1.97× |
| short-6 | 1/1 | 1.17 | 1.22 | 1.63 | 2.92 | 🟢 快 1.39× |
| short-7 | 0/0 | 1.28 | 1.37 | 1.71 | 1.89 | 🟢 快 1.33× |

**汇总**：complex 13 条（剔除两边 0 行的 c4）**7,592.27 vs 3,225.68 ms = 2.35×**；
short 7 条 **9.82 vs 14.31 ms**（eugraph 更快，亚毫秒逐条受噪声主导）。

**结果一致性**：`verify_ldbc_results.py --eg-uri bolt://127.0.0.1:7688 --eg-db sf1
--neo-uri bolt://127.0.0.1:8688 --neo-db neo4j` → **21/21 MATCH，差异/错误 0**；
A/B 的 rows(eg/neo) 也全部一致（含 c4/c7 的 0 行）。

**与 §2（2026-11-29）的关系**：eugraph complex 合计 6,827.70 → 7,592.27（+11%），
neo4j 3,297.50 → 3,225.68（-2%），比值 2.07× → 2.35×。这不是同二进制 A/B：当前机器
available ~3 GB、swap 已用、两引擎同时常驻，且 §2 的 neo4j 数据来自另一轮；因此
**不能把 +11% 归因于本分支**。本轮的 planner/binder 改动以职责归位为主，执行计划/结果
未变（22 条 EXPLAIN 快照 0 diff、21 条结果 0 diff）；如需判定性能回退，需要在同一机器
上对 main/前一个 commit 做同二进制交错 A/B（尤其 c3/c5/c9/c10/c11/c14）。

## 6. 2026-12-01 复测（PR #341，PhysicalPlanner 纯度，release）

> 目的：V3 childless / actual kind 归位 / Phase E 折叠删除 / `deferred_slots` 显式化后，
> 用 release 构建复核 SF1 当前性能与结果一致性。**这不是同二进制优化 A/B**：只测了当前
> 分支，不和 main 或前一 commit 交替；绝对值不能归因于 PR #341。
> 口径：`scripts/bench_ldbc_ab.py` 同机交错 A/B，3 轮 warmup + 5 轮计时取 min/p50；
> `personId=933`、`person1Id=933`、`person2Id=1129`、`messageId=3`。
> 环境：AMD Ryzen 7 5825U / 16 threads（scaling ~69%）；eugraph Release 8 compute /
> 4 storage IO / 4 thrift / 4 GB WT cache / `--wt-txn-sync none`，Bolt 7688，db `sf1`；
> neo4j 5.26.33，2 GB heap / 2 GB pagecache，Bolt 8688。机器状态：运行中 load average
> ~1.2，available ~7 GB，swap ~1 GB used。**与 §5 的机器状态不同，跨轮绝对值不可直接比较。**

| query | rows eg/neo | eg min | eg p50 | neo min | neo p50 | eg/neo |
|---|---:|---:|---:|---:|---:|---:|
| complex-1 | 20/20 | 31.28 | 32.81 | 15.62 | 19.13 | 2.00× |
| complex-2 | 20/20 | 33.00 | 33.98 | 15.91 | 16.07 | 2.07× |
| complex-3 | 1/1 | 1485.44 | 1524.39 | 478.41 | 498.29 | 3.10× |
| complex-4 | 0/0 | 45.54 | 45.73 | 17.33 | 18.89 | 2.63× |
| complex-5 | 20/20 | 2471.30 | 2526.19 | 1084.47 | 1115.59 | 2.28× |
| complex-6 | 10/10 | 11.85 | 12.47 | 400.95 | 403.30 | 0.03×（eugraph 33.8× 快） |
| complex-7 | 5/5 | 4.92 | 5.00 | 3.69 | 3.90 | 1.33× |
| complex-8 | 20/20 | 3.18 | 3.33 | 3.60 | 3.78 | 0.88×（eugraph 1.13× 快） |
| complex-9 | 20/20 | 1500.34 | 1573.29 | 497.88 | 507.32 | 3.01× |
| complex-10 | 10/10 | 219.35 | 221.51 | 136.42 | 141.00 | 1.61× |
| complex-11 | 10/10 | 38.40 | 40.38 | 16.36 | 17.05 | 2.35× |
| complex-12 | 4/4 | 354.18 | 363.96 | 177.92 | 182.91 | 1.99× |
| complex-13 | 1/1 | 1.70 | 1.79 | 3.02 | 3.17 | 0.56×（eugraph 1.78× 快） |
| complex-14 | 12/12 | 851.79 | 873.22 | 234.32 | 267.39 | 3.64× |
| short-1 | 1/1 | 1.27 | 1.29 | 2.24 | 2.51 | 0.57× |
| short-2 | 10/10 | 3.17 | 3.24 | 3.65 | 4.42 | 0.87× |
| short-3 | 5/5 | 1.25 | 1.41 | 2.47 | 2.53 | 0.51× |
| short-4 | 1/1 | 0.83 | 0.98 | 1.76 | 1.89 | 0.47× |
| short-5 | 1/1 | 1.05 | 1.09 | 2.14 | 2.33 | 0.49× |
| short-6 | 1/1 | 1.51 | 1.63 | 2.49 | 2.75 | 0.61× |
| short-7 | 0/0 | 1.14 | 1.25 | 1.60 | 1.89 | 0.71× |

**汇总**：complex 13 条（剔除两边 0 行的 c4）**7,006.73 vs 3,068.58 ms = 2.28×**；
short 7 条 **10.22 vs 16.35 ms**（eugraph 更快；亚毫秒逐条受噪声主导）。
与 §5 的 7,592.27 / 3,225.68 ms（2.35×）相比，本轮 eugraph 合计 -7.7%、neo4j -4.9%；
但机器状态、缓存与轮次不同，**不能把这 7.7% 归因于 PR #341**，只能作为当前 release 基线。

**结果一致性**：A/B 的 rows(eg/neo) 全部一致；`verify_ldbc_results.py` 对 21 条读写查询
逐行比对 → **21/21 MATCH，差异/错误 0**。22 条 EXPLAIN 快照在本地仍为 0 diff。

**观察**：c14/c3/c9/c5 仍是主要差距（3.6×/3.1×/3.0×/2.3×）；c6 仍显著快于 neo4j。
这些是后续 P6/R1/R3 的输入，本轮不做归因或优化。
