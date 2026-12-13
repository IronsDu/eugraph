# Physical planner 遗留 access-path / PE 决策清单（审计记录）

> 状态：**2026-12-01 审计完成 + P1.1/V2/V4/V5 已归位 + V3 资格上移**。A–E 类全部归位/删除；
> P1.1（用户 slot 分配）已落地（[user-slot-ownership-design.md](../../../query/engine/optimizer/user-slot-ownership-design.md) §11），
> physical/binder 均不再调用 `resolveSlotReferences`（原 `allocateAllSlots`）、不再分配用户槽；
> V2/V4/V5 与 V3 的资格判定均已迁入 `optimizer/analysis`；V3 的 full-edge-scan
> 现已直接实例化 childless 算子（EXPLAIN 不再有不执行的 AllNodeScan child）；
> actual kind 由 analysis 提供；Phase E 折叠已删除；`PlanContext::deferred_slots`
> 已改为显式参数。planner 目录只剩 lowering/实例化。
> 新问题与优先级统一在 [optimizer-next-steps.md](../../../query/engine/optimizer/optimizer-next-steps.md) §3 跟踪；
> 本文保留“当初哪些决策越界、如何归位”的记录。

## 1.1 2026-11-30 复审补充（A–F 之外）

对 `physical_planner.cpp` 全量复审后新增 4 项；V2/V4/V5 已按“决策归 optimizer、
lowering 只消费策略”归位；V3 的资格/形态也已归位（仍为确定性 analysis 策略，
是否成本化见 R14，不再要求规则候选作为前置）：

| # | 位置 | lowering 里的决策 | 应属 | 备注 |
|---|---|---|---|---|
| V2 | ~~`physical_planner.cpp:2099-2116`~~ → `optimizer/analysis/expand_strategy.cpp` | 用 `label_vertex_counts` + 魔数 `65536` 决定把 dst label 谓词搬进 PE（`setRequiredLabels` + `clearDstLabelFilter`） | optimizer（谓词放置 / 物化边界） | **已归位（2026-11-30）**：资格门（只读 + 每个 dst label 基数 ≥64K）由 `analyzeExpandStrategy` 产出 `defer_dst_label_filter`；lowering 只保留“PE 是否直接在 Expand 之上”的结构检查并 attach。P2 后再把物化边界本身变成计划属性 |
| V3 | ~~`physical_planner.cpp:2047-2059`~~ → `optimizer/analysis/expand_strategy.cpp` | 按子树形状选 `full_edge_scan` 并枚举 catalog 全部边 label；被顶掉的 `AllNodeScan` 子算子仍出现在 EXPLAIN 但不执行 | optimizer access-path 策略 | **已完成（2026-12-01）**：`analyzeExpandStrategy` 判定 full-edge-scan（方向/anon 源/AllNodeScan child/无 dst label/端点未绑定/边 label 枚举），lowering 直接构造 **childless** `ExpandPhysicalOp`，不再计划也不渲染不执行的 AllNodeScan；运行时扫描路径未变。验证：TCK match 381/381、`FullEdgeScanExplainAndExecution` 回归、22 条 EXPLAIN 快照 0 diff |
| V4 | ~~`physical_planner.cpp:2062-2067` → `expand_physical_op.cpp:1060-1062`~~ → `optimizer/analysis/expand_strategy.cpp` | 把 label 行数传入算子，算子里用 `kFetchVsScanCostRatio = 12` 比较“逐邻居取 label”与“全 label 扫描” | optimizer 成本模型 | **已归位（2026-11-30）**：analysis 用 catalog 的 label 基数算出 `dst_label_fetch_budget = rows / 12`（未知基数 → `kUnknownDstLabelFetchBudget`，等价旧 65536 邻居上限）；operator 只执行 runtime `distinct <= budget`，不再持有统计/比值 |
| V5 | ~~`physical_planner.cpp:2072-2073`~~ | ~~由 `hasExpandDescendant(child_op)` + 子计划深度 + `read_only` 推断邻居缓存策略~~ | optimizer/Impl 属性 | **已归位（2026-11-30）**：`optimizer/analysis::analyzeExpandStrategy` 在生产计划上一次性算出策略表，lowering 只查表转发；`hasExpandDescendant` 形状探测已删除 |

另有无行为残留（**已清理**）：`tryPlanListIndexJoin` 仅声明无定义、`PlanContext::index_registry`/
`txn_start_generation` 在 planner 内 0 引用、`ExpandPhysicalOp` 的 allowed-dst 机制
（`setAllowedDst*` 零调用者）—— 均已在 slot ownership 后续提交中删除。


## 0. 判定标准

