# Neo4j Bolt 协议支持设计

> 状态：当前。最后核验：2026-12-22。


## 概述

EuGraph 支持 Neo4j Bolt 协议后，允许任何 Neo4j 官方/社区驱动（Python、Java、Go、JS、C#、Rust）直接连接 EuGraph，无需修改客户端代码。

### 支持的 Bolt 版本

**实际测试通过**：Bolt v5.1（Python neo4j 5.28.x 驱动 + cypher-shell 5.26.x）、v5.0（Python neo4j 5.0.0 驱动）、v4.4（Python neo4j 4.4.0 驱动）。

握手阶段声明支持 v5.1、v5.0、v4.4 三个版本并可协商成功。v5.0+ 使用 UTC epoch 秒和 0x49/0x69 标签，v4.x 使用本地墙上时间和 0x46/0x66 标签，根据协商版本自动分派。

## 架构

```
┌──────────────────────────────────────────────────────────────────────┐
│                        EuGraph Process                                │
│                                                                       │
│  ┌─────────────────────┐  ┌──────────────────────────────────────┐   │
│  │  fbthrift Server    │  │  Bolt Server                         │   │
│  │  port 9090          │  │  port 7687                           │   │
│  │  EuGraphHandler     │  │  BoltSession                         │   │
│  └─────────┬───────────┘  └──────────────┬───────────────────────┘   │
│            │                              │                           │
│            └──────────────┬───────────────┘                           │
│                           ▼                                           │
│          ┌────────────────┴────────────────┐                        │
│          │       GraphService               │                        │
│          │  协议无关业务逻辑层                │                        │
│          └────────────────┬────────────────┘                        │
│                           │                                           │
│           ┌───────────────┼───────────────┐                          │
│           │               ▼               │                          │
│    QueryExecutor    GraphManager    Storage Layer                     │
│                                                                       │
└──────────────────────────────────────────────────────────────────────┘
```

### 设计原则

1. **同一进程**：Bolt 服务器与 fbthrift 服务器在同一进程中运行，直接复用 IoScheduler 和 CPUThreadPoolExecutor，零额外网络开销
2. **共享服务层**：从 `EuGraphHandler` 抽取 `GraphService` 作为协议无关的业务逻辑层，Thrift 和 Bolt 共用
3. **零改动**：`QueryExecutor`、存储层、`GraphManager`、Cypher 解析器完全不需要修改

## Bolt 协议流程

### 消息状态机

```
客户端                          服务端
  |                               |
  |--- HANDSHAKE (0x6060B017) --->|
  |<-- 版本协商 ------------------|
  |--- HELLO {user_agent, ...} -->|
  |<-- SUCCESS {server, ...} -----|
  |--- LOGON {scheme, auth} ----->|
  |<-- SUCCESS -------------------|
  |                               |
  |--- RUN "MATCH (n) RETURN n" ->|
  |<-- SUCCESS {fields, ...} -----|
  |--- PULL {n: 1000} ----------->|
  |<-- RECORD [node1, node2, ...] |
  |<-- SUCCESS {type: "r"} -------|
  |                               |
  |--- GOODBYE ------------------>|
  |<-- (连接关闭) -----------------|
```

### 会话状态

```
CONNECTING → READY → STREAMING → READY
                 → TX_READY → TX_STREAMING → TX_READY
任何状态 → FAILED → (RESET) → READY
任何状态 → (GOODBYE) → CLOSED
```

### 支持的消息类型

| 消息 | 标签 | 方向 | 描述 |
|------|------|------|------|
| HELLO | 0x01 | C→S | 客户端认证与协议协商 |
| LOGON | 0x6A | C→S | 认证（Bolt v5.0+ 驱动） |
| LOGOFF | 0x6B | C→S | 登出 |
| RUN | 0x10 | C→S | 执行 Cypher 查询 |
| PULL | 0x3F | C→S | 拉取结果批次（`n` 限制；未取完时返回 `has_more=true`，驱动继续 PULL） |
| DISCARD | 0x2F | C→S | 丢弃剩余结果 |
| BEGIN | 0x11 | C→S | 开始显式事务 |
| COMMIT | 0x12 | C→S | 提交事务 |
| ROLLBACK | 0x13 | C→S | 回滚事务 |
| RESET | 0x0F | C→S | 重置连接状态（任意状态下可用） |
| GOODBYE | 0x02 | C→S | 关闭连接 |
| ROUTE | 0x66 | C→S | 获取路由表（neo4j:// 协议，返回自身单节点桩） |
| TELEMETRY | 0x54 | C→S | 驱动 API 遥测（返回空 SUCCESS 表示已收到） |
| NOOP | 0x00 | C→S | 保活心跳（chunk terminator 0x0000 隐式处理） |
| SUCCESS | 0x70 | S→C | 操作成功响应 |
| FAILURE | 0x7F | S→C | 操作失败响应 |
| IGNORED | 0x7E | S→C | 操作被忽略（FAILED 状态下的后续消息） |
| RECORD | 0x71 | S→C | 查询结果行 |

