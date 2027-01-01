# EuGraph 文档导航

> 状态：当前（导航）。最后核验：2026-12-13，main `07c82af9`。
> 这里是知识入口：先按任务路由到当前文档。历史设计/一次性排查不再作为
> docs 目录维护，需要时通过 Git 历史与相关 PR 查阅。

EuGraph 是一个单机图数据库：C++20 + WiredTiger，支持 openCypher、Bolt 协议和内置
[Web Console](service/web-console.md)；查询引擎采用 Cascades 优化器 + Pull-based 协程算子。

## 第一次来

1. 看 [architecture/system-architecture.md](architecture/system-architecture.md) 了解分层；
2. 按 [build/build-guide.md](build/build-guide.md) 构建；
3. 按 [program/usage/server.md](program/usage/server.md) 启动 server，用
   [program/usage/shell.md](program/usage/shell.md) 或 [Web Console](service/web-console.md) 连接；
4. 想看查询引擎内部，从 [query/engine/README.md](query/engine/README.md) 进入。

## 先读

| 场景 | 文档 |
|---|---|
| 构建、运行、测试 | [build/build-guide.md](build/build-guide.md)、[program/usage/server.md](program/usage/server.md)、[tests/tck-guide.md](tests/tck-guide.md) |
| 工作契约、风险分级、验证阶梯 | [AGENTS.md](../AGENTS.md)、[eugraph-verify](../.agents/skills/eugraph-verify/SKILL.md)、[eugraph-perf](../.agents/skills/eugraph-perf/SKILL.md) |
| 性能基线/测量口径 | [benchmark/README.md](benchmark/README.md) |

## 任务路由

| 任务 | 先读 | 关键源码 |
|---|---|---|
| 添加/修改 Cypher 语法 | [query/syntax/cypher-syntax.md](query/syntax/cypher-syntax.md)、[query/syntax/cypher-parser-design.md](query/syntax/cypher-parser-design.md) | `src/query/parser/`、`planner/` |
| Schema DDL（建标签/关系、加删属性） | [storage/ddl.md](storage/ddl.md)、[query/syntax/cypher-syntax.md](query/syntax/cypher-syntax.md) | `src/query/parser/`、`src/storage/meta/`、`src/query/executor/` |
| 添加查询算子 | [query/engine/README.md](query/engine/README.md)、[query/engine/query-engine-design.md](query/engine/query-engine-design.md) | `src/query/physical_plan/` |
| 优化器规则/CBO/属性/统计 | [query/engine/optimizer/README.md](query/engine/optimizer/README.md) | `src/query/optimizer/` |
| slot 身份/pattern join/PE 布局 | [query/engine/optimizer/slots.md](query/engine/optimizer/slots.md)、[pattern-join.md](query/engine/optimizer/pattern-join.md) | `src/query/optimizer/`、`src/query/lowering/` |
| ORDER BY + LIMIT / TopN / 排序 | [query/engine/operators/order-topn.md](query/engine/operators/order-topn.md)、[physical-properties.md](query/engine/optimizer/physical-properties.md) | `src/query/physical_plan/operator/topn_*` |
| Expand 预算/谓词/标签过滤 | [query/engine/operators/expand.md](query/engine/operators/expand.md) | `src/query/physical_plan/operator/expand_*` |
| VLE / IndexProbe / IndexJoin | [query/engine/operators/vle.md](query/engine/operators/vle.md)、[index-access.md](query/engine/operators/index-access.md)、[operators/README.md](query/engine/operators/README.md) | `src/query/optimizer/rules/`、`src/query/physical_plan/operator/` |
| PE / 延迟物化 / TopN 边界 | [query/engine/operators/projection.md](query/engine/operators/projection.md)、[query/engine/execution/explicit-property-load.md](query/engine/execution/explicit-property-load.md) | `src/query/physical_plan/planner/` |
| 内存预算 / Spill / OOM 治理 | [query/engine/execution/memory-and-spill.md](query/engine/execution/memory-and-spill.md) | `src/query/physical_plan/`、`src/query/executor/` |
| JSON 配置文件 / 服务配置 | [program/design/configuration.md](program/design/configuration.md) | `src/program/server/`、`src/common/config/` |
| 执行模型/协程/PROFILE/事务/错误 | [query/engine/execution/README.md](query/engine/execution/README.md) | `src/query/executor/`、`src/query/physical_plan/` |
| EXPLAIN 计划树 | [query/engine/explain/explain.md](query/engine/explain/explain.md) | `src/query/physical_plan/explain/` |
| KV 编码/存储接口/索引 | [storage/README.md](storage/README.md) | `src/storage/` |
| 在线索引构建 | [storage/online-index-build-design.md](storage/online-index-build-design.md) | `src/storage/index/` |
| 数据导入/CSV Loader | [program/usage/loader.md](program/usage/loader.md)、[program/design/loader-design.md](program/design/loader-design.md) | `src/program/loader/` |
| Bolt / RPC / Web Console / 线程归属 | [service/README.md](service/README.md) | `src/service/`、`src/program/server/` |
| 测试/TCK | [tests/README.md](tests/README.md) | `tests/`、`tests/tck/` |
| 诊断/trace/环境变量 | [debugging/metrics-and-tracing.md](debugging/metrics-and-tracing.md)、[reference/environment-variables.md](reference/environment-variables.md) | `src/common/config/env_vars.hpp` |
| 已知缺陷 | [development/known-defects.md](development/known-defects.md) | — |

## 文档地图

| 区域 | 入口 | 说明 |
|---|---|---|
| 架构 | [architecture/system-architecture.md](architecture/system-architecture.md) | 分层、sync/async、线程模型 |
| 查询 | [query/README.md](query/README.md) | syntax、engine |
| 查询引擎 | [query/engine/README.md](query/engine/README.md) | execution / optimizer / operators / explain |
| 存储 | [storage/README.md](storage/README.md) | KV、索引、在线构建、多图、会话 |
| Benchmark | [benchmark/README.md](benchmark/README.md) | 当前结果与测量方法 |
| 程序/服务 | [program/usage/server.md](program/usage/server.md)、[service/README.md](service/README.md) | server/shell/loader、RPC/Bolt/Web |
| 测试 | [tests/README.md](tests/README.md) | TCK、Bolt 驱动 |
| 构建/参考 | [build/build-guide.md](build/build-guide.md)、[reference/environment-variables.md](reference/environment-variables.md) | 构建、依赖、env |
| 开发跟踪 | [development/README.md](development/README.md) | 已知缺陷、优化器路线图 |

## 文档状态约定

- **当前**：描述 main 上的实现；接口/行为变化时同 PR 更新。
- **设计（未实现）**：写明前置条件/验收；实现后并入当前主题；历史记录通过 Git 历史/PR 查阅。
- 完整文档清单见 [INDEX.md](INDEX.md)（自动生成）。
- 每个目录的 `README.md` 是该目录的入口；新文档必须被某个目录 README 链接。
- 提交前可跑 `python3 scripts/check_docs.py --strict --write-index`：检查链接/失效代码路径/
  状态头，并生成 [INDEX.md](INDEX.md)。

## 请求处理流程（简）

```text
Shell/Client → Bolt/Thrift → QueryExecutor
  → Parser(AST) → Binder(BoundStatement) → Optimizer(Cascades/ChosenPlan)
  → PhysicalPlanner(lowering) → 协程算子 → AsyncGraphDataStore → WiredTiger
```

细节见 [query/engine/query-engine-design.md](query/engine/query-engine-design.md) 与
[query/engine/execution/execution-model.md](query/engine/execution/execution-model.md)。
