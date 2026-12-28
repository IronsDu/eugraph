# SF10 复杂查询 feature 对照（eugraph vs Neo4j）

> 状态：当前。最后核验：2026-12-27，PR 分支 `fix/optimizer-single-hop-anchor` 的 `04cb3612`（Release）。feature 文件已随本文档放在同目录；其中原期望值未使用，仅比较 eugraph 与 Neo4j 实际结果。

## 摘要

- 40 个 Scenario 全部按 feature 原文执行（不做 `EXISTS` 改写），**忽略 feature 期望值**，只比较两个引擎的实际结果。
- **38/40 与 Neo4j 一致**；`#14`、`#30` 因 Neo4j 的 2 GiB heap / 1.4 GiB transaction memory 上限 OOM，eugraph 分别完成 287.7s、377.4s（`#30` 为宿主 OOM 后停止 Neo4j 单独复测）；`#35` 无排序 `LIMIT 1`，按 feature 语义只比较行数（两边均 1 行）。
- 本轮重点：固定链单跳目的端锚定修复后，`#6` 14.8s（上一轮 32.8s），`#31` 5.92s（上一轮 30.8s，已快于 Neo4j 的 8.95s）；`#6` 仍慢于 Neo4j 的 4.66s。38 条可比查询中，eugraph min 更快 12 条，Neo4j 更快 26 条。
- 其他耗时：`#37` eugraph 26.6s vs Neo4j 515.9s；`#12` 2.48s vs 0.48s；`#7` 2.48s vs 1.68s。
- 运行事件：`#30` warmup 时宿主内存压力触发内核 OOM，eugraph-server 被终止；`#31–#40` 在重启后的 eugraph/Neo4j 上重跑，`#30` eugraph 在停止 Neo4j 后单独复测。

标准 LDBC SF10 21 条对照见 [ldbc-snb-sf10-comparison.md](ldbc-snb-sf10-comparison.md)。

## 环境与口径

- 数据：`/home/dodo/eugraph-sf10-opt-data` / `/home/dodo/code/fuck/neo4j-sf10`（29,987,835 顶点 / 176,623,433 边）
- eugraph：PR 分支 `fix/optimizer-single-hop-anchor` 的 `04cb3612`，Release，8 compute / 4 storage IO，2 GiB WT cache，`--wt-txn-sync none`，Bolt 7792，graph `sf10`
- Neo4j：5.26.33，2 GiB heap / 2 GiB pagecache，Bolt 8690，database `neo4j`
- 查询：同目录 [sf10_complex_queries.feature](sf10_complex_queries.feature) 的全部 40 个 Scenario；**原样执行**（不进行 `EXISTS` 改写），**忽略 feature 期望值**，只比较 eugraph 与 Neo4j 实际结果。该文件为外部原始 feature 的原样副本（sha256 `ba8e3a5011789df0a559fdb197f313bc0c892d7fc34728ccebba3de00e0667ab`）。
- 运行窗口：2026-12-27 20:04:47–21:20:18。逐条 JSON 保留了每次运行。
- 中断与恢复：本轮使用 `systemd-inhibit`（sleep:idle），未发生 s2idle 挂起。`#30` warmup 时宿主内存压力触发内核 OOM，eugraph-server 被终止；`#1–#29` 结果有效，`#31–#40` 在重启后的 eugraph/Neo4j 上重跑；`#30` eugraph 在停止 Neo4j 后单独复测。计时使用 `time.perf_counter()` = `CLOCK_MONOTONIC`。
- Neo4j 的 `#14/#30` OOM 来自 2 GiB heap / 1.4 GiB transaction memory 上限；两者本轮仍 OOM。
- 计时：每条查询每引擎先 warmup 1 次，再按 warmup 最大值选择 3/2/1 轮交错计时；子进程超时隔离（首次 900s，超时后复测 60s）；表中为 measured 轮 min / p50（ms），warmup 不计。
- 结果比较：查询含 `ORDER BY` 时按顺序比较，否则按多重集比较；仅 #35 因 `LIMIT 1` 无排序，按 feature 语义只比较行数。`ORDER-TIE` 表示多重集一致但并列顺序不同。

## 结果（40 个 Scenario）

