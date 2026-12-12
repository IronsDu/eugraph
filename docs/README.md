# EuGraph 文档导航

> 本文档为 EuGraph 项目的知识入口，按任务类型路由到对应文档。

## 项目概述

- **定位**：分布式图数据库，支持 Cypher 查询语言
- **语言**：C++20
- **存储引擎**：WiredTiger
- **协程库**：folly
- **RPC 框架**：fbthrift

## 请求处理流程

```
Shell/Client（src/program/shell/）
  → fbthrift RPC（src/program/server/，EuGraphHandler）
    → QueryExecutor（src/query/executor/）：编排全流程
      → CypherQueryParser（src/query/parser/）：字符串 → AST
      → Binder（src/query/planner/）：AST → BoundStatement（语义绑定，符号解析，类型推断）
      → QueryOptimizer（src/query/optimizer/）：Cascades 逻辑优化（Filter 下推等）
      → ColumnResolver（src/query/planner/）：BoundVariableRef → BoundColumnRef（名称→列索引）
      → PhysicalPlanner（src/query/physical_plan/）：BoundLogicalPlan → PhysicalPlan
      → 协程执行器（Pull-based 火山模型，1024 行/批）
        → 物理算子 → AsyncGraphDataStore（src/storage/data/）
          → IoScheduler（src/storage/io_scheduler.hpp）→ SyncGraphDataStore（src/storage/data/）
            → WiredTiger
  ← 结果通过 AsyncGenerator<Row> 流式返回
```

DDL 操作（CREATE GRAPH / DROP LABEL 等）由 `EuGraphHandler` 直接协调元数据服务，不经过查询引擎。

## 模块职责速查

| 模块 | 职责 | 关键类/接口 | 源码 | 设计文档 |
|------|------|-----------|------|---------|
| 类型系统 | 基础类型定义 | `VertexId`, `EdgeId`, `Properties`, `PropertyValue`, `IndexState` | `src/common/types/` | [architecture/type-definitions.md] |
| Sync 数据存储 | WiredTiger 同步 CRUD，物理表管理，事务 | `ISyncGraphDataStore`, `SyncGraphDataStore` | `src/storage/data/` | [storage/interfaces.md] |
| Async 数据存储 | 协程包装，IO 线程池调度 | `IAsyncGraphDataStore`, `AsyncGraphDataStore` | `src/storage/data/` | [storage/interfaces.md] |
| **会话 / 游标 / 事务归属** | **显式所有权**：连接归 `WtConnectionStore`、事务归 `GraphSession`、池拥有会话 + 非拥有 `SessionLease`、cursor 归 `CursorProvider`（move-only `CursorHandle`，打开失败可见）、`StickyError` + `TxnErrorClass`（失败禁止提交、Busy 不毒化、**无 TLS / 无 cursor 池**）；含多副本就绪性决策（暂缓） | `WtConnectionStore`, `SessionPool`, `SessionLease`, `GraphSession`, `TxnController`, `CursorProvider`, `CursorHandle` | `src/storage/session/`, `src/storage/wt_connection_store.hpp`, `src/storage/wt_error.hpp` | [storage/session-cursor-pool-design.md](storage/session-cursor-pool-design.md) |
| Sync 元数据存储 | 元数据 KV 持久化（连接归 `WtConnectionStore`） | `ISyncGraphMetaStore`, `SyncGraphMetaStore` | `src/storage/meta/` | [storage/interfaces.md], [storage/metadata-service-design.md] |
| Async 元数据服务 | Label/EdgeLabel/索引管理、ID 分配、GraphSchema | `IAsyncGraphMetaStore`, `AsyncGraphMetaStore`, `GraphSchema` | `src/storage/meta/`, `src/common/schema/graph_schema.hpp` | [storage/metadata-service-design.md] |
| KV 编解码 | Key/Value 序列化（多表 WT，无前缀字节） | `KeyCodec`, `ValueCodec`, `IndexKeyCodec` | `src/storage/kv/` | [storage/kv-encoding.md] |
| IO 调度器 | IO 线程池封装，协程调度 | `IoScheduler` | `src/storage/io_scheduler.hpp` | [architecture/system-architecture.md] |
| 存储原语 / Schema DDL | 表级 KV、统一 `scanRange`、单连接 DDL 序列（锁 + 失败清理） | `wt::table_*`, `SchemaDdl` | `src/storage/wt_table_ops.hpp`, `src/storage/schema_ddl.hpp` | [storage/session-cursor-pool-design.md](storage/session-cursor-pool-design.md) |
| 线程基础设施 | NUMA 拓扑发现与线程绑节点（可选，默认关闭） | `NumaTopology`, `NumaThreadFactory` | `src/common/thread/` | [architecture/system-architecture.md] |
| Cypher 解析器 | ANTLR4 语法，Parse Tree → AST | `CypherQueryParser`, `AstBuilder` | `src/query/parser/` | [query/syntax/cypher-parser-design.md] |
| 语义绑定 | AST → `BoundStatement`（符号解析，类型推断） | `Binder`, `BoundLogicalOperator`, `ColumnResolver` | `src/query/planner/`, `src/query/planner/binder/` | [query/engine/query-engine-design.md] |
| 逻辑优化 | Cascades 框架逻辑优化（Filter 下推等） | `QueryOptimizer`, `Memo`, `OptRule`, `TaskQueue` | `src/query/optimizer/` | [query/optimizer/cascades-optimizer.md] |
| 物理计划 | BoundLogicalPlan → 物理算子（ID 解析、存储引用绑定、索引扫描优化） | `PhysicalPlanner`, `PhysicalOperator` | `src/query/physical_plan/` | [query/engine/query-engine-design.md] |
| 表达式求值 | 向量化表达式求值 | `VectorizedEvaluator` | `src/query/evaluator/` | [query/engine/query-engine-design.md] |
| 数据容器 | 列存数据块、运行时值类型 | `DataChunk`, `Column`, `Value` | `src/query/dataset/` | [query/engine/query-engine-design.md] |
| 查询执行器 | 协程管道执行，事务管理 | `QueryExecutor` | `src/query/executor/` | [query/engine/query-engine-design.md], [query/engine/execution-model.md] |
| RPC 服务 | fbthrift 服务端，DDL 协调，流式 DML，图管理 | `EuGraphHandler` | `src/program/server/` | [service/rpc-service.md] |
| Web Console | 内嵌 HTTP 资产、`/api/info`、Bolt-over-WS 控制台 | `WebConsoleServer`, `WebRouter` | `src/service/web/` | [service/web-console.md](service/web-console.md) |
| Shell | 交互式 REPL（RPC 连接 server，图切换） | `ShellRepl`, `EuGraphRpcClient` | `src/program/shell/` | [program/design/server-shell-design.md] |
| Catalog | 全局图目录（WT 独立数据库） | `CatalogStore` | `src/storage/catalog/` | [storage/multi-graph.md] |
| 图管理器 | 多图生命周期、连接管理 | `GraphManager` | `src/graph/graph_manager.hpp` | [storage/multi-graph.md] |
| Thrift IDL | RPC 接口定义 | - | `proto/eugraph.thrift` | [service/rpc-service.md] |
| Thrift 格式化 | ResultValue/PropertyType 格式化（Shell + TCK 共用） | `formatResultValue`, `propertyTypeToString` | `src/service/thrift/` | — |

