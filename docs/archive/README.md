# 归档文档

> 状态：历史。这里保留已完成/被取代的设计、审计与一次性排查记录，**不作为当前实现入口**。
> 当前文档见 [docs/README.md](../README.md)。

归档规则：

- 已完成的一次性 per-PR 设计（实现已并入当前主题文档）；
- 已被新设计取代的旧方案；
- 带绝对时间数字、只用于当时结论复盘的 benchmark/profile 分析；
- 排查过程记录，保留“试过什么/为什么失败/证据”，但不再维护当前性。

目录：

| 目录 | 内容 |
|---|---|
| [query/engine](query/engine/) | physical planner 审计、slot-id 早期设计、pattern comprehension batching/anchor sharing、TCK 修复设计、旧 anchor/join order 等 |
| [query/optimizer](query/optimizer/) | Columbia 对齐路线图 |
| [query](query/) | c5/c9 与 neo4j 计划对比、旧 c5/c9 实施计划、pattern comprehension 排查记录 |
| [benchmark](benchmark/) | 旧 profiling、sf0.1 计划质量/优化计划、storage-vs-neo4j 外部评审稿 |
| [debugging](debugging/) | 旧开发调试笔记 |
| [storage](storage/) | scan callback 实现记录 |
| [program](program/design/) | Server+Shell 旧设计（内容已并入 usage） |

历史文档中的代码路径/数字可能不再适用；引用前先对照当前源码。
