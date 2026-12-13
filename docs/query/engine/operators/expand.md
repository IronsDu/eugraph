# Expand 算子

> 状态：当前（合并文档）。最后核验：2026-12-13，main `07c82af9`。
> 本页由该主题此前的多篇设计记录合并而成；历史推导见 Git 历史与相关 PR。
> 各节保留原设计记录的日期/状态；当前状态以页首“当前”与代码为准。
> 本页内容：输出行预算（#354/#379）、邻居标量属性谓词下推、目标标签过滤优化。


## 输出行预算（#354/#379）

> 状态：2026-12-13，**已实现并合并**（PR #379，main `07c82af9`）。
> 关联：[Issue #354](https://github.com/IronsDu/eugraph/issues/354)、
> [#290](https://github.com/IronsDu/eugraph/issues/290)（128 输入上限的来源）。
> 入口：`src/query/physical_plan/operator/expand_physical_op.*`、
> `src/common/config/env_vars.hpp`、下游 `ProjectionExtract` 批量属性读。

### 1. 问题

##290 给 `ExpandPhysicalOp` 加了 `EUGRAPH_EXPAND_INPUT_ROWS`（默认 128，上限 4096）：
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

### 2. 方案

#### 2.1 数据流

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

#### 2.2 环境变量

| 变量 | 默认 | 作用 |
|---|---:|---|
| `EUGRAPH_EXPAND_INPUT_ROWS` | 128 | staging 切片上限；上限 4096；不再决定输出 chunk |
| `EUGRAPH_EXPAND_BATCH_ROWS` | 1024 | 输入缓冲中一次展开批处理的行数；上限 4096 |
| `EUGRAPH_EXPAND_OUTPUT_BUDGET` | 128k (131072) | 单个输出 chunk 行预算；上限 1,048,576；0 关闭并回退 legacy |

`0`/非法值/超上限均回退默认（`OUTPUT_BUDGET=0` 是显式关闭，例外）。

#### 2.3 可观测性

`profileDetails()` 输出：

```
outputBudget=131072, effectiveBudget=131072, outputChunks=N,
budgetHits=K, maxChunkRows=M
```

另有静态计数器（测试/诊断）：`outputChunkCount()`、`outputBudgetHitCount()`、
`maxOutputChunkRows()`、`outputBudgetLegacyFallbackCount()`、`resetOutputBudgetCounts()`。
`EUGRAPH_OP_TRACE` 的 `chunks` 仍能看到下游 PE 的输入 chunk 数。

### 3. 测量

#### 3.1 环境

AMD Ryzen 7 5825U / 16 逻辑核 / 14 GB；Release；8 compute / 4 storage IO /
2048 MB WT cache / `--wt-txn-sync none`；数据 `eugraph-data-direction-sf1`（17 索引）；
参数 `personId=933`、`messageId=3`、`person1Id=933, person2Id=1129`。
同二进制交错 A/B：5 轮全量预热 + 3 warmup + 15 轮，min/p50；RSS 为 fresh server +
3 warmup 后单次执行的 `VmHWM`。

#### 3.2 ON/OFF（预算 128k vs `EUGRAPH_EXPAND_OUTPUT_BUDGET=0`）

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

#### 3.3 峰值 RSS（fresh server，VmHWM MB）

| query | OFF(128) | ON(128k) | 1024 输入（legacy） |
|---|---:|---:|---:|
| c3 | 779.3 | 837.2 | 847.4 |
| c5 | 833.2 | 896.8 | 920.3（另一次 904.3） |
| c9 | 676.1 | 744.2 | 744.2 |
| c14 | 569.8 | 569.8 | 570.9 |

ON 的 c3/c9/c14 不高于 1024 方案；c5 在 896.8–909.5 MB 之间，与 1024 的
904.3–920.3 MB 处于同一测量噪声带，且低于 920.3 的重测值。绝对 RSS 仍主要由
WT cache/allocator 基线决定；输出预算把峰值 chunk 行数钳在 128k。

#### 3.4 chunk / 预算命中（OP_TRACE，128k 默认）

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

#### 3.5 预算档位选择

| 预算 | c5 峰值 RSS | c5 min | 结论 |
|---|---:|---:|---|
| 64k | 872.6 MB | 1778 | RSS 最好，但 chunk 多、c5 收益偏小 |
| 96k | 876.4 MB | 1730 | RSS 好；c5 与 128k 基本等价（128k/96k A/B：1683.9/1687.5） |
| **128k** | **896.8–909.5 MB** | **1724** | **默认：c5 优于 1024，RSS 与 1024 同噪声带** |
| 256k | 947.3 MB | 1678.7 | 比 1024 高 43 MB，时间无显著收益 |
| 512k | — | — | 投影 chunk 更少但 RSS 更高，未采用 |

选择 128k 的依据：c5 从 96k 到 128k 时间基本不变；256k 没有可测时间收益却把 RSS 推高
到 1024 方案之上；128k 在 c5 上优于 1024 输入，且 c3/c9/c14 均低于 1024 RSS。

### 4. 验收

- 输出 chunk 行数 ≤ 预算（单行超预算/乱序批精确切分例外）；峰值 RSS 不高于 1024 输入方案；
- c3/c5/c9 优于 1024 输入方案；21 条 rows 一致；
- LIMIT 早停（TopN boundary）、UNDIRECTED 双 pass、dst_bound、label filter 回归；
- `query_executor_tests` 766/766、`optimizer_tests` 237/237；
- 新增预算定向测试 4/4；受影响 TCK 子集（match / match-where / with /
  existentialSubqueries / pattern）**504 scenarios / 1988 steps 全通过**；
- PROFILE 可见 outputBudget/outputChunks/budgetHits/maxChunkRows；`=0` 回退可执行。

### 5. 非目标 / 已否证方向

- 不调大 `EUGRAPH_EXPAND_INPUT_ROWS` 默认值；不把输出预算做成计划决策/CBO。
- 不做 PE 跨 chunk 聚合（把内存风险搬到 PE）。
- 不做全局 MemoryTracker/spill（P10）。
- 不按 label/query id 特判；宽输入列/STRING 的回退是行宽/拷贝成本启发式，不是查询特判。

### 6. 复现

```bash
## 构建
cmake --build build/release --target eugraph-server query_executor_tests optimizer_tests -j2

## 服务（128k 默认）
./build/release/eugraph-server --data-dir /home/dodo/code/fuck/eugraph-data-direction-sf1 \
  --bolt-port 7688 --web-port 0 --thrift-port 9091 \
  --compute-threads 8 --storage-io-threads 4 --wt-cache-size-mb 2048 --wt-txn-sync none

## 同二进制 OFF
EUGRAPH_EXPAND_OUTPUT_BUDGET=0 ./build/release/eugraph-server ...

## 预算命中/回退诊断
EUGRAPH_OP_TRACE=1 ...            # chunk 数 + profileDetails
EUGRAPH_EXPAND_OUTPUT_BUDGET=0   # legacy
```

### 7. 关联

- [#290](https://github.com/IronsDu/eugraph/issues/290)：128 输入上限的来源；
- [#354](https://github.com/IronsDu/eugraph/issues/354)：本项 issue；
- [SF1 benchmark 表](../../../benchmark/ldbc-snb-sf1-comparison.md)。


## 邻居标量属性谓词下推

> 状态：已实现（Phase 1，2026-12-06；默认开启，A/B/行值/TCK 验证见 §14）。
> 目标：把 **Filter 中针对 Expand 目标顶点标量属性的谓词**下推到 Expand，在扫描边后、
> 构建中间结果前丢弃不匹配的行；不碰存储、不引入缓存、不依赖标签派生关系。
> PoC 证据见文末 §11（本地未提交 PoC：c3 −30%、c9 −21%）。

### 1. 目标与非目标

#### 目标

- 通用地支持一类谓词：**单跳 Expand 的目标顶点、单个标量属性、字面量比较的 AND 合取**
  （`=, <, <=, >, >=`；c3 是区间，c9 是单边上界）。
- 在 Expand 内完成属性读取与谓词判断，只把通过的行交给上层；减少中间结果和上层
  `ProjectionExtract`/Filter 的逐行处理。
- 决策由 optimizer/analysis 产出 descriptor，physical 只执行；storage 不改。

#### 非目标

- 不改 KV 编码、不加索引/缓存、不做 edge projection、不改 label 语义。
- 不做 VLE 的属性下推、不做源端属性下推、不做任意表达式/OR/IN/函数谓词（后续阶段）。
- 不在本阶段删除 Filter 或改写 PE 需求（见 §8 的 Phase 2）。
- 不优化 c5 的边属性（`joinDate`）——那是独立方向。

### 2. 现状与证据

c3 的当前计划（EXPLAIN）：

```text
Filter((end > message.creationDate) AND (message.creationDate >= start))
└─ ProjectionExtract(load=[message.creationDate])
   └─ Expand(friend→message, HAS_CREATOR IN)      914,399 rows
```

Filter 已经在 PE 之上，PE 只加载日期；但 914k 行的 PE/中间结果仍然存在。c3 的
PE self ≈ 1.24 s（含 914k 次属性读），Filter 之后只剩 13,667 行。

PoC（把同样的 range 挂到 Expand，Expand 内读属性并过滤；Filter/PE 保留）结果：

| 配置 | c3 min / median | c9 min / median |
|---|---:|---:|
| baseline | 1479.9 / 1494.3 ms | 1560.8 / 1563.0 ms |
| **只下推（不碰存储）** | **1032.5 / 1033.5（−30%）** | **1228.2 / 1230.9（−21%）** |

为什么只有 20–30%：下推把 **914k 次属性读从 PE 搬到 Expand**，省掉的是
914k 行中间结果及 PE 处理（约 266 ms），**读放大没有变**。要 2.5× 需要属性值本身
变便宜（edge 投影/索引/缓存），不在本方案范围。

### 3. 语义与适用范围

#### 3.1 可下推的谓词

一个 `BoundFilterOp` 的谓词按 `AND` 拆分后，每个可下推的合取项必须满足：

1. 是 `BoundBinaryOp` 比较：`=, <, <=, >, >=`；
2. 一侧是 **目标变量的属性访问** `BoundPropertyRef`，且其 `object` 解析到 Expand 的
   `dst_variable`/`dst_slot_id`；
3. 另一侧是 `BoundLiteral`（int64/double/bool；参数在 binder 阶段已替换为字面量）；
4. 属性候选集合非空、所有候选的属性类型一致且为标量；混合类型/ANY 时不下推；
5. 只处理 `AND`；出现 `OR`/`IN`/函数/动态属性时该合取项不下推（保留原 Filter）。

#### 3.2 计划形状

从 Filter 向下到 Expand 的路径只允许：

- `Filter`（可继续拆分）、`Project`（纯转发；不改变绑定）、`ProjectionExtract`
  （物理期，逻辑上是属性需求）、`Sort`、`Distinct`。

不允许：

- `Limit`/`Skip`（先过滤 vs 先截断不等价）；
- `Aggregate`（逐行过滤 vs 分组后过滤不等价）；
- `LeftJoin`/optional 的 null-producing 侧、`Apply`/相关子计划；
- 任何写算子（`SET`/`REMOVE`/`DELETE`/`CREATE`/`MERGE`）；
- 源端/边属性（本阶段只做目标顶点属性）。

另外：

- Expand 必须是**单跳、普通路径**（`BoundExpandOp`，非 `BoundVarLenExpandOp`）；
- `dst_variable` 是本 Expand 新引入的绑定（未 bound；bound dst 的优化后续再做）；
- 整个语句只读（`read_only == true`）；若语句含 optional/left join，本阶段保守地
  整条语句不下推（避免 null 扩展语义）。
- 谓词必须位于同一 **inner-join region**；若 Filter 上方存在会改变行数/语义的边界，
  不满足 §3.2 的条件即跳过。

#### 3.3 null / 多值语义

- 属性缺失（null）：比较结果不是 true，WHERE 丢弃；Expand 可以丢弃该行。
- coalesce 产生多个值（多标签都声明同名属性）：**不下推该行**，保留给上方 Filter
  判断，保证语义完全一致；只对“恰好一个标量值”的行做预过滤。
- 值的运行时类型与字面量不一致：保留该行，交上方 Filter。
- 下推是**冗余预过滤**：上方 Filter 原样保留（Phase 1），因此任何保守处理都不会
  改变结果。

### 4. 模块归属与数据流

```text
Binder（不改）
  → 逻辑计划（Filter/Expand 原样）
optimizer/analysis
  → analyzeExpandPredicatePushdown(root, catalog, stats, read_only)
  → ExpandPushedPredicateMap（事实 + 成本门控）
optimizer（descriptor）
  → 存入 ExpandStrategy / PlanContext（与 neighbor_cache、defer_dst_label_filter 同构）
physical_plan/planner
  → 只把 descriptor 传给 ExpandPhysicalOp（不判断 eligibility）
physical_plan/operator/expand
  → 执行：批量读目标属性 + 比较 + 丢弃；EXPLAIN/计数器
storage
  → 复用 values-only 的 batchGetVertexCoalesceProperties；不改
```

| 层 | 文件（建议） | 职责 | 禁止 |
|---|---|---|---|
| optimizer/analysis | `src/query/optimizer/analysis/expand_predicate_pushdown.{hpp,cpp}` | 识别形状、候选属性、字面量、类型、成本/选择性、descriptor | 不执行、不改物理计划 |
| optimizer/analysis | `src/query/optimizer/analysis/expand_strategy.hpp` / `expand_strategy.cpp` | 持有 descriptor map（与已有 Expand 策略同构） | 不在 lowering 里重算 |
| optimizer | `src/query/optimizer/framework/...`（如需要） | descriptor 类型/序列化（无外部兼容面） | 不写执行细节 |
| physical_plan/planner | `plan_expand_operators.cpp` | 查 descriptor 并传给算子 | 不重新判断能否下推、不解析 predicate |
| physical_plan/operator | `expand_physical_op.{hpp,cpp}` | 批量属性读、比较、丢弃、explain、计数 | 不做计划选择 |
| storage | 无改动 | 复用 values-only 的 `batchGetVertexCoalesceProperties` | — |
| binder/parser | 无改动 | Filter 语义不变 | — |

**归属判定的关键句**：把“哪些 Filter 可以下推、下推后成本是否合适”放在 optimization/analysis；
physical 只实例化 descriptor。PoC 中“在 physical planner 里解析 Filter predicate 并调用
Expand”的写法不会进入正式实现。

> 与现有 `analyzeExpandStrategy` 的关系：它已经是 optimizer/analysis 产出的 per-Expand
> 执行策略，physical planner 只调用并转发。本方案沿用同一契约。若评审希望更严格地放进
> optimizer pipeline，可把调用点移到 `query_optimizer`，但决策代码仍只在
> optimizer/analysis；physical 不新增判断。

### 5. Descriptor

```cpp
namespace eugraph::optimizer {

enum class PredicateCompare : uint8_t { EQ, LT, LTE, GT, GTE };

struct PushedComparison {
    PredicateCompare op;
    PropertyValue literal;   // int64 / double / bool
};

struct ExpandPushedPredicate {
    binder::SlotId dst_slot = binder::INVALID_SLOT_ID;
    // 目标属地的 coalesce 候选（label, prop）；来自 BoundPropertyRef::candidates。
    std::vector<std::pair<LabelId, uint16_t>> candidates;
    std::vector<PushedComparison> comparisons; // AND
    // 分析期估计；未知时 0.0，由运行期 guard 兜底。
    double estimated_selectivity = 0.0;
};

using ExpandPushedPredicateMap =
    std::unordered_map<const binder::BoundExpandOp*, ExpandPushedPredicate>;

} // namespace eugraph::optimizer
```

- `dst_slot` 必须与 Expand 的 `dst_slot_id` 一致；analyzer 从 `BoundPropertyRef::object`
  解析。
- `candidates` 由 `BoundPropertyRef::candidates` 提供；若 property 声明在多个 label 上，
  保留全部候选（运行时 coalesce 语义）。
- `comparisons` 只包含可下推的合取项；同一属性、同一 slot；至少 1 条。
- **没有** query id/查询文本/label 名/id 特判；所有条件由表达式/绑定/类型驱动。
- descriptor 按 Expand 指针存放（与 `ExpandStrategy` 现有 map 一致）；逻辑计划生命周期
  覆盖 physical planning。

### 6. Analysis 设计

`analyzeExpandPredicatePushdown(const binder::BoundLogicalOperator& root,
                                bool read_only,
                                const catalog::Catalog* catalog,
                                const GraphStatsStore* stats)`：

1. `read_only == false` 或整条语句含 optional/left join → 返回空。
2. 遍历逻辑计划，找到 `BoundFilterOp`；对 predicate 做 `AND` 拆解，收集满足 §3.1 的
   合取项。
3. 从 Filter 向下走安全链（§3.2），找到唯一的 `BoundExpandOp`：
   - 解析属性访问的绑定与 Expand 的 `dst_slot_id` 是否一致；
   - 确认 dst 未 bound、单跳；
   - 若路径出现不安全算子，丢弃该候选。
4. 将同一 Expand、同一属性的比较合并成一个 descriptor（`AND`）；候选类型必须一致且
   标量；否则丢弃。
5. **成本门控**：
   - 有统计（属性值分布/基数）时估计选择率；`estimated_rows ≈ expand_rows × selectivity`；
     只有 `(expand_rows − estimated_rows)` 足够大、且额外 survivor 属性读的代价可接受时才
     写入 descriptor。收益模型见 §8。
   - 没有统计时：写入 descriptor，但标记 `estimated_selectivity = 0`，由 Expand 的
     运行期 guard（§7）在采样后决定是否继续；这是执行期 fallback，不是计划选择。
6. 结果写入 `ExpandStrategy`（新增 `pushed_predicates` 字段），不修改逻辑计划；不删除
   Filter，不重算 requirements。

#### 6.1 为什么不新增 rule / 不改 BoundExpandOp

- 这不是“换一个逻辑等价计划”，而是给已有 Expand 增加一个**执行策略**；仓库已有
  `neighbor_cache`、`defer_dst_label_filter`、`dst_label_fetch_budget` 作为
  optimizer/analysis 产出的 per-Expand descriptor，physical 只转发。沿用同一模式可以
  避免在 Binder/requirements 中引入一个“半 Filter”字段。
- **不采用 `ChosenPlan`/Impl rule**：`ChosenPlan` 只覆盖 CBO 路径，且会为一个 per-Expand
  执行策略引入新的 logical/ChosenPlan 字段；`ExpandStrategy` 在 planBound/planChosen 两条
  路径上都会被分析，且已有 `neighbor_cache`/`defer_dst_label_filter` 的同构契约。
  决策仍在 optimizer/analysis，physical 只转发。

### 7. Physical 执行

`ExpandPhysicalOp` 接收 `ExpandPushedPredicate`（构造函数或 setter；physical planner
从 `ExpandStrategy` 传入），在正常 Expand 的 edge scratch 构建后、输出 chunk 前：

1. 收集本批 `edges` 的 `dst_id`；
2. 一次 `store_.batchGetVertexCoalesceProperties(vids, descriptor.candidates)`；
   只取 coalesce 属性值，不构造每个 destination 的 `LabelIdSet`；
3. 对每行：
   - `values.empty()` → 丢弃（null，比较不为 true）；
   - `values.size() != 1` → 保留（§3.3，交上方 Filter）；
   - 类型与 literal 不匹配 → 保留；
   - 否则按 `comparisons` 的 AND 求值，不通过则丢弃；
4. 把保留下来的 edge 交给现有输出构建；
5. 计数器/EXPLAIN：`pushedPredicate=...`、`pushedFilterDropped=N`、`pushedFilterDisabled=0/1`。

**运行期 guard（无统计时）**：按 chunk 采样，累计 `seen/passed`；当 `seen ≥ sample_min`
且 `passed/seen > threshold`（例如 0.8）时，对本次 Expand 的剩余 chunk 关闭预过滤，
把行原样交给上方 Filter。它只影响执行细节，不改变计划选择；用于避免非选择性谓词
把属性读翻倍。descriptor 的存在/成本门控仍由 analysis 决定。

**为什么不在这里删 Filter/PE**：Phase 1 保留 Filter 作为正确性兜底；survivor 仍会被
上方 PE 读一次属性（c3 仅 13.7k 行，代价可忽略）。Phase 2 可在 optimizer 里删除已
下推的合取项/PE demand，省掉 survivor 的重复读，但会动 requirements/Filter 拆分，
单独评估。

### 8. 成本模型与守卫

设 Expand 输出 N 行，谓词通过 S 行：

- baseline：Expand N；PE 读属性 N；Filter 丢弃 N−S；下游处理 N。
- 下推（Phase 1）：Expand 读属性 N，过滤；PE 读 survivor S；下游处理 S。
- 属性读：N+S（比 baseline 多 S）；节省：下游/PE 对 N−S 行的处理与中间结果。
- 选择性好（S≪N）→ 净收益；选择性差（S≈N）→ 多 N 次属性读，可能回归。

守卫：

1. 有 stats → analysis 估算选择性，差则不下推；
2. 无 stats → descriptor 标记未知，Expand 运行期 guard（采样后关闭预过滤）；
3. 全局回退开关 `EUGRAPH_EXPAND_PREDICATE_PUSHDOWN_OFF=1`（默认开启后可用）；
4. 观测：`pushedFilterDropped`/`pushedFilterDisabled`/EXPLAIN，测试必须证明路径生效；
5. 不对 optional/left join、写语句、VLE、Limit/Aggregate 间的 Filter 下推。

默认策略：**Phase 1 默认开启**（只对 eligible 形状生效），保留
`EUGRAPH_EXPAND_PREDICATE_PUSHDOWN_OFF=1` 作为 kill switch；实现 PR 必须先跑 21 条 +
TCK + 3×5 A/B，若出现回归则改为默认关。c9 通过率 13%，80% 的 guard 阈值不会误关。

### 9. 测试计划

#### 9.1 单元测试（optimizer）

- 可下推：`Filter(prop >= lit AND prop < lit) ← Expand`，dst 单跳未绑定，只读；
- 拒绝：optional/left join、Limit/Skip/Aggregate 介于 Filter 与 Expand、VLE、写语句、
  source 属性、边属性、参数未替换、混合类型/ANY、OR/IN/函数、bound dst；
- 候选合并：同一 Expand 多合取项、不同属性不合并；
- 成本门控：有 stats 时低选择性不产 descriptor；无 stats 时产 descriptor 且标记未知。

#### 9.2 单元测试（physical）

- 区间闭合/开闭、单边上界、等值；
- null/缺失、多值 coalesce（保留给 Filter）、类型不匹配（保留）；
- guard：低选择性采样后关闭预过滤，剩余行仍正确；
- 计数器/EXPLAIN 展示；无下推时行为与 baseline 完全一致。

#### 9.3 集成/性能

- LDBC 21 条行值对照（c3 1 行、c9 20 行）；
- 同二进制交错 A/B 3×5：c3/c9 目标 ≥20%；c4/c11 计划/耗时不回归（1–4 ms 噪声规则）；
- 受影响 TCK 子集；PR 后全量 TCK/ASan（CI）；
- EXPLAIN 证明 `pushedPredicate` 生效，guard 未误关。

### 10. 实施步骤

1. **analysis + descriptor**（optimizer/analysis）：
   - 新文件 `expand_predicate_pushdown.{hpp,cpp}`；`ExpandStrategy` 加 map；
   - 单测覆盖 eligibility/成本/拒绝形状。
2. **physical 转发 + 执行**：
   - `plan_expand_operators.cpp` 传 descriptor；
   - `expand_physical_op` 批量读/比较/过滤/guard/explain/计数器；
   - 单测覆盖语义边界。
3. **集成与测量**：21 行、A/B、TCK 子集；修正阈值。
4. **文档/基准/PR**：设计文档与 benchmark 同步；默认开关决策。

预计工作量：analysis/descriptor 2–3 天，physical 2–3 天，测试/测量 2–3 天；不涉及
storage/KV/grammar/Bolt/Thrift。

### 11. PoC 证据（未提交）

- 分支 `poc/edge-projection`，patch 保存在 `bench-logs/poc-early-filter.patch`；
  PoC 直接在 physical planner 解析 predicate 并挂到 Expand，另含内存仪表，**不是正式实现**。
- 测量：SF1，personId=933，3 warmup + 5，同二进制交错；baseline 1479.9/1560.8 ms，
  只下推 1032.5/1228.2 ms（−30%/−21%）；行数 1/20 一致。
- 仅下推 + 内存仪表（非生产）556/645 ms（−62%/−59%），说明剩余瓶颈是 914k 次属性读；
  这部分要 edge 投影/索引，不在本方案。

### 12. 风险、兼容与回滚

- **T2 计划形状/执行策略变更**：新增 per-Expand descriptor；无外部 API/KV/Bolt/grammar
  变化，无 TCK 基线变化。
- 风险：optional/limit 语义、非选择性回归、c9 余量小、物理重复属性读；通过 §3.2 限制、
  §8 守卫、§9 测试覆盖。
- 回退：`EUGRAPH_EXPAND_PREDICATE_PUSHDOWN_OFF=1`；默认开启（eligible 形状）；
  descriptor 不存在时 physical 行为与 baseline 完全一致。实现 PR 的 A/B/TCK 若有回归，
  合并前改为默认关。
- 兼容性：无历史数据/重导入要求；不碰存储。

### 13. 已定决策（模块归属与落地方式）

1. **descriptor 放在 `ExpandStrategy`（optimizer/analysis），不新增 `ChosenPlan` 字段。**
   原因：它是 per-Expand 执行策略，和 `neighbor_cache`/`defer_dst_label_filter` 同类；
   `analyzeExpandStrategy` 在 planBound/planChosen 两条路径都运行；`ChosenPlan` 只覆盖
   CBO 且会引入新的 logical/ChosenPlan 字段。physical 仅转发。
2. **无 stats 时采用运行期 guard。** analysis 有统计时先估算选择性；无统计时产 descriptor
   但标记未知，Expand 采样后根据通过率关闭剩余预过滤。guard 是执行期预算/回退（同类于
   `dst_label_fetch_budget`），不是计划选择。
3. **Phase 1 默认开启（仅 eligible 形状），实现 PR 的 A/B/TCK 无回归后保持默认开；**
   保留 `EUGRAPH_EXPAND_PREDICATE_PUSHDOWN_OFF` kill switch；若发现回归则合并前改为默认关。
4. **Phase 2 单独 PR**：删除已下推的 Filter 合取项/PE demand（省 survivor 重复读）涉及
   requirements/Filter 拆分，风险与收益不对等，不混入 Phase 1。
5. **调用点保持现有 `analyzeExpandStrategy` 位置**（planBound/planChosen 入口）：
   决策代码在 optimizer/analysis，physical planner 只是计划入口的调用者/转发者；不把
   eligibility 搬进 physical，也不为此重构 optimizer pipeline。

上述决策不改变 §2 的预期收益（c3 −30%、c9 −21%）；实现按 §10 的顺序进行。

### 14. 实现与验证（Phase 1，2026-12-06）

#### 14.1 落地位置

| 层 | 文件 | 内容 |
|---|---|---|
| optimizer/analysis | `expand_pushed_predicate.hpp` | 纯 descriptor：`PredicateCompare` / `PushedComparison` / `ExpandPushedPredicate` / map alias；physical 只 include 这个 POD 头 |
| optimizer/analysis | `expand_predicate_pushdown.{hpp,cpp}` | Filter→安全链→单跳 Expand 识别、AND 合取/候选/字面量/类型校验、小规模成本门控、可选性未知标记 |
| optimizer/analysis | `expand_strategy.{hpp,cpp}` | `ExpandStrategy::pushed_predicates`；`analyzeExpandStrategy` 统一计算，full-edge-scan 路径与谓词下推互斥 |
| physical_plan/planner | `plan_expand_operators.cpp` | 只查 map 并 `setPushedPredicate`；`dst_bound` 时不转发；不解析 Filter |
| physical_plan/operator | `expand_physical_op.{hpp,cpp}` | 批量读 values-only coalesce、按 descriptor 比较/丢弃、运行期 guard、计数器、EXPLAIN |

Phase 1 保留 Filter 与 PE demand 不变；下推只是冗余预过滤。缺失属性（null）丢弃；
多值 coalesce 或运行时类型不符的行保留给上方 Filter。`estimated_selectivity` 当前恒为 0
（引擎还没有属性分布统计），因此所有下推都走运行期 guard。

#### 14.2 实现中确定的三点

1. **full-edge-scan 与谓词下推互斥。** full-edge-scan 直接从边扫描产出 topology 列，
   不经过 `EdgeEntryScratch`；analysis 在产出策略时把该 Expand 的 descriptor 删除，
   lowering/operator 不需要再判断形状。
2. **每个 edge 行读一次目标属性，不做 destination 去重。** 同机交错 A/B 中，带
   `unordered_map` 去重的版本 c3/c9 为 1141.4/1317.0 ms；按行读为 1022.0/1225.1 ms
   （c3/c9 的 destination 本身唯一，去重只增加哈希开销）。基线 PE 也是按行读属性，
   所以按行读不会放大读次数；多边共享 destination 的形状仍与 baseline 同阶。
3. **无统计时 guard 是执行期预算。** 默认采样 1024 行；累计通过率 >80% 后对剩余 chunk
   关闭预过滤。`EUGRAPH_EXPAND_PUSHDOWN_GUARD_MIN` 可覆盖采样行数（诊断/测试）。
   `EUGRAPH_EXPAND_PREDICATE_PUSHDOWN_OFF=1|true` 在 analysis 关闭整条路径。
4. **谓词预过滤只读 values-only coalesce。** 目标是比较属性值，不需要 labels；使用
   `batchGetVertexCoalesceProperties` 避免为 c3/c9 的 90 万+ destination 各建一个
   `LabelIdSet`。同二进制交错 A/B（3×5）：c3 min 1015.6 → 917.2 ms（−9.7%），
   c9 1211.1 → 1119.3 ms（−7.6%）；8 并发下 c3 QPS 4.00 → 6.40（+60%）、p50
   1927 → 1191 ms，c9 QPS 3.24 → 4.69（+45%）、p50 2407 → 1682 ms。值/行数不变。

#### 14.3 验证证据

- 单测：`optimizer_tests` 209 个通过（新增 eligibility/optional/limit/aggregate/VLE/
  source-edge-property/bound-dst/parameter/mixed-type/OR/cost-gate/kill-switch/
  full-edge-scan 互斥用例）；`query_executor_tests` 716 个通过（新增区间/开闭/等值/
  null/多值/guard/kill-switch/EXPLAIN 用例）。
- LDBC 21 条相关行值：c3/c9/c4/c11 在 pushdown on/off 下 `dump_ldbc_rows.py` 结果逐行
  完全一致（c3 1 行、c9 20 行、c4 0 行、c11 10 行）。
- 性能（SF1，本机 16 逻辑核，`personId=933`，同二进制交错 3 轮 ×（3 warmup + 5）；
  min = 各轮单轮 min 的最小值，median = 3 轮 median 的中位数）：

| 查询 | baseline off min/median (ms) | pushdown on min/median (ms) | Δ min / Δ median |
|---|---:|---:|---:|
| c3 | 1476.4 / 1487.6 | 1022.0 / 1050.6 | −30.8% / −29.4% |
| c9 | 1559.2 / 1574.7 | 1225.1 / 1250.6 | −21.4% / −20.6% |
| c4 | 46.5 / 48.5 | 47.2 / 49.7 | +0.7 / +1.2 ms |
| c11 | 42.1 / 44.0 | 41.1 / 44.2 | −1.0 / +0.2 ms |

  c4/c11 的差异在 1–4 ms 噪声规则内，计划与结果不变；c3/c9 达到 ≥20% 目标。
- EXPLAIN/PROFILE：`Expand(..., pushedPredicate=creationDate < ... AND >= ...,
  pushedFilterDropped=N, pushedFilterDisabled=0/1)`；`pushedFilterDropped`/
  `pushedFilterDisabled` 同时提供进程级静态计数供测试断言。
- 受影响 TCK 子集：`clauses/match`、`clauses/match-where`、`clauses/with-where`
  本地 release 跑 434 scenarios / 1692 steps，全部通过；全量 TCK/ASan 由 PR 的
  required checks 覆盖。

#### 14.4 Phase 2（未包含）

删除已下推的 Filter 合取项与对应 PE demand，省掉 survivor 的重复属性读；需要动
requirements/Filter 拆分，按 §13 决策单独 PR。


## 目标标签过滤优化

> 状态：当前。最后核验：2026-12-13，main `07c82af9`。

### 1. 背景

Cypher 模式中的标签过滤有两类：

1. 扫描输入变量时直接按标签扫描（`LabelScan`）；
2. `Expand` 产生邻居后，要求邻居满足 `dst_label_ids_`。

第二类在 LDBC 查询里很常见，例如：

```cypher
MATCH (p:Person {id:933})-[:KNOWS*1..2]-(f:Person)
MATCH (f)<-[:HAS_CREATOR]-(m:Message)
RETURN count(*)
```

`Expand(f, m, HAS_CREATOR, IN)` 先得到 message 候选，再要求 `m` 有 `Message` 标签。

### 2. 原有实现

`ExpandPhysicalOp` 在边上过滤阶段对每个不同的 `dst_id` 调用
`getVertexLabelsBatch(neighbors)`：

```text
neighbors 去重
-> getVertexLabelsBatch(neighbors)
-> 建立 vid -> labels 映射
-> 逐边检查所有 dst_label_ids_
```

正确，但对大结果集是大量标签点查：每个邻居一次 B-tree seek。
complex-3 的这一步约 5.8 万邻居，实测旧实现约 60.6ms。

### 3. 改动

`src/query/physical_plan/operator/expand_physical_op.cpp`：

- `edges.size() < 4096`：保留逐 neighbor 标签点查；
- `edges.size() >= 4096`：
  1. 收集本批 `neighbor_set`；
  2. 对每个需要的标签，顺序扫 `label_fwd_{label}`；
  3. 只保留同时属于 `neighbor_set` 的 vid，得到 `members`；
  4. 多标签时对 `members` 取交集；
  5. 按 membership 过滤边。

即用一次/几次顺序标签扫描代替数万次随机标签点查。

阈值 4096 是实测折中：小集合点查更便宜，无条件扫描会让 complex-2/8/10 这类
小集合查询变慢。

### 4. 性能

#### 4.1 重新导入数据

使用 sf0.1 原始 CSV 重新导入，避免沿用旧数据目录：

```text
social_network-sf0.1-CsvBasic-LongDateFormatter
schema: /tmp/loader-schema-sf01-basic.json
loader: --batch-size 5000 --rpc-connections 4 --parallel-files 4
```

说明：本节标签过滤 A/B 使用首次 fresh import（未导入 Person `email`/`speaks`），
因为 friend_msg / complex-6 的读取路径不使用这两个属性；最终与 neo4j 对照使用补齐
`email`/`speaks` 的导入数据（见 benchmark §4）。

导入后核对：

- 顶点：327,588
- 边：1,477,965
- Person：1,528
- Message：286,744

把导入后的数据目录复制成两份，分别启动：

- `base`：`ad71a72^`（仅去掉标签过滤改动）
- `opt`：`ad71a72`（本分支）

同机、同数据、同参数、8 compute、cache 256MB，交错执行取 min。

#### 4.2 核心步骤

| 项目 | base | opt | 变化 |
|---|---:|---:|---:|
| friend_msg（complex-3 核心步骤） | 56.47ms | **35.64ms** | **1.58×** |

#### 4.3 全量 short + complex

| 查询 | base (ms) | opt (ms) | opt/base |
|---|---:|---:|---:|
| short-1 | 1.07 | 0.91 | 0.85 |
| short-2 | 3.66 | 3.58 | 0.98 |
| short-3 | 0.90 | 0.92 | 1.03 |
| short-4 | 1363.08 | 1356.44 | 1.00 |
| short-5 | 395.45 | 393.42 | 0.99 |
| short-6 | 397.34 | 395.57 | 1.00 |
| short-7 | 392.77 | 397.20 | 1.01 |
| complex-1 | 16.82 | 16.92 | 1.01 |
| complex-2 | 14.69 | 14.50 | 0.99 |
| complex-3 | 130.90 | 131.63 | 1.01 |
| complex-4 | 7.84 | 8.10 | 1.03 |
| complex-5 | 504.36 | 470.32 | **0.93** |
| complex-6 | 124.40 | 89.88 | **0.72** |
| complex-7 | 4.40 | 4.36 | 0.99 |
| complex-8 | 3.43 | 3.44 | 1.00 |
| complex-9 | 407.48 | 393.71 | 0.97 |
| complex-10 | 34.55 | 34.84 | 1.01 |
| complex-11 | 6.89 | 6.52 | 0.95 |
| complex-12 | 353.43 | 350.52 | 0.99 |
| complex-13 | 1.12 | 1.07 | 0.96 |
| complex-14 | 80651.68 | 75619.08 | **0.94** |

读法：

- complex-6 从 **124.4ms 降到 89.9ms（-28%）**，其计划中包含 `(post:Post)` 大集合目标标签过滤；
- complex-5、complex-14 也分别约 -7%、-6%，但未像 friend_msg 一样逐算子拆解，不能全部归因于同一路径；
- complex-3 整体仅 1% 波动：其核心 friend→message 步骤已 1.58×，但 City/Country/属性部分占主导；
- short-4..7 是更新/事务型查询（约 0.4–1.3s），标签过滤不参与，base/opt 基本一致；
- 其余 complex 在 ±3% 内，complex-4 约 +3% 属于小集合点查路径的边界波动。

### 5. 代价与边界

- 多标签过滤可能扫多张 `label_fwd`；小集合仍走点查；
- `neighbor_set`/`members` 内存 O(邻居数 + 命中标签数)；
- 大标签（如 Message 28 万）全扫是顺序 I/O，但若 neighbor 数很小，点查更便宜，故保留阈值；
- 标签前向索引与标签点查结果必须一致；由现有 `scanVerticesByLabel` 提供。

### 6. 验证

- `query_executor_tests`：584/584
- `eugraph_tests`：77/77
- 全量 ctest：**1304/1304**，含 `tck_tests`（723.90s）全部通过
- 上述 fresh import A/B 使用 baseline/opt 两个二进制，对同一份导入数据的两份副本交错测试

### 7. 后续

- 阈值可按实际标签基数自适应：例如 `label_count / neighbor_count` 决定扫描或点查；
- IN/OUT 邻接缓存已在 `feat/storage-vertex-data` 中实现，但默认关闭（N=0，`edge_index` 全量）；编码与实测见 [kv-encoding.md](../../../storage/kv-encoding.md)。本文的分析范围仍只限标签过滤；
- 本分支只提交标签过滤优化及本分析文档。

### 5. 无类型 Expand 的单次邻接扫描与计划显示

无类型的 `-[]->` 在 binder 阶段仍会把所有 edge label 放入 `BoundExpandOp.edge_label_ids`，
但执行层不应按每个 label 各做一次 `search_near`：

- `ExpandPhysicalOp::executeChunk()` 对含多个 label 的过滤集合折叠成一次无类型前缀扫描
  （`scan_filters = {nullopt}`），再在内存里按允许的 label 集合过滤返回的邻接项；
- 单个 label 仍走带 label 的前缀扫描，避免为少量边做全邻接扫描；
- **目标顶点已绑定时不折叠**：`scanEdgesExact` 的 `{src}{dir}{label}{neighbor}` 精确 seek 是
  同变量端点（`(a)-[r]-(a)`）过滤非自环边的唯一路径。折叠成无 label 扫描会绕过它，导致
  `(a)-[r]-(a)` 保留来自其它顶点的入边，并让无向自环出现两次。回归见 TCK Match7 [24] /
  Match8 [2] 和 `BoundSameVariableUndirectedSelfLoopKeepsOnlySelfLoop`。

计划文本同步反映这一语义：

- label 集合覆盖全部 edge label，或 operator 没有 label filter：显示 `labels=<any>`；
- 显式指定少量 label：按 id 排序后显示 `labels=[...]`，避免 catalog 遍历顺序带来的不稳定 diff；
- 显式空集合（不存在的类型）：显示 `labels=[]`。

回归测试 `QueryExecutorTest.ExplainUntypedExpandAndCountWithoutProperties` 覆盖：

- 无类型 Expand 显示 `labels=<any>`，不再输出 15 个 catalog id；
- `count(m)` 不生成只用于属性/标签物化的 `ProjectionExtract`；
- `count(m.name)` 才生成属性加载的 `ProjectionExtract`。

### 5. 按标签规模+目的端数估价的成本模型（2026-11-11）

`ffd1ffdd` 把固定阈值从 4096 提到 65,536（按**边数**），仍是单点折中：
每邻居 fetch 的成本按**去重后的目的端数**增长，标签扫描的成本按**该标签顶点数**
增长，用边数比较会把「多边指向少目的端」和「窄标签」两种情况估错。

现在的选择（`ExpandPhysicalOp::filterDstLabels`）：

```text
distinct = 本批 list 里不同的 dst_id 数
scan_rows = Σ ctx.label_vertex_counts[dst_label]        // planner 传入
fetch     ≈ distinct × 1.3 us
scan      ≈ scan_rows × 0.11 us
prefer_fetch = scan_rows > 0 ? distinct × 12 <= scan_rows
                             : distinct < 65536         // 计数未知时回退旧阈值
```

要点：

- 条件用 **distinct** 而不是边数：同一目的端被多条边命中时不会重复计价；
- 用标签规模定价后，窄标签（City/Country 只有 1k 级顶点）即使 10 万邻居也走扫描，
  不会因为放大固定阈值而出现 100ms 级回归；
- SF1 实测：80,607 条 `HAS_CREATOR` 边（80,607 个不同消息，过滤出 21,892 个 Post）
  原来走标签扫描，Expand 自身约 121ms；fetch 路径约 109ms（扣除 9ms 邻接扫描后
  约 100 vs 112ms）。complex-10 同会话采样由 360ms 降到 **345ms**；complex-14 在
  同一时段由 755ms 降到 **713ms**。本机频率漂移下绝对值有 ±5% 波动。

回归：`query_executor_tests` 635/635、`optimizer_tests` 124/124、
`verify_ldbc_results.py` 21/21 语义一致。

### 6. 扫描路径按算子 memo（2026-11-12）

`filterDstLabels` 每处理一个输入 chunk 调用一次，而扫描路径每次都会把**整张标签**
从头扫一遍。c11/SF1 的 `(friend)-[workAt:WORK_AT]->(company:Company)` 有 2,089 个
friend、18 个 chunk：4,580 条 WORK_AT 结果对应的却是 **17 × 1,575 = 26,775 行**
Company 扫描；`(company)-[:IS_LOCATED_IN]->(:Country)` 又叠加 41 × 111 行。

同一语句内一个标签的顶点集合不会变，因此改为按 operator 实例 memo：

- 扫描路径首次遇到某标签时，把该标签的完整 vid 集合存进
  `label_scan_memo_`（`unordered_map<LabelId, unordered_set<VertexId>>`），
  之后的 chunk 只做内存成员判断；
- memo 只缓存总量 ≤ `kMaxMemoisedLabelVids`（默认 65,536 vid，可用
  `EUGRAPH_LABEL_MEMO_MAX_VIDS` 覆盖）的标签；超预算的标签保持旧行为——
  只把自己 chunk 的邻居与扫描结果求交，不把大标签（如 100 万顶点的 Post）
  常驻内存；
- 判定逻辑不变（多标签仍要求全部命中），只是把「整标签扫描 + 求交」换成
  「整标签扫描一次 + 逐 chunk 成员判断」。
- 可观测性：`EXPAND` 的 `labelScanCount()` 只统计真实扫描次数，
  新增 `labelScanMemoHitCount()` 统计由 memo 命中的 chunk 数；
  两者与 `labelFetchCount()` 一起由 `resetLabelFilterCounts()` 清零。
  回归 `QueryExecutorTest.DestinationLabelScanIsMemoisedAcrossChunks` 强制
  `EUGRAPH_EXPAND_INPUT_ROWS=1`（10 个 chunk）断言扫描 1 次、memo 命中 > 0，
  并用 `EUGRAPH_LABEL_MEMO_MAX_VIDS=1` 断言超预算分支回到 10 次扫描、结果不变。

SF1 实测（同机交错 A/B，20 轮取 min，bench-sf1 数据）：

| 查询 | 改前 min | 改后 min | 变化 |
|---|---:|---:|---:|
| complex-11 | 39.20 | 36.92 | −5.8%（重复测 −4.2% ~ −8.0%） |
| complex-4 / complex-7 / complex-1 / complex-2 | — | — | ±1% 以内 |

complex-11 的 PROFILE：`totalScanRows` 37,744 → 约 9,000（Company 26,775→1,575，
Country 4,551→111），wall 35.8 → 29.9ms。

注意：c11 剩余时间仍在 2,572 行 `friend` 的属性/顶点点读（9.3ms，实测换成 3 个扁平
属性同样价）与 WORK_AT/IS_LOCATED_IN 两跳的逐源点查上；那部分属于「单次点读成本 +
单 IO 线程串行」问题，不在本 memo 的覆盖范围。