| # | 场景 | rows | eugraph min / p50 (ms) | Neo4j min / p50 (ms) | eg/neo (min) | 结果 |
|---|---|---:|---:|---:|---:|---|
| 1 | 2-hop Person→KNOWS→Person→LIKES→Comment (起点 id=8599) | 1 | 449.1 / 471.4 | 398.7 / 424.5 | 1.13× | MATCH |
| 2 | 2-hop Person→KNOWS→Person→HAS_CREATOR→Post (起点 id=8599, 空结果) | 1 | 9.3 / 9.8 | 13.3 / 13.5 | 0.70× | MATCH |
| 3 | 3-hop Person→KNOWS→Person→KNOWS→Person→LIKES→Comment (起点 id=8599) | 1 | 17164.2 / 17164.2 | 33867.0 / 33867.0 | 0.51× | MATCH |
| 4 | 2-hop friends of friends 具体节点 (起点 id=8599, LIMIT 20) | 20 | 102.0 / 104.0 | 53.8 / 54.0 | 1.90× | MATCH |
| 5 | 2-hop 异构 Person→KNOWS→Person→WORK_AT→Org←STUDY_AT←Person (起点 id=8599, 空结果) | 1 | 12.1 / 13.2 | 15.6 / 15.6 | 0.78× | MATCH |
| 6 | Post→HAS_CREATOR→Person 反查 Post 数 Top-10 | 10 | 14773.7 / 14773.7 | 4655.3 / 4655.3 | 3.17× | MATCH |
| 7 | [:KNOWS*1..3] 每层去重人数 (起点 id=8599) | 3 | 2477.8 / 3867.2 | 1682.6 / 1702.2 | 1.47× | MATCH |
| 8 | [:KNOWS*2..4] 去重可达人数 (起点 id=8599) | 1 | 2933.4 / 3134.0 | 1479.7 / 1493.9 | 1.98× | MATCH |
| 10 | shortestPath 两人最短路径 | 1 | 3.8 / 3.9 | 10.9 / 11.2 | 0.35× | MATCH |
| 11 | 变长 hops>1 结果采样 (起点 id=8599, LIMIT 20) | 20 | 6242.0 / 6340.5 | 3546.3 / 3591.4 | 1.76× | MATCH |
| 12 | 双向变长 Undirected KNOWS*1..3 去重可达 (起点 id=8599) | 1 | 2481.6 / 3201.6 | 477.9 / 479.1 | 5.19× | MATCH |
| 13 | 反向变长 Incoming KNOWS*1..3 (起点 id=8599) | 1 | 3.5 / 3.8 | 6.9 / 7.2 | 0.51× | MATCH |
| 14 | [:KNOWS*2] 每人 friend-of-friend 去重计数 Top-10 | 10/— | 287685.9 / 287685.9 | DNF | — | Neo4j OOM |
| 15 | 度分布桶聚合 | 5 | 1275.4 / 1489.4 | 297.5 / 311.4 | 4.29× | MATCH |
| 16 | 变长路径 + COLLECT 聚合 (起点 id=8599, 1~2 hop) | 1 | 90.7 / 97.1 | 41.1 / 47.0 | 2.20× | MATCH |
| 17 | 多跳 + 聚合 LIKED Comments (起点 id=8599) | 1 | 1217.5 / 1217.5 | 674.3 / 674.3 | 1.81× | MATCH |
| 18 | 变长 KNOWS*1..2 路径中人 LIKED 的 Comments 去重总数 (起点 id=8599) | 1 | 14362.5 / 14513.3 | 11657.8 / 11695.9 | 1.23× | MATCH |
| 19 | 2-hop 好友 LIKED Comments 去重 (起点 id=8599) | 1 | 10183.4 / 10576.9 | 12038.4 / 12138.0 | 0.85× | MATCH |
| 20 | 2-hop 排序+分页 SKIP 0 (起点 id=8599) | 20 | 224.7 / 232.3 | 54.3 / 54.6 | 4.14× | MATCH |
| 21 | 2-hop 排序+分页 SKIP 1000 (大偏移量)(起点 id=8599) | 10 | 226.2 / 227.6 | 58.1 / 58.7 | 3.89× | MATCH |
| 22 | 2-hop 排序+分页 SKIP 10000 (远端页)(起点 id=8599) | 10 | 250.5 / 267.0 | 74.6 / 76.0 | 3.36× | MATCH |
| 23 | 多字段排序 (起点 id=8599, 按朋友名+ID升序) | 15 | 9.7 / 9.9 | 9.3 / 9.8 | 1.04× | MATCH |
| 24 | COLLECT 朋友样本 (起点 id=8599) | 1 | 8.5 / 9.6 | 9.7 / 10.1 | 0.87× | MATCH |
| 24b | COLLECT 朋友样本后五个 (起点 id=8599, 按名升序) | 1 | 8.4 / 8.6 | 8.4 / 8.8 | 1.00× | MATCH |
| 25 | 并行路径: KNOWS且LIKES同一Comment (起点 id=8599) | 1 | 101.0 / 112.8 | 76.9 / 78.1 | 1.31× | MATCH |
| 26 | 笛卡尔交叉: KNOWS × LIKES (起点 id=8599) | 1 | 111.7 / 112.2 | 111.4 / 115.2 | 1.00× | MATCH |
| 27 | Forum→HAS_MEMBER→Person→KNOWS→Person 混合2-hop | 1 | 40966.4 / 40966.4 | 74122.1 / 74122.1 | 0.55× | MATCH |
| 28 | Comment→REPLY_OF→Post→HAS_CREATOR→Person 回复链 | 1 | 63463.7 / 63463.7 | 19886.6 / 19886.6 | 3.19× | MATCH |
| 29 | Comment→REPLY_OF*1..5→Comment 嵌套回复 (变长同一类型) | 1 | 94856.3 / 94856.3 | 95396.5 / 95396.5 | 0.99× | MATCH |
| 30 | Message Reply 深度统计 | 1/— | 377445.5 / 377445.5 | DNF | — | Neo4j OOM |
| 31 | Forum 成员数排名 Top-10 | 10 | 5923.2 / 5923.2 | 8948.0 / 8948.0 | 0.66× | MATCH |
| 32 | Person IS_LOCATED_IN Place 层次聚合 Top-10 | 10 | 83.0 / 86.8 | 31.1 / 35.1 | 2.67× | MATCH |
| 33 | HAS_INTEREST Tag 共现 (共同兴趣 via KNOWS) | 1 | 38763.7 / 38763.7 | 18312.2 / 18312.2 | 2.12× | MATCH |
| 34 | 不存在 Person ID 变长路径返回空 | 1 | 3.4 / 3.4 | 10.4 / 10.4 | 0.32× | MATCH |
| 35 | 存在但无出边 KNOWS 的孤立 Person | 1 | 13.9 / 14.0 | 8.4 / 10.3 | 1.65× | MATCH (row count；un-ordered LIMIT) |
| 36 | 变长路径 + 中间节点过滤 (排除指定 Person) | 10 | 8008.3 / 8058.9 | 6963.9 / 7050.6 | 1.15× | MATCH |
| 37 | 变长路径 + 终点条件 (终点 LIKES Comment) | 20 | 26570.8 / 26570.8 | 515864.5 / 515864.5 | 0.05× | MATCH |
| 38 | 全部节点满足条件过滤 (非孤立节点路径) | 10 | 6183.0 / 6185.0 | 5110.9 / 5528.4 | 1.21× | MATCH |
| 39 | 2-hop HAS_CREATOR 全为零的验证 (确认起点朋友均未创建Post) | 1 | 12.8 / 13.0 | 11.5 / 11.9 | 1.12× | MATCH |
| 40 | 大结果集 count 验证: 全表 KNOWS 关系数 | 1 | 2393.8 / 3193.6 | 874.6 / 892.3 | 2.74× | MATCH |