## 任务路由

| 任务类型 | 先读文档 | 关键源码 |
|---------|---------|---------|
| 添加/修改 Cypher 语法 | [query/syntax/cypher-syntax.md], [query/syntax/cypher-parser-design.md], [query/engine/query-engine-design.md] | `src/query/parser/`, `planner/` |
| 添加查询算子 | [query/engine/query-engine-design.md] | `src/query/physical_plan/`, `executor/` |
| Expand 输出行预算 / 执行层 chunk 预算（#354） | [query/engine/expand-output-budget.md](query/engine/expand-output-budget.md) | `src/query/physical_plan/operator/expand_physical_op.*`, `src/common/config/env_vars.hpp` |
| ORDER BY + LIMIT / Top-N 算子 / 排序物化边界 | [query/engine/topn-operator.md](query/engine/topn-operator.md) | `src/query/optimizer/extraction/materialization_boundary.cpp`, `src/query/physical_plan/operator/topn_physical_op.*`, `src/query/physical_plan/planner/plan_projection_operators.cpp` |
| Physical properties / order propagation（P8.3/P16，Cascades winner/InputReqdProp） | [query/engine/physical-properties.md](query/engine/physical-properties.md) | `src/query/optimizer/framework/{cbo,memo,task,physical_expr}.hpp`, `src/query/optimizer/analysis/order_analysis.*` |
| Index-ordered scan / 流式有序扫描（索引顺序满足 ORDER BY） | [query/engine/index-ordered-scan.md](query/engine/index-ordered-scan.md) | `src/query/optimizer/framework/memo.cpp`, `src/query/optimizer/framework/chosen_plan.hpp`, `src/query/physical_plan/planner/plan_projection_operators.cpp` |
| 实现 PROFILE / 查询诊断 | [query/engine/profile-design.md] | `src/query/physical_plan/`, `src/query/executor/`, `src/service/bolt/` |
| 添加优化规则 | [query/optimizer/cascades-optimizer.md] | `src/query/optimizer/` |
| 继续 optimizer 待办（slot ownership / enforcer / 统计 / 规则化） | [query/engine/optimizer-next-steps.md](query/engine/optimizer-next-steps.md) §3 + §5, [query/engine/module-responsibilities.md](query/engine/module-responsibilities.md), [query/engine/user-slot-ownership-design.md](query/engine/user-slot-ownership-design.md)（P1.1 设计） | `src/query/optimizer/`, `src/query/physical_plan/` |
| 修改 shadowed-name slot 身份 / PE·VLE 布局 / index-anchored OR split（c12） | [query/engine/shadowed-name-slot-identity-design.md](query/engine/shadowed-name-slot-identity-design.md), [query/engine/pattern-join-planner-design.md](query/engine/pattern-join-planner-design.md) §4.4, [query/engine/late-materialization-design.md](query/engine/late-materialization-design.md) | `src/query/optimizer/`, `src/query/lowering/`, `src/query/physical_plan/planner/` |
| VLE 方向/锚点规则化（CBO 候选、反向遍历、canonical 输出列序） | [query/engine/varlen-direction-cbo-design.md](query/engine/varlen-direction-cbo-design.md) | `src/query/optimizer/analysis/varlen_direction.*`, `src/query/optimizer/rules/logical/generate_reverse_varlen.*`, `src/query/optimizer/framework/log_prop.cpp`, `src/query/physical_plan/planner/plan_expand_operators.cpp` |
| 回溯 physical planner 越界决策及归位记录 | [query/engine/physical-planner-residue-audit.md](query/engine/physical-planner-residue-audit.md)（审计已完成）, [query/engine/index-probe-operator.md](query/engine/index-probe-operator.md) | `src/query/optimizer/rules/` |
| 添加/修改函数（标量/聚合） | [query/engine/query-engine-design.md], [query/engine/aggregate-typed-execution-design.md](query/engine/aggregate-typed-execution-design.md) | `src/query/function/`, `binder/` |
| 修改 KV 存储编码 | [storage/kv-encoding.md] | `src/storage/kv/` |
| 强/弱混合模式（属性归属、多标签差异、弱空间、`::`、索引、`properties`/`keys`） | [features/strong-weak-hybrid.md](features/strong-weak-hybrid.md) | `src/query/physical_plan/operator/create_node_physical_op.cpp`, `set_physical_op.cpp`, `merge_physical_op.cpp`, `remove_physical_op.cpp` |
| 顶点标签/属性/邻接存储（vertex_data） | [storage/kv-encoding.md](storage/kv-encoding.md) | `src/storage/kv/key_codec.*`, `src/storage/data/sync_graph_data_store.*` |
| Expand 目标标签过滤优化 | [query/expand-label-filter-optimization.md](query/expand-label-filter-optimization.md) | `src/query/physical_plan/operator/expand_physical_op.cpp` |
| Expand 目标属性谓词下推（Filter over Expand 的标量属性比较，正式方案） | [query/engine/expand-neighbor-predicate-pushdown-design.md](query/engine/expand-neighbor-predicate-pushdown-design.md) | `src/query/optimizer/analysis/`, `src/query/physical_plan/planner/`, `src/query/physical_plan/operator/` |
| PatternComprehension 锚点标签扫描 | [query/pattern-comprehension-anchor-label-scan.md](query/pattern-comprehension-anchor-label-scan.md) | `src/query/planner/binder/bind_match.cpp` |
| 表达式求值不应发起 IO（属性读取收敛到算子） | [query/engine/expression-io-boundary.md](query/engine/expression-io-boundary.md) | `src/query/evaluator/`, `src/query/optimizer/extraction/projection_extraction.cpp` |
| LDBC c5/c9 计划分析 | [query/ldbc-c5-c9-plan-analysis.md](query/ldbc-c5-c9-plan-analysis.md) | `src/query/physical_plan/` |
| EXPLAIN 计划树 | [query/engine/explain-design.md](query/engine/explain-design.md) | `src/query/physical_plan/explain/` |
| LDBC 慢查询执行层优化（不改存储） | [benchmark/ldbc-storage-unchanged-optimization-plan.md](benchmark/ldbc-storage-unchanged-optimization-plan.md), [benchmark/ldbc-plan-quality-analysis.md](benchmark/ldbc-plan-quality-analysis.md) | `src/query/physical_plan/`, `src/query/planner/`, `src/storage/data/` |
| 添加 DDL 操作 | [storage/ddl.md], [storage/metadata-service-design.md], [storage/session-cursor-pool-design.md] | `src/storage/schema_ddl.*`, `src/storage/meta/`, `src/storage/data/` |
| 多图/图管理 | [storage/multi-graph.md] | `src/storage/catalog/`, `src/graph/graph_manager.hpp` |
| 修改类型系统 | [architecture/type-definitions.md], [storage/kv-encoding.md] | `src/common/types/` |
| 添加/修改 RPC 接口 | [service/rpc-service.md] | `proto/eugraph.thrift`, `src/program/server/` |
| Neo4j Bolt 协议支持 | [service/neo4j-bolt-protocol.md] | `src/service/bolt/`, `src/service/graph_service.*` |
| 修改 Web Console / 前端资产 | [service/web-console.md](service/web-console.md) | `src/service/web/`, `web/`, `scripts/build-web.sh` |
| Thrift/RPC 线程归属 | [service/thrift-thread-model.md](service/thrift-thread-model.md) | `src/service/thrift/eugraph_handler.*`, `src/service/query_stream_hop.hpp` |
| 修改 Shell 交互 | [program/design/server-shell-design.md] | `src/program/shell/` |
| 添加二级索引 | [storage/index_design.md], [storage/kv-encoding.md] | `src/storage/` |
| 在线索引构建 / 构建期写入 / 索引生命周期 | [storage/online-index-build-design.md](storage/online-index-build-design.md), [storage/index_design.md] | `src/storage/index/`, `src/query/executor/`, `src/storage/meta/` |
| 数据导入/CSV 加载 | [program/usage/loader.md], [program/design/loader-design.md] | `src/program/loader/` |
| 主键/外部键引用（loader 主键化） | [program/design/loader-design.md] | `src/program/loader/`, `proto/eugraph.thrift`, `src/storage/data/` |
| 事务/MVCC | [query/engine/transaction-model.md], [storage/interfaces.md], [storage/session-cursor-pool-design.md] | `src/storage/` |
| 执行模型/协程/流式 | [query/engine/execution-model.md], [query/engine/query-engine-design.md] | `src/storage/io_scheduler.hpp`, `executor/` |
| 表达式求值/懒加载属性 | [query/engine/evaluator-prefetch-design.md](query/engine/evaluator-prefetch-design.md) | `src/query/evaluator/`, `src/query/physical_plan/operator/` |
| 表达式临时对象/分配优化 | [query/engine/evaluator-scratch-reuse-design.md](query/engine/evaluator-scratch-reuse-design.md) | `src/query/evaluator/`, `src/query/dataset/data_chunk.hpp` |
| 性能剖析 / 指标与 trace | [debugging/metrics-and-tracing.md] | `src/query/physical_plan/`, `src/query/executor/`, `src/storage/data/async_graph_data_store.hpp` |
| 元数据/Schema 管理 | [storage/metadata-service-design.md] | `src/storage/meta/`, `src/common/schema/graph_schema.hpp` |
| 表达式求值相关 | [query/syntax/cypher-syntax.md], [query/engine/query-engine-design.md] | `executor/vectorized_evaluator.cpp`, `binder/` |
| 时间类型/时间运算语义 | [query/engine/temporal-semantics.md] | `src/common/types/temporal_value.*`, `function/scalar/temporal_functions.hpp` |
| 查询错误分类/状态码 | [query/engine/error-model.md] | `src/common/types/query_error.*`, `src/service/bolt/bolt_session.cpp` |