## PackStream 编解码

Bolt 协议使用 PackStream 二进制编码（类似 MessagePack），定义在 `src/service/bolt/packstream/`。

### 类型映射

| PackStream | 标记 | C++ 类型 |
|-----------|------|---------|
| Null | `0xC0` | `std::monostate` |
| Boolean | `0xC2`/`0xC3` | `bool` |
| Integer | `0xC8`/`0xC9`/`0xCA`/`0xCB` | `int64_t` |
| Float | `0xC1` | `double` |
| String | `0x80-0x8F`/`0xD0`/`0xD1`/`0xD2` | `std::string` |
| Bytes | `0xCC`/`0xCD`/`0xCE` | `std::vector<uint8_t>` |
| List | `0x90-0x9F`/`0xD4`/`0xD5`/`0xD6` | `std::vector<PackStreamValue>` |
| Dictionary | `0xA0-0xAF`/`0xD8`/`0xD9`/`0xDA` | `std::unordered_map<string, PackStreamValue>` |
| Structure | `0xB0-0xBF` | `{tag, fields[]}` |

### Bolt 结构体标记（v5.1）

**Client→Server 消息**：
| 标记 | 名称 | 描述 |
|------|------|------|
| 0x01 | HELLO | 握手/认证 |
| 0x02 | GOODBYE | 关闭连接 |
| 0x0F | RESET | 重置状态 |
| 0x10 | RUN | 执行查询 |
| 0x11 | BEGIN | 开始事务 |
| 0x12 | COMMIT | 提交事务 |
| 0x13 | ROLLBACK | 回滚事务 |
| 0x2F | DISCARD | 丢弃结果 |
| 0x3F | PULL | 拉取结果 |
| 0x54 | TELEMETRY | 驱动遥测 |
| 0x66 | ROUTE | 路由表查询 |
| 0x6A | LOGON | 认证 |
| 0x6B | LOGOFF | 登出 |

**Server→Client 响应**：
| 标记 | 名称 | 描述 |
|------|------|------|
| 0x70 | SUCCESS | 成功响应 |
| 0x71 | RECORD | 数据行 |
| 0x7E | IGNORED | 忽略响应 |
| 0x7F | FAILURE | 失败响应 |

**结果结构体**：
| 标记 | 名称 | 描述 |
|------|------|------|
| 0x4E | NODE | 节点结构体 |
| 0x50 | PATH | 路径结构体 |
| 0x52 | RELATIONSHIP | 关系结构体 |

**时间类型结构体**：
| 标记 | 名称 | 字段 |
|------|------|------|
| 0x44 | DATE | `[days_since_epoch: int]` |
| 0x45 | DURATION | `[months: int, days: int, seconds: int, nanos: int]` |
| 0x49 | DATETIME | `[utc_seconds: int, nanos: int, offset_seconds: int]` |
| 0x54 | TIME | `[nanos: int, offset_seconds: int]` |
| 0x64 | LOCAL_DATETIME | `[seconds: int, nanos: int]` |
| 0x69 | DATETIME_ZONE_ID | `[utc_seconds: int, nanos: int, zone_id: string]` |
| 0x74 | LOCAL_TIME | `[nanos: int]` |

> **Bolt v5.0+ 变更**：DATETIME 标签从 0x46 改为 0x49，DATETIME_ZONE_ID 从 0x66 改为 0x69。`seconds` 字段从本地墙上时间改为 UTC 纪元秒（local_seconds - tz_offset_sec）。

## 数据类型映射（Value → Bolt）

| 内部 `Value` 类型 | Bolt 结构体 |
|-------------------|------------|
| `bool` | Boolean |
| `int64_t` | Integer |
| `double` | Float |
| `std::string` | String |
| `std::monostate` | Null |
| `VertexValue` | `NODE(id, labels[], properties{})` |
| `EdgeValue` | `RELATIONSHIP(id, startNodeId, endNodeId, type, properties{})` |
| `PathValue` | `PATH(nodes[], relationships[], sequence[])` |
| `ListValue` | List |
| `MapValue` | Dictionary |
| `DateTimeValue` | DateTime/Date/LocalDateTime/DateTimeZoneId（按 kind 分派） |
| `TimeValue` | Time/LocalTime（按 kind 分派） |
| `DurationValue` | Duration |
| `BytesValue` | Bytes |

