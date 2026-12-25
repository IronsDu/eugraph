# Optimizer / Access Path 路线图

> 状态：当前（合并文档）。最后核验：2026-12-13，main `07c82af9`。
> 本页由该主题此前的多篇设计记录合并而成；历史推导见 Git 历史与相关 PR。
> 各节保留原设计记录的日期/状态；当前状态以页首“当前”与代码为准。
> 本页内容：当前待办与优先级。


## 当前待办与优先级

> 状态：2026-12-13（main `07c82af9`；#354/#379、#375、#377、#378 已合并）。
> 规则归位（P1–P5）、physical 遗留审计（A–F）与 P1.1 已完成；剩余待办集中在 §3。
> 新会话请从 **§3（待办）** 与 **§5（如何继续）** 开始；历史细节见
> Git 历史。

### 0. 原则

> **会改变计划/访问路径/join 形状/物化边界的优化决策 → `optimizer/rules/logical`
> 候选（CBO 用成本选）；physical 的 Impl 规则只产 `PhysicalOpTag`/属性，lowering 只实例化；
> normalization 只保留不改变选择的语义规范化/标注（binder 生成物的 canonicalization）。**

判断句：如果这个决定会改变计划或成本，它属于 optimizer；如果只是把已决定的计划变成可执行
对象，它属于 physical lowering。

#### 0.1 目的：模块边界与可组合性（2026-12-01）

目标不是“文件更小”，而是**每个概念只有一个归属、每层只做自己的事**：

- **binder**：名称/类型/身份（Q1）与作用域；不引用 optimizer/planner 类型；
- **optimizer/analysis**：只产事实与策略输入（selectivity、requirements、slot/plan refs）；任何会改变计划的策略必须显式成为候选/属性，不能只以 analysis 结果影响 lowering；
- **optimizer/rules**：产出等价候选或明确的 refinement/prune，由 CBO 成本选择；normalization 只做不改变选择的语义规范化/标注；规则不依赖“group 只有一个表达式”的探索顺序假设；
- **optimizer/extraction**：PE/物化边界决策可以在这里，但表达式 lowering、slot 传播等必须移出；目标拆成 slot/PE 计划、materialization boundaries、expression lowering、internal slots 四块；
- **physical_plan/planner**：只消费 ChosenPlan/策略表/descriptor，做 schema/layout/column/表达式编译与算子实例化；不做 access path、成本、物化边界、实际表示类型推断，也不改写逻辑树；
- **explain**：只读展示，输入显式（不反向依赖 planner）；
- **storage**：KV/index 编码与 IO，不做 Cypher 语义。

判据：新代码若能让计划/代价变化，必须在 optimizer/analysis|rules 中可观测（候选/属性/标记）；
lowering 只读不选，EXPLAIN/计数器能证明路径生效。

### 1. 已完成（截至 2026-12-02）

