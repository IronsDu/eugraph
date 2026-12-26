# Expand 算子

> 状态：当前设计。
> 本文内容：输出行预算、邻居标量属性谓词下推、目标标签过滤、full-edge-scan 与
> LIMIT/WHERE label 下推。

## 输出行预算（#354/#379）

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

SF1 基线（128 默认）：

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
- 不做全局 MemoryTracker/spill（内存治理后续）。
- 不按 label/query id 特判；宽输入列/STRING 的回退是行宽/拷贝成本启发式，不是查询特判。

### 6. 验证方法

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
- 不在本阶段删除 Filter 或改写 PE 需求（见 §8 的 后续能力）。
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
- 下推是**冗余预过滤**：上方 Filter 原样保留（基础能力），因此任何保守处理都不会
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

**为什么不在这里删 Filter/PE**：基础能力 保留 Filter 作为正确性兜底；survivor 仍会被
上方 PE 读一次属性（c3 仅 13.7k 行，代价可忽略）。后续能力 可在 optimizer 里删除已
下推的合取项/PE demand，省掉 survivor 的重复读，但会动 requirements/Filter 拆分，
单独评估。

### 8. 成本模型与守卫

设 Expand 输出 N 行，谓词通过 S 行：

- baseline：Expand N；PE 读属性 N；Filter 丢弃 N−S；下游处理 N。
- 下推（基础能力）：Expand 读属性 N，过滤；PE 读 survivor S；下游处理 S。
- 属性读：N+S（比 baseline 多 S）；节省：下游/PE 对 N−S 行的处理与中间结果。
- 选择性好（S≪N）→ 净收益；选择性差（S≈N）→ 多 N 次属性读，可能回归。

守卫：

1. 有 stats → analysis 估算选择性，差则不下推；
2. 无 stats → descriptor 标记未知，Expand 运行期 guard（采样后关闭预过滤）；
3. 全局回退开关 `EUGRAPH_EXPAND_PREDICATE_PUSHDOWN_OFF=1`（默认开启后可用）；
4. 观测：`pushedFilterDropped`/`pushedFilterDisabled`/EXPLAIN，测试必须证明路径生效；
5. 不对 optional/left join、写语句、VLE、Limit/Aggregate 间的 Filter 下推。

默认策略：对 eligible 形状默认开启，保留 `EUGRAPH_EXPAND_PREDICATE_PUSHDOWN_OFF=1`
作为运行时回退。发布前需完成 21 条语义对照、受影响 TCK 子集和同二进制 A/B；若出现回归则改为默认关。
c9 通过率 13%，80% 的 guard 阈值不会误关。

### 9. 验证要求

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

### 12. 边界、兼容与回退

- **计划形状/执行策略变更**：新增 per-Expand descriptor；无外部 API/KV/Bolt/grammar
  变化，无 TCK 基线变化。
- 风险：optional/limit 语义、非选择性回归、c9 余量小、物理重复属性读；通过 §3.2 限制、
  §8 守卫、§9 测试覆盖。
- 回退：`EUGRAPH_EXPAND_PREDICATE_PUSHDOWN_OFF=1`；默认开启（eligible 形状）；
  descriptor 不存在时 physical 行为与 baseline 完全一致。发布前 A/B/TCK 若有回归，改为默认关。
- 兼容性：无历史数据/重导入要求；不碰存储。

### 13. 模块归属与实现位置

1. **descriptor 放在 `ExpandStrategy`（optimizer/analysis），不新增 `ChosenPlan` 字段。**
   原因：它是 per-Expand 执行策略，和 `neighbor_cache`/`defer_dst_label_filter` 同类；
   `analyzeExpandStrategy` 在 planBound/planChosen 两条路径都运行；`ChosenPlan` 只覆盖
   CBO 且会引入新的 logical/ChosenPlan 字段。physical 仅转发。
2. **无 stats 时采用运行期 guard。** analysis 有统计时先估算选择性；无统计时产 descriptor
   但标记未知，Expand 采样后根据通过率关闭剩余预过滤。guard 是执行期预算/回退（同类于
   `dst_label_fetch_budget`），不是计划选择。