### 参数方向（Bolt → `Value`，`boltParamToValue`）

| 参数 | 支持情况 |
|------|----------|
| Null / Boolean / Integer / Float / String / List / Dictionary | 支持（逐层递归） |
| Date `0x44`、Time `0x54`、LocalTime `0x74`、LocalDateTime `0x64`、Duration `0x45` | 支持 |
| DateTime `0x49`/`0x46`（带偏移） | 支持：本地字段 = 纪元秒 + 偏移 |
| DateTime `0x69`/`0x66`（命名时区） | 支持：按 UTC 日期查出时区偏移后折算本地字段，`tz_name` 保留 |
| Bytes `0xCC`/`0xCD`/`0xCE` | 支持：映射为 `BytesValue`（内部二进制值），可写入属性并按内容比较 |

回归：`tests/test_query_executor.cpp` 的 `BytesParamsAndPropertiesRoundtrip`（期望值实测自 neo4j）。

## PROFILE 结果摘要

`PROFILE <cypher>` 执行完成后，最终 `PULL` 的 `SUCCESS` metadata 增加：

- `profile`：与 neo4j driver 的 `ProfiledPlan` 兼容的树（`operatorType`、`args`、
  `identifiers`、`dbHits`、`rows`、`time`、`children`）；
- `eugraph`：语句级摘要（planning/execution/commit、rows/chunks、dbHits、ioDispatches、
  wtSearch/wtSearchNear、scanRows、prefetchHits/prefetchMisses）。扫描算子（如
  `LabelScan`）的 `dbHits` 包含扫描游标读出的行数，因此不再出现 0。

EuGraph 专有指标同时写入每个节点的 `args.eugraph`（嵌套 map），因为官方 JS driver 的
`ProfiledPlan` 只保留 `args` 和标准字段；Python driver 还能读到节点顶层 `eugraph` 子对象。
cypher-shell 的 `Other` 列会直接显示这个嵌套 map，而不是一串无键名的数字。
标准 `args` 还必须保留 `Rows` / `DbHits`：cypher-shell 用这两个 key 决定是否渲染
`Rows` / `DB Hits` 列；删除后表格会只剩 `Operator | Details | Other`。

根节点的 `args.eugraph` 同时保留根算子自身指标和语句级 `total*` 汇总（`totalIoDispatches`、
`totalWtSearch`、`totalWtSearchNear`、`totalDbHits`、`totalRows`、`totalChunks`、
`totalPrefetch*`）；Web 的汇总卡片读 `total*`，避免把根算子的 0 当成语句总量。

节点级 `time` 是**整数毫秒**（Java driver 的 `ProfiledPlan.time()` 是 `long`；发送 double 会报
`Cannot coerce FLOAT to Java long without losing precision`）。更精确的 self/inclusive 时间在
`eugraph.selfTimeMs` / `eugraph.inclusiveTimeMs`。

`PULL` 未取完（`has_more=true`）时不带 profile；只有最后一次完整 `PULL` 才带摘要。
`DISCARD`/取消不产生 profile。`EXPLAIN` 仍走普通结果行（Plan 文本），不使用该摘要。

## 实现机制

### 1. 分块传输编码（Chunked Transfer Encoding）

Bolt v5.1 使用分块传输编码进行消息帧定界：

```
[2字节 chunk_size (大端)] [chunk_size 字节数据] ... [2字节 chunk_size] [chunk] [0x00 0x00 终止符]
```

- **多 chunk 支持**：`BoltConnection::processMessage()` 循环读取 chunk 头，将数据累积到 `message_accumulator_`，遇到 `0x0000` 终止符后解码完整消息。chunk 大小上限 16383 (0x3FFF)，消息总大小上限 64 MiB（防内存耗尽）
- **握手响应不分块**：客户端握手（0x6060B017）及服务端版本协商响应均为原始字节
- **消息流水线**：驱动会流水线发送 HELLO+LOGON 和 RUN+PULL，`processMessage()` 在一次 `readDataAvailable` 回调中循环处理缓冲区的全部消息
- **NOOP 保活**：空的 `0x0000` 终止符视为 NOOP，直接忽略

### 2. 握手协商

```
客户端 → 服务端: 0x6060B017 (4字节 BOLT 魔数)
客户端 → 服务端: 4 个 4 字节版本提案槽（不足时零填充，共 20 字节）
服务端 → 客户端: [selected_version] (4字节)
```

