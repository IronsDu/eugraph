# LDBC SNB Interactive SF10 对照（eugraph vs Neo4j 全 21 条）

> 状态：PR #402 测量记录（2026-12-20，测量提交 `fbcbc724`）。
> 相关 issue：SF10 complex-5 的 count-left-join 去相关回退 [#403](https://github.com/IronsDu/eugraph/issues/403)。

> **2026-12-23 #430 回归检查**：21 条 on+Neo4j 两引擎复测（on/off 回归另见文末说明）。

> **2026-12-20 后续（移除 import-time property bounds）**：本表使用带属性范围
> sidecar 的构建测得。随后已删除该统计链路并复核 complex-2/3/5/9：计划完全一致
> （c9 仍为 ordered-prefix）；eugraph-only（warmup 1 + iters 2）c9 为
> **791.7 → 800.3 ms**（删除前 → 删除后，min；轮间噪声），未观察到该统计在
> 当前查询上的计划/性能收益，因此未创建运行时统计 issue。

- 日期：2026-12-20
- 数据集：`/home/dodo/下载/social_network-sf10-CsvComposite-LongDateFormatter`（CsvComposite / LongDateFormatter）
- eugraph 数据目录：`/home/dodo/eugraph-sf10-opt-data`，graph `sf10`；**29,987,835 顶点 / 176,623,433 边 / 17 个索引 PUBLIC**。
- Neo4j 数据目录：`/home/dodo/code/fuck/neo4j-sf10`，database `neo4j`；**29,987,835 nodes / 176,623,433 relationships**，15 个命名索引 + 2 个内部 LOOKUP。
- eugraph：`--wt-cache-size-mb 2048 --compute-threads 8 --storage-io-threads 4 --wt-txn-sync none`；Neo4j：2 GiB heap + 2 GiB pagecache（Neo4j 5.26.33）。
- 语义：`verify_ldbc_results.py` 全 21 条 **21/21 MATCH**；性能轮 rows 全部一致。
- 参数：沿用仓库 benchmark 口径覆盖 `personId=933, messageId=3, person1Id=933, person2Id=1129`（查询文件自带的默认 ID 不在 SF10 数据中）；其余参数取查询文件默认值。
- 测量：两引擎同轮交错 A/B，`bench_ldbc_ab.py --warmup 1 --rounds 2 --timeout 1200`；下表为 min/p50（ms）。为避免歧义，`eg/neo` 为 eugraph 时间除以 Neo4j 时间，**<1 表示 eugraph 更快**。

## 结果（全部 21 条）

| 查询 | rows(eg/neo) | eugraph min | eugraph p50 | Neo4j min | Neo4j p50 | eg/neo |
|---|---:|---:|---:|---:|---:|---:|
| complex-1 | 20/20 | 166.09 | 306.39 | 105.24 | 109.41 | 1.58× |
| complex-10 | 10/10 | 874.11 | 911.96 | 762.74 | 775.14 | 1.15× |
| complex-11 | 10/10 | 64.08 | 74.50 | 44.56 | 47.57 | 1.44× |
| complex-12 | 11/11 | 1570.09 | 1797.27 | 312.88 | 945.54 | 5.02× |
| complex-13 | 1/1 | 1.46 | 1.85 | 3.41 | 3.53 | 0.43× |
| complex-14 | 1/1 | 101.90 | 102.07 | 69.78 | 71.92 | 1.46× |
| complex-2 | 20/20 | 135.20 | 263.16 | 61.15 | 362.94 | 2.21× |
| complex-3 | 8/8 | 43557.67 | 44104.74 | 139777.22 | 141386.44 | 0.31× |
| complex-4 | 0/0 | 181.26 | 254.97 | 67.29 | 67.76 | 2.69× |
| complex-5 | 20/20 | 256581.07 | 264837.30 | 55595.46 | 56516.61 | 4.62× |
| complex-6 | 10/10 | 2441.72 | 2854.36 | 3252.57 | 3257.45 | 0.75× |
| complex-7 | 20/20 | 9.18 | 10.61 | 7.33 | 7.66 | 1.25× |
| complex-8 | 20/20 | 4.47 | 4.48 | 4.16 | 4.61 | 1.08× |
| complex-9 | 20/20 | 3191.31 | 3892.40 | 117488.59 | 120827.99 | 0.03× |
| short-1 | 1/1 | 1.94 | 2.08 | 2.94 | 3.04 | 0.66× |
| short-2 | 10/10 | 4.20 | 22.26 | 4.02 | 4.42 | 1.04× |
| short-3 | 11/11 | 1.93 | 2.03 | 2.93 | 3.10 | 0.66× |
| short-4 | 1/1 | 1.56 | 1.66 | 3.28 | 3.36 | 0.47× |
| short-5 | 1/1 | 1.20 | 1.25 | 2.48 | 2.61 | 0.49× |
| short-6 | 1/1 | 1.44 | 1.71 | 2.50 | 2.91 | 0.58× |
| short-7 | 0/0 | 1.63 | 1.90 | 2.17 | 2.38 | 0.75× |

- complex 合计（仅作量级参考）：eugraph **308879.61 ms**，Neo4j **317552.37 ms**，eg/neo **0.97×**。由于 eugraph c5 与 Neo4j c9 各自占主导，合计不代表整体体验。
- short 合计：eugraph **13.89 ms**，Neo4j **20.32 ms**，eg/neo **0.68×**。

## 关键观察

- **eugraph 大幅领先**：complex-9 3,191.31 vs 117,488.59 ms（约 36.8× 更快），complex-3 43,557.67 vs 139,777.22 ms（约 3.2× 更快），complex-6 2,441.72 vs 3,252.57 ms；complex-13 与 short-1/3/4/5/6/7 也更快。c9 的 ordered-prefix 计划与 c3 的计划优势在 SF10 上继续成立。
- **complex-5 是最明确的大幅回退**（tracked in [#403](https://github.com/IronsDu/eugraph/issues/403)）：eugraph 256,581.07 ms vs Neo4j 55,595.46 ms（约 4.6× 慢）。同一数据上关闭 count-left-join 去相关候选（`EUGRAPH_DECORRELATE_COUNT_LEFT_JOIN_OFF=1`，eugraph-only，warmup 1 + iters 2）后为 **62,515.5 ms**（median 63,468.5 ms），回到与 Neo4j 同量级；说明 SF10 的 c5 变慢主要来自该候选被 CBO 选中。当前 scale guard 是 `kMinLargeInputRows = 131,072`；SF10 **实际左输入 forum 行数为 469,298**（`personId=933, minDate=1288612800000`），当前查询的 CBO 估计仍放行了该候选，实际计划走 UnionAll 去相关路径；SF30 上该候选仍为收益项。
- **其他有差距的查询**：complex-12 1,570.09 vs 312.88 ms（5.0×）；complex-4 181.26 vs 67.29 ms（2.7×）；complex-2 135.20 vs 61.15 ms（2.2×）；complex-1 166.09 vs 105.24 ms（1.6×）；complex-14 101.90 vs 69.78 ms（1.5×）；complex-11 64.08 vs 44.56 ms（1.4×）；complex-10 874.11 vs 762.74 ms（1.15×）。短查询中 short-2 min 4.20 vs 4.02 ms（基本持平），其 p50 受单次抖动影响。

## 复现命令

```bash
python3 scripts/verify_ldbc_results.py --queries-dir /home/dodo/code/fuck/ldbc_snb_interactive_v1_impls/cypher/queries \
  --eg-uri bolt://127.0.0.1:7792 --eg-db sf10 --neo-uri bolt://127.0.0.1:8690 --neo-db neo4j --neo4j-id-type int --timeout 900
python3 scripts/bench_ldbc_ab.py --queries-dir /home/dodo/code/fuck/ldbc_snb_interactive_v1_impls/cypher/queries \
  --eg-uri bolt://127.0.0.1:7792 --eg-db sf10 --neo-uri bolt://127.0.0.1:8690 --neo-db neo4j --neo4j-id-type int \
  --warmup 1 --rounds 2 --timeout 1200 --json /home/dodo/sf10-bench-artifacts/bench_sf10_all21.json
```

产物位于 `/home/dodo/sf10-bench-artifacts/`：`verify_sf10_all21.txt`, `bench_sf10_all21.txt`, `bench_sf10_all21.json`, `bench_sf10_c5_decorroff.txt`, `explain_c5_sf10.txt`, `explain_c9_sf10.txt`, `explain_c5_decorroff_sf10.txt`, 导入日志 `import_sf10.log`, `neo4j_import_sf10.log`, `create_indexes_sf10.log`, `relations_sf10.log`。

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
