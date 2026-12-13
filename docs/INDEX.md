# 文档索引

> 由 `python3 scripts/check_docs.py --write-index` 生成；不要手工编辑。
> 当前文档只列 active 区；历史设计/一次性分析见 [archive/README.md](archive/README.md)。

## 当前文档

| 文档 | 标题 | 状态 |
|---|---|---|
| [architecture/data-model.md](architecture/data-model.md) | 数据模型 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [architecture/system-architecture.md](architecture/system-architecture.md) | 系统架构 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [architecture/type-definitions.md](architecture/type-definitions.md) | 核心类型定义 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [benchmark/ldbc-snb-sf0.1-comparison.md](benchmark/ldbc-snb-sf0.1-comparison.md) | LDBC SNB Interactive SF0.1 对照（最新状态） | # LDBC SNB Interactive SF0.1 对照（最新状态） |
| [benchmark/ldbc-snb-sf1-comparison.md](benchmark/ldbc-snb-sf1-comparison.md) | LDBC SNB Interactive SF1 对照（最终版） | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [benchmark/methodology/query-performance-optimization-notes.md](benchmark/methodology/query-performance-optimization-notes.md) | 查询性能排查与优化笔记（complex-3 复盘） |  |
| [benchmark/methodology/scheduler-hop-throughput.md](benchmark/methodology/scheduler-hop-throughput.md) | 双调度器 hop 的并发吞吐（单 worker） | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [benchmark/methodology/storage-operation-costs.md](benchmark/methodology/storage-operation-costs.md) | Storage 操作成本：WT seek 与 IO dispatch | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [build/build-guide.md](build/build-guide.md) | 构建与运行指南 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [build/dependency-versions.md](build/dependency-versions.md) | 依赖版本（vcpkg） | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [debugging/metrics-and-tracing.md](debugging/metrics-and-tracing.md) | 指标与诊断日志（op-trace / io-trace / plan debug） | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [features/strong-weak-hybrid.md](features/strong-weak-hybrid.md) | 强/弱混合属性模式 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [program/design/loader-design.md](program/design/loader-design.md) | Loader 设计 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [program/usage/loader.md](program/usage/loader.md) | CSV Loader 使用指南 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [program/usage/server.md](program/usage/server.md) | Server 使用指南 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [program/usage/shell.md](program/usage/shell.md) | Shell 使用指南 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [query/engine/execution/error-model.md](query/engine/execution/error-model.md) | 查询错误模型（错误分类 → Neo4j 状态码） | # 查询错误模型（错误分类 → Neo4j 状态码） |
| [query/engine/execution/evaluator-prefetch-design.md](query/engine/execution/evaluator-prefetch-design.md) | 表达式求值 Prefetch 设计 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [query/engine/execution/evaluator-scratch-reuse-design.md](query/engine/execution/evaluator-scratch-reuse-design.md) | Evaluator 临时对象复用与分配优化设计 | **状态**：已落地第一批（P0/P1），后续项见 §8。 |
| [query/engine/execution/execution-model.md](query/engine/execution/execution-model.md) | 运行时执行模型 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [query/engine/execution/expression-io-boundary.md](query/engine/execution/expression-io-boundary.md) | 表达式求值不应发起 IO：把属性读取收敛到算子 | Status: 设计（未实施）。本文记录问题、证据、目标不变量与分阶段落地方案。 |
| [query/engine/execution/profile-design.md](query/engine/execution/profile-design.md) | PROFILE 设计（neo4j 语法 + EuGraph 专有指标） | 状态：**Phase 1 已实现**（Bolt + Web Console + Thrift/shell）。 |
| [query/engine/execution/temporal-semantics.md](query/engine/execution/temporal-semantics.md) | 时间类型的语义（对齐 neo4j）— 设计与验证 | 状态: **阶段 1 已实现并对照验证**（50/50 与 neo4j 5.26.30 一致） |
| [query/engine/execution/transaction-model.md](query/engine/execution/transaction-model.md) | 事务模型 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [query/engine/explain/explain-design.md](query/engine/explain/explain-design.md) | EXPLAIN 计划树设计 | Status: 2026-11-23. |
| [query/engine/explain/explain-semantic-metadata.md](query/engine/explain/explain-semantic-metadata.md) | EXPLAIN 语义元信息 | 状态：2026-11-25。EXPLAIN 读取 Binder SlotSemantics、PEPlan 和 Catalog， |
| [query/engine/module-responsibilities.md](query/engine/module-responsibilities.md) | 模块职责与代码归属 | 状态：当前。最后核验：2026-12-13，main `07c82af9`（R12-1 数据边界 + R12-2 实现拆分完成）。 |
| [query/engine/operators/aggregate-typed-execution-design.md](query/engine/operators/aggregate-typed-execution-design.md) | Aggregate Typed Execution 设计 | 状态：已确认，随 `perf/evaluator-scratch-reuse` 分支落地第一批。 |
| [query/engine/operators/c9-order-driven-design.md](query/engine/operators/c9-order-driven-design.md) | c9 order-driven early stop（a4）设计（Phase 0） | 状态：2026-12-13，**Phase 0–3 完成并合并**（#375 索引方向、#377 方向感知选路、 |
| [query/engine/operators/correlated-exists-probe.md](query/engine/operators/correlated-exists-probe.md) | Correlated EXISTS probe（执行期存在性探测） | 状态：当前（已实现）。最后核验：2026-12-13，main `07c82af9`；基于 PR #341 合并后的实现。 |
| [query/engine/operators/deferred-label-filter-design.md](query/engine/operators/deferred-label-filter-design.md) | 延迟目标标签判定（Expand dst label filter → PE 物化时过滤） | 状态：**已实现（label 顶点数 ≥64K 门控；2026-11-02）**；门控与只读资格已于 |
| [query/engine/operators/dynamic-index-join-shared-source.md](query/engine/operators/dynamic-index-join-shared-source.md) | Dynamic IndexJoin：单次 Source 消费 | 状态：2026-11-25。动态 key 的 IndexJoin 已从 |
| [query/engine/operators/expand-label-filter-optimization.md](query/engine/operators/expand-label-filter-optimization.md) | Expand 目标标签过滤优化 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [query/engine/operators/expand-neighbor-predicate-pushdown-design.md](query/engine/operators/expand-neighbor-predicate-pushdown-design.md) | Expand 邻居属性谓词下推（正式方案） | 状态：已实现（Phase 1，2026-12-06；默认开启，A/B/行值/TCK 验证见 §14）。 |
| [query/engine/operators/expand-output-budget.md](query/engine/operators/expand-output-budget.md) | Expand 输出行预算（#354） | 状态：2026-12-13，**已实现并合并**（PR #379，main `07c82af9`）。 |
| [query/engine/operators/index-direction-design.md](query/engine/operators/index-direction-design.md) | 索引方向（ASC/DESC）设计 | 状态：2026-12-13，**已实现并合并**（PR #375；SF0.1+SF1 重导、21 条 LDBC 21/21）。目标是在**一个 PR** 内完成索引方向相关能力； |
| [query/engine/operators/index-ordered-scan.md](query/engine/operators/index-ordered-scan.md) | Index-ordered scan / 流式有序扫描（P8.1 + P8.2 core） | 状态：2026-12-13，**已实装并合并**（P8.1 + P8.2 core，PR #368）。 |
| [query/engine/operators/index-probe-operator.md](query/engine/operators/index-probe-operator.md) | IndexProbe operator and rule split | 状态：2026-11-27。R1/R2/R3 + physical lowering 已落地；未标注目标变量的索引覆盖 |
| [query/engine/operators/late-materialization-design.md](query/engine/operators/late-materialization-design.md) | Late Materialization Design (sf1 complex-9 / c2 / c5) | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [query/engine/operators/merge-clause-design.md](query/engine/operators/merge-clause-design.md) | MERGE Clause Design | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [query/engine/operators/path-count-fusion.md](query/engine/operators/path-count-fusion.md) | Fixed-path count fusion (`PathCountPhysicalOp`) | Status: implemented as a logical rewrite plus a CBO implementation |
| [query/engine/operators/pattern-comprehension-shared-prefix-design.md](query/engine/operators/pattern-comprehension-shared-prefix-design.md) | Pattern comprehension shared-prefix fork（c14 规则化设计） | Status: **2026-12-02 已实现（optimizer 候选 + fork IR + physical lowering）**；c14 SF1 |
| [query/engine/operators/projection-extract-design.md](query/engine/operators/projection-extract-design.md) | ProjectionExtract 按需属性物化设计 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [query/engine/operators/topn-operator.md](query/engine/operators/topn-operator.md) | Top-N 算子（ORDER BY + LIMIT） | 状态：2026-12-13，**已实装并合并**（TopN #366/#372、boundary capability #373）。 |
| [query/engine/operators/varlen-direction-cbo-design.md](query/engine/operators/varlen-direction-cbo-design.md) | VLE 方向/锚点的 Cascades 规则化 | 状态：2026-12-13，PR #370 已合并；Phase 1（基础）已实现； |
| [query/engine/optimizer/cascades-optimizer.md](query/engine/optimizer/cascades-optimizer.md) | Cascades 逻辑优化器 | **2026-11-30 状态**：CBO 已默认启用（`extractChosen` 成功即执行 chosen plan，RBO 只作 |
| [query/engine/optimizer/optimizer-architecture.md](query/engine/optimizer/optimizer-architecture.md) | Optimizer architecture and Columbia migration | 状态：当前（框架契约）。最后核验：2026-12-13，main `07c82af9`。 |
| [query/engine/optimizer/optimizer-next-steps.md](query/engine/optimizer/optimizer-next-steps.md) | Optimizer / Access Path 后续规划 | 状态：2026-12-13（main `07c82af9`；#354/#379、#375、#377、#378 已合并）。 |
| [query/engine/optimizer/pattern-join-planner-design.md](query/engine/optimizer/pattern-join-planner-design.md) | Pattern Join Planner 与作用域 Slot 重构设计 | 状态：设计（未实现）。最后核验：2026-12-13，main `07c82af9`；当前代码中没有 |
| [query/engine/optimizer/physical-properties.md](query/engine/optimizer/physical-properties.md) | Physical properties / order propagation（P8.3 / P16） | 状态：2026-12-13，P8.3/P16 核心已实装并合并（main `07c82af9`，基于 PR #368/#369）。 |
| [query/engine/optimizer/shadowed-name-slot-identity-design.md](query/engine/optimizer/shadowed-name-slot-identity-design.md) | Shadowed-name slot 身份与 PE/VLE 布局契约 | 状态：2026-12-03，`perf/c12-index-anchored-or`。本文记录 c12 index-anchored OR split |
| [query/engine/optimizer/statistics-and-join-cbo-design.md](query/engine/optimizer/statistics-and-join-cbo-design.md) | 统计信息与 Join CBO 统一设计 | 状态：设计定稿，分阶段实现。目标不是“让某个 LDBC 查询变快”，而是让 CBO 在 |
| [query/engine/optimizer/user-slot-ownership-design.md](query/engine/optimizer/user-slot-ownership-design.md) | 用户 Slot 归属设计：alias slot 的分配点与继承契约（P1.1） | 状态：2026-11-30 **v2 已实现**（v1 "把 `allocateAllSlots` 搬进 binder" 的方案已废弃： |
| [query/engine/query-engine-design.md](query/engine/query-engine-design.md) | 查询引擎设计 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [query/known-defects-todo.md](query/known-defects-todo.md) | 已知缺陷待办 | **状态总览（更新至 2026-12-12）**： |
| [query/syntax/ast-reference.md](query/syntax/ast-reference.md) | AST 节点参考 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [query/syntax/cypher-parser-design.md](query/syntax/cypher-parser-design.md) | Cypher Parser 设计 | 状态：参考设计（2026-06）。最后核验：2026-12-13，main `07c82af9`；行为以 `src/query/parser/` 为准。 |
| [query/syntax/cypher-syntax.md](query/syntax/cypher-syntax.md) | Cypher 语法参考 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [reference/environment-variables.md](reference/environment-variables.md) | 环境变量参考 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [service/neo4j-bolt-protocol.md](service/neo4j-bolt-protocol.md) | Neo4j Bolt 协议支持设计 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [service/rpc-service.md](service/rpc-service.md) | RPC 服务层设计 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [service/thrift-thread-model.md](service/thrift-thread-model.md) | Thrift 线程模型：计算 / 网络 / 存储 IO 分离 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [service/web-console.md](service/web-console.md) | 内嵌 Web Console | 当前实现状态：内嵌 HTTP 资产 + Bolt-over-WebSocket 控制台。 |
| [storage/ddl.md](storage/ddl.md) | DDL（数据定义语言）设计 | **当前实现状态**：`ISyncGraphDataStore` 已实现 `dropLabel`/`dropEdgeLabel` 的**物理清理 + 删表**：先通过 `label_fwd`/`etype` 枚举受影响的顶点或边，删除 `vertex_data` / `edge_index` 中对应记录，再 drop per-label 表。handler 层尚未暴露这些操作。列操作（增/删/改）均未实现。 |
| [storage/index_design.md](storage/index_design.md) | 二级索引设计 |  |
| [storage/interfaces.md](storage/interfaces.md) | 接口设计 | 状态：当前（接口摘要）。最后核验：2026-12-13，main `07c82af9`。 |
| [storage/kv-encoding.md](storage/kv-encoding.md) | KV 编码设计 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [storage/metadata-service-design.md](storage/metadata-service-design.md) | 元数据服务设计 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [storage/multi-graph.md](storage/multi-graph.md) | 多图支持设计 | **状态**：已实现。支持在同一个 eugraph-server 进程中创建和管理多个图。 |
| [storage/online-index-build-design.md](storage/online-index-build-design.md) | 在线索引构建 v2 设计（基于 main 重做：后台构建 + 变更表 + 构建闸门） | 状态：**已实现（as-built）**；PR #322 合并，main `07c82af9`。本文保留 v2 设计/协议， |
| [storage/online-index-build-test-plan.md](storage/online-index-build-test-plan.md) | 在线索引构建 v2 测试计划（判据先行） | 状态：**已落地为测试契约**（在线索引构建 v2，PR #322）。 |
| [storage/session-cursor-pool-design.md](storage/session-cursor-pool-design.md) | 会话 / 游标 / 连接 / 事务的归属设计（定稿） | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [tests/bolt-driver-integration-notes.md](tests/bolt-driver-integration-notes.md) | Bolt 驱动集成测试：设施说明与已知缺陷排查记录 | 状态：当前测试设施 + 历史排查记录。最后核验：2026-12-13，main `07c82af9`。 |
| [tests/tck-guide.md](tests/tck-guide.md) | TCK 测试执行指南 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [tests/tck-results.md](tests/tck-results.md) | TCK 结果 | 状态：生成/参考。最后核验：2026-12-13，main `07c82af9`。 |