## 构建与运行

| 文档 | 说明 |
|------|------|
| [构建指南](build/build-guide.md) | 前置条件、CMake Presets、ASan/UBSan 构建、测试、代码格式化 |
| [依赖版本](build/dependency-versions.md) | vcpkg baseline、直接依赖版本、libunwind overlay 与 CI ccache 滚动策略 |
| [Server 使用](program/usage/server.md) | eugraph-server 启动参数与典型流程 |
| [Shell 使用](program/usage/shell.md) | eugraph-shell 启动参数、命令列表、交互示例 |
| [CSV Loader 使用](program/usage/loader.md) | LDBC SNB 格式导入、schema 推断、批量 RPC 插入 |

## 性能测试

| 文档 | 说明 |
|------|------|
| [LDBC c5/c9/c14 neo4j 计划对比](query/ldbc-neo4j-plan-comparison.md) | PROFILE 形状/dbHits、eugraph 对应计划与下一步优化方向 |
| [索引方向（ASC/DESC）设计](query/engine/index-direction-design.md) | 逐 accessor ASC/DESC、混合复合索引、方向感知 key 编码/扫描；单 PR 索引范围；不做兼容/迁移、重导 SF1/SF0.1；CBO/order 与 c9 后续阶段 |
| [c9 order-driven early stop 设计](query/engine/c9-order-driven-design.md) | c9 的 916k 边扫描替代：有序 Message.creationDate 索引 + friend lookup + streaming TopN/早停；Phase 0 数据（110 条 message 覆盖 top20）、P8 DESC/复合 order 前置、CBO rule+cost、物理 lookup/取消、验收与回退 |
| [LDBC 计划质量与剩余瓶颈](benchmark/ldbc-plan-quality-analysis.md) | c5/c6/c9/c14 的 EuGraph vs neo4j 逐算子 rows/dbHits 对照：计划形状是否一致、标签扫描/per-edge seek/PC 冗余的实测成本与优先级 |
| [LDBC SNB SF1 对比测试](benchmark/ldbc-snb-sf1-comparison.md) | EuGraph vs Neo4j SF1 同源数据同机 A/B（3,181,724 顶点，10 轮 + 3 warmup）：21 条读查询与汇总；c6 9.12× 更快；c10 542→269 ms（5.58×→2.47×）、c14 1099→775 ms（3.89×→2.57×）仍为主要缺口；含 c1 SF1 数据差异说明 |
| [LDBC SNB SF0.1 对比测试](benchmark/ldbc-snb-sf0.1-comparison.md) | EuGraph vs Neo4j 同源数据同机交错 A/B 耗时对比（最新 2026-11-08 稳态基准）、21/21 结果一致性验证（`scripts/verify_ldbc_results.py`）、并发 QPS（`scripts/bench_bolt_qps.py`）、慢查询与能力缺口、复现命令（`scripts/bench_ldbc_ab.py`）；§5 记录 2026-11-03/11-04 的存储/算子/evaluator 改动归因与下一步 |
| [同步扫描回调设计](storage/scan-callback-design.md) | `std::function` → `folly::FunctionRef` 的同步 callback 边界、生命周期契约与不变量 |
| [存储结构不变前提下的 LDBC 执行层优化计划](benchmark/ldbc-storage-unchanged-optimization-plan.md) | 不改 KV 布局、不加二级索引（与 neo4j 公平对比）前提下，c14/c5/c10/c6/c12 的可执行优化、预期收益、风险与验证判据 |
| [双调度器 hop 并发吞吐](benchmark/scheduler-hop-throughput.md) | 两个单 worker executor 下 compute→IO→compute 的吞吐/延迟曲线，区分并发流水线与 batch 摊薄 |
| [Storage 操作成本](benchmark/storage-operation-costs.md) | WT `search`/`search_near` 与 IO dispatch 的单次成本、语句级计数与归因方法 |
| [Value 拷贝审计](query/engine/value-copy-audit.md) | 查询热路径中不必要的 Value 物化、统一 cell 访问入口、仍必须拥有的拷贝清单与后续候选 |
| [Aggregate typed execution 设计](query/engine/aggregate-typed-execution-design.md) | 聚合参数 chunk 级 typed 列视图、函数指针回调、null/count(*)/DISTINCT 不变量与 DuckDB 对照 |
| [模块职责与代码归属](query/engine/module-responsibilities.md) | parser/binder/optimizer/physical/storage/explain 的职责边界、判断问题与近期反例 |
| [Optimizer 架构与 Columbia 迁移](query/engine/optimizer-architecture.md) | binder/analysis/passes/rules/extraction/framework 分层、规则扩展点、Columbia 已迁移项与剩余缺口 |
| [Dynamic IndexJoin 单次 Source 消费](query/engine/dynamic-index-join-shared-source.md) | 动态 key 路径从 ReexecuteSource 改为单算子一次消费；含内存预算与后续磁盘 spill 路线 |
| [EXPLAIN 语义元信息](query/engine/explain-semantic-metadata.md) | SlotSemantics + PEPlan + Catalog 驱动的 EXPLAIN 渲染、LDBC 前后对比、回退与扩展方式 |
| [Correlated EXISTS probe](query/engine/correlated-exists-probe.md) | EXISTS 存在性探测：analysis/rule/descriptor/lowering 分层、守卫、成本与 SF1 证据 | `src/query/optimizer/analysis/exists_probe.*`, `src/query/optimizer/rules/physical/`, `src/query/physical_plan/operator/semi_join_physical_op.*` |
| [Optimizer / Access Path 后续规划](query/engine/optimizer-next-steps.md) | 2026-12-02 待办：R12-1/R12-2 已完成，当前 R12-3（lowering 落点 + Q2 宽度）；§3 含 P7 Q1 后续性能与 Q2 计划宽度归属，§3.1 是 R12 拆分顺序，§5 是新会话入口 |
| [Extraction lowering 落点设计（R12-3）](query/engine/extraction-lowering-placement-design.md) | `slot_lowering` 移出 optimizer 的落点对比（physical_plan/lowering vs 新建 query/lowering）、职责划分、迁移步骤、Q2 宽度后续方案与验收 |
| [PatternComprehensionApply batching](query/engine/pattern-comprehension-batching.md) | 相关子计划按 batch key 分组、一次执行并分发列表；c10 sf0.1 41→20ms，existence-only 回退逐行 |
| [Pattern comprehension shared-prefix fork 设计](query/engine/pattern-comprehension-shared-prefix-design.md) | c14 规则化：把两个 PC 的共享前缀延长到端点 Filter/target 之后，optimizer 候选 + fork IR + physical lowering；模块边界、等价性守卫、验收与实施顺序 |
| [Late materialization 设计](query/engine/late-materialization-design.md) | 输出/LIMIT 延迟物化；whole-object 需求规则（含 `collect` 列表仅 size/pattern 消费时保持拓扑阶段） |
| [相关端点：绑定目的端与集合探针](query/engine/correlated-endpoint-set-probe.md) | c10 sf1 490→366ms：把 `id(dst)=id(saved)` 折进 Expand、批量精确 seek、按批物化目的端邻接做成员判定；预算回退与语义不变量 |
| [c6 tag-anchored join reorder](query/engine/tag-anchored-c6-join-reorder.md) | 受基数门控的 c6 专用 join 重排：knownTag 锚点驱动 pattern，sf1 2.1s → 56ms；规则位置、守卫与 A/B |
| [固定路径 count 融合](query/engine/path-count-fusion.md) | 末跳 Expand 不物化行，用 outdegree + 关系唯一性修正直接计数；范围、证明与验证 |
| [Evaluator 临时对象复用设计](query/engine/evaluator-scratch-reuse-design.md) | 表达式求值的 scratch/temp column 复用、typed copy、list comprehension/quantifier/reduce 单行 chunk 复用与分配热点 |
| [查询值拷贝性能剖析](benchmark/query-value-copy-profiling.md) | 定位 complex-10 的真实瓶颈（值拷贝而非 VLE/推导本身）、消除深拷贝的四处改动与交替顺序 A/B 判据 |
| [查询性能排查与优化笔记](benchmark/query-performance-optimization-notes.md) | complex-3 复盘：GDB 协程采样方法、逐行重复物化/空查询的检查清单、neo4j 计划对照、存储布局级后续优化思路 |
| [列表推导内模式推导：发现与待修缺陷](query/deferred-pattern-comprehension-findings.md) | complex-10 的根因证据、被证伪的方向、探针规范与验收口径 |
| [模式推导缺陷排查经验](query/comprehension-defect-debugging-notes.md) | 十一轮排查的复盘：为何反复走错、哪三个动作最终定位到根因、可复用的检查清单 |
| [已知缺陷待办](query/known-defects-todo.md) | 排查中顺带确认、与 complex-10 无关的既有缺陷（反向模式、类型硬编码、列集合冲突、loader 越界、测量陷阱） |