## 失败与限制

- 结果：38/40 与 Neo4j 一致，2 条不一致/未完成。
  - #14：eg_error=None neo_error=TransientError: {neo4j_code: Neo.TransientError.General.MemoryPoolOutOfMemoryError} {message: The allocation of an extra 2.0 MiB would use more than the limit 1.4 GiB. Currently using 1.4 GiB. dbms.memory.transaction.total.max threshold reached} {gql_status: 50N42} {gql_status_description: error: general processing exception - unexpected error. Unexpected error has occurred. See debug log for details.}
  - #30：eg_error=None neo_error=TransientError: {neo4j_code: Neo.TransientError.General.MemoryPoolOutOfMemoryError} {message: The allocation of an extra 256.0 MiB would use more than the limit 1.4 GiB. Currently using 1.3 GiB. dbms.memory.transaction.total.max threshold reached} {gql_status: 50N42} {gql_status_description: error: general processing exception - unexpected error. Unexpected error has occurred. See debug log for details.}
- #30 的 eugraph 在宿主 OOM 后、停止 Neo4j 的情况下单独复测；Neo4j 侧 #30 仍为事务内存 OOM。

> 本报告不使用 feature 中的期望值；原 feature 文件内容未修改（本目录为其原样副本）。

## 复现与产物

- 测量脚本：`/home/dodo/ldbc-bench-20261227/sf10_complex/run_feature.py`（原始查询文本、子进程超时隔离、只比较两个引擎的实际结果；FEATURE 指向同目录的 feature 副本）。
- feature 文件：[sf10_complex_queries.feature](sf10_complex_queries.feature)（包含原始期望表；这些期望值未用于判定）。
- 原始结果：`/home/dodo/ldbc-bench-20261227/sf10_complex/results.json`。
- 分段结果：`results_part1-29.json`、`results_tail.json`、`run30_eg.json`；合并结果 `results.json`。
- 逐条汇总：`/home/dodo/ldbc-bench-20261227/sf10_complex/analysis.txt`。
- 运行方式：先启动 SF10 eugraph（Bolt 7792，graph `sf10`，2 GiB WT cache）与 Neo4j（Bolt 8690，2 GiB heap/2 GiB pagecache），再运行上述脚本。
