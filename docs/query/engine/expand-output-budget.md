# Expand 输出行预算（#354）

> 状态：2026-12-12，**已实现**（分支 `perf/expand-output-budget`，PR 待开）。
> 关联：[Issue #354](https://github.com/IronsDu/eugraph/issues/354)、
> [#290](https://github.com/IronsDu/eugraph/issues/290)（128 输入上限的来源）。
> 入口：`src/query/physical_plan/operator/expand_physical_op.*`、
> `src/common/config/env_vars.hpp`、下游 `ProjectionExtract` 批量属性读。

## 1. 问题

#290 给 `ExpandPhysicalOp` 加了 `EUGRAPH_EXPAND_INPUT_ROWS`（默认 128，上限 4096）：
每次调用把整个输入切片（128 行）的输出边收进**一个** DataChunk。这个守卫防止了
3-hop walk 单 chunk 59M 行 / 9.16 GB RSS 的 OOM，但带来一个执行形状问题：

- 每个 Expand 都把上游 chunk 重新切成 128 行；链式 Expand 会逐跳放大 chunk 数。
  SF1 实测（旧 128 默认）：c5 `post→friend` 6783 chunks、c14 `__anon_11→__anon_13`
  1197 chunks、c3 `message→country` 114 chunks；下游 PE 也按这些 chunk 做批量属性读。
- 输入切片放大到 512/1024 能减少 chunk 数和扫描/过滤 per-batch 开销，但直接放大默认值
  会让单输出 chunk 重新变成无界，违背 #290。

当前 main 的基线（2026-12-12 重测，128 默认）：

| query | 128 min | 512 min | 1024 min |
|---|---:|---:|---:|
| c3 | 970.9 | 809.3 | 753.2 |
| c5 | 1935.1 | 1742.9 | 1777.8 |
| c9 | 857.4 | 748.0 | 761.5 |
| c10 | 254.5 | 249.7 | 247.4 |
| c12 | 161.8 | 151.3 | 152.1 |
| c14 | 403.0 | 377.3 | 380.6 |

512/1024 的收益主要来自把“每 128 行一个输出 chunk”摊薄；512 已经拿到 1024 的绝大部分，
1024 对 c5/c9 反而略慢。因此目标不是调大默认输入，而是**把输入 staging 切片和输出 chunk
解耦**。

## 2. 方案

### 2.1 数据流

```
child chunk (天然大小，可较大)
  └─ slicedChild(): 仍按 EUGRAPH_EXPAND_INPUT_ROWS(128) 切成 staging 切片
       └─ appendSliceToBuffer(): 逐行追加到 flat input_buffer
            └─ 每 EUGRAPH_EXPAND_BATCH_ROWS(1024) 行执行一次现有展开逻辑
                 （batch scan / probe / exact seek / per-row 路径原样复用）
                 └─ 过滤后的 EdgeEntryScratch 进入 pending
                      └─ 达到 EUGRAPH_EXPAND_OUTPUT_BUDGET(128k) 即按行边界 co_yield 一个 chunk
```

关键点：

- **输入切片上限保留**：`EUGRAPH_EXPAND_INPUT_ROWS` 仍是 staging 切片上限（默认 128，
  上限 4096）；输入缓冲把多个切片拼成一个 flat DataChunk，再按 `BATCH_ROWS` 展开。
  输出 chunk 不再受 128 行切片约束。
- **输入列只拷贝一次**：`appendSliceToBuffer` 对 FLAT 源走 `Column::copyValueFrom` 的
  typed fast path；DICTIONARY/CONSTANT/ANY 回退 `getValue/setValue`。输出 chunk 的输入列
  用 DICTIONARY 映射到同一个 input_buffer，避免逐输出行复制。
- **行边界切 chunk**：pending 追加时优先按输入行分组；加完一行后若 ≥ 预算则 emit。
  单行 degree 本身超预算时，该行单独成一个 chunk（允许超预算，不截断）。如果某批 edges
  不是按 `src_row` 有序（极少见：同一 source id 出现在多行），退化为精确预算前缀切分，
  仍不丢行。
- **硬上限**：input_buffer 行数 ≤ `max(OUTPUT_BUDGET, BATCH_ROWS, INPUT_ROWS)`；
  pending ≤ 预算 + 一个 batch 的输出；输出 chunk 行数 ≤ 预算（单行超预算除外）。
- **生命周期**：input_buffer 的 ColumnBuffer 由已 yield 的 chunk 通过 `shared_ptr` 持有；
  只有当所有引用它的 edges 都已 emit、pending 为空（或达到 buffer cap）时才 reset。
  不会边 yield 边改同一个 buffer。
- **LIMIT 早停保护**：挂有 `TopNBoundaryState` 的 Expand，把有效预算降到
  `min(OUTPUT_BUDGET, 8192)`，让 TopN 仍能频繁收紧 boundary；只影响 chunk 粒度，不改结果。
- **回退**：
  - `EUGRAPH_EXPAND_OUTPUT_BUDGET=0` → 完整 pre-#354 路径（`slicedChild` 128 行切片、
    每切片一个 chunk），同二进制 A/B / 回退开关；
  - 输入含 STRING passthrough，或输入列数 ≥ 8（逐行拷贝成本高，如 c14 的
    allShortestPaths path bindings）→ 自动回退到 legacy 路径（计数器可见）；
  - `full_edge_scan_`（edge type scan）不经过该路径，行为不变。

### 2.2 环境变量

| 变量 | 默认 | 作用 |
|---|---:|---|
| `EUGRAPH_EXPAND_INPUT_ROWS` | 128 | staging 切片上限；上限 4096；不再决定输出 chunk |
| `EUGRAPH_EXPAND_BATCH_ROWS` | 1024 | 输入缓冲中一次展开批处理的行数；上限 4096 |
| `EUGRAPH_EXPAND_OUTPUT_BUDGET` | 128k (131072) | 单个输出 chunk 行预算；上限 1,048,576；0 关闭并回退 legacy |

`0`/非法值/超上限均回退默认（`OUTPUT_BUDGET=0` 是显式关闭，例外）。

### 2.3 可观测性

`profileDetails()` 输出：

```
outputBudget=131072, effectiveBudget=131072, outputChunks=N,
budgetHits=K, maxChunkRows=M
```

另有静态计数器（测试/诊断）：`outputChunkCount()`、`outputBudgetHitCount()`、
`maxOutputChunkRows()`、`outputBudgetLegacyFallbackCount()`、`resetOutputBudgetCounts()`。
`EUGRAPH_OP_TRACE` 的 `chunks` 仍能看到下游 PE 的输入 chunk 数。

## 3. 测量

### 3.1 环境

AMD Ryzen 7 5825U / 16 逻辑核 / 14 GB；Release；8 compute / 4 storage IO /
2048 MB WT cache / `--wt-txn-sync none`；数据 `eugraph-data-direction-sf1`（17 索引）；
参数 `personId=933`、`messageId=3`、`person1Id=933, person2Id=1129`。
同二进制交错 A/B：5 轮全量预热 + 3 warmup + 15 轮，min/p50；RSS 为 fresh server +
3 warmup 后单次执行的 `VmHWM`。

### 3.2 ON/OFF（预算 128k vs `EUGRAPH_EXPAND_OUTPUT_BUDGET=0`）

| query | OFF min | OFF p50 | ON min | ON p50 | ON/OFF |
|---|---:|---:|---:|---:|---:|
| c3 | 888.9 | 905.9 | **681.2** | 706.5 | 0.766 |
| c5 | 1799.7 | 1810.5 | **1724.0** | 1728.8 | 0.958 |
| c9 | 813.2 | 822.6 | **730.0** | 732.7 | 0.898 |
| c10 | 231.1 | 234.8 | **229.1** | 232.4 | 0.991 |
| c12 | 147.9 | 150.7 | **137.3** | 139.9 | 0.928 |
| c14 | 356.1 | 361.9 | 358.6 | 361.7 | 1.007 |
| **6 条合计** | **4236.9** | | **3860.2** | | **0.911** |

- c3/c5/c9 均**优于 1024 输入方案**（753.2 / 1777.8 / 761.5），达到目标；
- c14 因宽输入列自动回退 legacy，与 OFF 持平（0.7% 在噪声内）；
- 21 条 rows 与 128 baseline 逐值一致（c12 collect 列表按集合归一）。

### 3.3 峰值 RSS（fresh server，VmHWM MB）

| query | OFF(128) | ON(128k) | 1024 输入（legacy） |
|---|---:|---:|---:|
| c3 | 779.3 | 837.2 | 847.4 |
| c5 | 833.2 | 896.8 | 920.3（另一次 904.3） |
| c9 | 676.1 | 744.2 | 744.2 |
| c14 | 569.8 | 569.8 | 570.9 |

ON 的 c3/c9/c14 不高于 1024 方案；c5 在 896.8–909.5 MB 之间，与 1024 的
904.3–920.3 MB 处于同一测量噪声带，且低于 920.3 的重测值。绝对 RSS 仍主要由
WT cache/allocator 基线决定；输出预算把峰值 chunk 行数钳在 128k。

### 3.4 chunk / 预算命中（OP_TRACE，128k 默认）

| query | 主 Expand | outputChunks | maxChunkRows | budgetHits |
|---|---|---:|---:|---:|
| c3 | `message→country`（13,667 行） | 1 | 13,667 | 0 |
| c3 | `friend→message`（13,667 行） | 1 | 13,667 | 0 |
| c5 | `forum→post`（832,748 行，142 次相关调用） | 142 | 11,353 | 0 |
| c5 | `post→friend`（832,748 行） | 142 | 11,353 | 0 |
| c5 | `friend→forum`（538,726 行） | 5 | 131,017 | 0 |
| c9 | `friend→message`（48,739 行，effectiveBudget=8192） | 7 | 8,154 | 0 |
| c10 | `p→__anon_7`（19,535 行，196 次相关调用） | 196 | 1,283 | 0 |
| c12 | `comment→__anon_4`（8,974 行） | 1 | 8,974 | 0 |
| c14 | 宽输入回退 legacy | 1,197 | — | — |

SF1 的这些形状没有单个 Expand 调用输出超过 128k，因此 `budgetHits=0` 正常：预算在这里
是硬上限/守卫，主要收益来自“不再按 128 行切片产出 chunk + 1024 行批处理”。
高 degree 单测（单 hub 50 条边、预算 8）会命中预算并切出 ≤8 行的 chunk；单行 20 条边、
预算 4 时按单行放行一个 20 行 chunk。

### 3.5 预算档位选择

| 预算 | c5 峰值 RSS | c5 min | 结论 |
|---|---:|---:|---|
| 64k | 872.6 MB | 1778 | RSS 最好，但 chunk 多、c5 收益偏小 |
| 96k | 876.4 MB | 1730 | RSS 好；c5 与 128k 基本等价（128k/96k A/B：1683.9/1687.5） |
| **128k** | **896.8–909.5 MB** | **1724** | **默认：c5 优于 1024，RSS 与 1024 同噪声带** |
| 256k | 947.3 MB | 1678.7 | 比 1024 高 43 MB，时间无显著收益 |
| 512k | — | — | 投影 chunk 更少但 RSS 更高，未采用 |

选择 128k 的依据：c5 从 96k 到 128k 时间基本不变；256k 没有可测时间收益却把 RSS 推高
到 1024 方案之上；128k 在 c5 上优于 1024 输入，且 c3/c9/c14 均低于 1024 RSS。

## 4. 验收

- 输出 chunk 行数 ≤ 预算（单行超预算/乱序批精确切分例外）；峰值 RSS 不高于 1024 输入方案；
- c3/c5/c9 优于 1024 输入方案；21 条 rows 一致；
- LIMIT 早停（TopN boundary）、UNDIRECTED 双 pass、dst_bound、label filter 回归；
- `query_executor_tests` 766/766、`optimizer_tests` 237/237；
- 新增预算定向测试 4/4；受影响 TCK 子集（match / match-where / with /
  existentialSubqueries / pattern）**504 scenarios / 1988 steps 全通过**；
- PROFILE 可见 outputBudget/outputChunks/budgetHits/maxChunkRows；`=0` 回退可执行。

## 5. 非目标 / 已否证方向

- 不调大 `EUGRAPH_EXPAND_INPUT_ROWS` 默认值；不把输出预算做成计划决策/CBO。
- 不做 PE 跨 chunk 聚合（把内存风险搬到 PE）。
- 不做全局 MemoryTracker/spill（P10）。
- 不按 label/query id 特判；宽输入列/STRING 的回退是行宽/拷贝成本启发式，不是查询特判。

## 6. 复现

```bash
# 构建
cmake --build build/release --target eugraph-server query_executor_tests optimizer_tests -j2

# 服务（128k 默认）
./build/release/eugraph-server --data-dir /home/dodo/code/fuck/eugraph-data-direction-sf1 \
  --bolt-port 7688 --web-port 0 --thrift-port 9091 \
  --compute-threads 8 --storage-io-threads 4 --wt-cache-size-mb 2048 --wt-txn-sync none

# 同二进制 OFF
EUGRAPH_EXPAND_OUTPUT_BUDGET=0 ./build/release/eugraph-server ...

# 预算命中/回退诊断
EUGRAPH_OP_TRACE=1 ...            # chunk 数 + profileDetails
EUGRAPH_EXPAND_OUTPUT_BUDGET=0   # legacy
```

## 7. 关联

- [#290](https://github.com/IronsDu/eugraph/issues/290)：128 输入上限的来源；
- [#354](https://github.com/IronsDu/eugraph/issues/354)：本项 issue；
- [SF1 benchmark 表](../../benchmark/ldbc-snb-sf1-comparison.md)。