3. **基础能力 默认开启（仅 eligible 形状），发布前 A/B/TCK 无回归后保持默认开；**
   保留 `EUGRAPH_EXPAND_PREDICATE_PUSHDOWN_OFF` kill switch；若发现回归则合并前改为默认关。
4. **后续能力单独设计**：删除已下推的 Filter 合取项/PE demand（省 survivor 重复读）涉及
   requirements/Filter 拆分，风险与收益不对等，不混入 基础能力。
5. **调用点保持现有 `analyzeExpandStrategy` 位置**（planBound/planChosen 入口）：
   决策代码在 optimizer/analysis，physical planner 只是计划入口的调用者/转发者；不把
   eligibility 搬进 physical，也不为此重构 optimizer pipeline。

上述决策不改变 §2 的预期收益（c3 −30%、c9 −21%）；实现按 §10 的顺序进行。

### 14. 实现与验证

#### 14.1 实现位置

| 层 | 文件 | 内容 |
|---|---|---|
| optimizer/analysis | `expand_pushed_predicate.hpp` | 纯 descriptor：`PredicateCompare` / `PushedComparison` / `ExpandPushedPredicate` / map alias；physical 只 include 这个 POD 头 |
| optimizer/analysis | `expand_predicate_pushdown.{hpp,cpp}` | Filter→安全链→单跳 Expand 识别、AND 合取/候选/字面量/类型校验、小规模成本门控、可选性未知标记 |
| optimizer/analysis | `expand_strategy.{hpp,cpp}` | `ExpandStrategy::pushed_predicates`；`analyzeExpandStrategy` 统一计算，full-edge-scan 路径与谓词下推互斥 |
| physical_plan/planner | `plan_expand_operators.cpp` | 只查 map 并 `setPushedPredicate`；`dst_bound` 时不转发；不解析 Filter |
| physical_plan/operator | `expand_physical_op.{hpp,cpp}` | 批量读 values-only coalesce、按 descriptor 比较/丢弃、运行期 guard、计数器、EXPLAIN |

基础能力 保留 Filter 与 PE demand 不变；下推只是冗余预过滤。缺失属性（null）丢弃；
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

#### 14.4 后续能力（不在本设计范围）

删除已下推的 Filter 合取项与对应 PE demand，省掉 survivor 的重复属性读；需要动
requirements/Filter 拆分，按 §13 决策单独 PR。

## 目标标签过滤优化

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

### 4. 代价与边界

- 多标签过滤可能扫描多张 `label_fwd`；小集合仍走逐邻居点查，避免把小的 `complex-2/8/10` 拖慢；
- `neighbor_set`/`members` 内存 O(邻居数 + 命中标签数)；
- 大标签（如 Message 28 万）全扫是顺序 I/O，但若 neighbor 数很小，点查更便宜，因此保留 4096 阈值；
- 标签前向索引与标签点查结果必须一致；由现有 `scanVerticesByLabel` 提供；
- 阈值可按 `label_count / neighbor_count` 自适应，但需要按查询形状/数据分布验证后再调整；
- IN/OUT 邻接缓存默认关闭（N=0，`edge_index` 全量）；编码见 [kv-encoding.md](../../../storage/kv-encoding.md)。

验证以“标签过滤结果与逐邻居 `getVertexLabelsBatch` 逐行一致”为准；性能回归按同机
A/B 与 benchmark 文档记录，不在本文重复原始测量表。

### 4.1 2026-12：membership-only 点查改走 `label_fwd`

§2/§3 记录的是更早的 “fetch 全标签 vs 全量 scan memo” 实现；当前是否 fetch
仍由 optimizer/analysis 的 `ExpandStrategy.dst_label_fetch_budget` 决定。本次
只改 **fetch 分支内部** 的存储访问：

- 新的 `matchVertexLabelsBatch(vids, required_labels)` 对每个 required label
  在 `label_fwd_{label}` 上做精确成员探测，返回与输入对齐的 `uint8_t` 结果；
  不读 `vertex_summary`/`vertex_data` 的全标签前缀，不构造每顶点 `LabelIdSet`；
- Expand fetch 分支使用该 API，并用一个 `vid -> 邻居位置` 的 map 同时承担
  去重和结果对齐；旧的全标签读取路径可用
  `EUGRAPH_LABEL_MEMBERSHIP_PATH=summary` 在同一二进制上复现；
