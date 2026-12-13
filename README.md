# EuGraph

![OpenCypher TCK](https://img.shields.io/badge/OpenCypher%20TCK-3906%20passed%2C%201%20known%20failure-yellow)
![CALL](https://img.shields.io/badge/Builtin%20CALL-Supported-brightgreen)

单机图数据库：

- 支持 [openCypher](https://opencypher.org/) 查询语言，并做了若干扩展
- 实现 Neo4j Bolt 协议，任意 Neo4j 官方/社区驱动可直接连接

## 特性

### 查询语言：openCypher（含扩展）

openCypher TCK 当前为 **3959 scenarios / 3906 passed / 52 undefined / 1 known failure**；
52 个 undefined 主要是自定义 `CALL` / procedure 场景，唯一的 known failure 是
`Temporal2 [6]` 的 tzdata/LMT 差异；没有新增回归。详细分类结果见
[docs/tests/tck-results.md](docs/tests/tck-results.md)。

**扩展**（在 openCypher 基础上新增）

- `EXPLAIN` 前缀（`EXPLAIN MATCH ...`）
- `PROFILE` 前缀（执行查询并返回普通结果 + 算子级 profile；与 `EXPLAIN` 互斥）
  - 指标包括 rows/chunks、dbHits（WT seek + scan rows）、ioDispatches、WT search/search_near、
    self/inclusive wall/CPU、prefetch hits/misses；支持 Bolt、Web Console、Thrift 和 shell
  - 详见 [docs/query/engine/execution/profile-design.md](docs/query/engine/execution/profile-design.md)
- `FOREACH (x IN list | ...)` 更新子句
- 内置过程调用：`CALL db.*`、`SHOW ...`、`CALL ... YIELD ...`；自定义过程尚未实现
- 多标签与强弱模式混合属性访问
  - **便捷模式 / 弱模式**：`n.name` 按「家」解析（声明该键的标签列 + `__anon__` 有值）；唯一家返回标量，多个家报 `AmbiguousProperty`
  - **强模式 / 类型安全模式**：`n::Label` / `n::Label.prop`，在编译期校验属性是否存在，并只访问指定标签下的属性；也支持 `SET n::Label.prop = ...`
  - 支持多标签节点 `(n:A:B)`、`CREATE (n:A:B {...})`、`SET n:Label` 等；`properties(n)` 按家摊平、`keys(n)` 去重
  - 通用多标签语义遵循 Neo4j，不单独展开；只描述按标签分列带来的差异
  - 详见 [docs/features/strong-weak-hybrid.md](docs/features/strong-weak-hybrid.md)
- 额外数值字面量格式：十六进制（`0xFF`）、八进制（`0o17`）、下划线分隔（`1_000_000`）—— 标准 openCypher 仅支持十进制和科学计数法

**暂未实现 / 远期规划**

- 自定义 `CALL` / procedure（内置 `db.*`、`SHOW ...` 已支持）
- Neo4j 扩展中的 `LOAD CSV`（项目另有独立的 `eugraph-loader` CSV 批量导入工具替代）

### Neo4j Bolt 协议支持

实现了 Neo4j Bolt 二进制协议（v4.4 / v5.0 / v5.1），任何 Neo4j 驱动（Python、Java、Go、JS、C#、Rust 等）或 `cypher-shell` 都能直接连接 EuGraph，无需修改客户端代码。

实测通过的客户端：Python `neo4j` 5.28.x / 5.0.0 / 4.4.0 驱动、`cypher-shell` 5.26.x。详见 [docs/service/neo4j-bolt-protocol.md](docs/service/neo4j-bolt-protocol.md)。

### 内嵌 Web Console

`eugraph-server` 默认在 `http://127.0.0.1:7475` 提供 Web Console（`--web-port 0` 可关闭）：前端资产编译进二进制，
通过 Bolt-over-WebSocket 执行 Cypher；启动时先登录，连接后进入主界面，结果以可堆叠的
frame 保留，可切换表格 / 图视图 / RAW，支持参数、历史、CSV 导出、深色/浅色主题与
best-effort Stop；不需要额外的 Web 容器或静态文件目录。
设计与打包流程见 [docs/service/web-console.md](docs/service/web-console.md)。

## 技术栈

| 组件 | 选择 |
|------|------|
| 语言 | C++20 |
| 构建系统 | CMake + vcpkg |
| 协程库 | folly |
| RPC | fbthrift |
| KV 存储 | WiredTiger |
| 日志 | spdlog |
| 测试 | GoogleTest |

## 文档

技术文档、架构设计、使用指南等详见 [docs/README.md](docs/README.md)。

## 许可证

MIT License