## 格式化
运行 `./scripts/check-format.sh --fix` 可自动格式化所有源码（`.cpp/.h/.hpp`），检查用 `./scripts/check-format.sh`。

## 架构与设计

| 文档 | 说明 |
|------|------|
| [系统架构](architecture/system-architecture.md) | 分层架构、sync/async 分离、线程模型、IoScheduler |
| [数据模型](architecture/data-model.md) | Vertex/Edge 概念、Label/EdgeLabel 映射、属性模型、PK、运行时类型 |
| [类型定义](architecture/type-definitions.md) | C++ 核心类型（ID、属性值、LabelDef/EdgeLabelDef、运行时类型） |

## 存储引擎

| 文档 | 说明 |
|------|------|
| [KV 编码](storage/kv-encoding.md) | WT 多表架构、vertex_data 标签/属性/邻接编码、Key/Value 编码格式、二级索引编码 |
| [接口设计](storage/interfaces.md) | sync/async 分离接口 |
| [元数据服务](storage/metadata-service-design.md) | AsyncGraphMetaStore、GraphSchema、索引元数据、batch ID 分配 |
| [二级索引](storage/index_design.md) | B-tree 索引、IndexKeyCodec、状态机、IndexScan 优化 |
| [在线索引构建 v2](storage/online-index-build-design.md) | 后台构建 + 变更表 + 准入闸门：运行时注册表、**状态流转（as-built）**、模块/依赖、最终化协议、崩溃/关图/DROP、可观测、兼容性 |
| [在线索引构建 v2 测试计划](storage/online-index-build-test-plan.md) | P0–P4 用例矩阵：fail-first 判据、确定性钩子、全表扫 oracle、chaos harness、执行矩阵 |
| [DDL 设计](storage/ddl.md) | 删除标签类型、删除关系类型、列的增删改（设计规划） |
| [多图支持](storage/multi-graph.md) | 多图隔离存储、Catalog、GraphManager、Shell 图切换 |