- 每个提案在线上按 4 字节大端 `[reserved, range, minor, major]` 编码：例如 5.1 为
  `00 00 01 05`，4.4 为 `00 00 04 04`；`range` 表示覆盖从 `minor - range` 到 `minor`
  的连续次版本。
- 服务端支持 v5.1 (内部编码 `0x0501`)、v5.0 (`0x0500`)、v4.4 (`0x0404`)；按客户端提案
  顺序匹配，同一提案内优先选择服务端支持的最高版本，第一个匹配项获胜。
- 必须收满完整 20 字节 preamble 后才开始协商（TCP 分包/粘包不会截断提案列表，残留数据
  会被保留）；WebSocket 传输同样要求二进制握手帧包含完整 20 字节。
- 无共同支持版本时返回 4 字节 `00 00 00 00`，随后关闭连接（TCP 与 WebSocket 相同），
  不进入消息处理阶段，不处理后续流水线消息，`RESET` 也无法重新激活会话。
- **兼容性说明**：旧实现收到 ≥8 字节即协商，且无匹配时默认回落到 5.1。本实现改为严格
  按 Bolt 规范协商，对所有平台生效。

### 3. 认证机制

支持两种认证流程：

- **HELLO 内联认证**（Bolt v5.0+ 客户端）：HELLO 字段中直接包含 `scheme`、`principal`、`credentials`，在 `handleHello()` 中校验
- **LOGON 分离认证**（Python 驱动 v5.x、cypher-shell）：HELLO 只含 `user_agent`，auth 信息通过 LOGON 消息独立发送，在 `handleLogon()` 中提取 scheme 并校验

默认密码硬编码为 `"eugraph"`，用户名任意。无 scheme 声明的连接跳过认证（兼容无认证模式）。

### 4. 因果一致性（Bookmark）

单机场景下简化为单调递增 ID：

- `BoltServer` 维护 `std::atomic<uint64_t> bookmark_counter_`
- COMMIT 和自动提交 PULL 后生成 `"eugraph:bookmark:N"` 并返回给客户端
- RUN/BEGIN 从 `extra` metadata 中提取 `bookmarks` 列表存入会话

### 5. ROUTE 路由（单机桩）

`handleRoute()` 返回固定路由表，指向 `localhost:7687`：

```
{ rt: { servers: [
  { addresses: ["localhost:7687"], role: "WRITE" },
  { addresses: ["localhost:7687"], role: "READ"  },
  { addresses: ["localhost:7687"], role: "ROUTE" }
], ttl: 3600 } }
```

使 `neo4j://` 协议的驱动能正常连接单节点。ROUTE 在 READY 和 CONNECTING 状态下均可用。

### 6. 自动创建 Label

`CreateNodePhysicalOp::prepareLabels_()` 在 CREATE 节点时自动创建 AST 中指定但 catalog 中不存在的 label（Phase 0）。
与 Neo4j 一样无需预先执行 DDL。区别：自动创建的是**空标签**，CREATE 语句里的属性不会变成该标签的列——
未声明的键写入弱空间 `__anon__`（见 [strong-weak-hybrid.md](../features/strong-weak-hybrid.md)）。

### 7. CALL 存储过程

`BoundCallOp` 逻辑算子 + `CallPhysicalOp` 物理算子支持 CALL 子句。内置存储过程：

- `db.ping()`：连通性检查。
- `db.schema.visualization()`：返回 schema 可视化所需的虚拟 Node / Relationship 图（仅包含实际使用的 label 和 relationship type 组合）。
- `dbms.clientConfig()`：返回 Neo4j Browser 客户端配置（`name` / `value` 行）。
- `db.labels()`、`db.relationshipTypes()`、`db.propertyKeys()`：返回当前库的 label、关系类型和属性键。
- `db.indexes()`：返回当前库的索引信息。
- `dbms.procedures()`、`dbms.functions()`：返回内置存储过程 / 函数目录。
- `dbms.info()`：返回 DBMS id / name / creationDate。
- `dbms.components()`：返回 DBMS 组件版本信息。

### 8. Cypher DDL（数据库管理）

通过 `DatabaseDdlParser`（token-based）在 `GraphService::executeCypher()` 中拦截 DDL 语句，Bolt 和 Thrift 两条路径共享。支持：`CREATE DATABASE`、`DROP DATABASE`、`SHOW DATABASES [YIELD *]`、`SHOW DATABASE`、`SHOW PROCEDURES`、`SHOW FUNCTIONS`、`SHOW CURRENT USER`、`SHOW VECTOR INDEXES`、`USE <graph>`。