| 阶段 | 内容 | 结果 |
|---|---|---|
| P1 / P1.3 / P1.4 | access path 只由规则产出 descriptor（`GenerateIndexScan` / `GenerateIndexJoin` / `GenerateIndexProbe`）；physical 不再查 catalog 选索引、不再反解 property | 完成；`applyIndexAccessPaths` 只由规则调用 |
| A1–A5 | 边索引捷径、per-key probe、ListIndexJoin、VLE OR 剪枝、静态 label 裁剪移出 physical | 完成；A5 顶点侧删除（弱空间），边侧成 `PruneExpandEdgeLabels` |
| P2 / D1 | correlated 端点形状由 binder 生成（`dst=bound`）；normalization 只标注 probe 策略 | 完成 |
| P3 | `batch_shortest_path` 改为 `ChosenPlan` 属性（Impl 规则产出，lowering 只转发）；`join_conditions` 是语义事实 | 完成（成本化待 P3 统计） |
| P5 | EXPLAIN 属性名全面走 SlotSemantics/catalog/PE 符号（IndexScan、EdgeIndexScan、Filter/Projection、Bolt/Web plan Details） | 完成（2026-12-02）：派生/共享 label 属性 fallback、edge-label 属性列表、EXPLAIN 矩阵与 Bolt plan 回归、29 条 LDBC EXPLAIN 0 diff；无 `<prop#N>`/`<eprop#N>` 泄漏 |
| P4 / D2 | 删除 post-CBO 重写与 `PatternComprehensionFork` 管线 | 完成；c14 代价见 §3 R3 / [Issue #338](https://github.com/IronsDu/eugraph/issues/338) |
| R2 | IndexJoin 跨 label 索引守卫：fallback 只接受目的 label 集合内的索引 | 完成（PR #346）：借索引被拒 + 正常候选择单测；29 条 LDBC EXPLAIN 0 diff |
| R12-1/R12-2 | extraction 数据边界 + 实现拆分（plan_data / slot_resolution / requirement_collection / pe_plan_builder / materialization_boundary / slot_lowering） | 完成（PR #344）：依赖无环；analysis/explain 不再依赖完整 extraction 头 |
| B1 / B2 / B3 / B5 | join 算法由 `join_conditions` + tag 决定；HashJoin build 侧、IndexProbeJoin build 侧是候选 + 成本 + 预算；`CorrelatedVertexProbe` 是 CBO 候选 | 完成 |
| C1 / C2 / C3 | Limit/Filter 物化边界与 collected-list demand guard 迁入 optimizer/extraction；physical 只实例化 | 完成（C3 本身是 lowering） |
| E1 / E2 | join-key descriptor 契约化；规划分析进 `optimizer/analysis`（`plan_refs` / `slot_refs`） | 完成 |
| 正确性 | VLE 反向重写丢谓词（short-6 3M→1 行）、`DISTINCT`/`LIMIT` 顺序（#335）、IndexProbeJoin 大 anchor 预算报错、`need_entire` 只在查询输出链（c4 28×→~42ms）、关联变量类型/反查歧义、UNION 跨分支 slot 冲突、`STARTS WITH` 前缀索引恢复 | 完成；细节见 `known-defects-todo.md` §1/2/3/12/13 与 residue audit §2 |
| 基准 | SF1 同机 main → 本分支（min）：c4 46.9→41.9、c1 30.3→29.9、c10 224.3→217.2、c2 37.9→34.4、c3 1547.3→1450.5、c5 2562.4→2369.3、c6 11.5→9.2、c12 404.7→371.4；c9 为语义修复后的正确结果 | 见 `docs/benchmark/ldbc-snb-sf1-comparison.md` |
| **P1.1 slot ownership** | `ProjectItem` 收敛为单一 `slot`（binder 唯一分配）；extraction/lowering 的用户槽分配与兜底全部删除；`alias_map` 改为分析派生；`ProjectionCarriers` 作为 lowering 状态（树不可变）；新增 `auditUserSlots` 高水位校验 + 3 个边界回归；删除 `ExpandPhysicalOp` allowed-dst 死代码与 `PlanContext` 死字段 | 完成（2026-11-30）：178 optimizer + 697 query_executor + 1731 ctest 全绿、audit 0 违规；设计/记录/后续处置见 [slots.md](../query/engine/optimizer/slots.md) §11 |
| **R5 第一批** | `buildExplainSymbols` 迁入 `physical_plan/explain/`（纯函数，输入显式参数）；`PlanContext::explain_symbols` 展示状态移除（executor 按需构建）；`PlanContext::label_order_by_name` → `explain/label_order`（展示元数据归位）；explain 不再反向依赖 planner | 完成（2026-11-30）：179 optimizer + 697 query_executor + 1735 ctest 全绿（1 skipped）；22 条 EXPLAIN 快照逐字 0 diff；check-format 通过 |
| **V2/V4/V5 归位** | Expand dst-label 策略统一由 `optimizer/analysis::analyzeExpandStrategy` 从逻辑计划 + catalog 统计产出：V2 `defer_dst_label_filter`（只读 + 每个目标 label ≥64K）、V4 `dst_label_fetch_budget`（label 基数 / fetch:scan 成本比）、V5 `neighbor_cache`；lowering 只查表并保留 PE attach 结构检查，`ExpandPhysicalOp` 只执行 runtime `distinct <= budget`；删除 `PlanContext::label_vertex_counts` 与 operator 内的 `65536`/比值 | 完成（2026-11-30）：V2 门控/V4 预算单测 + V2/V4 行为回归（defer/scan/fetch 计数）；V5 此前已完成 |
| **PhysicalPlanner 拆分 / V3 资格** | `physical_plan/planner/` 子目录：`planBoundOperator` 改为薄 dispatcher，33 类 visit 分支按 scan/expand/join/projection/dml/misc 六族分文件；PE dispatch、IndexJoin lowering、ChosenPlan materialization、公共 helper 各自成文件。V3 `full_edge_scan` 资格（方向、anon 源、AllNodeScan child、无 dst label、边 label 枚举）由 `analyzeExpandStrategy` 产出；后续 PR #341 进一步改为 childless 实例化 | 完成（2026-12-01）：184 optimizer + 697 query_executor + 1740 ctest（1 skipped）；22 条 EXPLAIN 逐字 0 diff；格式通过 |

| **PhysicalPlanner 纯度（PR #341）** | V3 full-edge-scan 改为 childless Expand（EXPLAIN 无 dead child）；actual kind 改为 `analyzeSlotRepresentations` 只读；Phase E Enricher 折叠删除、planner 输入树不可变；`PlanContext::deferred_slots` 改为显式 `DeferredSlotSet*` | 完成（2026-12-01）：optimizer 184、query 699、ctest 1742（1 skipped）、TCK match 381 / match+with+return 1850 / limit 280 steps、SF1 21/21、EXPLAIN 0 diff、format pass |

| **Correlated EXISTS probe** | analysis 校验精确 EXISTS 形状；`ImplExistsProbeRule` 产出 `ExistsProbe` 候选/descriptor；lowering 只读 descriptor；执行期第一条匹配邻边即停 | 完成（2026-12-02）：Q1 23.6→5.2s，700 query/184 optimizer，EXISTS 回归 22/22；详见 [misc-operators.md](../query/engine/operators/misc-operators.md) |

### 2. 目标边界（不变）

```text
Binder
  → 用户 SlotId / SlotSemantics 定稿

Optimizer
  → 选择 access path / join 算法 / 物化边界
  → ChosenPlan 携带完整 descriptor

Physical planner
  → 只实例化 PhysicalOperator
  → schema / slot_layout / column_index / 表达式编译
  → internal PE slot 分配
```

`physical planner` 不应再：

- 选择 forward/reverse index；
- 选择 HashJoin/IndexJoin tag；
- 分配用户 SlotId；
- 重新推断 property 语义；
- 决定 PE / LateMaterialize 边界。

### 3. 待办优先级队列（新会话从这里开始）

> **当前焦点（2026-12-09）**：新增 P8–P15（TopN 之后的算子/能力盘点，见下方补充说明）；
> **P8.1/P8.2 core、P8.3 核心（order propagation）已完成**；DESC/reverse、
> required-property full scan、InterestingProps/join-group order、O_GROUP ANY 未做。R12-1/R12-2、P5 已完成；P2 成本化、R14/R6 策略
> 候选化依赖 P3 统计，按顺序解锁。
> 已完成的 PhysicalPlanner 纯度、V3/actual kind/Phase E/deferred_slots、correlated
> EXISTS probe、R2、R12-1/R12-2 记录见 §1。

| ID | 事项 | 状态 | 前置 / 入口 | 验收 |
|---|---|---|---|---|
| **P2** | **PE / LateMaterialize enforcer 成本化**：边界由 ChosenPlan/PhysProp 描述、CBO 可成本化。planner 侧 `deferred_slots` 状态已删除（PR #341），剩余是 optimizer 的 enforcer/成本形态 | 待办（前置 P1.1 已就绪） | 依赖 P1.1 | 边界决策可成本化；SF1 不回退 |
| **P3** | **degree/selectivity 统计**（边数、in/out degree、index selectivity、StatsDelta/snapshot/journal/Catalog） | 待办（先设计评审） | **先设计评审**；解锁 probe/batch 成本化、J8 收尾、部分 IndexJoin 候选 | 统计可用且有回退 |
| **P4** | **c3 无标签父 label 索引**：loader 持久化派生标签（Post/Comment ⊂ Message）与边端点标签 → binder 收窄候选 → R2 覆盖判定。原型见 [#356](https://github.com/IronsDu/eugraph/pull/356)（closed，分支 `perf/c3-derived-label-index-probe`，未合入 main；main 无 `EUGRAPH_DERIVED_LABEL_PROBE`）；后续见 [#355](https://github.com/IronsDu/eugraph/issues/355)：先做 `SET/REMOVE` 派生闭包 + dirty 兜底，再默认开启。 | 待办（原型 #356 未合入；#355 待做） | IndexProbe 最后一块 | c3 ≤ ~150ms 且结果不变 |
| **P5** | **EXPLAIN 全面使用 SlotSemantics**（IndexScan 属性名、Filter/Projection、Bolt/Web） | 完成（PR #347 已合并） | — | 无 `<prop#N>` 泄漏 |
| **P6** | **执行层性能**：c5 批量边属性/friends 下推、c14 共享邻居、c10 去相关、c12 VLE 早剪、c9/c3 统计后重评、PE/Expand 批量化；Expand 输出行预算见 [#354](https://github.com/IronsDu/eugraph/issues/354) / [expand.md](../query/engine/operators/expand.md)（#290 的 128 输入守卫背景） | **部分完成**：Expand 输出预算已合并（#379）；其余子项待办 | 独立性能项 | 见 benchmark 表 |
| **P7** | **Q1 correlated EXISTS 后续性能**：当前 5.2s = VLE 1..3 跳 ~2.8s + per-left EXISTS probe ~2.6s。候选：probe 批量化/目标 label 成员缓存（带预算与回退）或 LIKES→Comment 源集合候选；VLE 1..3 跳 top-N/批量化。必须 rule/descriptor 或 execution-local policy + 可观测性 + 短提案 | 待办（前置 P3/R1/P6） | P3/R1/P6；先 profile + 提案 | Q1 结果逐行一致；有 rule/descriptor 与同机 A/B；不设硬目标直至设计确认 |
| **P8** | **Index-ordered scan / 流式有序扫描**：P8.1（chosen-plan provided order）+ P8.2 core（`PhysProp.order_keys`、`Winner.provided_order`、streaming Sort candidate 成本 0、winner-provided order、IndexScan provider）已实装；支持 ASC、索引 key 前缀、等值前缀之后排序、`IS NOT NULL` 全索引扫描、slot 身份、orderable 标量类型。**DESC 方向由 [index-access.md](../query/engine/operators/index-access.md) 的逐列 ASC/DESC 索引解决（独立索引 PR，CBO 后续）；reverse cursor 不列为本路线需求**。仍待：required-property 无 Filter full scan、`InterestingProps`/join/group interesting-order、O_INPUTS order Context 传播。 | **P8.1/P8.2 完成（2026-12-09）；索引方向已合并（#375）；方向感知 provided order/guard 移除已实现（Phase 2）** | `framework/cbo.hpp`/`task.cpp`/`memo.cpp`/`impl_rules.cpp`；`storage/kv/index_key_codec.*` | 计划无 Sort/TopN、CBO 可在普通/streaming Sort 间按 cost 选择、结果逐行一致、不匹配形状回退、同机 A/B |
| **P9** | **TopN 后续能力**：(a) 运行时边界值下推：**(a1) #372、a2a/a5/a6 #373 已合并**；**a2b 已评估 no-go**；**a4 已完成并合并**（索引方向 #375、方向感知选路 #377、ordered probe join/早停 #378；见 [vle.md](../query/engine/operators/vle.md)），**a4 前置索引方向设计已完成**；a3 dynamic-only 属性读、a7 复合 key、a8 通用 dynamic-filter 待办；(b) 有统计后加 DuckDB `CanOptimize`（依赖 P3）；(c) sort-key 编码 / TopOne 快路径。机制归属见 [order-topn.md](../query/engine/operators/order-topn.md) §9.1.1。 | **(a1) #372；a2a/a5/a6 #373；a2b no-go；a4 #375/#377/#378 已合并；a3/a7/a8/(b)/(c) 待办** | a1 descriptor；a4 前置索引方向 + rules+candidate+cost；P3 | 输入行减少、结果不变、fallback 可强制 |
| **P10** | **Spill + MemoryTracker**：Sort / HashAggregate / HashJoin / Distinct / DynamicIndexJoin 的磁盘 spill；先落统一的 MemoryTracker/预算接口，再按算子接 spill。DynamicIndexJoin 已有 spill 路线（见 [index-access.md](../query/engine/operators/index-access.md)）。设计见 [memory-and-spill.md](../query/engine/execution/memory-and-spill.md)（配置见 [configuration.md](../program/design/configuration.md)）。 | 阶段 0 已实现：JSON 配置、MemoryTracker 层级/硬预算、默认 1 GiB/4 GiB/8 GiB、目标算子记账与 PROFILE 内存字段；阶段 1 已实现 Sort 外部归并与 LIMIT 有界堆、requested/granted 预算管理、ExternalSorter/SpillableRowStore、启动清理；阶段 2 已实现 HashJoin Grace Hash Join 与 DynamicIndexJoin source/key 分区、index chain 重入；阶段 3 已实现 Distinct 分区去重与 Aggregate 状态 export/import/combine、独立 DISTINCT 去重表。阶段 4 收口待办 | [Issue #216](https://github.com/IronsDu/eugraph/issues/216)；MemoryTracker 先行 | 大查询不 OOM/不因预算报错；spill 结果与内存版按多重集一致；预算可强制；回退明确 |
| **P11** | **每查询并行执行**：Exchange/Morsel 调度、并行 scan/aggregate/join、并行 TopN。当前 compute 线程只用于多查询，单条大查询吃不满多核。 | 待办（战略项，单独设计） | 执行模型/线程模型评审；依赖 MemoryTracker | 单条大查询用满多核；结果一致；小查询不回退；有开关/回退 |
| **P12** | **Index-only / covering scan**：索引覆盖查询所需属性时不回表；index descriptor 记录覆盖列，physical scan 直接输出。 | 待办 | storage index metadata + rules | 覆盖查询无 vertex_data 读；非覆盖回退；EXPLAIN 标记 |
| **P13** | **MergeJoin（低优先）**：仅当两侧按 join key 有序时作为候选；依赖 P8 提供有序输入。 | 待办（低优先） | P8 有序输入 | 有序输入下成本胜出；无序回退 HashJoin |
| **P14** | **Limit-aware join/aggregate**：LIMIT 早停/下推到 Join/Aggregate/Expand（当前 limit hint 只穿透行保持算子）；需要区分纯读/写与语义安全。 | **部分完成**：普通 Expand 消费 LIMIT hint + ProjectionExtract 行过滤传播守卫（#445）；Join/Aggregate 早停待办 | rules/analysis + descriptor | 语义等价、写副作用不变；计划标记；A/B |
| **P15** | **count/degree 元数据 + `count(*)`/EXISTS 融合**：P3 负责 degree/selectivity 的存储与统计；本项负责执行侧融合，避免为计数展开全部边。 | 待办（与 P3 一起设计） | P3 元数据/统计 | count/EXISTS 从 O(E) 降到 O(V)/O(1)；结果一致；回退明确 |
| **P16** | **跨算子的重复 `ORDER BY` / order propagation（P8.3，设计见 [physical-properties.md](../query/engine/optimizer/physical-properties.md)）**：exact required-property winner、`InputReqdProp`/`FindPhysProp`、O_INPUTS order context、Sort 双候选、Project alias 映射、Expand/VLE/Apply/LeftJoin/IndexJoin 左序、HashJoin probe/build 已实装；小 fixture 的 inner TopN + Expand + outer 同 key `ORDER BY` 已消除外层 Sort。已补：两阶段 physical build + per-context CostContext 显式生命周期、Enricher 自引用 topology 输入、weak property/alias order、SF1 目标 query 外层 Sort 消除（8.06 ms p50，3 行）。未完成：`InterestingProps`/M_WINNER、ordered+materialization 同时要求的完整 enricher 顺序属性、全量 LDBC 21 条语义逐行对照。 | **P8.3 核心完成（2026-12-09）；剩余扩展待办** | P8.2；`analysis/{order_analysis,physical_properties}`；`framework/{memo,task}` | 外层计划无重复 Sort；有序 expand 结果逐行一致；HashJoin probe/build、右 key/反向 key 回退；全量回归 |
| **R1** | **VLE 方向规则化**：从目的 label 反向开始作为带守卫的规则候选 + 成本（“源侧谓词/索引不可丢”）；Phase 1 基础（descriptor + 方向无关 LogProp + anchor/probe 规则 + canonical 输出列序）实现中；Phase 2 OR 谓词拆分组合、Phase 3 path/edge/统计待办。设计见 [vle.md](../query/engine/operators/vle.md) | **Phase 1 PR #370 已合并（main `060dc490`，2026-12-10）** | rules/logical + framework/cost + physical lowering | c12 warm 145–150ms 不变（OR split 已达标）；`mon_fwd` 型 252→≤70ms；21 条 A/B 无回退；边界不产候选；env 回退 |
| **R2** | **IndexJoin 跨 label 索引守卫**：`find_idx` 在目标 label 无索引时遍历所有 label 借索引（可能漏行/错绑）；加“索引 label ∈ 目的 label 集合”守卫 + 回归测试，或禁用 fallback（J8 统计后重开） | 完成（PR #346 已合并） | **正确性风险**（优化器规则内） | 单测覆盖“借索引被拒”+ 正常候选择 |
| **R3** | **c14 shared-anchor 规则化**（[Issue #338](https://github.com/IronsDu/eugraph/issues/338)）：863.1 vs 同机 main 586.7（1.47×）；设计已改为 shared-prefix fork（共享到端点 Filter 之后），见 [设计](../query/engine/operators/pattern-comprehension.md) | **已完成（2026-12-02/03）**：fork 规则/IR/physical + labels PE 延迟物化 + endpoint-id hoisting；SF1 c14 **377.9 vs 842.7 ms（约 −55%）**，12 行一致，**≤600ms 目标达成** | — | c14 ≤ ~600ms，12 行不变 |
| **R4** | **A2/A3 probe descriptor 恢复**：list/correlated-driven probe 的规则 + descriptor（UNWIND 逐 key、Q12 形状）；当前 CrossProduct+Filter 保证正确性 | 待办 | rules/logical | 形状恢复且不回退 |
| **R6** | **`probe_bound_dst` 策略标注** → Impl 属性（与 batch/build 侧同一模式） | 待办（依赖 P3） | 依赖 P3 统计 | — |
| **R7** | **framework 与具体 Bound 变体解耦** | 待办（Issue #293） | [Issue #293](https://github.com/IronsDu/eugraph/issues/293)（单独议题） | — |
| **R8** | **B4 `planIndexJoin` 收尾**：dynamic-key/多跳链的 fallback 收敛（descriptor 化保持） | 待办 | rules/logical；相关 bug [#345](https://github.com/IronsDu/eugraph/issues/345) | 无 lowering 侧形状判断 |
| **R9** | **B1 第二步**：`join_conditions` 语义化 + 删除物理层 Filter-join 融合（Cypher 语义面，**T2 需评审**） | 待办（T2 需评审） | 开发者确认 | — |
| **R12** | **extraction 分层**：R12-1 数据边界（`plan_data`、`slot_representation`、analysis/explain 依赖收敛）与 R12-2 实现拆分（`slot_resolution`/`requirement_collection`/`pe_plan_builder`/`materialization_boundary`）已完成；expression lowering 已移到 `query/lowering/`，需求 shaping 归 `requirement_normalization`（设计见 Git 历史）；LDBC complex-2 的 `__fwd_*` 宽度收敛待办 | 部分完成（R12-1/2 #344 已合并；lowering 拆分本 PR；宽度收敛待办） | P2 前置 | planner 不依赖 extraction lowering；各文件单一职责；complex-2 3 行/1.7ms、EXPLAIN 宽度下降 |
| **R13** | **rules 分类与可组合性**：`rules/logical` 拆 transformation 与 access-path 候选；`ResolveIndexProbe`/`Prune*` 明确为 refinement/prune；`FilterPushdown` 拆 Project-alias 与通用下推；`impl_rules.cpp` 按规则/族拆文件；去掉/文档化 `group.logical_exprs.size()==1` 的顺序依赖 | 待办（R12-3 后） | rules 维护 | 规则顺序无关（或显式声明 phase 依赖）；候选由 CBO 选 |
| **R14** | **策略与标注的候选化**：`analysis/expand_strategy`（V2–V5）与 `normalization` 的 `probe_bound_dst`/endpoint probe 标注是 interim policy；P3 后升级为 Impl 候选/成本属性，analysis 只保留事实 | 待办（依赖 P3） | P3 统计 | 无“非 rule 隐藏选择”；EXPLAIN 可见 |

> **2026-12-09 补充（2026-12-15 更新）**：P8–P15 来自 TopN 之后的算子/能力盘点。
> Window、Intersect/Except、grouping sets、递归 CTE 不属于当前 Cypher 需求，不列入；
> MergeJoin 依赖有序输入，列 P13 低优先。Sort/Aggregate/Join 的 spill 已由 P10
> 阶段 0–3 实现；每查询并行（P11）仍是独立的大工程，先设计评审再排期。

#### 3.1 R12 extraction 拆分顺序（当前优先，行为不变为主线）

> 目标是“先边界、后实现、最后 lowering”，每批单独验证；不要一次重写 2133 行文件。

1. **R12-1 数据边界（先做）— 已完成（2026-12-02）**
   - 新增 `optimizer/extraction/plan_data.hpp`：只放 `PEPlan` / `PEPlans` /
     `VariableRequirement` / `PlanRequirements` / `SplitPEPlans` / `SourceTypes` /
     `ProjectionCarriers` 等数据契约；
   - `projection_extraction.hpp` include 它并删除重复定义；
   - `slot_representation` 从 `optimizer/analysis/` 迁到 `optimizer/extraction/`（或
     plan-data 层），消除 analysis→extraction 反向依赖；
   - `physical_plan/explain/explain_symbols.cpp` 只 include `plan_data.hpp`；
   - 不搬函数、不改行为；验收：测试/EXPLAIN 0 diff，include 依赖收敛。
   - **结果**：`slot_representation.hpp` 只依赖 `plan_data.hpp` + 逻辑计划 fwd；
     `analysis/`、`explain/` 已无完整 `projection_extraction.hpp` include。
     验证：optimizer_tests 184/184、query_executor_tests 700/700、
     `ctest --preset release -E 'tck_tests|bolt_|web_console'` 1743
     （1742 passed + 1 skipped）、同一 SF0.1 库上 29 条 LDBC interactive 语句
     EXPLAIN 前后二进制逐字 0 diff、`check-format` 504 文件通过、无新增编译警告。

2. **R12-2 实现拆分 — 已完成（2026-12-02）**
   - 删除 `projection_extraction.{hpp,cpp}`，按职责拆成 `extraction/` 下的独立单元：
     `plan_walk.hpp`（extraction 子树遍历；`IndexJoin` 是显式边界）、
     `slot_resolution.*`（SlotResolver / canonical slot / alias map / 名字提取）、
     `requirement_collection.*`（per-slot demand / source types / topology-only guard）、
     `pe_plan_builder.*`（PE 列计划 + internal PE slot 分配）、
     `materialization_boundary.*`（pre-LIMIT/deferred 与逐节点边界）、
     `slot_lowering.*`（alias passthrough + column-index lowering，R12-3 移出）；
   - 依赖方向 data ← resolution ← {requirements, boundary, lowering} ← builder，无环；
     单测/planner 只 include 需要的单元，不再有“全功能”头；
   - 顺带清理：`analysis/expression_slots.hpp` 的 header 函数补 `inline`
     （新增第二个 includer 暴露的 ODR 问题）、删除未使用的 `rewriteExpression`
     包装、去掉 `buildExtractionInfo/buildExtractionPlans` 未使用的 resolver 参数；
   - **结果（2026-12-02）**：optimizer_tests 184/184、query_executor_tests 700/700、
     `ctest --preset release -E 'tck_tests|bolt_|web_console'` 1743
     （1742 passed + 1 skipped）、29 条 LDBC interactive 语句 EXPLAIN 前后逐字 0 diff、
     `check-format` 通过、无新增编译警告。

3. **R12-3 expression lowering + Q2 宽度 — lowering 拆分已完成（2026-12-02），宽度收敛待办**
   - 已评审：采用方案 B（新建 `query/lowering/`）；设计见
     Git 历史；
   - **本次拆分（本 PR）**：`lowerAliasPassthrough` / `lowerColumnIndices` 移到
     `query/lowering/slot_lowering.*`；`lowerEdgeUniquenessRefs` / `lowerPredicateRefs`
     作为需求 shaping 留在 extraction，改名 `normalizeEdgeUniquenessRefs` /
     `normalizePredicateRefs`（`requirement_normalization.*`）；planner 不再 include
     extraction lowering 头；
   - **后续（待办）**：LDBC complex-2 的 `__fwd_*` 宽度收敛（设计 §6）；
   - Q2 的 `__fwd_*` 重复列：优先跳过已被显式 ProjectItem 覆盖的 PE 列，或复用
     PE flat slot；只做可证明等价的收敛，不做冒险的 object 化；
   - 验收：Q2 仍 3 行/1.7ms 量级，EXPLAIN 宽度下降；planner 不依赖 extraction lowering。

#### 3.2 会话交接待办（2026-12-10）

> 承接上一会话的优先级清单，避免遗忘；已完成项保留状态，未完成项按依赖顺序排列。
> 口径纠正（2026-12-10 实测）：正确参数下 SF1 为 c3 1 行 / c4 0 / c5 20 / c11 10、
> short-4/5/6 各 1 / short-7 0；SF0.1 为 c3 0 / c4 0 / c5 20 / c11 4、short-4/5/6 各 1 /
> short-7 0；两引擎逐条一致，SF1/SF0.1 各 21/21。c12 430ms 是冷启动 / OR-off / 无索引
> 数据，warm 为 145–150ms；c6 1.9s 来自 P16 spot 的无索引 reflink 副本，当前 `-fix`
> 数据为 11.76ms。

> **机制归属（2026-12-10 评审）**：运行时过滤、不换计划 → optimizer/analysis +
> descriptor，physical 只接线（TopN 边界、`expand_strategy`、`ExistsProbe`…）；
> 换访问路径/join/计划形状/成本 → Memo rule + candidate + cost（R1 方向、P9a-4
> order-driven、换 scan/index）。新增 producer 前先抽 capability（P9a-2a），不要在
> analysis 里继续堆形状分支；详细取舍见 [order-topn.md](../query/engine/operators/order-topn.md)
> §9.1.1/§9.1.2。

| # | 项 | 状态 | 说明 / 验收 |
|---|---|---|---|
| 1 | **P16 收尾** | **代码已合并（main `060dc490`，2026-12-10）；语义 21/21 已验；docs closeout 待开 docs PR** | 本地 `docs/p16-closeout`（`78544a33`）已修 P8 旧描述（O_INPUTS order context 已传播）、补 P16 SF1 快照与 `physical-properties.md` §1.4；#370 已合并，rebase 后开 docs PR。 |
| 2 | **R1 VLE 方向规则化** | **完成，PR #370 已合并（main `060dc490`，2026-12-10）** | c12 仍走 OR split（warm 145–150ms、4 行）；新候选在 `mon_fwd` 形状 239→0.75ms、`all_fwd` 201→58ms；Phase 2（OR 谓词拆分组合）、Phase 3（path/edge、统计）见 [vle.md](../query/engine/operators/vle.md)。 |
| 3 | **P9(a) TopN 运行时边界** | **(a1) #372；a2a/a5/a6 #373；a2b no-go；a4 #375/#377/#378 已合并；a3/a7/a8 待办** | v1 = Expand producer + 第一 sort key（c9/c2 形状）；c9 1.095→0.819s（−25%），复测 1.123→0.816s（−27%）；Expand 输出 120,248→11,353 行，结果一致；Expand 的 916k 边扫描不变。机制/差距见 [order-topn.md](../query/engine/operators/order-topn.md) §9.1.1/§9.1.2；a2b no-go 见 §3.2 记录；a4 设计见 [vle.md](../query/engine/operators/vle.md)。 |
| 4 | **P3 统计 / join order** | 待设计评审 | profile 证据：c9 Expand 810ms/916k 边、c5 Expand 617ms/833k 行、c3 Expand 863ms/1.83M dbHits；解锁 P2/R6/R14/probe/batch 成本化。 |
| 5 | **P6 c6/c9 执行层 profile** | **已完成（2026-12-10）** | c6 = 11.76ms（不是 1.9s；DynamicIndexJoin 5.7ms）；c9 热点 = `Expand(HAS_CREATOR)` 810ms + PE 294ms；c5 = Expand 617ms + PE 420ms + Aggregate 317ms；c3 = Expand 863ms；c10 258ms；c14 400ms。 |
| 6 | **P9(a2a) `TopKBoundary` capability 抽象 + A+B** | **已合并（PR #373，main `060dc490`）** | capability/`shouldEnforce` 分离（capability 只看结构/访问路径，policy 看 shared read/成本）；typed `TopKBoundaryProducerRef` variant；`TopNBoundaryBinding` 带 kind，lowering 先校验；a5 的 `observe` guard + PROFILE 计数。测试：230/230、762/762；c9 20 行 + 标记，PROFILE seen=108,948/rejected=108,895/disabled=0。 |
| 7 | **P9(a2b) scan / IndexScan producer** | **evaluated / no-go（2026-12-11）** | SF1 Phase 0 实测：scan 型 TopN 的 key 读取者是 `ProjectionExtract`（raw LabelScan/IndexScan 只输出 VertexRef，storage `scanVerticesByIndex*` 只返回 VertexId）；PE/Filter 边界在 key 物化之后，最多省 TopN/Filter 的 3–12%，不能省 PE 的属性读（79–88%）。raw scan 加边界需要 storage key 暴露（a2b-2，T2）或 a4；不为框架完整性硬做。详见 [order-topn.md](../query/engine/operators/order-topn.md) §9.1.2 与下方测量记录。 |
| 8 | **P9(a3) dynamic-only 属性读** | 待办 | 没有静态 `pushedPredicate` 的 Expand/scan 也能使用边界；先做预算（属性读成本 vs 剪枝收益）+ 运行时 guard，再启用；不要默认全开。 |
| 9 | **P9(a4) c9 order-driven early stop** | **已完成并合并（#375/#377/#378）：索引方向、方向感知选路、ordered probe join + 早停；SF1 c9 826→17.5ms，20 行一致；默认 benchmark 不建联合索引** | SF1 Phase 0：2,089 friends；top20 第 20 条 date B=1289899854684；global `[B,maxDate)` 仅 **110** 条 message，friend 20 条；候选计划 = **正向** `(creationDate DESC, id ASC)` 混合索引 + friend lookup + streaming TopN/早停，替代 916k `HAS_CREATOR` 边扫描。前置：[index-access.md](../query/engine/operators/index-access.md)（单索引 PR）、CBO order/rule/cost、friend lookup join/取消；**不能是 post-hoc descriptor**。详见 [vle.md](../query/engine/operators/vle.md)。 |
| 10 | **P9(a5) 边界 guard / 观测** | **已合并（PR #373）** | `observe` 统计 seen/rejected；seen≥4096 且 rejected<1% 关闭比较（结果不变）；PROFILE details 显示 `dynamicBoundarySeen/Rejected/Updates/Disabled`。静态成本估计保留为可选后续（当前每行比较有界，guard 兜底）；c9/c2 A/B 已完成。 |
| 11 | **P9(a6) descriptor 身份/生命周期审计** | **已合并（PR #373）** | plan 存 typed `producer` + `sort_node`/`producer_node`；`TopNBoundaryBinding` 带 `producer_kind`，lowering 先校验；单测检查节点身份；analysis/lowering 共用同一 materialized tree 的不变式写入注释。descriptor 集合变大时再迁 plan-level。 |
| 12 | **P9(a7) 复合 key 边界** | 待办（低优先） | 第一 key 等值时用后续 key 做字典序剪枝；等值必须保留；依赖 a5 的 guard/观测，避免过度比较。 |
| 13 | **P9(a8) 通用 dynamic-filter capability** | 待办（设计评审） | 把 capability 扩到 bloom/range 等其他运行时过滤；与 a2a 一起设计，避免每个 filter 一套特判。 |
| 14 | **P9(b) DuckDB `CanOptimize`** | 待办（依赖 P3） | 大 limit 相对子基数比例过大时回退全排序。 |
| 15 | **P9(c) sort-key 编码 / TopOne** | 低优先 | order-preserving 编码 + TopOne 快路径。 |
| 16 | **索引方向（ASC/DESC）** | **已合并 PR #375（设计 + 实现，CI 全绿；SF0.1+SF1 重导、LDBC 21/21×2）；方向感知选路/guard 移除见 P8** | 逐 accessor ASC/DESC、混合复合索引、方向感知 key 编码/scan、builder/maintenance、SHOW/EXPLAIN、CBO 选路 guard；不做兼容/迁移，重导 SF1/SF0.1；CBO/order 与 a4 后续阶段。 |

**a2b Phase 0 测量（2026-12-11，SF1 `-fix`，8/4/2048，warm，2 warmup + 5 轮取 min）**

| 形状 | 总时间 | key 属性 PE | TopN self | Filter self | a2b 上限（只能省 PE 之上） |
|---|---:|---:|---:|---:|---:|
| filtered indexed date range（400k 行） | 416ms | **327ms（79%）** | 49ms | — | ≤49ms（~12%） |
| unfiltered label scan（3.06M 行） | 1587ms | **1337ms（84%）** | 71ms | — | ≤71ms（~4.5%） |
| filtered indexed + id（LateMaterialize） | 454ms | **357ms（79%）** | 54ms | — | ≤54ms（~12%） |
| filter on length（两个 PE） | 3134ms | date 1390 + length 1363（88%） | 87ms | 103ms | ≤87ms（~2.8%） |
| 非索引 date Filter（`date % 2 = 0`） | 1707ms | **1343ms（79%）** | 61ms | 123ms | ≤184ms（~11%） |

> 结论：真正的 key 读取者是 PE（非索引 Filter 形状中 Filter 在 PE 之上）；边界在 key 物化之后，
> 最多省 PE 之上的 TopN/Filter。**不实现 a2b v1**；raw scan 需 storage/index cursor 暴露
> key（a2b-2，T2 storage），或走 a4。a2b 的 capability 框架保留给未来 key-exposing producer。
> 详见 [order-topn.md](../query/engine/operators/order-topn.md) §9.1.2。

### 4. 验收原则

- 优化器规则产生候选，不调用手工过程；
- physical planner 不做 access path 决策；
- 同二进制 A/B、结果逐行一致；
- 每条规则有 explain 标记/可观测性；
- 最后统一跑全量测试与 SF1 benchmark，不逐项跑 CI。

### 5. 如何继续（新会话入口）

- **分支 / PR**：当前 main 为 `07c82af9`（#379 合并后）。新任务从最新 `main` 建分支。
  merge 永远由人点击；折叠/force-push 只在开发者明确要求时做。
- **当前待办入口**：R12-1/R12-2 已完成（2026-12-02）；R12-3 的 lowering 拆分已完成
  （`query/lowering/`，本 PR）；下一步是 LDBC complex-2 的 `__fwd_*` 宽度收敛
  （历史设计见 Git 历史），
  之后进入 R13。
- **构建**：
  `cmake --build --preset release --target optimizer_tests query_executor_tests eugraph-server -j 6`；
  格式化 `./scripts/check-format.sh [--fix]`。
- **验证阶梯**：
  1. 单测：`./build/release/optimizer_tests`、`./build/release/query_executor_tests`；
  2. 全量单元：`ctest --preset release -E 'tck_tests|bolt_|web_console'`（~4 min，1743 条：1742 passed + 1 skipped）；
  3. TCK 子集：`python3 tests/tck/run_tck.py --server-bin build/release/eugraph-server
     --tck-bin build/release/tests/tck/tck_tests --data-dir <disk 目录>
     --features third_party/openCypher/tck/features/<clause>`；
  4. LDBC：`python3 scripts/bench_ldbc_interactive.py --queries-dir
     /home/dodo/code/fuck/ldbc_snb_interactive_v1_impls/cypher/queries
     --uri bolt://127.0.0.1:7688 --database sf1 --person-id 933 --person1-id 933
     --person2-id 1129 --override messageId=3 --warmup 3 --iters 5`。
- **环境开关**：`EUGRAPH_OPTIMIZER_FORCE_RBO=1`、`EUGRAPH_DISABLE_PROBE_RULES=1`、
  `EUGRAPH_CBO_TRACE=1`、`EUGRAPH_PLAN_DEBUG=1`。
- **数据**：SF1 目录 `-d /home/dodo/code/fuck/eugraph-data-sf1-fix`；测试数据目录不要放 `/tmp`
  （tmpfs）。
- **相关 Issue**：[#335](https://github.com/IronsDu/eugraph/issues/335)（已修，merge 后可关）、
  [#338](https://github.com/IronsDu/eugraph/issues/338)（c14 回退，§3 R3）、
  [#304](https://github.com/IronsDu/eugraph/issues/304)（PR #337）、
  [#293](https://github.com/IronsDu/eugraph/issues/293)（§3 R7）。

## 开放决策：Slot 身份与布局

1. **D1 身份语义**：确认"每个 Project 输出绑定一个唯一 slot（含 `WITH n AS m` 与 `WITH n, n AS m`）"，
   即别名是新变量身份，而不是复用源槽？（本文的终态与校验都依赖它）
2. **D2 `slot` 字段名**：直接叫 `slot`，还是保留 `output_slot` 名字但只给 binder 写？
3. **D3 零拷贝布局**：接受"layout 表达 identity→源列映射"（S3 的主要改动），
   还是暂时保留 lowering 写回 `output_slot`（少改一处，但树在 lowering 期仍可变）？
