# SF10 复杂查询 feature 对照（eugraph vs Neo4j）

> 状态：当前。最后核验：2026-12-27，main `54ea5956`（Release）。feature 文件已随本文档放在同目录；其中原期望值未使用，仅比较 eugraph 与 Neo4j 实际结果。

## 摘要

- 40 个 Scenario 全部按 feature 原文执行（不做 `EXISTS` 改写），**忽略 feature 期望值**，只比较两个引擎的实际结果。
- **38/40 与 Neo4j 一致**；`#14`、`#30` 因 Neo4j 的 2 GiB heap / 1.4 GiB transaction memory 上限 OOM，eugraph 分别完成 288.5s、235.2s；`#35` 无排序 `LIMIT 1`，按 feature 语义只比较行数（两边均 1 行）。
- 关键改善：`#33` 与 Neo4j 结果一致（`3,535,566`，此前错误）；`#37` eugraph 25.2s vs Neo4j 571.3s；`#12` 1.99s vs 0.50s；`#7` 2.37s vs 1.67s。38 条可比查询中，eugraph min 更快 12 条，Neo4j 更快 26 条。
- 运行期间 3 次 s2idle 挂起只影响本 feature 的 `#21/#37`；计时使用 `CLOCK_MONOTONIC`，不含挂起时间。四尺度 LDBC benchmark 在此之前（21:13 前）已全部完成，不受影响。

标准 LDBC SF10 21 条对照见 [ldbc-snb-sf10-comparison.md](ldbc-snb-sf10-comparison.md)。

## 环境与口径

- 数据：`/home/dodo/eugraph-sf10-opt-data` / `/home/dodo/code/fuck/neo4j-sf10`（29,987,835 顶点 / 176,623,433 边）
- eugraph：`main` 54ea5956，Release，8 compute / 4 storage IO，2 GiB WT cache，`--wt-txn-sync none`，Bolt 7792，graph `sf10`
- Neo4j：5.26.33，2 GiB heap / 2 GiB pagecache，Bolt 8690，database `neo4j`
- 查询：同目录 [sf10_complex_queries.feature](sf10_complex_queries.feature) 的全部 40 个 Scenario；**原样执行**（不进行 `EXISTS` 改写），**忽略 feature 期望值**，只比较 eugraph 与 Neo4j 实际结果。该文件为外部原始 feature 的原样副本（sha256 `ba8e3a5011789df0a559fdb197f313bc0c892d7fc34728ccebba3de00e0667ab`）。
- 运行窗口：2026-12-26 21:18–2026-12-27 07:50。逐条 JSON 保留了每次运行。
- 休眠影响：期间本机发生 3 次 s2idle 挂起：21:38:26–22:16:42（38m16s）、22:48:40–04:17:32（5h28m52s）、04:18:00–07:34:11（3h16m11s）。第一次发生在 #21 的最后一轮执行附近（该轮 eugraph 383.6ms / Neo4j 353.7ms，高于其余轮次，但 min/p50 不受影响）；后两次发生在 #37 Neo4j warmup 期间，measured 轮在最终恢复后执行。计时使用 `time.perf_counter()` = `CLOCK_MONOTONIC`，不包含挂起时间；受影响查询的 rows 仍与 Neo4j 一致。
- Neo4j 的 `#14/#30` OOM 来自 2 GiB heap / 1.4 GiB transaction memory 上限；`#14` 在第一次挂起前发生，且此前同配置复测也 OOM，与休眠无关。
- 计时：每条查询每引擎先 warmup 1 次，再按 warmup 最大值选择 3/2/1 轮交错计时；子进程超时隔离（首次 900s，超时后复测 60s）；表中为 measured 轮 min / p50（ms），warmup 不计。
- 结果比较：查询含 `ORDER BY` 时按顺序比较，否则按多重集比较；仅 #35 因 `LIMIT 1` 无排序，按 feature 语义只比较行数。`ORDER-TIE` 表示多重集一致但并列顺序不同。

## 结果（40 个 Scenario）