**库级 vs 图级**：上面这些（含 `SHOW *`）是库级语句，一律从**默认图**取答案；而 `DESCRIBE` 家族
（`DESCRIBE LABELS` / `DESCRIBE RELATIONSHIPS` / `DESCRIBE LABEL <name>` /
`DESCRIBE RELATIONSHIP <name>`，别名 `DESC` / `REL`）是**图级**的，按会话当前选中的图
（Bolt 的 `current_database_`，即 `:use` / `session(database=...)`）取 schema。
两者共用 `handleDatabaseDdl(stmt, GraphInstance&)`，由该函数内的语句类型分派。
选中的图不存在时回退到默认图，因此库级语句（如 `DROP DATABASE x`）不会因会话指向一个已消失的图而失败。
语句与输出列形状见 [query/syntax/cypher-syntax.md](../query/syntax/cypher-syntax.md) 第八节。

**Neo4j Browser 兼容（2026-10-20 修复）**：Browser 会把 home database 设为 `system` / `neo4j`，
并用**显式事务**执行 `SHOW CURRENT USER` / `SHOW DATABASES` / `dbms.components()` 等元数据查询。
`GraphService::resolveGraph` 现在统一把这两个名字映射到 default（覆盖 `executeCypher`、`beginSession`、
DDL、批量导入所有入口）；此前别名只写在 `executeCypher`，显式事务路径会报
`Graph not found or being dropped: system`，Browser 停在 `reconnecting`。
实测 Browser（`http://127.0.0.1:7474`）以 `bolt://localhost:7688`、用户名 `neo4j`、密码 `eugraph` 连接成功。

### 9. 结果流分页（PULL 的 has_more 语义）

RUN 只负责把查询编译成算子流水线并返回 `fields`；真正的结果按 PULL 逐页拉取，服务端必须严格遵守分页契约：

- **只返回本页请求的记录数**：`PULL {n}` 最多返回 `n` 条；`n = -1` 表示不限量。服务端**不得**多返回，也不得在 `n` 用尽后丢弃剩余结果。
- **未取完必须报告 `has_more=true`**，驱动据此继续 PULL；只有生成器真正耗尽（`next()` 返回空）时才能回 `has_more=false` 并结束流。
- **流在多次 PULL 之间保持存活**：`stream_ctx_`（算子树 + 游标 + 事务）在 PULL 之间不销毁，事务只在流耗尽或 DISCARD/RESET 时才提交/回滚。
- **页边界可以落在一个 chunk 中间**：一个 `DataChunk` 往往大于一页。被截断的那个 chunk 剩余部分保存在 `pending_chunk_` / `pending_row_`，由下一次 PULL 从断点继续，绝不丢弃。

> ⚠️ 历史缺陷：早期实现的 `handlePull` 会把生成器一次性抽干、丢掉第 `n` 条之后的所有记录，却仍然回 `has_more=false`。客户端因此静默拿到被截断的结果（`MATCH (n) RETURN n` 在 10 万节点上只返回 1000 条）——这是数据正确性问题，不是性能问题。

### 10. 查询取消（客户端断开的感知）

结果流可能很长，而生成结果是**拉取式（pull-based volcano）**的：只有真正持有存储游标的“生产者”算子会持续产生数据，父算子只是向上游要数据。因此取消只需要一个显式标志，不需要中断协程：

- **标志存放位置**：`QueryContext`——每语句一份的执行上下文（`src/query/physical_plan/query_context.hpp`）。`prepareStream()` 造出它，并用 `setQueryContext()` 一次性挂到算子树根上（基类递归下发到所有子算子，算子通过 `shared_ptr` 持有，因此不必担心拆解顺序）；算子用基类提供的 `cancelled()` 检查，**不需要改任何算子签名**。
  > 令牌一度寄生在 `IAsyncGraphDataStore` 上——那个类型同时也被一个图里的所有查询共享：一旦有人对共享实例 setter，会话绑定 facade 的拷贝会让**之后每个查询一出生就是"已取消"**。现在存储层完全不参与取消：`IAsyncGraphDataStore` 上既没有令牌也没有 setter，查询级状态只存在于 `QueryContext`。
