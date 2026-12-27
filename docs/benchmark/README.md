# Benchmark 文档

> 状态：当前。最后核验：2026-12-27（SF0.1/SF1/SF10/SF30 主表已按 `main` 54ea5956 复测；SF30 数据索引已恢复为 17/17 PUBLIC 并重跑，complex-12 正常；SF10 复杂查询 feature 见 [sf10-complex-feature-comparison.md](sf10-complex-feature-comparison.md)）。2026-12-26 复测产物：`/home/dodo/ldbc-bench-20261226/`（SF0.1/SF1/SF10）；SF30 重跑产物：`/home/dodo/ldbc-bench-20261227/sf30/`。

> SF10 复杂查询 40 Scenario（2026-12-27 按固定链单跳锚定修复分支 `04cb3612` 复测；产物 `/home/dodo/ldbc-bench-20261227/sf10_complex/`）：[sf10-complex-feature-comparison.md](sf10-complex-feature-comparison.md)（38/40 与 Neo4j 结果一致；#14/#30 为 Neo4j 事务内存 OOM；feature 期望值未使用）。

> SF10 复杂查询原始 feature 文件：[sf10_complex_queries.feature](sf10_complex_queries.feature)（含原期望表；本轮仅比较 eugraph 与 Neo4j 实际结果，未使用期望值）。

## 当前结果

| 文档 | 内容 |
|---|---|
| [ldbc-snb-sf30-comparison.md](ldbc-snb-sf30-comparison.md) | SF30：complex-10/11/14 同二进制 A/B、优化后 Neo4j 对照、计划/CPU/IO 瓶颈归因；附 2026-12-27 索引恢复后的全 21 条探索性表（complex-12 通过） |
| [ldbc-snb-sf10-comparison.md](ldbc-snb-sf10-comparison.md) | SF10：eugraph vs Neo4j 全 21 条读查询；含 c5 scale-guard 回退与 c9 早停结果 |
| [sf10-complex-feature-comparison.md](sf10-complex-feature-comparison.md) | SF10 自定义复杂查询 feature：40 Scenario 的 eugraph vs Neo4j 结果/耗时（38/40 一致；#14/#30 Neo4j OOM） |
| [ldbc-snb-sf1-comparison.md](ldbc-snb-sf1-comparison.md) | SF1：EuGraph vs Neo4j 同机交错 A/B、21 条读查询、RSS/计划注释 |
| [ldbc-snb-sf0.1-comparison.md](ldbc-snb-sf0.1-comparison.md) | SF0.1：同口径 A/B、并发 QPS、慢查询/能力缺口 |
| [methodology/storage-operation-costs.md](methodology/storage-operation-costs.md) | WT seek / IO dispatch 单次成本与语句级归因 |
| [methodology/scheduler-hop-throughput.md](methodology/scheduler-hop-throughput.md) | compute→IO→compute hop 的吞吐/延迟 |
| [methodology/query-performance-optimization-notes.md](methodology/query-performance-optimization-notes.md) | 排查方法、执行形状 checklist、被否证方向 |

## 口径

- 性能结论要求**同二进制交错 A/B**；跨时间数字先确认机器状态（CPU 频率可漂移约 2×）。
- 报告 min/p50 + 绝对差；1–4 ms 差异不写成优化/回归。
- benchmark 表注明轮数、warmup、机器状态、数据目录、线程数。
- 当前 SF 主表来自 main 上的 release 构建；SF10 复杂查询 feature 为固定链单跳锚定修复分支 `04cb3612` 的复测；历史轮次不直接可比。

复现脚本：`scripts/bench_ldbc_ab.py`、`scripts/bench_ldbc_interactive.py`、
`scripts/dump_ldbc_rows.py`、`scripts/verify_ldbc_results.py`；
协议/数据准备见各 comparison 的“口径/复现”章节。