- VLE 的邻居标签预加载、SemiJoin 的 EXISTS 标签检查同样只做 membership，
  复用该 API；需要完整 label 集合的 `ProjectionExtract`/`Call` 仍走
  `getVertexLabelsBatch`；
- **可观测性**：PROFILE 中 label_fwd 成员探测计入 `wtS`（精确 search），旧的
  summary 路径计入 `wtN`（`search_near`）；结果语义由
  `WTGraphStoreTest.MatchVertexLabelsBatchMatchesFullFetch` 覆盖；
- **多 required label**：逐 label 探测并短路；不按查询/标签名分支。
  是否所有多标签形状都优于一次 summary 读取，需要在全量 21 条查询 A/B 中继续
  验证；开关保留旧路径作为回退。

SF30 c10 的 `Expand(friend<-HAS_CREATOR-post, dstLabels=[Post])` 在 433,561 个
候选 message 上做标签检查：旧 summary 路径 warm profile 约 2.4s，label_fwd
路径约 0.21–0.24s；同二进制 A/B 的 c10 min 从 3.21s 降到 0.77s，结果行一致。
存储背景（`vertex_summary` 12GB vs `label_fwd_Post` 215MB）和 Neo4j 计划/CPU
对照见 [ldbc-snb-sf30-comparison.md](../../../benchmark/ldbc-snb-sf30-comparison.md)。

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

### 5. 按标签规模+目的端数估价的成本模型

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

### 6. 扫描路径按算子 memo

`filterDstLabels` 每处理一个输入 chunk 调用一次，而扫描路径每次都会把**整张标签**
从头扫一遍。c11/SF1 的 `(friend)-[workAt:WORK_AT]->(company:Company)` 有 2,089 个
friend、18 个 chunk：4,580 条 WORK_AT 结果对应的却是 **17 × 1,575 = 26,775 行**
Company 扫描；`(company)-[:IS_LOCATED_IN]->(:Country)` 又叠加 41 × 111 行。

只读语句内一个标签的顶点集合不会变，因此只在只读语句按 operator 实例 memo；
写语句可能通过 `SET`/`REMOVE` 等在查询内改变标签，继续逐 chunk 扫描、不使用该 memo：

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
  写计划变体 `DestinationLabelScanMemoDisabledForWritePlan` 使用同一形状的
  `SET` 查询：写计划强制 scan 路径时 `labelScanCount=10`、`labelScanMemoHitCount=0`，
  只读对照仍为 1 次扫描 + memo 命中，结果逐行一致。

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

### 7. fetch 路径跨 chunk 成员缓存（[#443](https://github.com/IronsDu/eugraph/issues/443)）

`filterDstLabels` 的 fetch 路径在每个展开 batch 内先对 destination 去重，再调用
`matchVertexLabelsBatch`。SF10 #18/#19 在 #442 的 endpoint prune 之后仍有 100 个
输出 chunk、Expand 约 1,300 万行，而不同 destination 只有 537,020 / 535,286 个；
Expand 的 `wtSearch` 仍为 6,425,758 / 6,409,077，即同一 destination 的成员关系在
batch 之间被重复读取。该现象由 `EUGRAPH_LABEL_MEMBERSHIP_PATH=summary` 差分确认：
Expand 的 `wtSearch` 为 0、`wtSearchNear` 增加 6,425,758，结果不变。

实现（仅执行层）：

- 每个 `ExpandPhysicalOp` 实例维护 `VertexId -> uint8_t` 的 `dst_label_memo_`；value
  是 destination 是否满足该算子固定的全部 `dst_label_ids_`（正、负结果都缓存）。
  缓存的是成员关系，不缓存查询结果，不跨算子/跨查询；
- 仅在**只读语句**启用：`PlanContext::read_only`（由 `planHasWriteOperator` 计算）
  为真时才初始化。依据与 SemiJoin probe memo / VLE root prefetch 相同：只读语句在
  整个执行期持有一个读快照，标签成员关系不会在查询内变化；写计划继续走逐 chunk
  fetch；
