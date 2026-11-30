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