- **谁来置位**：Bolt 会话把自己的连接存活标志（`BoltConnection::closed_`）作为取消标志传给 `executeCypher()`。socket 断开后，正在执行的查询在下一次检查点就会自行收敛。Thrift 路径目前传 `nullptr`（永不取消）。
- **检查点全在算子侧，且只有一个原语**：`PhysicalOperator::cancellable(gen)`（`physical_operator_base.hpp`），凡是"按 chunk 消费上游"的地方包一层——存储来源（`store_.scanXxx()`，34 处）与算子来源（`child_->executeChunk()`，38 处）都要包；后者是必需的，因为**阻断型算子**（`Sort` / `Aggregate`，以及"先物化再吐 chunk"的存储包装）在物化期间不会回到上游，必须由消费它的上游算子（如 `CreateNodePhysicalOp`）在拿到 chunk 时检查并停止拉取。`expand` / `varlen_expand` 这类单行就能炸开整棵遍历的重算子再额外按输入行检查。精度是"最多多做一个 batch"；唯一例外是顶点索引扫描——存储层的 `scanVerticesByIndex*` / `scanVerticesByIndexId*` 在第一次 `next()` 内就把该索引值的匹配集收集完（同步索引 API 无可续游标），那期间取消要等收集结束。扫描算子已经不是例外：`AllNodeScanPhysicalOp` 与 `IndexScanValuesPhysicalOp` 现为流式（全图扫描走 `createAllVertexScanCursor`，多标签做 vid 归并去重，内存 O(label 数 × 批)），`scanAllVertices()` 也已换成游标式分批。
- **收敛方式**：被取消的算子直接 `co_return`，生成器提前结束，父算子自然展开退出——不需要向上传播异常。
- **RESET 的即时取消**：RESET 在 Bolt 状态机里本来只能排队，而连接同一时刻只跑一个消息，阻塞型 PULL 会让 RESET 等到查询结束。现在 `BoltConnection::processMessage()` 在解码出 `B0 0F` 时、**入队之前**就调用 `BoltSession::requestCancel()`；算子持有的 `QueryContext` 观察同一个标志，在下一个检查点停止，`handlePull` 随后回滚并返回 FAILURE，排队的 RESET 再被处理并重新武装标志。这样官方驱动的 `session.close()`（发送 RESET）即可停止流式查询；单条阻断型算子（例如对超大 `UNWIND` 做聚合）仍可能观察不到检查点，客户端侧需要超时兜底。
- **实测收敛延迟**（2026-09-26）：持续负载下服务端累计烧 7.75 s CPU 时 `kill -9` 客户端，
  断开后**只再多算 0.28 s** 即停；随后 45 s 内累计仅 +0.09 s。即取消以**一个迭代为粒度**生效
  （最坏约 0.44 s，见上文精度说明）。测量方式：`/proc/<pid>/stat` 的 utime+stime 增量采样
  ——注意不要用 `ps` 的累计平均 CPU 判断"是否还在算"，那会把历史平均误读成当前负载。
- **事务语义**：取消**不等于**查询正常跑完。生成器提前结束和“真的取完”在协议层都表现为 `next()` 返回空，所以 `handlePull()` 会把“取消了”显式判定出来（`streamCancelled()`），走与客户端断开相同的分支：**回滚事务**、结束流、回 `FAILURE`，绝不提交一个客户端没看全的写事务。
- **顺序红线：先拆流，再结束事务**（销毁 `gen`/`phys_op` → `StreamContext::commit()` / `rollback()`）。顶层生成器返回空**不代表**所有游标都已关闭：`LIMIT` 这类算子提前 `co_return` 时会把子生成器留在 `co_yield` 上挂着，活游标就在那些帧里，直到 `endStream()` 销毁算子树才析构。如果先 commit/rollback，WT session 与游标已被释放，随后 `~WtCursor` 再去 `cursor_->close()` 就是 use-after-free——实测直接 SIGSEGV（栈帧 `~WtCursor` ← `~VertexScanCursorImpl` ← `~StreamContext`）。`handlePull()` 因此先保留 `StreamContext` 的 `shared_ptr`，`endStream()` 后销毁算子树，最后才 commit/rollback。
- **另一条红线：任何"丢掉流"的路径都必须回滚**。会话租约随 `StreamContext` 返回池，`GraphSession::close()` 会兜底回滚未提交事务；但"丢弃流"的路径仍必须显式销毁算子树后 `StreamContext::rollback()`，否则游标可能晚于会话释放。
  因此 Bolt 侧所有拆流点统一走 `BoltSession::abandonStream(rollback_explicit)`：连接断开 / GOODBYE / RESET 传 `true`（连显式事务一起回滚），DISCARD 与新 RUN 传 `false`（显式事务留给客户端 COMMIT）。显式事务跨语句共享同一个 `SessionScope`（会话租约 + 图使用租约），COMMIT/ROLLBACK 时结束。Thrift/RPC 侧用 `StreamAbandonRollback`（`eugraph_handler.cpp`）做同一件事。