## 查询引擎

### 语法解析

| 文档 | 说明 |
|------|------|
| [Cypher 语法参考](query/syntax/cypher-syntax.md) | 支持的 Cypher 语法边界（子句、表达式、聚合、索引 DDL） |
| [AST 参考](query/syntax/ast-reference.md) | AST 节点层次与类型速查 |
| [Cypher 解析器](query/syntax/cypher-parser-design.md) | ANTLR4 集成、AST 构建策略、设计决策 |
| [统计与 Join CBO](query/engine/statistics-and-join-cbo-design.md) | stats journal/并发合并、Cascades HashJoin/IndexJoin 候选、性能验证协议 |

### 执行引擎

| 文档 | 说明 |
|------|------|
| [查询引擎](query/engine/query-engine-design.md) | 逻辑计划、物理计划、Catalog、FunctionRegistry、BoundExpression、DataChunk、向量化求值 |
| [表达式求值 Benchmarks](query/engine/evaluator-benchmarks.md) | google benchmark 基线、优化前后对比与运行方法 |
| [执行模型](query/engine/execution-model.md) | Pull-based 火山模型、协程调度、IO/Compute 分离、流式执行、关键不变量 |
| [PROFILE 设计](query/engine/profile-design.md) | `PROFILE` 语法/执行/结果摘要，Bolt/Thrift 输出，算子级 dbHits/ioDispatches/prefetch 等 EuGraph 指标（Bolt + Web + Thrift/shell 已实现） |
| [表达式求值 Prefetch 设计](query/engine/evaluator-prefetch-design.md) | 求值器不再做 IO：算子边界 prefetch、裸顶点批量加载、startNode/endNode dry pass、missingPrefetchCount |
| [事务模型](query/engine/transaction-model.md) | 事务生命周期、snapshot isolation、流式事务、批量操作事务 |
| [时间语义（对齐 neo4j）](query/engine/temporal-semantics.md) | 月末夹取、duration.between 的月/天拆分、时区比较、epoch 基准、date - date 扩展与验证方式 |
| [查询错误模型](query/engine/error-model.md) | 错误分类 → Neo4j 状态码、消息契约、整数溢出/除零与 map 参数校验、与 neo4j 的差异清单 |
| [ProjectionExtract 按需属性物化设计](query/engine/projection-extract-design.md) | 需求驱动的属性物化：SlotId 系统、六阶段管线、PEPlan、ColumnSpec |
| [延迟目标标签判定设计](query/engine/deferred-label-filter-design.md) | Expand 的 dst label filter 延迟到 PE 物化时过滤：标签+属性同一前缀扫描、PE 行压缩、planner 门控；目标 c9/c6 的 286k/135k 行标签扫描 |
| [SlotId 架构设计](query/engine/slot-id-design.md) | 全局唯一槽位标识符：动机、设计决策、物理布局映射、内部/用户槽位分区 |
| [用户 Slot 归属设计（P1.1）](query/engine/user-slot-ownership-design.md) | alias slot 由 binder 一次定稿、规则只继承、lowering 只读 + 校验；`next()`/`nextInternal()` 不变量与 S1–S4 迁移步骤 |
| [CrossProduct 相关变量等值约束](query/engine/cross-product-correlation.md) | WITH 后独立 MATCH / 多 pattern 同名变量的独立作用域绑定与实体 ID 等值约束设计 |
| [Pattern 作用域与 Join 等值约束](query/engine/pattern-scope-join-design.md) | 剩余 TCK 失败的模块化设计：合法性前置分析、统一 Join 等值、OPTIONAL 关联、varlen 列表与标签顺序 |
| [Pattern Join Planner 与作用域 Slot 重构](query/engine/pattern-join-planner-design.md) | v4 重构方案：统一 pattern join 模型、ScopedSlotResolver、BoundEdgeFilter、LabelOrderContext |
| [剩余 TCK 失败修复设计](query/engine/remaining-tck-fixes-design.md) | v5 后收尾：两段 MATCH 路径唯一性、混合 OR pattern predicate 的根因与修复方案 |
| [物理算子审计](query/engine/physical-operator-audit.md) | 拓扑/语义类型分离的设计推理、PE 收敛历程、未落地方向（列裁剪、CBO） |