| # | 场景 | rows | eugraph min / p50 (ms) | Neo4j min / p50 (ms) | eg/neo (min) | 结果 |
|---|---|---:|---:|---:|---:|---|
| 1 | 2-hop Person→KNOWS→Person→LIKES→Comment (起点 id=8599) | 1 | 474.9 / 481.0 | 404.9 / 440.1 | 1.17× | MATCH |
| 2 | 2-hop Person→KNOWS→Person→HAS_CREATOR→Post (起点 id=8599, 空结果) | 1 | 9.5 / 10.0 | 12.7 / 13.1 | 0.75× | MATCH |
| 3 | 3-hop Person→KNOWS→Person→KNOWS→Person→LIKES→Comment (起点 id=8599) | 1 | 18052.1 / 18052.1 | 35416.6 / 35416.6 | 0.51× | MATCH |
| 4 | 2-hop friends of friends 具体节点 (起点 id=8599, LIMIT 20) | 20 | 105.8 / 106.1 | 55.5 / 58.8 | 1.91× | MATCH |
| 5 | 2-hop 异构 Person→KNOWS→Person→WORK_AT→Org←STUDY_AT←Person (起点 id=8599, 空结果) | 1 | 12.2 / 13.0 | 16.4 / 16.7 | 0.75× | MATCH |
| 6 | Post→HAS_CREATOR→Person 反查 Post 数 Top-10 | 10 | 32827.5 / 32827.5 | 5012.7 / 5012.7 | 6.55× | MATCH |
| 7 | [:KNOWS*1..3] 每层去重人数 (起点 id=8599) | 3 | 2365.7 / 2417.7 | 1671.7 / 1726.4 | 1.42× | MATCH |
| 8 | [:KNOWS*2..4] 去重可达人数 (起点 id=8599) | 1 | 1815.0 / 1890.3 | 1545.5 / 1545.6 | 1.17× | MATCH |
| 10 | shortestPath 两人最短路径 | 1 | 4.2 / 4.4 | 9.6 / 10.8 | 0.43× | MATCH |
| 11 | 变长 hops>1 结果采样 (起点 id=8599, LIMIT 20) | 20 | 6807.2 / 6820.5 | 3769.2 / 3774.8 | 1.81× | MATCH |
| 12 | 双向变长 Undirected KNOWS*1..3 去重可达 (起点 id=8599) | 1 | 1993.6 / 2383.5 | 504.4 / 504.4 | 3.95× | MATCH |
| 13 | 反向变长 Incoming KNOWS*1..3 (起点 id=8599) | 1 | 3.5 / 3.6 | 6.7 / 7.3 | 0.53× | MATCH |
| 14 | [:KNOWS*2] 每人 friend-of-friend 去重计数 Top-10 | 10/— | 288525.5 / 288525.5 | DNF | — | Neo4j OOM |
| 15 | 度分布桶聚合 | 5 | 1341.4 / 1489.5 | 332.4 / 337.2 | 4.04× | MATCH |
| 16 | 变长路径 + COLLECT 聚合 (起点 id=8599, 1~2 hop) | 1 | 96.7 / 105.2 | 43.1 / 46.4 | 2.24× | MATCH |
| 17 | 多跳 + 聚合 LIKED Comments (起点 id=8599) | 1 | 1380.7 / 1380.7 | 729.2 / 729.2 | 1.89× | MATCH |
| 18 | 变长 KNOWS*1..2 路径中人 LIKED 的 Comments 去重总数 (起点 id=8599) | 1 | 11739.3 / 12350.1 | 12151.5 / 12182.2 | 0.97× | MATCH |
| 19 | 2-hop 好友 LIKED Comments 去重 (起点 id=8599) | 1 | 10869.7 / 10942.1 | 11406.8 / 11739.2 | 0.95× | MATCH |
| 20 | 2-hop 排序+分页 SKIP 0 (起点 id=8599) | 20 | 220.8 / 229.1 | 53.9 / 57.8 | 4.10× | MATCH |
| 21 | 2-hop 排序+分页 SKIP 1000 (大偏移量)(起点 id=8599) | 10 | 226.7 / 235.4 | 56.3 / 86.1 | 4.03× | MATCH |
| 22 | 2-hop 排序+分页 SKIP 10000 (远端页)(起点 id=8599) | 10 | 238.7 / 245.1 | 74.3 / 78.5 | 3.21× | MATCH |
| 23 | 多字段排序 (起点 id=8599, 按朋友名+ID升序) | 15 | 9.6 / 9.9 | 10.6 / 10.7 | 0.91× | MATCH |
| 24 | COLLECT 朋友样本 (起点 id=8599) | 1 | 9.2 / 9.4 | 9.3 / 10.1 | 0.99× | MATCH |
| 24b | COLLECT 朋友样本后五个 (起点 id=8599, 按名升序) | 1 | 8.3 / 9.2 | 8.2 / 9.2 | 1.01× | MATCH |
| 25 | 并行路径: KNOWS且LIKES同一Comment (起点 id=8599) | 1 | 97.5 / 109.9 | 77.1 / 83.8 | 1.26× | MATCH |
| 26 | 笛卡尔交叉: KNOWS × LIKES (起点 id=8599) | 1 | 111.4 / 112.2 | 109.0 / 112.1 | 1.02× | MATCH |
| 27 | Forum→HAS_MEMBER→Person→KNOWS→Person 混合2-hop | 1 | 32160.9 / 32160.9 | 73687.7 / 73687.7 | 0.44× | MATCH |
| 28 | Comment→REPLY_OF→Post→HAS_CREATOR→Person 回复链 | 1 | 61144.2 / 61144.2 | 14643.2 / 14643.2 | 4.18× | MATCH |
| 29 | Comment→REPLY_OF*1..5→Comment 嵌套回复 (变长同一类型) | 1 | 93410.3 / 93410.3 | 63715.3 / 63715.3 | 1.47× | MATCH |
| 30 | Message Reply 深度统计 | 1/— | 235183.3 / 235183.3 | DNF | — | Neo4j OOM |
| 31 | Forum 成员数排名 Top-10 | 10 | 30758.9 / 30758.9 | 9711.6 / 9711.6 | 3.17× | MATCH |
| 32 | Person IS_LOCATED_IN Place 层次聚合 Top-10 | 10 | 105.4 / 106.8 | 26.5 / 27.3 | 3.97× | MATCH |
| 33 | HAS_INTEREST Tag 共现 (共同兴趣 via KNOWS) | 1 | 57036.4 / 57036.4 | 27128.3 / 27128.3 | 2.10× | MATCH |
| 34 | 不存在 Person ID 变长路径返回空 | 1 | 3.7 / 4.0 | 7.2 / 7.4 | 0.52× | MATCH |
| 35 | 存在但无出边 KNOWS 的孤立 Person | 1 | 14.7 / 14.7 | 6.6 / 7.2 | 2.22× | MATCH (row count；un-ordered LIMIT) |
| 36 | 变长路径 + 中间节点过滤 (排除指定 Person) | 10 | 8438.3 / 8629.0 | 7088.0 / 7126.9 | 1.19× | MATCH |
| 37 | 变长路径 + 终点条件 (终点 LIKES Comment) | 20 | 25178.4 / 25178.4 | 571349.8 / 571349.8 | 0.04× | MATCH |
| 38 | 全部节点满足条件过滤 (非孤立节点路径) | 10 | 6506.1 / 6707.4 | 5447.7 / 5482.0 | 1.19× | MATCH |
| 39 | 2-hop HAS_CREATOR 全为零的验证 (确认起点朋友均未创建Post) | 1 | 12.7 / 12.9 | 9.4 / 10.5 | 1.35× | MATCH |
| 40 | 大结果集 count 验证: 全表 KNOWS 关系数 | 1 | 945.6 / 1008.8 | 595.1 / 596.5 | 1.59× | MATCH |