- **事务起不来必须显式失败**：`prepareStream()` 取不到会话（池耗尽）或 `begin_*` 失败时会写入 `ctx->error` 并终止，绝不降级成非事务的逐行写。

### 11. 连接生命周期与读缓冲回卷

单条 Bolt 连接必须能承受**任意次数**的消息往返——官方驱动（如 LDBC 的
`neo4j-java-driver 4.4.3`）不会为每条语句重连，一次断开就等于整轮基准被打断。

读缓冲的实现要点在 `BoltConnection::getReadBuffer()`：

- **残留字节是常态，不是异常**：`processMessage()` 一旦把当前消息的字节消费完就返回，
  一个**只收到一半的 chunk 头/数据**会留在缓冲区里等下一次读。因此 `length()` 很少归零。
- **`trimStart()` 只推进数据指针，不回收前面的空间**：于是"仅在缓冲区为空时才重置"的写法
  会让偏移一路前进到末尾，最终 `tailroom() == 0`，而 folly 在拿到零长缓冲时抛
  `ReadCallback::getReadBuffer() returned empty buffer` 并**断开连接**。
- **修法**：`tailroom()` 低于阈值（`kMinReadTailroom`）时**回卷**——先把未消费残留
  （必要时 `coalesce()` 成连续段）搬进新分配的缓冲区，再交还给 folly。缓冲区大小
  取 `kReadBufSize` 与 `残留 + kMinReadTailroom` 的较大者，因此残留很大时也不会退化。
- **写入位置**：`getReadBuffer()` 返回 `writableTail()` 而不是 `writableData()`，否则
  残留字节会被下一次读取覆盖（这是本轮修复的独立读缓冲 bug）。
- **Windows 启停生命周期**：启动中途失败时，先在 primary EventBase 上停止接收并等待已注册
  回调确认 `acceptStopped()`，再释放 callback/退出循环（避免队列中的通知打到已释放对象）；
  `stop()` 在同一把锁下关闭接收并快照活动连接，迟到连接由所属 worker EventBase 直接关闭；
  在途消息用随异步任务传递的 RAII guard 计数，`stop()` 初始等 5s 后记录剩余数量并继续等待
  所有完成回调退出（含 `abandonStream(true)`）才停止 EventBase 循环，避免完成回调投递到已停止
  循环造成连接/会话泄漏；若底层 compute/IO 永久阻塞，`stop()` 会持续等待而不是在已停止的
  EventLoop 上泄漏回调/会话（硬时限由外层进程生命周期管理）；`acceptStopped()` 超时的 listener 状态保留在进程级容器中，避免
  EventBase 停止后析构 `AsyncServerSocket`。bookmark 生成器按值捕获共享原子计数器，晚到
  COMMIT 在 server 停止/析构后仍可安全生成单调 bookmark。

**为什么难发现**：耗尽时间只取决于"每次执行的字节数"，与查询语义无关。
实测（64 KiB 缓冲）：`RETURN 1`（约 78 B/次）在第 **~840** 次断开，
`RETURN '<1.5 KB 字面量>'`（约 1560 B/次）在第 **~41** 次断开——
两者都约等于 `64 KiB ÷ 每次字节数`，这正是"永不回卷"的指纹。
回归测试见 `tests/bolt/test_python_driver_integration.py::TestConnectionLifetime`
（用一个约 1 KiB 的、不依赖数据集的查询连跑 300 次）。

### 12. WebSocket Origin 校验

浏览器版驱动用 WebSocket 连接 Bolt 端口。Bolt 的 WebSocket 升级请求如果带 `Origin`，
服务端会在完成握手前校验：

- **无 Origin**：官方驱动（Node/Python/Java 等，走原始 TCP 或非浏览器 WS）放行，保持兼容；
- **回环 Origin**：`http(s)://localhost[:port]`、`http(s)://127.0.0.1[:port]`、
  `http(s)://[::1][:port]` 放行（控制台和 Vite dev server 使用不同端口，因此端口不参与判断）；
- **其他 Origin**：返回 `403 Forbidden` 并关闭；远程部署通过
  `--web-allowed-origin <origin>`（可重复）显式加白。

策略实现在 `src/service/bolt/ws_origin.*`，由 `eugraph-server` 装配；`BoltServer` 本身默认
仍接受全部 Origin，避免影响把 `BoltServer` 当库使用的其他程序。

## 文件清单

