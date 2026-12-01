# Optimizer / Access Path 后续规划

> 状态：2026-12-01（规则归位 PR #336 收尾 + P1.1 slot ownership 落地 + R5 第一批 explain 归位
> + V2/V4/V5 Expand 策略归位 + PhysicalPlanner 拆分为 planner/ 子目录、V3 资格归位）。
> 规则归位（P1–P5）、physical 遗留审计（A–F）与 P1.1 已完成；剩余待办集中在 §3。
> 新会话请从 **§3（待办）** 与 **§5（如何继续）** 开始；历史细节见
> [physical-planner-residue-audit.md](physical-planner-residue-audit.md)。

## 0. 原则

> **会改变计划/访问路径/join 形状/物化边界的优化决策 → `optimizer/rules/logical`
> 候选（CBO 用成本选）；physical 的 Impl 规则只产 `PhysicalOpTag`/属性，lowering 只实例化；
> normalization 只保留不改变选择的语义规范化/标注（binder 生成物的 canonicalization）。**

判断句：如果这个决定会改变计划或成本，它属于 optimizer；如果只是把已决定的计划变成可执行
对象，它属于 physical lowering。

## 1. 已完成（2026-11-30 快照）

| 阶段 | 内容 | 结果 |
|---|---|---|
| P1 / P1.3 / P1.4 | access path 只由规则产出 descriptor（`GenerateIndexScan` / `GenerateIndexJoin` / `GenerateIndexProbe`）；physical 不再查 catalog 选索引、不再反解 property | 完成；`applyIndexAccessPaths` 只由规则调用 |
| A1–A5 | 边索引捷径、per-key probe、ListIndexJoin、VLE OR 剪枝、静态 label 裁剪移出 physical | 完成；A5 顶点侧删除（弱空间），边侧成 `PruneExpandEdgeLabels` |
| P2 / D1 | correlated 端点形状由 binder 生成（`dst=bound`）；normalization 只标注 probe 策略 | 完成 |
| P3 | `batch_shortest_path` 改为 `ChosenPlan` 属性（Impl 规则产出，lowering 只转发）；`join_conditions` 是语义事实 | 完成（成本化待 P3 统计） |
| P4 / D2 | 删除 post-CBO 重写与 `PatternComprehensionFork` 管线 | 完成；c14 代价见 §3 R3 / [Issue #338](https://github.com/IronsDu/eugraph/issues/338) |
| B1 / B2 / B3 / B5 | join 算法由 `join_conditions` + tag 决定；HashJoin build 侧、IndexProbeJoin build 侧是候选 + 成本 + 预算；`CorrelatedVertexProbe` 是 CBO 候选 | 完成 |
| C1 / C2 / C3 | Limit/Filter 物化边界与 collected-list demand guard 迁入 optimizer/extraction；physical 只实例化 | 完成（C3 本身是 lowering） |
| E1 / E2 | join-key descriptor 契约化；规划分析进 `optimizer/analysis`（`plan_refs` / `slot_refs`） | 完成 |
| 正确性 | VLE 反向重写丢谓词（short-6 3M→1 行）、`DISTINCT`/`LIMIT` 顺序（#335）、IndexProbeJoin 大 anchor 预算报错、`need_entire` 只在查询输出链（c4 28×→~42ms）、关联变量类型/反查歧义、UNION 跨分支 slot 冲突、`STARTS WITH` 前缀索引恢复 | 完成；细节见 `known-defects-todo.md` §1/2/3/12/13 与 residue audit §2 |
| 基准 | SF1 同机 main → 本分支（min）：c4 46.9→41.9、c1 30.3→29.9、c10 224.3→217.2、c2 37.9→34.4、c3 1547.3→1450.5、c5 2562.4→2369.3、c6 11.5→9.2、c12 404.7→371.4；c9 为语义修复后的正确结果 | 见 `docs/benchmark/ldbc-snb-sf1-comparison.md` |
| **P1.1 slot ownership** | `ProjectItem` 收敛为单一 `slot`（binder 唯一分配）；extraction/lowering 的用户槽分配与兜底全部删除；`alias_map` 改为分析派生；`ProjectionCarriers` 作为 lowering 状态（树不可变）；新增 `auditUserSlots` 高水位校验 + 3 个边界回归；删除 `ExpandPhysicalOp` allowed-dst 死代码与 `PlanContext` 死字段 | 完成（2026-11-30）：178 optimizer + 697 query_executor + 1731 ctest 全绿、audit 0 违规；设计/记录/后续处置见 [user-slot-ownership-design.md](user-slot-ownership-design.md) §11 |
| **R5 第一批** | `buildExplainSymbols` 迁入 `physical_plan/explain/`（纯函数，输入显式参数）；`PlanContext::explain_symbols` 展示状态移除（executor 按需构建）；`PlanContext::label_order_by_name` → `explain/label_order`（展示元数据归位）；explain 不再反向依赖 planner | 完成（2026-11-30）：179 optimizer + 697 query_executor + 1735 ctest 全绿（1 skipped）；22 条 EXPLAIN 快照逐字 0 diff；check-format 通过 |
| **V2/V4/V5 归位** | Expand dst-label 策略统一由 `optimizer/analysis::analyzeExpandStrategy` 从逻辑计划 + catalog 统计产出：V2 `defer_dst_label_filter`（只读 + 每个目标 label ≥64K）、V4 `dst_label_fetch_budget`（label 基数 / fetch:scan 成本比）、V5 `neighbor_cache`；lowering 只查表并保留 PE attach 结构检查，`ExpandPhysicalOp` 只执行 runtime `distinct <= budget`；删除 `PlanContext::label_vertex_counts` 与 operator 内的 `65536`/比值 | 完成（2026-11-30）：V2 门控/V4 预算单测 + V2/V4 行为回归（defer/scan/fetch 计数）；V5 此前已完成 |
| **PhysicalPlanner 拆分 / V3 资格** | `physical_plan/planner/` 子目录：`planBoundOperator` 改为薄 dispatcher，33 类 visit 分支按 scan/expand/join/projection/dml/misc 六族分文件；PE dispatch、IndexJoin lowering、ChosenPlan materialization、公共 helper 各自成文件。V3 `full_edge_scan` 资格（方向、anon 源、AllNodeScan child、无 dst label、边 label 枚举）由 `analyzeExpandStrategy` 产出，lowering 只保留结构守卫 | 完成（2026-12-01）：184 optimizer + 697 query_executor + 1740 ctest（1 skipped）；22 条 EXPLAIN 逐字 0 diff；格式通过 |

## 2. 目标边界（不变）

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

## 3. 待办优先级队列（新会话从这里开始）

| ID | 事项 | 前置 / 入口 | 验收 |
|---|---|---|---|
| **P2** | **PE / LateMaterialize enforcer 化**：物化边界由 ChosenPlan/PhysProp 描述，CBO 可成本化；顺带删除 `PlanContext::deferred_slots` 的边界转发状态 | 依赖 P1.1 | 边界决策在 optimizer；SF1 不回退 |
| **P3** | **degree/selectivity 统计**（边数、in/out degree、index selectivity、StatsDelta/snapshot/journal/Catalog） | **先设计评审**；解锁 probe/batch 成本化、J8 收尾、部分 IndexJoin 候选 | 统计可用且有回退 |
| **P4** | **c3 无标签父 label 索引**：loader 持久化派生标签（Post/Comment ⊂ Message）与边端点标签 → binder 收窄候选 → R2 覆盖判定 | IndexProbe 最后一块 | c3 ≤ ~150ms 且结果不变 |
| **P5** | **EXPLAIN 全面使用 SlotSemantics**（IndexScan 属性名、Filter/Projection、Bolt/Web） | 部分完成 | 无 `<prop#N>` 泄漏 |
| **P6** | **执行层性能**：c5 批量边属性/friends 下推、c14 共享邻居、c10 去相关、c12 VLE 早剪、c9/c3 统计后重评、PE/Expand 批量化 | 独立性能项 | 见 benchmark 表 |
| **V3** | **Expand `full_edge_scan` 计划形态化**：资格已上移 `analyzeExpandStrategy`（2026-12-01）；剩余把 full-edge-scan 变成真正的计划形态——规则候选 + 同机 A/B + 去掉 EXPLAIN 中不执行的 AllNodeScan child | rules/logical + cost | 形状由规则产出；结果/收益不回退 |
| **R1** | **VLE 方向规则化**：从目的 label 反向开始作为带守卫的规则候选 + 成本（“源侧谓词/索引不可丢”）；c12 需要（~415→~165ms） | rules/logical + cost | c12 ≤ ~300ms，结果不变 |
| **R2** | **IndexJoin 跨 label 索引守卫**：`find_idx` 在目标 label 无索引时遍历所有 label 借索引（可能漏行/错绑）；加“索引 label ∈ 目的 label 集合”守卫 + 回归测试，或禁用 fallback（J8 统计后重开） | **正确性风险**（优化器规则内） | 单测覆盖“借索引被拒”+ 正常候选择 |
| **R3** | **c14 shared-anchor 规则化**（[Issue #338](https://github.com/IronsDu/eugraph/issues/338)）：863.1 vs 同机 main 586.7（1.47×）；正确修法是 optimizer 规则（fork/共享 anchor 候选 + 成本） | rules/logical + physical 支持 | c14 ≤ ~600ms，12 行不变 |
| **R4** | **A2/A3 probe descriptor 恢复**：list/correlated-driven probe 的规则 + descriptor（UNWIND 逐 key、Q12 形状）；当前 CrossProduct+Filter 保证正确性 | rules/logical | 形状恢复且不回退 |
| **R5** | **组织/纯度（第一批已完成）**：`buildExplainSymbols` + label 展示顺序已迁入 `physical_plan/explain/`（无行为变化）；剩余：extraction 拆分（slot_allocation / pe_plans / lowering / boundaries）、actual kind 写进 SlotSemantics | 无行为变化 | 审查可读性 |
| **R6** | **`probe_bound_dst` 策略标注** → Impl 属性（与 batch/build 侧同一模式） | 依赖 P3 统计 | — |
| **R7** | **framework 与具体 Bound 变体解耦** | [Issue #293](https://github.com/IronsDu/eugraph/issues/293)（单独议题） | — |
| **R8** | **B4 `planIndexJoin` 收尾**：dynamic-key/多跳链的 fallback 收敛（descriptor 化保持） | rules/logical | 无 lowering 侧形状判断 |
| **R9** | **B1 第二步**：`join_conditions` 语义化 + 删除物理层 Filter-join 融合（Cypher 语义面，**T2 需评审**） | 开发者确认 | — |
| **R10** | **测试基础设施**：[#304](https://github.com/IronsDu/eugraph/issues/304) 的 runner 修复已随 PR #337 合并；全量 TCK/ASan 交 CI | — | CI 绿 |
| **R11** | **Phase E：运行时 Enricher**：把 ChosenPlan 的 Enricher/PropertyExtract 从 `materializeChosen`/`applyEnrichInPlace` 折叠改为运行时算子；planner 不再改写 clone 出来的逻辑树 | optimizer/Impl + 新算子（T2 面） | 折叠代码删除；EXPLAIN/结果不变 |

> 已完成项不再列入本文；完成记录见 §1 与
> [physical-planner-residue-audit.md](physical-planner-residue-audit.md) §2。
> `V3` 的现状/基线见 residue audit §1.1；Phase E 的代码入口见 R11。

## 4. 验收原则

- 优化器规则产生候选，不调用手工过程；
- physical planner 不做 access path 决策；
- 同二进制 A/B、结果逐行一致；
- 每条规则有 explain 标记/可观测性；
- 最后统一跑全量测试与 SF1 benchmark，不逐项跑 CI。

## 5. 如何继续（新会话入口）

- **分支 / PR**：`refactor/index-access-path-optimizer`（单 commit，PR #336，ready，未 merge）；
  `fix/tck-runner-false-green`（PR #337，已合并）。AI 不 merge/force-push（折叠需开发者确认）。
- **构建**：
  `cmake --build --preset release --target optimizer_tests query_executor_tests eugraph-server -j 6`；
  格式化 `./scripts/check-format.sh [--fix]`。
- **验证阶梯**：
  1. 单测：`./build/release/optimizer_tests`、`./build/release/query_executor_tests`；
  2. 全量单元：`ctest --preset release -E 'tck_tests|bolt_|web_console'`（~2 min，1731 条）；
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