### 逻辑优化器

| 文档 | 说明 |
|------|------|
| [Cascades 优化器](query/optimizer/cascades-optimizer.md) | Memo、GroupExpr、Task 驱动优化、规则系统、FilterPushdown |
| [Columbia 对齐改造路线图](query/optimizer/columbia-alignment-roadmap.md) | 与 Columbia 参考实现逐项差异、修复进度与验证用例 |

## RPC 服务

| 文档 | 说明 |
|------|------|
| [RPC 服务层](service/rpc-service.md) | fbthrift Handler、流式执行协议、Value/Thrift 转换、RPC 客户端 |
| [Thrift 线程模型](service/thrift-thread-model.md) | 网络 IO / 计算 / 存储 IO 三池分离；async_tm 全量覆盖、回包投回连接 EB、fbthrift WriteBatcher 停顿与测试 |
| [Neo4j Bolt 协议](service/neo4j-bolt-protocol.md) | Bolt v5.1 协议支持、PackStream 编解码、Neo4j 驱动兼容 |

## 可执行程序

### 使用文档

| 文档 | 说明 |
|------|------|
| [Server 使用](program/usage/server.md) | 启动参数与典型流程 |
| [Shell 使用](program/usage/shell.md) | 启动参数、命令、交互示例 |
| [Loader 使用](program/usage/loader.md) | CSV 数据格式、启动参数、目标图（`--graph`）、装载前后语句、进度显示 |

