# Expand 邻居属性谓词下推（正式方案）

> 状态：已实现（Phase 1，2026-12-06；默认开启，A/B/行值/TCK 验证见 §14）。
> 目标：把 **Filter 中针对 Expand 目标顶点标量属性的谓词**下推到 Expand，在扫描边后、
> 构建中间结果前丢弃不匹配的行；不碰存储、不引入缓存、不依赖标签派生关系。
> PoC 证据见文末 §11（本地未提交 PoC：c3 −30%、c9 −21%）。

## 1. 目标与非目标

### 目标

- 通用地支持一类谓词：**单跳 Expand 的目标顶点、单个标量属性、字面量比较的 AND 合取**
  （`=, <, <=, >, >=`；c3 是区间，c9 是单边上界）。
- 在 Expand 内完成属性读取与谓词判断，只把通过的行交给上层；减少中间结果和上层
  `ProjectionExtract`/Filter 的逐行处理。
- 决策由 optimizer/analysis 产出 descriptor，physical 只执行；storage 不改。

### 非目标

- 不改 KV 编码、不加索引/缓存、不做 edge projection、不改 label 语义。
- 不做 VLE 的属性下推、不做源端属性下推、不做任意表达式/OR/IN/函数谓词（后续阶段）。
- 不在本阶段删除 Filter 或改写 PE 需求（见 §8 的 Phase 2）。
- 不优化 c5 的边属性（`joinDate`）——那是独立方向。

## 2. 现状与证据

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

## 3. 语义与适用范围

### 3.1 可下推的谓词

一个 `BoundFilterOp` 的谓词按 `AND` 拆分后，每个可下推的合取项必须满足：

1. 是 `BoundBinaryOp` 比较：`=, <, <=, >, >=`；
2. 一侧是 **目标变量的属性访问** `BoundPropertyRef`，且其 `object` 解析到 Expand 的
   `dst_variable`/`dst_slot_id`；
3. 另一侧是 `BoundLiteral`（int64/double/bool；参数在 binder 阶段已替换为字面量）；
4. 属性候选集合非空、所有候选的属性类型一致且为标量；混合类型/ANY 时不下推；
5. 只处理 `AND`；出现 `OR`/`IN`/函数/动态属性时该合取项不下推（保留原 Filter）。

### 3.2 计划形状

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

### 3.3 null / 多值语义

- 属性缺失（null）：比较结果不是 true，WHERE 丢弃；Expand 可以丢弃该行。
- coalesce 产生多个值（多标签都声明同名属性）：**不下推该行**，保留给上方 Filter
  判断，保证语义完全一致；只对“恰好一个标量值”的行做预过滤。
- 值的运行时类型与字面量不一致：保留该行，交上方 Filter。
- 下推是**冗余预过滤**：上方 Filter 原样保留（Phase 1），因此任何保守处理都不会
  改变结果。

## 4. 模块归属与数据流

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

## 5. Descriptor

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

## 6. Analysis 设计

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

### 6.1 为什么不新增 rule / 不改 BoundExpandOp

- 这不是“换一个逻辑等价计划”，而是给已有 Expand 增加一个**执行策略**；仓库已有
  `neighbor_cache`、`defer_dst_label_filter`、`dst_label_fetch_budget` 作为
  optimizer/analysis 产出的 per-Expand descriptor，physical 只转发。沿用同一模式可以
  避免在 Binder/requirements 中引入一个“半 Filter”字段。
- **不采用 `ChosenPlan`/Impl rule**：`ChosenPlan` 只覆盖 CBO 路径，且会为一个 per-Expand
  执行策略引入新的 logical/ChosenPlan 字段；`ExpandStrategy` 在 planBound/planChosen 两条
  路径上都会被分析，且已有 `neighbor_cache`/`defer_dst_label_filter` 的同构契约。
  决策仍在 optimizer/analysis，physical 只转发。

## 7. Physical 执行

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

## 8. 成本模型与守卫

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

## 9. 测试计划

### 9.1 单元测试（optimizer）

- 可下推：`Filter(prop >= lit AND prop < lit) ← Expand`，dst 单跳未绑定，只读；
- 拒绝：optional/left join、Limit/Skip/Aggregate 介于 Filter 与 Expand、VLE、写语句、
  source 属性、边属性、参数未替换、混合类型/ANY、OR/IN/函数、bound dst；
- 候选合并：同一 Expand 多合取项、不同属性不合并；
- 成本门控：有 stats 时低选择性不产 descriptor；无 stats 时产 descriptor 且标记未知。

### 9.2 单元测试（physical）

- 区间闭合/开闭、单边上界、等值；
- null/缺失、多值 coalesce（保留给 Filter）、类型不匹配（保留）；
- guard：低选择性采样后关闭预过滤，剩余行仍正确；
- 计数器/EXPLAIN 展示；无下推时行为与 baseline 完全一致。

### 9.3 集成/性能

- LDBC 21 条行值对照（c3 1 行、c9 20 行）；
- 同二进制交错 A/B 3×5：c3/c9 目标 ≥20%；c4/c11 计划/耗时不回归（1–4 ms 噪声规则）；
- 受影响 TCK 子集；PR 后全量 TCK/ASan（CI）；
- EXPLAIN 证明 `pushedPredicate` 生效，guard 未误关。

## 10. 实施步骤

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

## 11. PoC 证据（未提交）

- 分支 `poc/edge-projection`，patch 保存在 `bench-logs/poc-early-filter.patch`；
  PoC 直接在 physical planner 解析 predicate 并挂到 Expand，另含内存仪表，**不是正式实现**。
- 测量：SF1，personId=933，3 warmup + 5，同二进制交错；baseline 1479.9/1560.8 ms，
  只下推 1032.5/1228.2 ms（−30%/−21%）；行数 1/20 一致。
- 仅下推 + 内存仪表（非生产）556/645 ms（−62%/−59%），说明剩余瓶颈是 914k 次属性读；
  这部分要 edge 投影/索引，不在本方案。

## 12. 风险、兼容与回滚

- **T2 计划形状/执行策略变更**：新增 per-Expand descriptor；无外部 API/KV/Bolt/grammar
  变化，无 TCK 基线变化。
- 风险：optional/limit 语义、非选择性回归、c9 余量小、物理重复属性读；通过 §3.2 限制、
  §8 守卫、§9 测试覆盖。
- 回退：`EUGRAPH_EXPAND_PREDICATE_PUSHDOWN_OFF=1`；默认开启（eligible 形状）；
  descriptor 不存在时 physical 行为与 baseline 完全一致。实现 PR 的 A/B/TCK 若有回归，
  合并前改为默认关。
- 兼容性：无历史数据/重导入要求；不碰存储。

## 13. 已定决策（模块归属与落地方式）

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

## 14. 实现与验证（Phase 1，2026-12-06）

### 14.1 落地位置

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

### 14.2 实现中确定的三点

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

### 14.3 验证证据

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

### 14.4 Phase 2（未包含）

删除已下推的 Filter 合取项与对应 PE demand，省掉 survivor 的重复属性读；需要动
requirements/Filter 拆分，按 §13 决策单独 PR。