- 这个决定会**改变计划或代价** → optimizer（rule / descriptor / cost model）；
- 只是把已决定的计划**实例化** → physical lowering；
- 禁止按 query / label / 具体 ID 特化；
- 禁止 physical planner 用估算结果“改回”另一个计划（代价门禁、预算回退同属此类）。

## 1. 审计结论（2026-11-27；2026-11-30 完成）

| 类别 | 当初的越界（证据） | 现状 |
|---|---|---|
| **A 访问路径** | `tryBoundEdgeIndexScan`(A1)、`tryPlanCorrelatedIndexProbe`(A2)、`tryPlanListIndexJoin`(A3)、`trySetVarlenOrFilters`(A4)、`static_prune_hints`(A5) | **全部删除/迁移**：`GenerateIndexScan` / `GenerateIndexJoin` / `GenerateIndexProbe` 产 descriptor；A5 边侧成 `PruneExpandEdgeLabels`、顶点侧删除（弱空间） |
| **B join 形状** | `tryPlanGenericHashJoin`(B1)、HashJoin build/预算(B2)、`pc_anchor` 特判(B3)、`planIndexJoin` fallback(B4)、IndexProbeJoin build(B5) | B1/B2/B3/B5 完成；B4 保留 descriptor 化（fallback 收尾见 optimizer-next-steps §3 R8） |
| **C 物化 / PE** | `computeFilterDeferredSlots`(C1)、`findTopologyOnlyCollectedEntities`(C2)、`dispatchProjectionExtract`(C3) | C1/C2 完成（边界在 optimizer/extraction）；C3 本身是 lowering |
| **D post-CBO** | `rewriteDstBoundExpandFilters`(D1)、`post_cbo/` + fork 重写(D2) | 删除/迁入 binder；c14 代价见 §5 与 [#338](https://github.com/IronsDu/eugraph/issues/338) |
| **E 语义反解** | `resolveColumnProperty` 等(E1)、规划分析重复(E2) | 完成：`join_conditions` 契约；分析进 `optimizer/analysis` |
| **F 正常 lowering** | — | 保留（schema/layout/column_index/表达式编译/PE 实例化） |

## 2. 归位记录（压缩；细节见 git 历史与各设计文档）

- **A1 边索引捷径删除**：边索引在线后返回错误结果（180623 vs 正确 5，因丢弃 Expand 源端点约束）；
  删除后边属性过滤回到 Expand+Filter，加回归 `EdgePropertyFilterKeepsBoundSource`。
- **A2/A3 删除**：per-key 探针、`x.prop IN list` 的 ListIndexJoin 与 Q12 硬编码重写；
  测试改为语义契约。性能恢复（list/correlated probe descriptor）列入 §3 R4。
- **A4 VLE OR 剪枝 → `PruneVarlenOrFilters` 规则**；迁移中发现并修复框架缺陷：VLE allow-set
  未进 hash/eq → 候选去重 → `mergeGroups` 自引用 → `copyOut` 爆栈（已加自引用防御与回归）。
- **A5 边 label 裁剪 → `PruneExpandEdgeLabels`**；顶点侧按 schema 裁剪不安全（弱空间），删除。
- **B1/B2**：删除 physical 的 hash/cross 成本比较、build 侧选择与预算回退；build 侧成为候选属性
  （1.1×build + probe，预算作为候选可行性）；测试覆盖 build-left/right、预算不可行。
- **B3**：`CorrelatedVertexProbe` 成为 CBO 候选（`AnnotateEndpointProbeNormalization` 标注
  语义事实 + `ImplCorrelatedVertexProbeRule` + `0.5×right+left` 成本）；lowering 只按 tag
  实例化；删除 `pc_anchor`/`findEndpointVar`/`anchor_edge_var`/Materialize 兜底。
  （关键：`Memo::copyIn` 会把 join 的 left/right 移入 child group，规则须查 child group。）
- **B5 IndexProbeJoin build 侧**：原先固定 `build_left=true`，大 anchor 查询运行期超预算报错
  （Message 3M 行 build vs 370 probe）；改为两个候选 + 成本/预算，`materializeChosen` 记录、
  lowering 转发；该查询恢复 `build=right`、370 行。
- **C1 Limit/Filter 物化边界**：`optimizer/extraction::computeMaterializationBoundaries`
  一次自顶向下遍历产出 `SplitPEPlans::limit_deferrals` / `filter_deferrals`，复刻 lowering
  嵌套语义（LIMIT 替换继承集、Filter 追加、整实体转发抑制、相关算子右侧重置、含 PC 语句禁用）；
  physical 删除 `computeDeferredSlots`/`computeFilterDeferredSlots`/`isPEOutputSlot`/
  `deferredSlotsFromSplit`/`sameBinding`/`forwardsWholeEntity`/`subtreeHasTrait` 等策略与
  上下文标志；slot 引用分析进 `optimizer/analysis/slot_refs`。
  实测：29 个 LDBC 查询文件的 EXPLAIN 逐字一致（0 diff）；7 条 LateMaterialize 查询逐条恢复。
- **C2 collected-list demand guard**：`findTopologyOnlyCollectedEntities` +
  `suppressTopologyOnlyCollectedDemand` 进 extraction，CBO/RBO 两路共用；修掉 CBO 路径丢失
  抑制的回归（c10 SF1 357.5→265.1 ms）。
- **D1/D2**：端点折叠移入 binder（`dst=bound`，normalization 只标注 probe）；删除
  `post_cbo/` 与 `PatternComprehensionFork` 全部管线。**更正**：当年“fork 0 ms”的 A/B 是在
  两个都已退化的变体上测的（781 vs 784 ms）；同机 main 对比如今 c14 为 586.7 → 863.1 ms
  （1.47×），已记入 [#338](https://github.com/IronsDu/eugraph/issues/338)，正确修法是规则化
  shared anchor（§3 R3）。
- **E1/E2**：join-key descriptor = `join_conditions`（EQ 语义）；physical 只解析列、转发 build
  侧；无法解析时 fail-fast（不再静默回退 CrossProduct）。规划分析（`PlanRefIndex` 等）进
  `optimizer/analysis/plan_refs`。
- **J8 第一步 / IndexJoin 收敛**：`Winner` 记录候选输出基数（`outputCardinality`）；
  IndexJoin 静态反向路径在无统计时不产生候选，规则收敛为 dynamic-key；`kDynamicProbeSeekCost`
  占位（P3 统计后替换）。
- **迁移补齐（2026-11-29）**：
  - `STARTS WITH` 前缀索引恢复：`IndexableCondition → chooseIndexScan` + `BoundLabelScanOp::index_prefix`
    + lowering `ScanMode::PREFIX`；单列/复合末位/复合首列三种形状；
  - VLE lowering 的“从目的 label 反向开始”重写删除：它替换整棵子树、丢掉已下推的源侧谓词
    （short-6 3,055,774 → 1 行）；方向选择列入 §3 R1；
  - `planHonoredHashJoin` 解析失败 fail-fast；删除死代码 `planUsableIndex` /
    `containsCorrelatedSource`；
  - UNION 子查询延续全局 `SlotAllocator`：分支从 0 分配导致跨分支 slot 冲突、第二分支返回
    null（TCK Union1/Union2）；不变量见 `pattern-join-planner-design.md` §4.4 第 11 条。

## 2.5 长期（非阻塞）项

- extraction 拆分（slot 分配 / PE 计划 / lowering / 物化边界）；
- ~~`buildExplainSymbols` 移入 `physical_plan/explain/`（纯函数）~~ **已完成（2026-11-30）**：
  `explain/explain_symbols.cpp` 的纯函数，输入全部显式传入（var_slots / split_pe_plans /
  label_defs / edge_label_defs），explain 层不再依赖 `PlanContext`；
  `PlanContext::explain_symbols` 展示状态一并移除（executor 在 EXPLAIN 时按需构建）；
  `PlanContext::label_order_by_name` 迁入 `explain/label_order`（展示元数据，不再挂在 planner 上）；
- ~~`actualRefKind` / `isConstructedObjectSlot` / `representationType`~~ **已完成（2026-12-01）**：
  新增 `optimizer/analysis::analyzeSlotRepresentations`（PEPlan source/object slot + SourceTypes +
  Project carriers），physical 只读 `PlanContext::slot_representations`，不再从已规划 child
  反推实际表示类型。
详见 [optimizer-next-steps.md](../../../query/engine/optimizer/optimizer-next-steps.md) §3 R5。

## 2.6 PhysicalPlanner 文件组织（2026-12-01）

`physical_planner.{hpp,cpp}` 已迁入 `src/query/physical_plan/planner/` 并拆分；
`physical_planner.cpp` 只保留 `planBound`/`planChosen` 入口、编译与 slot 审计：

| 文件 | 职责 |
|---|---|
| `planner/physical_planner.{hpp,cpp}` | `PlanContext`、`PlanOperatorResult`、入口与整树 compile/audit |
| `planner/plan_operator_dispatch.cpp` | 薄 `planBoundOperator`：按族尝试，无 `if constexpr` 大分支 |
| `planner/plan_scan/expand/join/projection/dml/misc_operators.cpp` | 按算子族拆开的 `std::visit` 分支（每族只 visit 自己的类型，其他返回 `NotHandled`） |
| `planner/projection_extract.cpp` | PE 实例化与 LIMIT/Filter 延迟物化 |
| `planner/index_join_lowering.cpp` | IndexJoin / IndexProbeJoin descriptor lowering |
| `planner/chosen_plan_materialization.cpp` | ChosenPlan → 逻辑树（Enricher/PropertyExtract 只跳过，不折叠；树不可变） |
| `planner/plan_helpers.cpp` | layout/column/表达式/名解析/PE spec 等共享 helper |

规则：新增算子只改自己族的文件；决策（代价/access path/物化边界）仍必须进
`optimizer/analysis|rules`，不能放回这些 lowering 文件。

## 3. 建议顺序

1. ~~J8 第一步、A1–A5、B1–B3、C1/C2、D1/D2、E1/E2~~（已完成，见 §2）。
2. **P1.1 slot ownership**（唯一职责违反）→ **P2 PE enforcer 化**（依赖 P1.1）。
3. **P3 统计**（设计评审后）→ 解锁 probe/batch 成本化、J8 收尾；**P4 c3 元数据**。
4. **R1 VLE 方向规则化**（c12）、**R2 IndexJoin 跨 label 索引守卫**（正确性）、
   **R3 c14 shared-anchor 规则化**（[#338](https://github.com/IronsDu/eugraph/issues/338)）、
   **R4 A2/A3 probe descriptor 恢复**。
5. B4 `planIndexJoin` 收尾；B1 第二步（T2 评审）；R5 组织/纯度；P5/P6 性能与 EXPLAIN。

## 4. 实测与教训（历史记录）

> 以下数字是 2026-11-28 前后的历史测量（旧分支/旧机器状态），**当前口径以
> `docs/benchmark/ldbc-snb-sf1-comparison.md` 为准**。保留它们是为了记录决策依据。

- IndexJoin 收敛后：c2 32.1 ms（旧 IndexJoin 853 ms）；c6 10.8 ms（DynamicIndexJoin 保留）；
  c12 369 ms；c9 25.1 s（正确性优先，真实工作量）；c3 原文 1.50 s / `:Message` 诊断 133.6 ms。
- **LogProp 实验（已回退）**：只给 `deriveLabelScan` 乘索引选择性，c2 从 forward 38 ms 翻到
  多跳 IndexJoin 5.6 s —— 必须把“按候选的基数（PlanProp）”与 IndexJoin 成本一起改（J8）。
- **可观测性**：`EUGRAPH_CBO_TRACE=1` 打印每个候选的 group/expr/tag/out_card/local/total/best；
  `EUGRAPH_PLAN_DEBUG=1` 打印 lowering 防御分支。
- **教训**：shape 决策若发生在 lowering，测试往往只覆盖结果、不覆盖性能/语义边界；迁移后
  必须补“EXPLAIN 逐字一致”或形状断言（C1 的 0-diff 是基准）。

## 5. 相关缺陷

- [#335](https://github.com/IronsDu/eugraph/issues/335)：`collect(distinct 顶点)+UNWIND+Expand`
  返回 0 行（LDBC c9）。**根因已修（2026-11-29）**：binder 的 `DISTINCT`/`LIMIT` 顺序颠倒，
  不是 `planIndexJoin` 丢行；四个构造点改为 `Project → Distinct → Skip → Limit`。
  交叉核验：显式 id 列表期望 1629 行 = `collect+unwind` 形状（修复前 23 行）。
- [**#338**](https://github.com/IronsDu/eugraph/issues/338)：c14 相对 main 回退 1.47×
  （586.7 → 863.1 ms，12 行结果逐行一致）；P4 fork 删除所致，修法见 §3 R3。
- [**#304**](https://github.com/IronsDu/eugraph/issues/304)：TCK runner 假绿/超时不收敛；
  修复已随 PR #337 合并（2026-11-29）。
- `HashJoin build side exceeded memory row budget`：B2/B5 已把 build 侧预算变成候选可行性，
  运行期算子仍按 `EUGRAPH_HASH_JOIN_MAX_BUILD_ROWS` 强约束；大 anchor 场景由 B5 修复。

## 6. 相关文档

- [模块职责与代码归属](../../../query/engine/module-responsibilities.md)
- [Optimizer / Access Path 后续规划](../../../query/engine/optimizer/optimizer-next-steps.md)
- [IndexProbe operator and rule split](../../../query/engine/operators/index-probe-operator.md)
- [Late materialization 设计](../../../query/engine/operators/late-materialization-design.md)
