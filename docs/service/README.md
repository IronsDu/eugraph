# 服务层文档

> 状态：当前。最后核验：2026-12-13，main `07c82af9`。

| 文档 | 内容 |
|---|---|
| [rpc-service.md](rpc-service.md) | fbthrift Handler、流式执行协议、Value/Thrift 转换 |
| [thrift-thread-model.md](thrift-thread-model.md) | 网络 IO / 计算 / 存储 IO 三池分离与线程归属 |
| [neo4j-bolt-protocol.md](neo4j-bolt-protocol.md) | Bolt v4.4/v5.x、PackStream、Neo4j 驱动兼容 |
| [web-console.md](web-console.md) | 内嵌 Web Console、`/api/info`、Bolt-over-WS |

源码入口：`src/program/server/`、`src/service/thrift/`、`src/service/bolt/`、`src/service/web/`。
