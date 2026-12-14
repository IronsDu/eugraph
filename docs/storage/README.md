# 存储文档

> 状态：当前。最后核验：2026-12-13，main `07c82af9`。

| 文档 | 内容 |
|---|---|
| [kv-encoding.md](kv-encoding.md) | WT 多表、vertex_data 标签/属性/邻接、Key/Value、索引编码 |
| [interfaces.md](interfaces.md) | sync/async 存储接口（session/cursor/transaction 归属以 session-cursor-pool-design 为准） |
| [session-cursor-pool-design.md](session-cursor-pool-design.md) | 连接/会话/事务/cursor 的显式所有权与池化 |
| [index_design.md](index_design.md) | 二级索引、IndexKeyCodec、状态机、IndexScan |
| [online-index-build-design.md](online-index-build-design.md) | 在线索引构建 v2、变更表、构建闸门 |
| [online-index-build-test-plan.md](online-index-build-test-plan.md) | 在线索引构建测试矩阵 |
| [metadata-service-design.md](metadata-service-design.md) | AsyncGraphMetaStore、GraphSchema、索引元数据 |
| [ddl.md](ddl.md) | Schema DDL 设计：CREATE LABEL/RELATIONSHIP、异步 ADD/DROP PROPERTY、歧义/类型校验、tombstone |
| [multi-graph.md](multi-graph.md) | 多图隔离、Catalog、GraphManager |

`scan-callback`（`folly::FunctionRef` 化）的约束已并入 [interfaces.md](interfaces.md) §13。
