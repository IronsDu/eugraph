# LDBC SNB Interactive SF10 对照（eugraph vs Neo4j 全 21 条）

> 状态：当前；2026-12-26 最新复测（`main` 54ea5956，Release）。
> 相关 issue：SF10 complex-5 的 count-left-join 去相关回退 [#403](https://github.com/IronsDu/eugraph/issues/403)。

> **2026-12-26 最新复测**：eugraph `eugraph-sf10-opt-data`（graph `sf10`，17 索引），Neo4j `neo4j-sf10`（15 命名索引+2 LOOKUP）；`verify_ldbc_results.py` **21/21 MATCH**；`bench_ldbc_ab.py --warmup 1 --rounds 2 --timeout 1200`，下表为 min/p50。历史轮次保留在下方。

> SF10 自定义复杂查询 feature（40 Scenario）最新结果见 [sf10-complex-feature-comparison.md](sf10-complex-feature-comparison.md)。

> **2026-12-23 #430 回归检查**：21 条 on+Neo4j 两引擎复测（on/off 回归另见文末说明）。

> **2026-12-20 后续（移除 import-time property bounds）**：本表使用带属性范围
> sidecar 的构建测得。随后已删除该统计链路并复核 complex-2/3/5/9：计划完全一致
> （c9 仍为 ordered-prefix）；eugraph-only（warmup 1 + iters 2）c9 为
> **791.7 → 800.3 ms**（删除前 → 删除后，min；轮间噪声），未观察到该统计在
> 当前查询上的计划/性能收益，因此未创建运行时统计 issue。

- 日期：2026-12-26
- 数据集：`/home/dodo/下载/social_network-sf10-CsvComposite-LongDateFormatter`（CsvComposite / LongDateFormatter）
- eugraph 数据目录：`/home/dodo/eugraph-sf10-opt-data`，graph `sf10`；**29,987,835 顶点 / 176,623,433 边 / 17 个索引 PUBLIC**。
- Neo4j 数据目录：`/home/dodo/code/fuck/neo4j-sf10`，database `neo4j`；**29,987,835 nodes / 176,623,433 relationships**，15 个命名索引 + 2 个内部 LOOKUP。
- eugraph：`--wt-cache-size-mb 2048 --compute-threads 8 --storage-io-threads 4 --wt-txn-sync none`；Neo4j：2 GiB heap + 2 GiB pagecache（Neo4j 5.26.33）。
- 语义：`verify_ldbc_results.py` 全 21 条 **21/21 MATCH**；性能轮 rows 全部一致。
- 参数：沿用仓库 benchmark 口径覆盖 `personId=933, messageId=3, person1Id=933, person2Id=1129`（查询文件自带的默认 ID 不在 SF10 数据中）；其余参数取查询文件默认值。
- 测量：`verify_ldbc_results.py` 后，两引擎同轮交错 A/B，`bench_ldbc_ab.py --warmup 1 --rounds 2 --timeout 1200`；下表为 min/p50（ms）。为避免歧义，`eg/neo` 为 eugraph 时间除以 Neo4j 时间，**<1 表示 eugraph 更快**。

## 结果（全部 21 条）

| 查询 | rows(eg/neo) | eugraph min | eugraph p50 | Neo4j min | Neo4j p50 | eg/neo |
|---|---:|---:|---:|---:|---:|---:|
| complex-1 | 20/20 | 157.97 | 688.23 | 108.84 | 109.68 | 1.45× |
| complex-10 | 10/10 | 1012.05 | 1025.15 | 756.17 | 762.49 | 1.34× |
| complex-11 | 10/10 | 68.64 | 69.94 | 41.63 | 41.88 | 1.65× |
| complex-12 | 11/11 | 685.69 | 1233.29 | 349.14 | 1190.51 | 1.96× |
| complex-13 | 1/1 | 1.39 | 1.42 | 3.01 | 3.16 | 0.46× |
| complex-14 | 1/1 | 97.45 | 106.52 | 67.31 | 68.34 | 1.45× |
| complex-2 | 20/20 | 153.42 | 518.84 | 60.99 | 490.07 | 2.52× |
| complex-3 | 8/8 | 48733.83 | 49732.05 | 308703.62 | 315848.26 | 0.16× |
| complex-4 | 0/0 | 218.82 | 360.00 | 66.33 | 66.74 | 3.30× |
| complex-5 | 20/20 | 322529.81 | 337067.88 | 62134.20 | 69954.54 | 5.19× |
| complex-6 | 10/10 | 2328.30 | 2659.64 | 3106.07 | 3193.39 | 0.75× |
| complex-7 | 20/20 | 9.53 | 10.99 | 5.48 | 7.12 | 1.74× |
| complex-8 | 20/20 | 4.60 | 4.74 | 4.83 | 5.05 | 0.95× |
| complex-9 | 20/20 | 1042.16 | 1542.58 | 192554.98 | 207107.69 | 0.01× |
| short-1 | 1/1 | 1.66 | 1.67 | 2.83 | 2.90 | 0.59× |
| short-2 | 10/10 | 5.18 | 20.90 | 4.14 | 4.24 | 1.25× |
| short-3 | 11/11 | 1.95 | 1.98 | 3.53 | 3.63 | 0.55× |
| short-4 | 1/1 | 1.32 | 1.32 | 2.52 | 2.86 | 0.52× |
| short-5 | 1/1 | 1.29 | 1.37 | 2.56 | 2.84 | 0.50× |
| short-6 | 1/1 | 1.51 | 1.63 | 2.79 | 2.98 | 0.54× |
| short-7 | 0/0 | 1.82 | 1.94 | 2.40 | 3.16 | 0.76× |

- complex 合计（仅作量级参考）：eugraph **377043.67 ms**，Neo4j **567962.59 ms**，eg/neo **0.66×**。由于 eugraph c5 与 Neo4j c3/c9 各自占主导，合计不代表整体体验。
- short 合计：eugraph **14.74 ms**，Neo4j **20.76 ms**，eg/neo **0.71×**。

## 关键观察

- **eugraph 大幅领先**：complex-9 1,042.16 vs 192,554.98 ms（约 184.8× 更快），complex-3 48,733.83 vs 308,703.62 ms（约 6.3× 更快），complex-6 2,328.30 vs 3,106.07 ms；complex-13 与 short-1/3/4/5/6/7 也更快。
- **complex-5 仍是最明确的大幅回退**（tracked in [#403](https://github.com/IronsDu/eugraph/issues/403)）：eugraph 322,529.81 ms vs Neo4j 62,134.20 ms（约 5.19× 慢）。本轮未重跑关闭 count-left-join 去相关候选的对照；2026-12-20 历史 off 测量为 **62,515.5 ms**（median 63,468.5 ms）。当前 CBO/scale guard 状态见 issue 讨论。
- **其他有差距的查询**：complex-4 218.82 vs 66.33 ms（3.30×）；complex-2 153.42 vs 60.99 ms（2.52×）；complex-12 685.69 vs 349.14 ms（1.96×）；complex-7 9.53 vs 5.48 ms（1.74×）；complex-11 68.64 vs 41.63 ms（1.65×）；complex-1 157.97 vs 108.84 ms（1.45×）；complex-14 97.45 vs 67.31 ms（1.45×）；complex-10 1,012.05 vs 756.17 ms（1.34×）；short-2 5.18 vs 4.14 ms（1.25×，p50 受抖动影响）。本轮 Neo4j c3/c9 绝对值明显高于历史轮（机器/cache 状态；#430 亦有类似现象），比较以同轮 eg/neo 与 rows 为准。

## 复现命令

```bash
python3 scripts/verify_ldbc_results.py --queries-dir /home/dodo/code/fuck/ldbc_snb_interactive_v1_impls/cypher/queries \
  --eg-uri bolt://127.0.0.1:7792 --eg-db sf10 --neo-uri bolt://127.0.0.1:8690 --neo-db neo4j --neo4j-id-type int --timeout 1200
python3 scripts/bench_ldbc_ab.py --queries-dir /home/dodo/code/fuck/ldbc_snb_interactive_v1_impls/cypher/queries \
  --eg-uri bolt://127.0.0.1:7792 --eg-db sf10 --neo-uri bolt://127.0.0.1:8690 --neo-db neo4j --neo4j-id-type int \
  --warmup 1 --rounds 2 --timeout 1200 --json /home/dodo/ldbc-bench-20261226/sf10/bench_all21.json
```

本轮产物位于 `/home/dodo/ldbc-bench-20261226/sf10/`：`verify_all21.txt`、`bench_all21.{txt,json}`、`eugraph_server.log`；历史导入与 profile 产物见 `/home/dodo/sf10-bench-artifacts/`。

## 2026-12-23 #430 回归检查（21 条，on+Neo4j）

> 数据/环境：eugraph 使用 `eugraph-sf10-opt-data` 的 on 副本，Neo4j 使用
> `neo4j-sf10`；Release 8 compute / 4 storage IO / 2 GiB WT cache /
> `--wt-txn-sync none`，Neo4j 2 GiB heap / 2 GiB pagecache。on/Neo4j 两引擎同轮交错，
> warmup 1 + 2 轮，min/p50（ms）；`on/neo` = on min / Neo4j min（<1 表示 eugraph 更快）。
> 21 条 rows 两引擎全部一致。
>
> 说明：#430 的 on/off 回归在 SF0.1/SF1 用三引擎（on/off/Neo4j）完成；SF10 在本机
> 14 GiB 上同时运行两个 eugraph（各 2 GiB WT cache）与 Neo4j 会造成明显内存压力
> （同一轮 Neo4j c3 曾退化为约 296s，而本表 c3 为约 28s），故 SF10 采用 on+Neo4j
> 两引擎公平对照。SF10 plan/profile 检查确认本组标准 21 条中只有 `short-2` 有 10 个
> 源行；`c3/c5/c6/c9/c10/c11/c12/short-6` 的 `rootBatches=0`（单源窗口回退逐源点扫描），
> `short-2` on/off spot check min/p50 2.27/2.97 vs 2.31/2.58（1.02x）。本轮 Neo4j
> 绝对值受机器/cache 状态影响（例如 c9 为 274.6s，历史轮约 117s），只合同轮 on/neo
> 比值一起解读，不可与上表历史绝对值逐项比较。

| query | rows on/neo | on min/p50 (ms) | neo min/p50 (ms) | on/neo |
|---|---:|---:|---:|---:|
| interactive-complex-1 | 20/20 | 143.01 / 145.63 | 107.89 / 111.33 | 1.33x |
| interactive-complex-10 | 10/10 | 816.29 / 822.30 | 710.30 / 715.91 | 1.15x |
| interactive-complex-11 | 10/10 | 77.25 / 81.58 | 49.02 / 54.23 | 1.58x |
| interactive-complex-12 | 11/11 | 952.74 / 1723.29 | 323.54 / 331.24 | 2.94x |
| interactive-complex-13 | 1/1 | 0.92 / 1.17 | 3.36 / 3.64 | 0.27x |
| interactive-complex-14 | 1/1 | 95.17 / 96.65 | 66.73 / 69.17 | 1.43x |
| interactive-complex-2 | 20/20 | 118.00 / 158.75 | 55.25 / 57.47 | 2.14x |
| interactive-complex-3 | 8/8 | 27472.07 / 36289.21 | 27896.15 / 74553.47 | 0.98x |
| interactive-complex-4 | 0/0 | 181.14 / 209.40 | 67.54 / 68.86 | 2.68x |
| interactive-complex-5 | 20/20 | 276437.16 / 282608.68 | 71447.12 / 72838.42 | 3.87x |
| interactive-complex-6 | 10/10 | 2650.36 / 2666.26 | 3026.25 / 3176.37 | 0.88x |
| interactive-complex-7 | 20/20 | 10.02 / 13.33 | 6.42 / 6.79 | 1.56x |
| interactive-complex-8 | 20/20 | 4.49 / 4.53 | 4.84 / 5.59 | 0.93x |
| interactive-complex-9 | 20/20 | 1107.89 / 2171.76 | 274649.66 / 283013.33 | 0.00x |
| interactive-short-1 | 1/1 | 1.07 / 1.35 | 2.48 / 2.60 | 0.43x |
| interactive-short-2 | 10/10 | 3.20 / 3.79 | 4.51 / 4.68 | 0.71x |
| interactive-short-3 | 11/11 | 1.34 / 1.78 | 3.43 / 3.49 | 0.39x |
| interactive-short-4 | 1/1 | 0.76 / 1.07 | 3.07 / 3.35 | 0.25x |
| interactive-short-5 | 1/1 | 0.80 / 1.11 | 2.41 / 2.54 | 0.33x |
| interactive-short-6 | 1/1 | 1.21 / 1.56 | 3.08 / 3.25 | 0.39x |
| interactive-short-7 | 0/0 | 1.79 / 1.87 | 2.86 / 3.31 | 0.63x |

- 本轮未在 SF10 重跑逐行 `verify_ldbc_results.py`（21 条 benchmark rows 两引擎一致）；
  SF0.1/SF1 已分别 21/21 语义一致。