```
src/service/graph_service.hpp/.cpp               # 协议无关服务层
src/service/bolt/packstream/types.hpp                   # PackStream 类型定义
src/service/bolt/packstream/encoder.hpp/.cpp            # PackStream 编码器
src/service/bolt/packstream/decoder.hpp/.cpp            # PackStream 解码器
src/service/bolt/bolt_messages.hpp                      # Bolt 消息结构与标签
src/service/bolt/bolt_session.hpp/.cpp                  # 会话状态机与消息处理
src/service/bolt/bolt_value_mapping.hpp/.cpp            # Value ↔ Bolt 类型映射
src/service/bolt/bolt_server.hpp/.cpp                   # TCP 服务端（folly::AsyncServerSocket）
src/service/bolt/ws_origin.hpp/.cpp                     # WebSocket Origin 策略（回环 + 显式白名单）
src/query/planner/logical_plan/operator/bound_call_op.hpp   # CALL 子句逻辑算子
src/query/planner/binder/bind_call.cpp                      # CALL 子句绑定
src/query/physical_plan/operator/call_physical_op.hpp/.cpp  # CALL 物理执行算子
src/query/physical_plan/query_context.hpp                   # 每语句执行上下文（取消令牌等）
src/query/parser/database_ddl_parser.hpp/.cpp               # 数据库 DDL 解析器
tests/test_packstream.cpp                       # PackStream 单元测试
tests/test_bolt_values.cpp                      # Bolt 类型映射测试
tests/test_ws_origin.cpp                        # WS 握手 + Origin 策略测试
tests/bolt/test_python_driver_integration.py    # Python 驱动集成测试
tests/bolt/test_js_ws_driver.cjs                # JS 驱动 WebSocket 集成测试
```

## 测试覆盖

| 测试层 | 数量 | 内容 |
|--------|------|------|
| C++ PackStream 单元测试 | 27 | 编解码往返（Null/Bool/Int/Float/String/Bytes/List/Dict/Struct） |
| C++ Bolt 类型映射测试 | 26 | 标量/Vertex/Edge/Path/时间类型 × Param 双方向 |
| Python 集成测试 | 36 | 连接、CRUD、全部类型往返、参数传递、显式事务提交/回滚、并发 PULL、**长连接寿命**（`TestConnectionLifetime`） |

### 长连接的验证手段

`TestConnectionLifetime`（pytest）用**不依赖数据集**的查询覆盖读缓冲回卷；但单测只能经驱动间接
验证，另有一个直接压长连接的脚本：

```bash
# 起 server 后（单独起，便于保留其日志），单连接/多连接连续执行，报第几次断开
scripts/repro_bolt_connection.py --port 7688 --database default --queries 300 --threads 4
```

它存在的理由：本轮所有基准脚本都是"每查询新建连接"，**恰好绕过了**这类连接寿命缺陷；
而官方 LDBC driver 不会重连，一次断开即整轮 run 失败。详见 §11。

## 已知缺陷

### 缺陷 1：LOGOFF 无实际清理

**严重程度**：低 | **影响范围**：长时间连接的会话

`handleLogoff()` 返回 SUCCESS 但不释放任何资源（stream_ctx_、pending_txn_ 等），资源实际在 RESET 或 GOODBYE 时才释放。

### 缺陷 2（已修复）：读缓冲不回卷导致长连接被断开

**严重程度**：高（长连接场景致命）| **影响范围**：任何单连接上的长消息序列

`getReadBuffer()` 仅在读缓冲为空时重置，而残留的半条消息让 `length()` 极少归零，
于是偏移前进到 64 KiB 末尾后 folly 抛 `getReadBuffer() returned empty buffer` 并断连。
表现为官方 LDBC driver 跑到 60–100 次操作时整个 run 被 `ServiceUnavailableException` 打断。
修法与实测见 [§11 连接生命周期与读缓冲回卷](#11-连接生命周期与读缓冲回卷)。

### 低优先级

| # | 问题 | 说明 |
|---|------|------|
| 1 | **空间类型 (Point) 缺失** | 类型系统无 Point2D/Point3D |
| 2 | **认证密码硬编码** | 密码 `"eugraph"` 写死在代码中，应从配置文件读取 |

## 参考

- [Neo4j Bolt Protocol Specification v5.1](https://neo4j.com/docs/bolt/current/)
- [ArcadeDB Bolt Plugin](https://docs.arcadedb.com/) — Java 参考实现
- [Memgraph](https://memgraph.com/) — C++ 图数据库 Bolt 实现
- [libneo4j-client](https://github.com/cleishm/libneo4j-client) — C Bolt 客户端库（PackStream 参考）
- [packstream](https://github.com/neo4j-packstream/neo4j-packstream-specification-v1)