## 归档

| 文档 | 标题 | 状态 |
|---|---|---|
| [archive/benchmark/ldbc-plan-quality-analysis.md](archive/benchmark/ldbc-plan-quality-analysis.md) | LDBC sf0.1 计划质量对照与剩余瓶颈（2026-11-02） |  |
| [archive/benchmark/ldbc-storage-unchanged-optimization-plan.md](archive/benchmark/ldbc-storage-unchanged-optimization-plan.md) | 存储结构不变前提下的 LDBC 执行层优化计划 | **状态**：第 1 步方案（未改代码）。 |
| [archive/benchmark/query-value-copy-profiling.md](archive/benchmark/query-value-copy-profiling.md) | 变长展开（VLE）性能剖析：瓶颈定位 |  |
| [archive/benchmark/storage-vs-neo4j-gap-analysis.md](archive/benchmark/storage-vs-neo4j-gap-analysis.md) | 存储结构 vs Neo4j：LDBC SF0.1 性能差距简报（供外部评审） |  |
| [archive/debugging/debugging-notes.md](archive/debugging/debugging-notes.md) | 开发调试笔记 |  |
| [archive/program/design/server-shell-design.md](archive/program/design/server-shell-design.md) | Server + Shell 设计 |  |
| [archive/query/comprehension-defect-debugging-notes.md](archive/query/comprehension-defect-debugging-notes.md) | 模式推导正确性缺陷：排查经验与结论 |  |
| [archive/query/deferred-pattern-comprehension-findings.md](archive/query/deferred-pattern-comprehension-findings.md) | Pattern comprehension inside a list comprehension: findings and the open defect | Status: the timeout is fixed; the **element count is still wrong** on a real store, |
| [archive/query/engine/anchor-join-order-design.md](archive/query/engine/anchor-join-order-design.md) | 选择性 Anchor / Join Order 设计 |  |
| [archive/query/engine/correlated-endpoint-set-probe.md](archive/query/engine/correlated-endpoint-set-probe.md) | 相关端点：绑定目的端、批量精确查与集合探针 | Status: 2026-11-11. LDBC complex-10 优化（sf1：同会话基线 490–508 ms → 277–300 ms，PC 子树 180 ms → 63 ms）。 |
| [archive/query/engine/create-op-redesign.md](archive/query/engine/create-op-redesign.md) | CreateNode/CreateEdge 算子重构设计 | 状态: 已实现 |
| [archive/query/engine/cross-product-correlation.md](archive/query/engine/cross-product-correlation.md) | CrossProduct 相关变量等值约束设计 |  |
| [archive/query/engine/evaluator-benchmarks.md](archive/query/engine/evaluator-benchmarks.md) | Expression Evaluator Benchmarks |  |
| [archive/query/engine/extraction-lowering-placement-design.md](archive/query/engine/extraction-lowering-placement-design.md) | Extraction expression lowering 落点设计（R12-3） | 状态：2026-12-02 **已评审并落地**：方案 B（`src/query/lowering/`）已实施； |
| [archive/query/engine/pattern-comprehension-anchor-sharing.md](archive/query/engine/pattern-comprehension-anchor-sharing.md) | Pattern comprehension anchor sharing（已删除；规则化待做） | Status: **removed 2026-11-28 (P4)**，**2026-11-30 更正结论**。本文原记录 LDBC complex-14 |
| [archive/query/engine/pattern-comprehension-batching.md](archive/query/engine/pattern-comprehension-batching.md) | PatternComprehensionApply batching | Status: 2026-11-07. First implementation of correlated sub-plan batching for |
| [archive/query/engine/pattern-scope-join-design.md](archive/query/engine/pattern-scope-join-design.md) | Pattern 作用域与 Join 等值约束设计 | 3. 合法性检查（`VariableTypeConflict` / `VariableAlreadyBound`）依赖绑定时的符号表状态， |
| [archive/query/engine/physical-operator-audit.md](archive/query/engine/physical-operator-audit.md) | 物理算子职责审计 |  |
| [archive/query/engine/physical-planner-residue-audit.md](archive/query/engine/physical-planner-residue-audit.md) | Physical planner 遗留 access-path / PE 决策清单（审计记录） | 状态：**2026-12-01 审计完成 + P1.1/V2/V4/V5 已归位 + V3 资格上移**。A–E 类全部归位/删除； |
| [archive/query/engine/property-demand-refactor.md](archive/query/engine/property-demand-refactor.md) | Property Demand / Late Materialization Refactor | Status: design accepted; implementation pending. |
| [archive/query/engine/remaining-tck-fixes-design.md](archive/query/engine/remaining-tck-fixes-design.md) | 剩余 TCK 失败修复设计（v5 后收尾） | 状态：待实现。 |
| [archive/query/engine/set-create-tck-fixes-design.md](archive/query/engine/set-create-tck-fixes-design.md) | Set / Create 子句 TCK 失败修复设计 | 状态: **已实现**（Phase 1-5 完成；Set 32→38，Create 48→64，净改进 22 场景） |
| [archive/query/engine/slot-id-design.md](archive/query/engine/slot-id-design.md) | SlotId 架构设计文档 |  |
| [archive/query/engine/tag-anchored-c6-join-reorder.md](archive/query/engine/tag-anchored-c6-join-reorder.md) | c6 tag-anchored join reorder | Status: **historical / removed**. 该规则曾在 2026-11-07 为 LDBC c6 引入， |
| [archive/query/engine/temporal-property-roundtrip-design.md](archive/query/engine/temporal-property-roundtrip-design.md) | Temporal 属性存取往返 — 重构设计 | 状态: **已实现**（416 测试全部通过，含新增 OrderByEdgeId 测试） |
| [archive/query/engine/value-copy-audit.md](archive/query/engine/value-copy-audit.md) | 查询执行热路径的 Value 拷贝审计 | 状态：随 `perf/evaluator-scratch-reuse` 分支落地第一批。 |
| [archive/query/ldbc-c5-c9-plan-analysis.md](archive/query/ldbc-c5-c9-plan-analysis.md) | LDBC complex-5 / complex-9 计划分析 |  |
| [archive/query/ldbc-neo4j-plan-comparison.md](archive/query/ldbc-neo4j-plan-comparison.md) | LDBC c5/c9/c14：neo4j 执行计划对比 |  |
| [archive/query/optimizer/columbia-alignment-roadmap.md](archive/query/optimizer/columbia-alignment-roadmap.md) | Columbia 对齐改造路线图 | ## 状态约定 |
| [archive/query/pattern-comprehension-anchor-label-scan.md](archive/query/pattern-comprehension-anchor-label-scan.md) | PatternComprehension / EXISTS 锚点标签扫描 |  |
| [archive/storage/scan-callback-design.md](archive/storage/scan-callback-design.md) | 同步扫描回调：从 std::function 到 folly::FunctionRef | 状态：已确认，随 `perf/evaluator-scratch-reuse` 分支落地。 |
| [archive/tests/tck-results-2026-11-02.md](archive/tests/tck-results-2026-11-02.md) | TCK 测试结果报告 |  |
