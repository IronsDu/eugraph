# 查询引擎文档

> 状态：当前。最后核验：2026-12-13，main `07c82af9`。
> 上级导航：[docs/README.md](../../README.md) · [query/README.md](../README.md)

查询引擎文档按“总览 / 执行 / 优化器 / 算子 / EXPLAIN”分组。**当前**文档描述 main 上的实现；
已完成的一次性设计、审计与排查记录在 [docs/archive](../../archive/README.md)，不作为入口。

## 入口

| 文档 | 内容 |
|---|---|
| [query-engine-design.md](query-engine-design.md) | 查询引擎总览：Catalog、类型、函数、BoundExpression、DataChunk、执行流水线 |
| [module-responsibilities.md](module-responsibilities.md) | parser/binder/optimizer/physical/storage/explain 的职责边界与归属判断 |
| [execution/README.md](execution/README.md) | Pull-based 执行、协程、PROFILE、事务、错误、时间、表达式求值 |
| [optimizer/README.md](optimizer/README.md) | Cascades、CBO、physical properties、slot 归属、pattern join、roadmap |
| [operators/README.md](operators/README.md) | Expand、ProjectionExtract、TopN、VLE、IndexProbe、DynamicIndexJoin 等算子 |
| [explain/explain-design.md](explain/explain-design.md) | EXPLAIN 计划树与语义元信息 |
| [../known-defects-todo.md](../known-defects-todo.md) | 当前已知缺陷/风险，不属于设计文档 |

## 约定

- “当前”文档必须与 main 行为一致；接口/计划形状变化时同 PR 更新。
- “设计（未实现）”文档在标题下注明状态和前置条件；实现后迁入对应主题或 archive。
- 完成的 per-PR 设计、评审记录、一次性 profile 记录统一放 [docs/archive](../../archive/README.md)，不进入主路由。