### 设计文档

| 文档 | 说明 |
|------|------|
| [Server + Shell 设计](program/design/server-shell-design.md) | 启动流程、双模式架构、Shell REPL 设计 |
| [Loader 设计](program/design/loader-design.md) | **权威版本**：schema 文件是唯一声明入口（顶层 `nodes` / `relationships`）；主键 = 普通 `UNIQUE` 索引、支持复合主键；Thrift 写协议去 VertexId；列类型/属性重命名/行级标签（多来源数组）/端点标签/分隔符/时间格式全部外部声明（后两者支持文件级覆盖）；**目标图 `--graph`（不存在则创建）**、**`before_load` / `after_load` 语句**（用 schema 声明装载后状态，如建索引）、**装载计划与原地刷新的进度条**；装载流程、服务端批量端点、错误处理；§12 记录当前限制 |

## 调试

| 文档 | 说明 |
|------|------|
| [调试笔记](debugging/debugging-notes.md) | 典型 bug 排查过程与经验总结 |
| [指标与诊断日志](debugging/metrics-and-tracing.md) | `EUGRAPH_OP_TRACE` / `EUGRAPH_IO_TRACE` / plan/pred/DPL debug 的开关、字段、归因语义与限制 |
| [环境变量参考](reference/environment-variables.md) | 运行期诊断/调优变量、默认值、读取点、开销与测试 harness 变量的统一总表 |

