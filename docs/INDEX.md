# 文档索引

> 由 `python3 scripts/check_docs.py --write-index` 生成；不要手工编辑。
> 历史设计/一次性分析不再作为 docs 文件维护；需要时查 Git 历史与相关 PR。

## 当前文档

| 文档 | 标题 | 状态 |
|---|---|---|
| [architecture/data-model.md](architecture/data-model.md) | 数据模型 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [architecture/system-architecture.md](architecture/system-architecture.md) | 系统架构 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [architecture/type-definitions.md](architecture/type-definitions.md) | 核心类型定义 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [benchmark/ldbc-snb-sf0.1-comparison.md](benchmark/ldbc-snb-sf0.1-comparison.md) | LDBC SNB Interactive SF0.1 对照（最新状态） | # LDBC SNB Interactive SF0.1 对照（最新状态） |
| [benchmark/ldbc-snb-sf1-comparison.md](benchmark/ldbc-snb-sf1-comparison.md) | LDBC SNB Interactive SF1 对照（最终版） | 状态：当前。最新复测：2026-12-26（§2）；历史后续 2026-12-20 见文末；主体表最后核验：2026-12-26，main `54ea5956`。 |
| [benchmark/ldbc-snb-sf10-comparison.md](benchmark/ldbc-snb-sf10-comparison.md) | LDBC SNB Interactive SF10 对照（eugraph vs Neo4j 全 21 条） | 状态：当前；2026-12-26 最新复测（`main` 54ea5956，Release）。 |
| [benchmark/ldbc-snb-sf30-comparison.md](benchmark/ldbc-snb-sf30-comparison.md) | LDBC SNB Interactive SF30 对照（complex-10/11/14） | 状态：当前。最新复测 2026-12-27（`main` 54ea5956，Release）；SF30 索引恢复后重跑；历史优化分支 |
| [benchmark/methodology/query-performance-optimization-notes.md](benchmark/methodology/query-performance-optimization-notes.md) | 查询性能排查与优化笔记（complex-3 复盘） | 状态：参考（历史复盘；文中绝对数值不作为当前基线）。最后核验：2026-12-13，main `07c82af9`。 |
| [benchmark/methodology/scheduler-hop-throughput.md](benchmark/methodology/scheduler-hop-throughput.md) | 双调度器 hop 的并发吞吐（单 worker） | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [benchmark/methodology/storage-operation-costs.md](benchmark/methodology/storage-operation-costs.md) | Storage 操作成本：WT seek 与 IO dispatch | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [benchmark/sf10-complex-feature-comparison.md](benchmark/sf10-complex-feature-comparison.md) | SF10 复杂查询 feature 对照（eugraph vs Neo4j） | 状态：当前。最后核验：2026-12-27，PR 分支 `fix/optimizer-single-hop-anchor` 的 `04cb3612`（Release）。feature 文件已随本文档放在同目录；其中原期望值未使用，仅比较 eugraph 与 Neo4j 实际结果。 |
| [build/build-guide.md](build/build-guide.md) | 构建与运行指南 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [build/dependency-versions.md](build/dependency-versions.md) | 依赖版本（vcpkg） | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [debugging/metrics-and-tracing.md](debugging/metrics-and-tracing.md) | 指标与诊断日志（op-trace / io-trace / plan debug） | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [development/known-defects.md](development/known-defects.md) | 已知缺陷待办 | **状态总览（更新至 2026-12-26）**： |
| [development/optimizer-roadmap.md](development/optimizer-roadmap.md) | Optimizer / Access Path 路线图 | 状态：当前（合并文档）。最后核验：2026-12-13，main `07c82af9`。 |
| [features/strong-weak-hybrid.md](features/strong-weak-hybrid.md) | 强/弱混合属性模式 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [program/design/configuration.md](program/design/configuration.md) | 服务配置与 JSON 配置文件设计 | 状态：阶段 0–3 已实现（JSON 配置、优先级、校验、内存预算、Sort/HashJoin/ |
| [program/design/loader-design.md](program/design/loader-design.md) | Loader 设计 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [program/usage/loader.md](program/usage/loader.md) | CSV Loader 使用指南 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [program/usage/server.md](program/usage/server.md) | Server 使用指南 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [program/usage/shell.md](program/usage/shell.md) | Shell 使用指南 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [query/engine/execution/error-model.md](query/engine/execution/error-model.md) | 查询错误模型（错误分类 → Neo4j 状态码） | # 查询错误模型（错误分类 → Neo4j 状态码） |
| [query/engine/execution/evaluator.md](query/engine/execution/evaluator.md) | 表达式求值 / Evaluator | 状态：当前设计。 |
| [query/engine/execution/execution-model.md](query/engine/execution/execution-model.md) | 运行时执行模型 | 状态：当前设计。 |
| [query/engine/execution/explicit-property-load.md](query/engine/execution/explicit-property-load.md) | 表达式求值零 IO：显式属性加载设计（Issue #275） | 状态：部分实现；当前处于“收尾 / 回归隔离”阶段（2026-12-14）。 |
| [query/engine/execution/memory-and-spill.md](query/engine/execution/memory-and-spill.md) | 内存预算与磁盘溢写（MemoryTracker + Spill） | 状态：阶段 0–3 已实现，阶段 4 收口待办。JSON 配置、MemoryTracker |
| [query/engine/execution/profile.md](query/engine/execution/profile.md) | PROFILE 设计 | 状态：当前设计。 |
| [query/engine/execution/temporal.md](query/engine/execution/temporal.md) | 时间语义 | 状态：当前设计。 |
| [query/engine/execution/transactions.md](query/engine/execution/transactions.md) | 事务模型 | 状态：当前设计。 |
| [query/engine/explain/explain.md](query/engine/explain/explain.md) | EXPLAIN 计划树与语义元信息 | 状态：当前设计。 |
| [query/engine/module-responsibilities.md](query/engine/module-responsibilities.md) | 模块职责与代码归属 | 状态：当前设计。 |
| [query/engine/operators/aggregate.md](query/engine/operators/aggregate.md) | Aggregate Typed Execution | 状态：当前设计。 |
| [query/engine/operators/expand.md](query/engine/operators/expand.md) | Expand 算子 | 状态：当前设计。 |
| [query/engine/operators/index-access.md](query/engine/operators/index-access.md) | 索引方向、IndexProbe 与 DynamicIndexJoin | 状态：当前设计。 |
| [query/engine/operators/misc-operators.md](query/engine/operators/misc-operators.md) | 其他算子（PathCount / MERGE / Correlated EXISTS） | 状态：当前设计。 |
| [query/engine/operators/order-topn.md](query/engine/operators/order-topn.md) | TopN 与有序扫描 | 状态：当前设计。 |
| [query/engine/operators/pattern-comprehension.md](query/engine/operators/pattern-comprehension.md) | PatternComprehension shared-prefix fork | 状态：当前设计。 |
| [query/engine/operators/projection.md](query/engine/operators/projection.md) | ProjectionExtract 与延迟物化 | 状态：当前设计。 |
| [query/engine/operators/vle.md](query/engine/operators/vle.md) | VLE 方向/锚点、length-only 路径物化与 c9 早停 | 状态：当前设计。 |
| [query/engine/optimizer/cascades.md](query/engine/optimizer/cascades.md) | Cascades 优化器与框架契约 | 状态：当前设计。 |
| [query/engine/optimizer/ordered-probe-and-count-decorrelation.md](query/engine/optimizer/ordered-probe-and-count-decorrelation.md) | Ordered-probe join 与 count-left-join 去相关 | 状态：当前实现记录（2026-12-20，含小输入 scale guard，已移除 property-bounds sidecar）。 |
| [query/engine/optimizer/pattern-join.md](query/engine/optimizer/pattern-join.md) | Pattern Join Planner（设计未实现） | 状态：设计（未实现）。 |
| [query/engine/optimizer/physical-properties.md](query/engine/optimizer/physical-properties.md) | Physical properties / order propagation | 状态：当前设计（部分能力未实现）。 |
| [query/engine/optimizer/slots.md](query/engine/optimizer/slots.md) | Slot 身份与归属契约 | 状态：当前设计。 |
| [query/engine/optimizer/statistics-cbo.md](query/engine/optimizer/statistics-cbo.md) | 统计信息与 Join CBO | 状态：设计（分阶段实现）。 |
| [query/engine/query-engine-design.md](query/engine/query-engine-design.md) | 查询引擎设计 | 状态：当前设计。 |
| [query/syntax/ast-reference.md](query/syntax/ast-reference.md) | AST 节点参考 | 状态：当前设计。 |
| [query/syntax/cypher-parser-design.md](query/syntax/cypher-parser-design.md) | Cypher Parser 设计 | 状态：当前设计。 |
| [query/syntax/cypher-syntax.md](query/syntax/cypher-syntax.md) | Cypher 语法参考 | 状态：当前设计。 |
| [reference/environment-variables.md](reference/environment-variables.md) | 环境变量参考 | 状态：当前。最后核验：2026-12-26，main `117c63b8`。 |
| [service/neo4j-bolt-protocol.md](service/neo4j-bolt-protocol.md) | Neo4j Bolt 协议支持设计 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [service/rpc-service.md](service/rpc-service.md) | RPC 服务层设计 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [service/thrift-thread-model.md](service/thrift-thread-model.md) | Thrift 线程模型：计算 / 网络 / 存储 IO 分离 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [service/web-console.md](service/web-console.md) | 内嵌 Web Console | 当前实现状态：内嵌 HTTP 资产 + Bolt-over-WebSocket 控制台。 |
| [storage/ddl.md](storage/ddl.md) | DDL（数据定义语言）设计 | **当前实现状态**：`ISyncGraphDataStore` 已实现 `dropLabel`/`dropEdgeLabel` 的**物理清理 + 删表**：先通过 `label_fwd`/`etype` 枚举受影响的顶点或边，删除 `vertex_data` / `edge_index` 中对应记录，再 drop per-label 表。handler 层尚未暴露这些操作。列操作（增/删/改）均未实现。 |
| [storage/index_design.md](storage/index_design.md) | 二级索引设计 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [storage/interfaces.md](storage/interfaces.md) | 接口设计 | 状态：当前（接口摘要）。最后核验：2026-12-13，main `07c82af9`。 |
| [storage/kv-encoding.md](storage/kv-encoding.md) | KV 编码设计 | 状态：当前。最后核验：2026-12-17，main `f46e6184` + PR #398。 |
| [storage/metadata-service-design.md](storage/metadata-service-design.md) | 元数据服务设计 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [storage/multi-graph.md](storage/multi-graph.md) | 多图支持设计 | **状态**：已实现。支持在同一个 eugraph-server 进程中创建和管理多个图。 |
| [storage/online-index-build-design.md](storage/online-index-build-design.md) | 在线索引构建 v2 设计（基于 main 重做：后台构建 + 变更表 + 构建闸门） | 状态：**已实现（as-built）**；PR #322 合并，main `07c82af9`。本文保留 v2 设计/协议， |
| [storage/online-index-build-test-plan.md](storage/online-index-build-test-plan.md) | 在线索引构建 v2 测试计划（判据先行） | 状态：**已落地为测试契约**（在线索引构建 v2，PR #322）。 |
| [storage/session-cursor-pool-design.md](storage/session-cursor-pool-design.md) | 会话 / 游标 / 连接 / 事务的归属设计（定稿） | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [tests/bolt-driver-integration-notes.md](tests/bolt-driver-integration-notes.md) | Bolt 驱动集成测试：设施说明与已知缺陷排查记录 | 状态：当前测试设施 + 历史排查记录。最后核验：2026-12-13，main `07c82af9`。 |
| [tests/tck-guide.md](tests/tck-guide.md) | TCK 测试执行指南 | 状态：当前。最后核验：2026-12-13，main `07c82af9`。 |
| [tests/tck-results.md](tests/tck-results.md) | TCK 结果 | 状态：生成/参考。最后核验：2026-12-13，main `07c82af9`。 |