- 仅在 fetch 分支生效：先对本 chunk 的 destination 去重，再分成 memo 命中与未命中，
  只把未命中集合送入 `matchVertexLabelsBatch`；结果按输入顺序对齐后沿用原有
  `remove_if` 过滤。storage 返回长度不对齐时保持原有“未对齐项丢弃”行为，且不写
  memo，避免后续 chunk 复用截断结果；
- 预算：默认最多 `kDefaultExpandDstLabelMemoMaxEntries = 1,048,576` 条
  （`EUGRAPH_EXPAND_DST_LABEL_MEMO_MAX_ENTRIES`），每条按 64 B 计入 query/global
  `MemoryTracker`（`MemoryClass::Cache`）。达到条目上限或内存预算后**停止插入新
  条目**，保留已有条目并继续走原 fetch 路径，不静默丢失正确性；条目上限与内存
  reserve 都在插入前检查；
- 运行时关闭：`EUGRAPH_EXPAND_DST_LABEL_MEMO_OFF` 非空即恢复逐 chunk fetch，用于
  同二进制 A/B（结果不变）；
- 可观测性：PROFILE Expand details 增加
  `dstLabelMemo=0|1, dstLabelMemoLimit=..., dstLabelMemoEntries=...,
  dstLabelMemoHits=..., dstLabelMemoOverflow=0|1, labelFetchLookups=...`。
  静态计数器：`labelFetchLookupCount()`（实际送往 storage 的 destination 数，
  原有 `labelFetchCount()` 仍是 fetch 分支 chunk 数）、`labelFetchMemoHitCount()`、
  `labelFetchMemoEntryCount()`、`labelFetchMemoOverflowCount()`，与
  `labelFetchCount()`/`labelScanCount()` 一起由 `resetLabelFilterCounts()` 清零。
