# 查询引擎文档

> 状态：当前。最后核验：2026-12-13，main `07c82af9`。
> 上级导航：[docs/README.md](../../README.md) · [query/README.md](../README.md)

查询引擎文档按“总览 / 执行 / 优化器 / 算子 / EXPLAIN”分组。**当前**文档描述 main 上的实现；
历史设计/一次性排查已从仓库移除，详细推导可查 Git 历史与相关 PR。

## 入口

| 文档 | 内容 |
|---|---|
| [query-engine-design.md](query-engine-design.md) | 查询引擎总览：Catalog、类型、函数、BoundExpression、DataChunk、执行流水线 |
| [module-responsibilities.md](module-responsibilities.md) | parser/binder/optimizer/physical/storage/explain 的职责边界与归属判断 |
| [execution/README.md](execution/README.md) | Pull-based 执行、PROFILE、事务、错误、时间、表达式求值 |
| [optimizer/README.md](optimizer/README.md) | Cascades、CBO、physical properties、slot、pattern join、roadmap |
| [operators/README.md](operators/README.md) | Expand、ProjectionExtract、TopN、VLE、IndexProbe、DynamicIndexJoin 等 |
| [explain/explain.md](explain/explain.md) | EXPLAIN 计划树与语义元信息 |
| [../known-defects-todo.md](../known-defects-todo.md) | 当前已知缺陷/风险 |

## 约定

- “当前”文档必须与 main 行为一致；接口/计划形状变化时同 PR 更新。
- “设计（未实现）”文档在标题下注明状态和前置条件；实现后并入对应主题或归档到 Git 历史。
- 一个主题只保留一个当前入口；历史 PR 记录不再作为 docs 文件维护。