## 测试

| 文档 | 说明 |
|------|------|
| [TCK 测试执行指南](tests/tck-guide.md) | 构建与运行 openCypher TCK 兼容性测试 |
| [Bolt 驱动集成测试：设施与排查记录](tests/bolt-driver-integration-notes.md) | 三个官方驱动兼容性测试的设施约定（端口组/互斥/超时/日志保留/jar 探测）与一次完整根因链排查记录 |
| [TCK 测试结果报告](tests/tck-results.md) | 测试结果分类、失败原因分析、修复进度 |

## 流程与协作

| 文档 | 说明 |
|------|------|
| [AGENTS.md](../AGENTS.md) | **工作契约**：T0/T1/T2 风险分级、预授权、DoD、性能协议、验证阶梯、PR/Issue 自动化 |
| [eugraph-verify](../.agents/skills/eugraph-verify/SKILL.md) | 验证阶梯 L0–L3、构建/测试/TCK 子集选择、证据格式 |
| [eugraph-perf](../.agents/skills/eugraph-perf/SKILL.md) | 性能协议：反投机、通用优先、特化/缓存提案、方向受挫、同二进制 A/B |
| [eugraph-deliver](../.agents/skills/eugraph-deliver/SKILL.md) | 交付：自审、commit 折叠、push、PR 标题/描述/label、Issue、CI 状态 |
| [PR 模板](../.github/pull_request_template.md) | PR 必填项：概要/范围/证据/性能/兼容性/未验证 |
| [Issue 模板](../.github/ISSUE_TEMPLATE/) | bug / optimization / task 三种模板 |