- 不改变 optimizer 决策、计划形状、EXPLAIN 文本、storage 访问路径或 Cypher 语义；
  既有 scan 路径 `label_scan_memo_` 的只读门控见 §6（
  [Issue #452](https://github.com/IronsDu/eugraph/issues/452)）。

回归（新增 query_executor_tests，均强制 1-row input chunk 以制造跨 chunk 重复）：

- `ExpandDstLabelMemoReusesDestinationsAcrossChunks`：两个 destination 标签 +
  缺失/无标签 endpoint + dangling VertexId；memo 命中后重复 destination 不再
  search，开启/关闭逐行一致；
- `ExpandDstLabelMemoHandlesDuplicateLabelPattern`：`(x:A:A)` 由 binder 去重为
  `[A]`，结果与关闭一致；
- `ExpandDstLabelMemoKillSwitchAndProfile`：关闭开关回退逐 chunk fetch；PROFILE
  字段可见；第二条同形语句重新建立 memo（证明不跨查询）；
- `ExpandDstLabelMemoDisabledForWritePlan`：含 `SET` 的写计划仍走 fetch 但
  entries/hits 为 0；只读对照有 memo；
- `ExpandDstLabelMemoBudgetOverflowKeepsResult`：
  `EUGRAPH_EXPAND_DST_LABEL_MEMO_MAX_ENTRIES=1` 时停止增长、overflow 可见，结果与
  关闭一致；
- `ExpandDstLabelMemoMemoryLimitFallsBack`：query memory 很小时 memo 不增长、
  overflow 可见，查询本身成功且结果正确；
- `ExpandDstLabelMemoKeepsOptionalNullRows`：`OPTIONAL MATCH` 的 null 行与关闭一致。

验证（2026-12-26，AMD Ryzen 7 5825U / 16 逻辑核 / powersave，release server，
`--compute-threads 8 --storage-io-threads 4 --wt-cache-size-mb 2048
--wt-txn-sync none`；两份独立 SF10 reflink 副本、同一二进制；3 轮 warmup + 5 轮
on/off 交错，按轮翻转先后顺序；运行期 loadavg 约 2.2–3.0，scaling 频率在
1.1–4.2 GHz 间波动）：

| 查询 | on min / p50 | off min / p50 | min 加速 | 结果（on/off） |
|---|---:|---:|---:|---:|
| #18 `count(DISTINCT c)` after KNOWS*1..2 + LIKES | **8.517s / 9.353s** | 12.209s / 13.015s | **1.43×** | 537020 / 537020 |
| #19 同形（KNOWS*2） | **8.427s / 8.515s** | 12.241s / 12.314s | **1.45×** | 535286 / 535286 |

同二进制 PROFILE（单次、warm cache；on 为默认，off 为
`EUGRAPH_EXPAND_DST_LABEL_MEMO_OFF=1`）：

| 查询 | Expand self off → on | Expand `wtSearch` off → on | memo entries | memo hits | label lookups | queryMemPeak off → on | 结果 |
|---|---:|---:|---:|---:|---:|---:|---:|
| #18 | 9,097.49 → **5,272.77 ms** | 6,425,758 → **994,900** | 994,900 | 5,430,858 | 994,900 | 51.6 → 115.2 MB | 537020 |
| #19 | 8,229.24 → **4,407.43 ms** | 6,409,077 → **991,772** | 991,772 | 5,417,305 | 991,772 | 51.4 → 114.9 MB | 535286 |

`entries + hits == off 侧 wtSearch`（6,425,758 / 6,409,077），`overflow=0`、
`memLimitHits=0`、`spillFiles=0`。注意 Expand 的 distinct destination 是 LIKES
的全部目标（包含非 Comment 顶点），所以 memo entries / `wtSearch` 约 0.99M，而
结果里满足 `:Comment` 的 distinct 只有 537,020 / 535,286；正、负成员结果都缓存。
服务器进程峰值 RSS（VmHWM）on 约 2.07–2.09 GB、off 约 1.98 GB（差值含 memo 及
分配器/缓存波动）；memo 的 query 记账为 64 B/条，约 63.7 MB（`queryMemPeak`
由约 51 MB 升到约 115 MB）。`memLimitHits=0`、`overflow=0`、`spillFiles=0`，
query/global MemoryTracker 未触发限制，未发生 OOM。

## Bound-dst Expand 的独立边扫描 HashJoin 候选

`optimizer/rules/logical/generate_bound_dst_join.cpp` 对满足条件的
**destination-bound Expand** 生成等价计划候选：

```text
Project(原 child 列 + edge)
└─ HashJoin(左 = 原 child, 右 = 独立边扫描)
   on (src = right.src AND dst = right.dst)
```

- 只在只读/commute-safe 计划、catalog 可用、Expand 有向、边类型显式（非
  `all_edge_labels`）、destination 已由左 child 绑定、edge 未绑定时生成；
  至少一端有已知 label。左 child 的输出 schema 必须能由当前支持的基本只读链
  （scan/label scan/expand/project/filter/sort/limit/skip/distinct）推导，否则
  不生成候选，保留原精确 seek Expand。
- 右分支是从一端 label 开始的 `LabelScan -> Expand`：可同时生成从 source label
  正向扫描和从 destination label 反向扫描两个候选，由 CBO 选择。原 edge label、
  方向、edge 变量/slot 以及原 child 列顺序/类型/slot 都由根 Project 保持；
  临时变量使用高位保留 slot，只存在于 helper group 中。
- 若某一端有单一已知 label，规则会把该已知 label 作为冗余 label 约束传给右分支
  目的端（左端已经通过 join/绑定保证该约束）。这既降低执行端不必要的 label 检查，
  也让现有 label-aware CBO 估计能看到右分支的真实限制。
- 两个 join key 由规则直接构造，不依赖跨 Filter 链的 join-condition 提取（#414 已让通用提取覆盖连续 Filter 链）。
  规则只产出逻辑候选；实现规则/CBO 选择 HashJoin，physical 只 lowering。
  `EUGRAPH_BOUND_DST_JOIN_OFF` 可关闭候选做同二进制 A/B。
- 估计器仍使用现有 CBO 统计；尤其是 #415 的 Expand destination-label 行数上限
  尚未修复（移除它会让 SF30 c11 的 forward plan 退化到 reverse IndexProbe），
  因此本候选的计划选择目前仍受该 label-aware 估计影响。

SF10 #33 验证（`MATCH (p:Person)-[:HAS_INTEREST]->(t:Tag) WITH p,t MATCH
(p)-[:KNOWS]-(friend:Person)-[:HAS_INTEREST]->(t) RETURN count(*)`）：

- CBO 选择 `HashJoin(build=right, keys=[friend, t])` 的计划，结果仍为
  `3,535,566`；初始 PROFILE wall 约 **47s**（此前精确 seek 基线 109–115s）。
- 初始 PROFILE：HashJoin self **40.0s**（89,347,772 probe rows、3,535,566 输出），
  query memory peak **589,636,448 bytes**，无 spill。
- #417 的 HashJoin 执行优化（探测 key 复用、<=2 key 内联存储）后，profile 中
  HashJoin self 降至 **31.2–31.5s**，query memory peak 约 601.9MB；热态单次查询约
  **38.6s**，冷态 profile 约 49.6s。与 Neo4j（约 21s）仍有差距。
- HashJoin build/probe 默认后端改为 `folly::F14FastMap<Key, Rows>`（`#413`）；
  `EUGRAPH_HASH_JOIN_FLAT_OFF=1` 可切回旧 `std::unordered_map` 做同二进制 A/B，
  PROFILE 以 `HashJoin(table=f14|chained)` 标识。F14 表在插入前按约 1.25× 显式
  `reserve`，避免默认大步扩容留下的容量余量；#33 实测保留表分配约 280.9MB，
  低于现有每-key 计费（约 294.8MB）。
- 同一 release 二进制、两份只读 reflink SF10 数据副本、warmup 1 + 3 轮交错
  PROFILE 测量（min / p50）：

  | 后端 | HashJoin self | wall | 结果 | queryMemPeak | spill |
  |---|---:|---:|---:|---:|---:|
  | chained（旧） | 33.49 / 33.83s | 41.83 / 43.33s | 3,535,566 | 601.9MB | 0 |
  | f14（新） | **19.04 / 19.04s** | **27.87 / 28.51s** | 3,535,566 | 601.9MB | 0 |

  两种后端都执行了 89,347,772 行 probe 输入，结果与计划不变。F14 扩容时旧/新表
  短暂并存，进程 VmHWM 比 chained 高约 0.3GB（未计入 queryMemPeak）；账本与
  spill 判断仍按保留容量/行数据计费。当前剩余差距主要仍需重新采样确认热点，
  下一步候选是 build 行紧凑化/列裁剪，而不是回到 runtime cache。

## Shared-anchor Expand 链重排候选（#409）

`GenerateSharedAnchorExpand` 识别同一已绑定锚点 `s` 上的连续固定长度 Expand：

```text
Expand1(s -> v) -> Expand2(s -> w) -> Expand3(w -> v, v already bound)
```

其中 `s` 已在 Expand1 的 child 中存在，且 Expand2 只依赖 `s`。原计划会把
Expand2 在每个 Expand1 行上重复执行，并把 Expand3 变成逐行精确 seek；规则在
`rules/logical` 生成两个等价 CBO 候选，由成本模型决定，不强制替换：

1. 重排链：`Expand2(s -> w) -> Expand3(w -> v) -> Expand1(s -> v, bound)`，根
   Project 恢复原输出列顺序/slot；
2. 共享锚点分支 HashJoin：`HashJoin(Expand1(s -> v), Expand2 -> Expand3)`，join
   key 通过内部 helper slot 复制，并保留一个等价残差 Filter 保证 RBO fallback
   （CrossProduct + Filter）语义正确。

规则只处理只读/commuteSafe 计划、固定长度有向且显式边类型的 Expand；join
候选还要求锚点子树不含 `rand()` 等 volatile 函数（锚点会在两个分支各执行一次）。
不按查询文本、label 或 ID 特判，也不改物理算子。
`EUGRAPH_SHARED_ANCHOR_EXPAND_OFF` 可关闭该候选做同二进制 A/B。

SF10 #25（`MATCH (p1:Person {id:8599})-[:KNOWS]->(p2:Person) MATCH
(p1)-[:LIKES]->(c:Comment)<-[:LIKES]-(p2) RETURN count(*)`）同二进制交错 A/B
（warmup 1 + 3 轮，结果均为 `30,778`）：关闭候选 min **1742.1 ms** / p50
**1743.8 ms**，开启候选 min **94.4 ms** / p50 **98.0 ms**。修复前最终
bound-dst Expand 的 `wtSearchNear` 为 **4,466,850**（self 约 1.65 s），修复后
为 **3,074**，执行时间约 **93 ms**。

## Fixed-chain 目的端锚定候选（#408/#445）

`GenerateFixedChainDestinationAnchor` 处理线性固定长度 Expand 链（含单跳）：
起点必须是单一 plain `LabelScan`；每条 Expand 都是有向、显式边类型、单一目的
标签且绑定/slot 唯一；目的标签顶点数必须小于源标签顶点数。规则只生成等价
CBO 候选，不强制替换：

```text
LabelScan(Person) -> Expand(Person -> City) -> Expand(City -> Country)
  ==>
Project(恢复原输出列序/slot)
  -> Expand(City <- Country) -> Expand(Person <- City)
  -> LabelScan(Country)
```

反向链的每条 Expand 交换 src/dst、翻转方向，并把原 source 端标签作为新的
`dst_label_ids`；根 `Project` 恢复 binder 输出列顺序和 slot，保证父组与 RBO
fallback 的位置不变。访问路径（LabelScan/IndexScan）仍由新锚点组内既有规则
独立选择；physical 不重新判断。`EUGRAPH_FIXED_CHAIN_ANCHOR_OFF` 可关闭该候选
做同二进制 A/B。

为让 CBO 看见“大标签驱动的逐行邻接 seek”和“小标签锚点”的成本差异，
`CostModel` 的 Expand local cost 在输出行数之外增加输入行数的源邻接访问项
（系数 5；对应 0.4–0.6 µs WT `search_near` 与约 0.1 µs 行扫描的实测比值
量级，保持保守）。VLE/MultiExpand 的成本公式不在本次改动范围。

SF10 #32（`MATCH (p:Person)-[:IS_LOCATED_IN]->(city:City)-[:IS_PART_OF]->(country:Country)
RETURN country.name AS country, count(p) AS personCount ORDER BY personCount DESC LIMIT 10`）
同二进制交错 A/B（同机、同一份 SF10 数据的两个只读副本，8 compute / 4 IO、
2048MB WT cache、`--wt-txn-sync none`，关闭/开启候选；warmup 5 轮 + 实测 10 轮，
结果均为 10 行且一致）：

- 关闭候选（forward `Person` 驱动）：min **210.6 ms** / p50 **215.6 ms**
- 开启候选（`Country` 驱动）：min **74.2 ms** / p50 **75.6 ms**
- PROFILE 热点：`Expand(p -> city)` self 约 **146.8 ms**、`wtSearchNear=65,645`；
  开启后两个反向 Expand 的 `wtSearchNear` 分别为 **111 + 1,343**。

第一阶段目标（≤100 ms）达成；剩余时间主要在 `ProjectionExtract` 的属性读取，
不继续用特化/缓存解决。

## 关系模式 LIMIT / edge-scan / WHERE label（#445）

> 关联 [Issue #445](https://github.com/IronsDu/eugraph/issues/445)。目标：关系模式
> `LIMIT N` 不再退化为 `AllNodeScan + Expand`，也不再先物化约 131k 行输出 chunk。
> 不新增统计信息；只使用现有 catalog label/edge 计数和逻辑形状。

### full-edge-scan 资格

- `analyzeExpandStrategy` 的 `full_edge_scan_labels` 现在允许命名源端点（子节点仍须
  是裸 `BoundScanOp`），以及有向 OUT、显式边类型时的 `dst_label_ids`。目标标签在
  edge scan 输出前复用 `ExpandPhysicalOp::filterDstLabels` 过滤；无向 + 目标标签
  仍不走该路径（反向副本的目标语义不同），源端 LabelScan/IndexScan、Filter、VLE 或
  绑定端点仍不走。
- physical lowering 只消费 descriptor，并将 `dst_label_fetch_budget` 传入算符；
  EXPLAIN/toString 对有类型的 edge scan 显示实际 `full_scan_labels`，不再显示
  `labels=<any>`。
- 无向 full-edge-scan 的 reverse copy 只交换输出 `src`/`dst` 列，`EdgeKey` 保留
  物理存储方向；路径渲染据此区分 `<-[:T]-` / `-[:T]->`（覆盖命名源端路径，
  `clauses/match/Match6.feature` 回归）。
- `EUGRAPH_EXPAND_EDGE_SCAN_EXT_OFF` 恢复旧的资格（匿名源、无目标标签）。

### WHERE label 谓词下推

`PushLabelPredicateNormalization`（`optimizer/normalization`）在 memo 前端规范化
parser 生成的 `'Label' IN labels(v)`（即 `v:Label`），等价于把它写成 inline label：

- 源端裸 `Scan` 吸收为带该标签的 `LabelScan`（可通过 Expand/Filter 源端链找到）；
  已有 plain `LabelScan` 只在标签已被覆盖时移除冗余 Filter，避免多标签合并丢失索引扫描；
- 目标端 `Expand` 吸收为 `dst_label_ids`；
- 只消费正向 label conjunct；其他 conjunct 保留为 residual Filter；匹配优先使用
  binder `SlotId`；未知 label、`NOT`/`OR` 形式、带 uniqueness scope 的 Filter 不消费；
- 这是与 inline label 等价的语义规范化，不参与 CBO 选择；
  `EUGRAPH_LABEL_PREDICATE_PUSHDOWN_OFF` 关闭。

### 单跳反向 Expand 候选

`GenerateFixedChainDestinationAnchor` 现包含单跳候选（仍要求源端是单一标签
LabelScan，且目的标签顶点数更小）。未标注源端点不生成反向候选：现有 CBO 对
`AllNodeScan` 的固定估计会让它无法胜出，同时会放大与 label 谓词下推组合的搜索
空间；这类形状由 full-edge-scan 覆盖。资格守卫使用现有 `Catalog::getVertexCount`，
未新增统计；根 `Project` 继续恢复 binder 输出列序/slot。
`EUGRAPH_FIXED_CHAIN_ANCHOR_OFF` 继续作为 A/B/回退开关。

### 普通 Expand 消费 LIMIT hint

- Limit 仍只对无副作用 child 下发 row bound；普通 Expand 在 budgeted 和 legacy 路径
  按**输出行数**早停，直到达到 N 行或 child 耗尽。小 LIMIT（≤ input slice）使用有限
  批处理，避免先展开整个 slice；大 LIMIT 保持正常批处理，仅收缩有效输出预算。
  无 hint 时走原路径，不改变无 LIMIT 查询的批处理。
- `ProjectionExtractPhysicalOp` 挂载 `required_labels` 时会丢行，它的
  `supportsLimitPushdown()` 返回 false，避免 `Limit(n) → PE → Expand` 欠行。
- PROFILE 中 Expand 的 Rows 从 131,008 降到 1 可直接验证早停（算子被 LIMIT 提前
  终止时 trace 名称可能仍停在初始 toString，不能用 `profileDetails` 的 rowLimit
  作为唯一判据）；`EUGRAPH_EXPAND_LIMIT_HINT_OFF` 关闭普通 Expand 消费，
  full-edge-scan 既有 limit 行为不变。

回归：`tests/tck/features-eugraph/relationship-label-predicates.feature` 覆盖关系模式
两端 `WHERE` label 谓词与 `LIMIT`/`ORDER BY` 的语义；query_executor 的
`FullEdgeScanExplainAndExecution`、`WhereLabelPredicatesLowerIntoScanAndExpand`、
`OrdinaryExpandConsumesLimitHint` 和 `ProjectionExtractStopsLimitPropagationWhenItDropsRows`
覆盖计划与早停行为。

SF1 定向同二进制 A/B（3 轮 × 3 次测量，warm，16C/14G；同一二进制用三个新 kill
switch + fixed-chain 开关模拟旧路径）：

- `MATCH (a)-[r:HAS_INTEREST]->(b) RETURN a,r,b LIMIT 1`：p50 **1,414.2 ms → 0.237 ms**；
  `totalScanRows` 2,293,476 → 1,024；`totalDbHits` 4,450,024 → 1,028；
  `totalWtSearchNear` 2,156,548 → 4。
- `... WHERE a:Person AND b:Tag ... LIMIT 1`：p50 **5,210.5 ms → 0.293 ms**；
  `totalScanRows` 2,300,763 → 1,094；`totalDbHits` 8,698,323 → 1,169；
  `totalWtSearchNear` 6,397,560 → 5。
- 两条无 LIMIT 的 `count(r)` 查询两种配置均返回 229,166（语义一致；p50 分别
  2,164.2 → 21.4 ms、2,136.3 → 54.7 ms）。