## 失败与限制

- 结果：38/40 与 Neo4j 一致，2 条不一致/未完成。
  - #14：eg_error=None neo_error=TransientError: {neo4j_code: Neo.TransientError.General.MemoryPoolOutOfMemoryError} {message: The allocation of an extra 2.0 MiB would use more than the limit 1.4 GiB. Currently using 1.4 GiB. dbms.memory.transaction.total.max threshold reached} {gql_status: 50N42} {gql_status_description: error: general processing exception - unexpected error. Unexpected error has occurred. See debug log for details.}
  - #30：eg_error=None neo_error=TransientError: {neo4j_code: Neo.TransientError.General.MemoryPoolOutOfMemoryError} {message: The allocation of an extra 256.0 MiB would use more than the limit 1.4 GiB. Currently using 1.3 GiB. dbms.memory.transaction.total.max threshold reached} {gql_status: 50N42} {gql_status_description: error: general processing exception - unexpected error. Unexpected error has occurred. See debug log for details.}

> 本报告不使用 feature 中的期望值；原 feature 文件内容未修改（本目录为其原样副本）。

## 复现与产物

- 测量脚本：`/home/dodo/ldbc-bench-20261226/sf10_complex/run_feature.py`（原始查询文本、子进程超时隔离、只比较两个引擎的实际结果）。
- feature 文件：[sf10_complex_queries.feature](sf10_complex_queries.feature)（包含原始期望表；这些期望值未用于判定）。
- 原始结果：`/home/dodo/ldbc-bench-20261226/sf10_complex/results.json`。
- 生成报告：`/home/dodo/ldbc-bench-20261226/sf10_complex/REPORT.md`。
- 运行方式：先启动 SF10 eugraph（Bolt 7792，graph `sf10`，2 GiB WT cache）与 Neo4j（Bolt 8690，2 GiB heap/2 GiB pagecache），再运行上述脚本。
