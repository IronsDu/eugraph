# Schema DDL 设计（标签 / 关系类型 / 属性）

> 状态：**设计（未实现）**。最后核验：2026-12-14。
> 关联 issue：[#231](https://github.com/IronsDu/eugraph/issues/231)（创建标签/关系、增删字段）、
> [#245](https://github.com/IronsDu/eugraph/issues/245)（增删属性的正确性）。
> 返回文档导航：[README.md](../README.md)。

本文档定义 EuGraph 的 schema DDL：创建顶点标签、创建关系类型、给二者增删属性，以及配套的
异步任务模型、歧义校验、类型校验和 `prop_id` 生命周期。**DROP LABEL / DROP RELATIONSHIP
不在本期**，其存储侧设计保留在附录 A，作为后续工作。

---

## 0. 决策记录

| 决策 | 结论 |
|---|---|
| 语法入口 | 扩展现有 DDL 拦截层（`IndexDdlParser` / `DatabaseDdlParser` 同款），在 Cypher parser 之前解析；不改 ANTLR openCypher grammar |
| 创建标签/关系 | `CREATE LABEL` / `CREATE RELATIONSHIP`，同步执行（空 schema，无数据扫描） |
| 增删属性 | `ALTER ... ADD PROPERTY` / `ALTER ... DROP PROPERTY`，**异步 DDL**，与 `CREATE INDEX` / `DROP INDEX` 同构 |
| ADD 歧义 | 异步任务内置校验：扫描目标标签的顶点，存在 `__anon__.p` 值或另一个声明 p 的持有标签则任务失败、schema 不变 |
| DROP 数据 | 逻辑删除在 G2 发布后生效；物理数据由后台 purge，`prop_id` **永不复用** |
| 旧事务 | ADD/DROP 都采用 barrier + pending marker：先 drain 旧 pin、再发布 schema 变更；DROP 的物理 purge 异步；不引入 `SchemaChangeLog`（本期） |
| 关系唯一性 | 不加 `UNIQUE` 语法糖；沿用现有 `CREATE UNIQUE INDEX ... FOR ()-[r:T]-() ...` |
| 类型校验 | 本期做，覆盖所有写路径（CREATE / MERGE / SET / 批量导入 / loader） |
| `ANY` | 支持，但只作为显式逃生口；禁止用于 `PRIMARY KEY` |
| 兼容性 | **不考虑旧元数据兼容**；测试数据重新导入（LDBC 等），不做旧库升级 |

---

## 1. 范围与非目标

**现状**：`ISyncGraphDataStore::dropLabel` / `dropEdgeLabel` 的物理清理已经存在，但 handler
层没有暴露；Cypher schema DDL、异步任务、tombstone、类型校验均未实现。已有 schema 声明仍走
loader schema / Thrift `createLabel` / shell `:create-label`。

### 1.1 做

- `CREATE LABEL` / `CREATE RELATIONSHIP`（带类型列；标签可选主键）。
- `ALTER LABEL` / `ALTER RELATIONSHIP` 的 `ADD PROPERTY` / `DROP PROPERTY`。
- 异步 DDL 任务：持久化、断点恢复、进度/状态查询、失败重试。
- ADD 的弱空间歧义校验；DROP 的物理数据清理。
- 写入路径类型校验，以及 `ANY` 类型。
- `SHOW SCHEMA TASKS` 观测入口。
- 现有索引/PK 依赖检查：有依赖时拒绝，提示先 `DROP INDEX`。

### 1.2 不做（本期）

- `DROP LABEL` / `DROP RELATIONSHIP`（存储侧已有 `dropLabel`/`dropEdgeLabel` 物理清理，handler 未暴露；见附录 A）。
- `ALTER PROPERTY TYPE`、`RENAME LABEL/PROPERTY`、修改主键。
- `NOT NULL` / `DEFAULT` / 约束（`CREATE CONSTRAINT`）。
- 关系类型的主键、端点类型约束（`FROM ... TO ...`）。
- `CREATE RELATIONSHIP ... UNIQUE (...)` 语法糖。
- 弱值自动迁移（`MIGRATE`）；ADD 遇到冲突只拒绝，不自动搬数据。
- 跨标签/跨图的属性迁移。

### 1.3 明确不兼容

本期允许修改 `LabelDef` / `EdgeLabelDef` 的元数据编码（新增 `deleted` 标记、schema task 记录），
不写旧格式解码分支。已有测试库需要重建/重新导入；文档和验收都按“干净数据”执行。

---

## 2. 语法

### 2.1 语句

```cypher
-- 创建顶点标签；列可为空；主键可选
CREATE LABEL [IF NOT EXISTS] <name>
    [ ( <prop> <type> [, ...] ) ]
    [ PRIMARY KEY ( <prop> [, ...] ) ]

-- 创建关系类型；没有主键
CREATE RELATIONSHIP [IF NOT EXISTS] <name>
    [ ( <prop> <type> [, ...] ) ]

-- 加/删属性（异步）
ALTER LABEL <name> ADD PROPERTY <prop> <type>
ALTER LABEL <name> DROP PROPERTY [IF EXISTS] <prop>
ALTER RELATIONSHIP <name> ADD PROPERTY <prop> <type>
ALTER RELATIONSHIP <name> DROP PROPERTY [IF EXISTS] <prop>

-- 异步 DDL 观测
SHOW SCHEMA TASKS
```

示例：

```cypher
CREATE LABEL Person (id INTEGER, name STRING, age INTEGER) PRIMARY KEY (id)
CREATE RELATIONSHIP KNOWS (since INTEGER)

ALTER LABEL Person ADD PROPERTY email STRING
ALTER LABEL Person DROP PROPERTY email
ALTER RELATIONSHIP KNOWS ADD PROPERTY weight FLOAT
ALTER RELATIONSHIP KNOWS DROP PROPERTY weight
```

### 2.2 词法

- 关键字大小写不敏感；类型名大小写不敏感。
- 标签/关系类型/属性名支持反引号转义，例如 ``CREATE LABEL `My Label` (`Full Name` STRING)``；
  反引号是语法，不进入 schema 名。
- `__anon__` 是保留名，禁止用 `CREATE LABEL` 创建。
- 属性名在同一个标签/关系类型内唯一；不同标签可以同名。

### 2.3 语义约定

- `CREATE LABEL` / `CREATE RELATIONSHIP` 是**同步** DDL：只建空 schema 和数据表，不扫数据。
- `IF NOT EXISTS`：
  - 目标不存在 → 创建。
  - 目标已存在且声明**完全一致**（属性名/类型集合，属性顺序不参与判据；PK 列及顺序参与）→ no-op。
  - 目标已存在但声明不同 → 报错，不静默忽略。
- 已存在的标签（包括 DML 自动建出的空标签）需要加列时，用 `ALTER ... ADD PROPERTY`；
  `CREATE LABEL` 不承担“声明已有标签”的职责。
- `PRIMARY KEY`：
  - 只允许出现在 `CREATE LABEL`，只允许新建标签时声明；不能通过 `ALTER` 添加/修改。
  - 主键列必须是已声明的**标量类型**（不能是 `ANY`、不能是数组）。
  - 顺序即主键元组顺序；自动创建唯一索引，命名规则沿用 loader 的
    `idx_<label>_<pk1>_<pk2>..._unique`。
  - 标签为空时索引构建是即时/近即时的；若建索引失败，需要补偿清理刚建的标签/表，不能留下
    “有 PK 声明但没有唯一索引”的坏状态。
- 关系类型没有主键；唯一性用现有 `CREATE UNIQUE INDEX` 表达。
- 每条 `ALTER` 只处理一个属性，便于任务原子性；多列变更由多条语句串行完成。
- `ALTER ... DROP PROPERTY IF EXISTS`：属性不存在（含已 tombstone）时 no-op。
- 显式事务内拒绝 DDL（沿用现有语义）；DDL 自己使用内部 session/事务。
- `EXPLAIN` / `PROFILE` 不执行 DDL（与现有 index DDL 的 skip 逻辑一致）。
- DDL 作用于当前图（连接选择的图 / `USE GRAPH` 之后的图），不存在跨图语法。

### 2.4 返回形状

DDL 返回单列 `result`（与现有 `CREATE INDEX` / `CREATE DATABASE` 一致），例如：

```text
Label created: Person
Relationship type created: KNOWS
Property add scheduled: Person.email
Property drop scheduled: Person.email
```

异步语句返回“已调度”而不是“已完成”；完成状态通过 `SHOW SCHEMA TASKS` 观察。
`SHOW SCHEMA TASKS` 列：

```text
taskId | kind | target | property | type | state | progress | error
```

`kind`：`add_property` / `drop_property`（后续可扩展 `drop_label`）。
`state`：`PENDING` / `VALIDATING` / `PUBLISHING` / `DRAINING` / `PURGING` / `COMPLETED` / `FAILED`。

---

## 3. 类型系统与类型校验

### 3.1 类型名

DDL 类型名以 `DESCRIBE` 的输出为准，保证 `DESCRIBE` → DDL 可以 round-trip：

| DDL 名称 | 别名 | `PropertyType` |
|---|---|---|
| `BOOLEAN` | `BOOL` | `BOOL` |
| `INTEGER` | `INT64`, `INT` | `INT64` |
| `FLOAT` | `DOUBLE` | `DOUBLE` |
| `STRING` | — | `STRING` |
| `DATE_TIME` | `DATETIME`, `DATE` | `DATETIME` |
| `TIME` | — | `TIME` |
| `DURATION` | — | `DURATION` |
| `BYTE_ARRAY` | `BYTES` | `BYTES` |
| `INTEGER_ARRAY` | `INT64_ARRAY`, `INTEGER[]` | `INT64_ARRAY` |
| `FLOAT_ARRAY` | `DOUBLE_ARRAY`, `FLOAT[]` | `DOUBLE_ARRAY` |
| `STRING_ARRAY` | `STRING[]` | `STRING_ARRAY` |
| `DATE_TIME_ARRAY` | `DATETIME_ARRAY`, `DATE_TIME[]` | `DATETIME_ARRAY` |
| `TIME_ARRAY` | `TIME[]` | `TIME_ARRAY` |
| `DURATION_ARRAY` | `DURATION[]` | `DURATION_ARRAY` |
| `ANY` | — | `ANY` |

- **未知类型必须报错**，不能复用 `parsePropertyType` 的“未知→STRING”兜底。
- GQL 的其他类型（`UINT64`、`DECIMAL`、`ZONED DATETIME`、`LIST<T>` 等）不支持，明确报错。
- `ANY` 只用于普通列；`PRIMARY KEY` 禁止 `ANY`。

### 3.2 `ANY`

`PropertyType::ANY` 已经存在，弱空间（`__anon__`）和边隐式列都在使用。DDL 允许显式声明 `ANY`：

- 含义：该列不做静态类型校验，任何 `PropertyValue` 都可写入。
- `DESCRIBE` 会显示 `ANY`，可以 round-trip。
- 不允许作为 `PRIMARY KEY`。
- 文档中明确标注为逃生口：新 schema 优先使用具体类型；`ANY` 会让类型校验和索引选择性变差。

### 3.3 写入路径校验

所有进入声明列的写入都要在**写入前**校验；校验失败则语句失败、事务回滚，不能半写。

覆盖路径：

- `CREATE (n:L {p: v})`、`MERGE` 的创建/匹配写属性；
- `SET n.p = v`、`SET n::L.p = v`、`SET n = {...}`、`SET n += {...}`；
- 边上的 `CREATE ()-[:T {p: v}]->()`、`SET r.p = v` / `SET r::T.p = v`；
- `batchInsertVertices` / `batchInsertEdges`（Thrift/loader）。

规则：

- `NULL` / 缺省：允许（本期没有 `NOT NULL`）；`SET n.p = null` 等价于删除，不做类型校验。
- `ANY`：任意类型通过。
- `INTEGER`：只接受 `int64_t`；`DOUBLE`（浮点）不自动截断成整数。
- `FLOAT`：接受 `double`；`INTEGER` 可以转 `double`，但必须**精确可表示**（超过 2^53 的整数拒绝，
  避免静默精度损失）。
- `STRING`：只接受 `std::string`，不做隐式 `toString`。
- `BOOLEAN`：只接受 `bool`。
- `DATE_TIME`：接受 `DateTimeValue`（DATE / LOCAL_DATETIME / DATETIME 都归到这一列类型）。
- `TIME` / `DURATION` / `BYTE_ARRAY`：分别接受 `TimeValue` / `DurationValue` / `std::vector<uint8_t>`。
- 数组：元素类型必须严格匹配；不做 `INTEGER_ARRAY ↔ FLOAT_ARRAY` 自动转换。
  空数组必须按声明类型落成对应的空 `vector`，不能落成 `monostate`/null；当前
  `valueToPropertyValue` 对空 list 的处理需要一起修（见 §10 风险）。
  异构 list（如 `[1, 'a']`）也可能被当前转换吞成 `monostate`；类型校验前必须把
  list → `PropertyValue` 的转换改成严格转换，不支持的 list 直接报错，不能静默变 null。
- `ANY` 列的空数组无类型可依，首版按 null 处理并在文档标注为已知限制。

错误：

```text
TypeMismatch: label 'Person', property 'age', expected INTEGER, got STRING
TypeMismatch: relationship 'KNOWS', property 'since', expected INTEGER, got DOUBLE
```

错误分类为不可重试的语句/事务错误；`CREATE` 失败不能留下顶点/边，批量导入失败整批回滚。

### 3.4 已有数据

- 类型校验只约束**新写入**；不对已有数据做回溯校验/重写。
- `ALTER ... ADD PROPERTY` 新增列对已有实体读出 null；因为列是新加的，不存在旧值。
- 边类型可能被 DML 隐式扩出 `ANY` 列（#317 已接受的行为）；`ALTER ... ADD PROPERTY` 遇到同名
  已存在属性时**不静默改类型**，报错。需要改类型时另立 `ALTER PROPERTY TYPE` 设计。
- `NOT NULL` / `DEFAULT` 暂不暴露：`PropertyDef.required` / `default_value` 目前会被持久化，
  但写路径没有校验/填充；先对外声明会造成“DDL 撒谎”。

---

## 4. 执行模型

### 4.1 解析与分发

新增 `SchemaDdlParser`，与 `IndexDdlParser` / `DatabaseDdlParser` 一样在 Cypher parser 之前拦截：

```text
executeCypher
  → DatabaseDdlParser（CREATE DATABASE / USE / DESCRIBE / SHOW ...）
  → IndexDdlParser（CREATE [UNIQUE] INDEX / DROP INDEX / SHOW INDEXES）
  → SchemaDdlParser（CREATE LABEL / CREATE RELATIONSHIP / ALTER ... / SHOW SCHEMA TASKS）
  → Cypher parser
```

不修改 `grammar/CypherParser.g4` / 生成代码；新 DDL 是 Cypher 的扩展方言，和现有 DDL 保持一致。

### 4.2 同步 vs 异步

| 语句 | 执行方式 |
|---|---|
| `CREATE LABEL` | 同步：meta + data table + 可选 PK 唯一索引 |
| `CREATE RELATIONSHIP` | 同步：meta + data table |
| `ALTER ... ADD PROPERTY` | 异步任务 |
| `ALTER ... DROP PROPERTY` | 异步任务 |
| `SHOW SCHEMA TASKS` | 同步只读 |

异步任务的作业队列复用/泛化现有 `IndexBuildService`（单线程、可持久化恢复）。同一张图上的
schema DDL、索引构建、索引清理**串行**执行，避免并发全表扫描和 schema 版本竞争。
具体类名在实现时定，设计约束是：一个图同时最多一个 schema DDL 任务。

同一张图上的**所有 schema 变更**都必须拿同一把按图 schema DDL 锁，包括 Cypher schema DDL、
Thrift `createLabel` / `createEdgeLabel` / `add*LabelProperties`、loader 的 schema merge，
以及 DML 的隐式 schema 变更（自动建空标签/关系类型、边隐式扩列）。
否则 ADD 的扫描/发布窗口里插进来一个声明 p 的新标签，扫描结果就不再权威；实现时不能只给
新 parser 加锁，而要给所有 meta schema mutation 入口加锁。

### 4.3 任务记录与恢复

异步任务持久化到 meta（新记录类型，例如 `M|schema_task:{id}`）：

```text
task_id, kind(add_property|drop_property), is_edge,
label_id/edge_label_id, prop_id, prop_name, type,
state, generation, progress, error, created_at, updated_at
```

- 启动时扫描未完成任务并恢复：
  - ADD：schema 尚未发布 → 重新校验；已发布 → 继续 drain；已 drain → 完成。
  - DROP：schema 尚未删除 → 恢复 marker/barrier/drain；已删除 → 继续 drain/purge；
    marker 从 task record 重建。
- 任务失败保留记录与错误，`SHOW SCHEMA TASKS` 可见；允许后续重试/人工清理。
- `CREATE LABEL` / `CREATE RELATIONSHIP` 与同目标的异步任务互斥：有 pending 任务时返回
  `SchemaChangeInProgress`（可重试）。

### 4.4 旧事务：generation barrier + pin drain

不加 `compat_version` / `SchemaChangeLog` 的逐元素中止（该设施当前未接线）。改用
**generation barrier + 等待旧 pin**，保证扫描/清理时没有旧 schema 的写事务在跑：

- 每个事务在 BEGIN 时 pin 一个 schema generation（现有 `SchemaGenerationTracker`）。
- ADD 和 DROP 都先发布一个**内容不变、generation +1** 的 barrier（新增 meta API
  `publishSchemaBarrier()`），让新事务 pin 新 generation；旧事务全部结束后才发布 schema
  的实质变更（ADD 的新属性 / DROP 的 tombstone）。
- `waitNoPinsOlderThan(barrier)` 等旧 generation 的事务全部结束，再扫描/发布/清理。
- ADD 任务期间通过 pending marker 阻止写入待加属性，或制造“目标标签 + 另一个声明
  同名属性的标签”的组合（见 §5.3）；DROP 任务期间通过 pending marker 阻止写入目标
  `L.p` / `T.p`（见 §6.3），直到删除发布后旧 pin 排空。
- 这样不需要 `SchemaChangeLog`：发布前旧写事务已经结束；marker 拦住发布前的新写；发布后
  新 schema 不再有目标属性。

这个协议依赖“异步等待”，因此任务可能持续一段时间；等待超时由任务状态和重试处理，不阻塞
DDL 语句返回。

### 4.5 与 MySQL / PostgreSQL 的对比

MySQL 和 PostgreSQL 的 schema DDL **在客户端看来都是同步的**：语句要等到操作完成才返回；
“online DDL / CONCURRENTLY”只是允许期间并发 DML，不是提交后台任务。它们通过 Performance
Schema / `pg_stat_progress_*` 暴露进度，而不是返回一个 task id。

| | MySQL 8.4 | PostgreSQL（current，19） |
|---|---|---|
| DDL 语句 | `ALTER TABLE` 阻塞到完成；`ALGORITHM=INSTANT` 的加/删列很快，但仍是同步语句 | `ALTER TABLE` 默认取 `ACCESS EXCLUSIVE` 锁并阻塞到提交；`CREATE INDEX CONCURRENTLY` 不阻塞写，但命令本身要等完成 |
| 并发 DML | Online DDL 允许（取决于算法/操作） | 部分操作允许；普通 `ALTER TABLE` 多数阻塞写 |
| 进度 | `performance_schema.events_stages_current` 的 `stage/innodb/alter table (...)` 阶段，`WORK_COMPLETED`/`WORK_ESTIMATED`；完成后看 `events_stages_history` | `pg_stat_progress_create_index`（CREATE INDEX/REINDEX）、`pg_stat_progress_repack`、`pg_stat_progress_vacuum`、`pg_stat_progress_cluster`、`pg_stat_progress_copy` 等；**没有通用的 `pg_stat_progress_alter_table`**，`ALTER TABLE` 只能看 `pg_stat_activity` |
| 失败/中断 | 语句报错；Online DDL 可能回滚或留下临时表 | 事务回滚；`CREATE INDEX CONCURRENTLY` 失败会留下 INVALID 索引，需要 DROP/REINDEX |
| 异步提交 | 核心没有；`pt-online-schema-change` / `gh-ost` 是外部工具 | 核心没有；`pg_repack` 等是外部工具 |

参考：
[MySQL Online DDL Operations](https://docs.oracle.com/cd/E17952_01/mysql-8.4-en/innodb-online-ddl-operations.html)、
[MySQL ALTER TABLE progress](https://docs.oracle.com/cd/E17952_01/mysql-8.4-en/monitor-alter-table-performance-schema.html)、
[PostgreSQL Progress Reporting](https://www.postgresql.org/docs/current/progress-reporting.html)、
[PostgreSQL ALTER TABLE](https://www.postgresql.org/docs/current/sql-altertable.html)。

EuGraph 选择异步，是因为：

- ADD 需要先等旧 pin、再扫描目标标签做歧义校验，期间还要用 marker 拦截冲突写；
- DROP 需要按 label/edge type 扫描并删除物理属性行，不能放在单个大事务里；
- 这两类操作都可能耗时较长，同步语句会占住客户端连接，也不利于失败重试/重启恢复。

代价是 DDL 返回“已调度”，客户端要通过 `SHOW SCHEMA TASKS` 等 `COMPLETED`；这与 MySQL/PG
“语句返回即完成”的契约不同，文档和驱动需要明确。

### 4.6 F1 / Spanner：真正的异步 DDL 先例

Google F1 的 schema change 是另一个模型：**异步 + 在线**。公开论文
[Online, Asynchronous Schema Change in F1](https://www.vldb.org/pvldb/vol6/p1045-rae.pdf)
的协议允许不同 F1 server 在不同的时间切换到新 schema，同时所有 server 都能继续读写数据。
它通过 schema lease 限制同一时间只有一个 active schema change，并把一次变更拆成多个
两两兼容的中间状态：

- 非中间状态：`absent`、`public`；
- 中间状态：`delete-only`（不可读；表/列只允许删除，索引只允许删除/更新旧条目）、
  `write-only`（可写不可读；索引对新写入维护，但查询不使用它加速）；
- 增加 required 列/索引的典型路径：
  `absent → delete-only → write-only → backfill → public`；删除反向，先 reorg 再退出。

这解释了一个关键点：**异步 DDL 不只是“丢到后台线程”，还需要中间 schema 状态和兼容性规则**，
否则不同 server/事务在旧/新 schema 下并发操作会写出孤儿数据或破坏索引。我们的
generation barrier、pending marker、tombstone 是单机、按图简化后的同类机制：
ADD 的 marker 类似“新属性可写但还不发布读”，DROP 的 tombstone 类似“先不可见、再清数据”。

Spanner 的公开 DDL API 把这种异步暴露成 **long-running operation**：

- `UpdateDatabaseDdl`（RPC/REST）提交一批 DDL，返回 operation；
- 期间可以继续读写数据库；`CREATE INDEX` 会 backfill 现有数据，可能耗时较长；
- 查询状态用 `GetOperation` / `projects.instances.databases.operations.get`，或
  `gcloud spanner operations describe`；`UpdateDatabaseDdlMetadata.progress` 提供每条语句的
  `OperationProgress`（Console 的 Operations 页也显示进度条）；
- DDL 可能产生多个 schema version；索引创建/数据校验可能跨多个版本。

参考：
[Spanner schema updates](https://docs.cloud.google.com/spanner/docs/schema-updates)、
[Manage and observe long-running operations](https://docs.cloud.google.com/spanner/docs/manage-and-observe-long-running-operations)、
[UpdateDatabaseDdlMetadata](https://docs.cloud.google.com/spanner/docs/reference/rest/v1/UpdateDatabaseDdlMetadata)。

所以三种模型可以这样摆：

| 系统 | DDL 返回 | 并发读写 | 状态查询 |
|---|---|---|---|
| PostgreSQL | 完成才返回（普通 `CREATE INDEX`/`ALTER TABLE`） | `CONCURRENTLY`/online 操作允许部分并发 | `pg_stat_progress_*`（无通用 ALTER TABLE） |
| MySQL | 完成才返回（online DDL 允许并发 DML） | 是 | `performance_schema` stage 进度 |
| F1 / Spanner | 异步 operation/协议 | 是 | Spanner operation API / progress metadata；F1 论文讲协议 |
| EuGraph | 返回“已调度” | 是（ADD 期间对冲突写做 marker 拦截） | `SHOW SCHEMA TASKS` |

EuGraph 是单机、按图 schema，不需要 F1 那么复杂的 lease/多 server 状态机；但“异步 + 中间状态 +
可查询进度”的方向和 F1/Spanner 一致，而不是 MySQL/PG 的同步语句模型。

---

## 5. `ALTER ... ADD PROPERTY`

### 5.1 前置检查（同步，任务入队前）

- 目标标签/关系类型存在。
- 属性不存在（active）；如果同名属性已 tombstone 且 drop 任务未完成 → `SchemaChangeInProgress`。
- 类型名合法；`ANY` 允许，但 `PRIMARY KEY` 不适用（ADD 不涉及 PK）。
- 索引依赖：
  - 标签：目标标签上存在引用该属性名的索引（强/弱/唯一）→ 拒绝，列出索引名；
    以及**其他标签的强 accessor** 指向 `(L, p)` 的索引 → 同样拒绝。必须先 `DROP INDEX`。
    弱索引在加列后取值语义会变，不能继续用旧条目。
  - 关系：目标类型上存在引用该属性名的索引 → 拒绝。
- 没有同目标的其他 pending schema DDL。

### 5.2 标签 ADD 的歧义校验

先明确“家”的规则（[property_home.hpp](../../src/common/types/property_home.hpp)）：

> 顶点实际持有的、**声明了**该键的每个标签各算一个家；**列存在即算，值可以是 NULL**。
>
> `__anon__` 里该键**有值**才算一个家。

因此 `ALTER LABEL L ADD PROPERTY p T` 之后，冲突条件不是只看 `__anon__`：

- 顶点只有 L，且 `__anon__.p` 没有值，也没有其他持有标签声明 p → 只有 L 一个家，
  `n.p` 返回 null，不歧义。
- 顶点有 L，且 `__anon__.p` 有值 → L（声明列，NULL）+ `__anon__`（有值）两个家，
  `n.p` / `SET n.p` 都会报 `AmbiguousProperty`。
- 顶点有 L，且还持有另一个**声明了 p** 的标签 M（无论 M.p 是否有值）→ L + M 两个家，
  同样歧义。多标签场景不能只扫弱空间。
- 旧事务在 ADD 之前 pin 旧 schema，即使数据原本干净，也可能在任务窗口内把 p 写到 `__anon__`；
  barrier + pin drain + pending marker 就是为关闭这个窗口。

校验算法（在任务内、旧 pin 排空之后）：

1. 先算出候选冲突来源：`__anon__` 是否注册了 p；以及除 L 之外，**还有哪些标签声明了 p**。
   两者都为空 → 不可能产生第二个家，跳过扫描（但仍保持 pending marker，防止任务期间新增）。
2. 否则扫描目标标签：`scanVerticesByLabel(L)`，对每个 vid：
   - 读取 `getVertexProperties(vid, __anon__)`，检查 p 的 `prop_id` 是否有值；
   - 读取 `getVertexLabels(vid)`，检查是否持有任何“声明 p 的其他标签”。
3. 有冲突 → 任务 `FAILED`，记录冲突数量/样例；schema 不变（仍是 barrier 版本，内容与开始时一致）；
   移除 pending marker；用户可清理 `__anon__.p`（`REMOVE n.p`）或移除冲突标签（`REMOVE n:M`）
   后重试。
4. 无冲突 → 发布带新属性的 schema；进入 drain。

不自动迁移弱值：本期不做 `MIGRATE`。这样行为可预测，也避免 DDL 期间的大规模数据重写。

### 5.3 pending marker（ADD 专用）

ADD 任务期间（从任务入队到 drain 完成）维护一个按图、按 `(label, property)` 的 pending 集合，
写路径检查：

- 拒绝把**非 NULL** 值写到待加属性：
  - `CREATE (n:L {p: ...})` / `MERGE (n:L {p: ...})`；
  - `SET n.p = ...` / `SET n::M.p = ...`（当 n 持有 L；无论当前会解析到 L、弱空间还是其他标签，
    发布后都会多出 L 这个家）。
- `SET n.p = null` / `REMOVE n.p` 是删除，允许（会减少冲突，不制造新的家）。
- 拒绝制造“L + 另一个声明 p 的标签”的组合：
  - 给“已持有声明 p 的其他标签 / 已有 anon p 值”的顶点 `SET n:L`；
  - 给“已持有 L”的顶点 `SET n:M`（M 是声明 p 的其他标签）；
- `CREATE` / `MERGE` 一个同时带 L 和声明 p 的其他标签的顶点（即使本次没写 p）。
- 错误：`SchemaChangeInProgress: property 'p' on label 'L' is being added; retry later`（可重试）。
- 不涉及 p 的写入、以及不声明 p 的标签操作不受影响。

实现上建议在写算子的目标解析处统一查询一个 `PendingSchemaChanges`（图级），不要在每个算子
里散落分支。DROP 的 marker 语义见 §6.3，和 ADD 共用同一张 pending 表。

### 5.4 任务流程

```text
1. 解析/前置检查；持久化 task(PENDING)；安装 pending marker
2. 发布 barrier：schema 内容不变，generation G1；新事务 pin G1
3. waitNoPinsOlderThan(G1)：旧事务结束
4. 歧义扫描（§5.2；关系类型跳过）；有冲突 → FAILED + 移除 marker，结束
5. 发布新属性：generation G2；task = PUBLISHING
6. waitNoPinsOlderThan(G2)：pin 在 G1 的事务结束（marker 仍拦截它们写 p / SET n:L）
7. 移除 marker；task = COMPLETED，删除 task record
```

- 第 2 步的 barrier 让“任务开始后新起的事务”pin G1，而不是继续 pin 旧 generation；
  marker 保证它们不会写 p。这样第 3 步只需要等真正的旧事务。
- 第 6 步不能省：G1 事务看到的是旧 schema（没有 p），发布后它们仍可能尝试写 p；
  marker 会拦截，但要等它们全部结束才能撤 marker。
- 如果第 3/6 步等待超时：任务保持 `PENDING`/`DRAINING`，marker 不撤；可重试。
  - 发布前超时：schema 不变，安全。
  - 发布后超时：属性已可见，新事务可正常写；旧 G1 事务被 marker 拦截，直到 drain 完成。
- 崩溃恢复按 §4.3 执行；marker 从 task record 重建。

### 5.5 关系类型 ADD

边是纯强模式，没有 `__anon__`，不存在“多个家”的歧义；但它有另一个竞态：
DML 会对已存在的关系类型隐式扩列（#317），如果 ADD 期间旧/新事务把 p 写成 `ANY`，
发布 typed p 时就会冲突。因此边 ADD 仍然走同一套 barrier/pin-drain/marker：

- 属性已存在（包括 DML 隐式加的 `ANY` 列）→ 报 `PropertyAlreadyExists`，不静默改类型。
- 入队后安装 pending marker：拒绝在 T 上写 p（`CREATE` / `MERGE` / `SET` 的隐式扩列路径），
  避免任务期间把 p 加成 `ANY`。
- `waitNoPinsOlderThan(G1)` 等旧事务结束后再发布。
- 旧事务可能在 barrier 之前已经通过隐式扩列把 p 加成 `ANY`；pin drain 后要**重新读取
  `EdgeLabelDef`**，发现 p 已存在则任务失败（`PropertyAlreadyExists`），不发布 typed p。
- 跳过 §5.2 的歧义扫描（没有弱空间/多标签家）。
- 发布 typed p；等旧 pin drain；撤 marker。
- 索引依赖同 §5.1；边的属性必须先声明才能建边索引。

---

## 6. `ALTER ... DROP PROPERTY`

### 6.1 前置检查

- 目标存在，属性是 active（不是 tombstone）；`IF EXISTS` 时不存在直接 no-op。
- 不是标签主键列。
- 没有索引引用该属性（强/弱/唯一）；检查范围包括：
  - 目标标签 L 自己的索引；
  - **任意标签**上以 `n::L.p` 为 accessor 的强索引（`source_label_id == L` 且属性名匹配）。
  有则拒绝并列出索引名，先 `DROP INDEX`。
- 没有同目标的其他 pending schema DDL（尤其是同名属性的 ADD 或 DROP）。
- 关系类型同样检查；边属性删除后，要防止 DML 隐式扩列把它“复活”（见 §6.5）。

### 6.2 tombstone 与 `prop_id`

`prop_id` 在每个 Label/EdgeLabel 内单调递增、**永不复用**。当前 `next_prop_id = properties.size()`，
所以 DROP **不能 erase** `PropertyDef`，否则后续 id 前移、KV 数据读错列。

本期采用：

```cpp
struct PropertyDef {
    uint16_t id;
    std::string name;
    PropertyType type;
    bool required = false;
    std::optional<PropertyValue> default_value;
    bool deleted = false;   // 新增：逻辑删除槽位
};
```

- `LabelDef.properties` / `EdgeLabelDef.properties` 保留 tombstone，`properties.size()` 继续作为
  `next_prop_id`。
- 所有用户可见路径过滤 `deleted`：
  - binder / planner / `resolvePropertyHome` / `SET` 目标解析；
  - `DESCRIBE LABEL` / `DESCRIBE RELATIONSHIP`；
  - `keys()` / `properties()` / `db.schema.*` / `SHOW`；
  - 索引 DDL 的 accessor 校验。
- 所有“按属性名找 `PropertyDef`”的内部 helper（如 `findPropId`、`findPropertyDefByName`）默认
  只返回 active 定义；需要遍历 tombstone 的场景（purge、重新分配槽位、元数据编码）单独提供入口。
  否则重新 ADD 同名属性会被旧 tombstone 误判为“已存在”。
- `pk_prop_ids` 不能指向 tombstone；DROP PK 直接拒绝。
- 重新添加同名属性 → 追加新的 active `PropertyDef`，分配新 `prop_id`；旧 tombstone 保留。
- 元数据编码新增 `deleted` 字段；按 §1.3 不保留旧格式兼容。

### 6.3 任务流程

DROP 也采用和 ADD 对称的 **pre-drain**；不能“先发布删除、再等旧事务”，否则在 Raft 下
旧事务的写会排在删除 entry 之后。

```text
1. 解析/前置检查；持久化 task(PENDING)；安装 DROP pending marker
   （阻止对 L.p / T.p 的非 NULL 写入）
2. 发布 barrier G1：schema 内容不变；新事务 pin G1
3. task = DRAINING；waitNoPinsOlderThan(G1)：旧事务（pin < G1）结束
4. 发布删除后的 schema G2：属性标记 deleted；新事务看不到
5. task = PUBLISHING；waitNoPinsOlderThan(G2)：pin 在 G1 的事务结束
   （marker 在这段期间继续拦截它们写 L.p / T.p）
6. 移除 marker；task = PURGING；按 §6.4 扫描并删除物理数据
7. task = COMPLETED，删除 task record
```

- DROP pending marker 只拦截**非 NULL** 的 `L.p` / `T.p` 写入（包括 `CREATE` / `MERGE` /
  `SET`、边隐式扩列路径，以及旧事务在任务开始后发起的写）；`SET n.p = null` / `REMOVE n.p`
  是删除，允许。DROP 不需要像 ADD 那样拦截标签组合：目标属性即将消失，不会新增第二个家。
- 逻辑删除在 **G2 发布**时生效：`DESCRIBE` 从此时起不显示，binder 对新事务拒绝 `n::L.p`，
  `n.p` 不再把 L 算作家。语句返回的 `scheduled` 不等于 G2 已发生；以 `SHOW SCHEMA TASKS`
  为准。
- 旧事务（pin < G1）在步骤 3 前可以继续读 p；任务开始后对 p 的**新写入**被 marker 拦截，
  返回 `SchemaChangeInProgress`。任务开始前已经提交、或已经开始执行但尚未提交的 p 写，
  在 drain 结束后随列一起删除。
  步骤 4 发布后不再有人能写 L.p：pin < G1 已 drain；pin 在 G1 的事务被 marker 拦截；
  新事务看到的新 schema 已无 p。
- 因此不存在“DROP 发布后旧事务写 p、再被 purge”的情况；任务 `COMPLETED` 表示物理数据已清完。
- 新事务在 DROP 之后写 `n.p`：L 不再声明 p，写入目标按其余的家解析（可能落到 `__anon__`
  或其他仍声明 p 的标签）；不会写回 L 的旧 `prop_id`。如果落到弱空间，不会被本任务的 purge
  删除（purge 只删 L 的旧 `prop_id` 行）。
- 失败/恢复：G1/G2 之前失败 → 移除 marker，schema 不变；G2 之后 purge 失败 → 保持
  `PURGING`，marker 已在 G1 pin drain 后移除，重试 purge；重启恢复按 §4.3。

### 6.4 物理清理

| 目标 | 扫描 | 删除 |
|---|---|---|
| 顶点标签 L | `scanVerticesByLabel(L)` | `deleteVertexProperty(vid, L, prop_id)` |
| 关系类型 T | `scanEdgesByType(T)` | `deleteEdgeProperty(eid, T, prop_id)` |

- 分批事务（参考 `IndexBuildService` 的 batch/session 模式），每批提交；进度写入 task record。
- 删除不存在的属性行是 no-op；任务可重试、幂等。
- 不修改顶点/边存在性、邻接、统计计数；不涉及 `vertex_existence`。
- 索引必须先删；因此清理期间没有索引条目需要同步维护。
- 物理删除完成后磁盘空间才真正回收；逻辑删除阶段 `SHOW SCHEMA TASKS` 显示 `PURGING`。

### 6.5 边类型 DROP 的特殊问题

边侧当前允许 DML 隐式扩列（#317 的结论：边只有单一关系类型，属性直接加在类型上）。
如果 `DROP PROPERTY p` 后用户又执行：

```cypher
CREATE ()-[:T {p: 1}]->()
```

`CreateEdgePhysicalOp` 会再次调用 `addEdgeLabelProperties`，把 p 以 `ANY` 加回来，导致
“刚删掉又复活”，并可能与 purge 任务竞争。

本期规则：

- DROP 任务 pending 期间，DROP marker 拦截 `CREATE ()-[:T {p: ...}]->()` / `SET r.p` 等
  对 `T.p` 的写入；G2 之后 tombstone 名检查阻止隐式扩列复活。
- DML 的隐式扩列路径（`CreateEdgePhysicalOp` / `MergePhysicalOp` / `SetPhysicalOp`）遇到
  **已 tombstone 的属性名**时，不再隐式添加，报
  `PropertyDropped: relationship 'T' property 'p' was dropped; re-add it with ALTER RELATIONSHIP`
  （可重试/需 DDL）。
- 真正的新属性名仍按 #317 的行为隐式扩列（`ANY`）。
- 只有 `ALTER RELATIONSHIP ... ADD PROPERTY` 能重新声明该名字（新 `prop_id`）。
- DROP 任务未完成时，同名 ADD 返回 `SchemaChangeInProgress`，避免 purge 与新建竞争。

---

## 7. `CREATE LABEL` / `CREATE RELATIONSHIP`

### 7.1 `CREATE LABEL`

1. 解析列/类型/主键；严格类型名校验。
2. meta 创建 `LabelDef`（属性、`pk_prop_ids`），data 创建 per-label 表。
3. 如果有 `PRIMARY KEY`：
   - 生成确定性唯一索引名 `idx_<label>_<pk...>_unique`；
   - 新标签为空，索引构建应很快完成；建立并等待可用（或按空表直接置 PUBLIC）；
   - 失败时补偿删除刚建的标签/表，返回错误。
4. 返回 `Label created: ...`。

已存在标签：

- 无 `IF NOT EXISTS` → `LabelAlreadyExists`。
- `IF NOT EXISTS` 且声明完全一致 → `Label already exists: ...`（no-op）；同时确认主键唯一索引
  存在，缺失时报 `PrimaryKeyIndexMissing`，不能返回“有 PK 但没有唯一索引”的坏状态。
- 声明不同 → 报错，提示用 `ALTER LABEL ... ADD PROPERTY` 演进。

自动建出的空标签（DML `CREATE (n:L)`）：

- `CREATE LABEL L` 视为已存在；加列请用 `ALTER`。
- 若空标签无属性、无 PK，`CREATE LABEL IF NOT EXISTS L`（不带列声明）可以 no-op；
  带列声明会被视为“声明不一致”而报错，需要改用 `ALTER`。
- 本期不支持给已存在标签补 `PRIMARY KEY`；需要主键的标签必须在第一次写入前用
  `CREATE LABEL ... PRIMARY KEY` 建好，或等后续 `ALTER ... ADD PRIMARY KEY` 设计。

### 7.2 `CREATE RELATIONSHIP`

1. 严格类型校验；创建 `EdgeLabelDef` + data 表（`etype_{id}` / `eprop_{id}`）。
2. 没有主键/端点约束；`directed` 保持默认 true。
3. 返回 `Relationship type created: ...`。

已存在类型（包括 DML 自动建出的类型）：

- 无 `IF NOT EXISTS` → `RelationshipTypeAlreadyExists`。
- `IF NOT EXISTS` 且声明完全一致 → no-op；不同 → 报错。
- 已有 `ANY` 列（DML 隐式扩列产生）与 DDL 声明同名不同类型 → 报错；本期没有类型收紧。
- 新属性用 `ALTER RELATIONSHIP ... ADD PROPERTY`。

### 7.3 关系唯一索引

不新增 `UNIQUE` 语法糖。关系唯一索引继续使用现有语法：

```cypher
CREATE UNIQUE INDEX idx_uknows_since
FOR ()-[r:KNOWS]-() ON (r.since)
```

- 语义：该关系类型内属性值唯一；不表达“端点对之间唯一”。
- 唯一索引只支持 ASC（DESC 拒绝）。
- 异步构建；重复值使索引进入 `ERROR`。
- 关系类型没有主键；边身份仍是内部 `EdgeId`。

---

## 8. 索引 / 主键依赖

| 操作 | 检查 | 行为 |
|---|---|---|
| `ALTER LABEL ADD PROPERTY p` | L 上任何引用 p 的索引（强/弱/唯一）；其他标签的强 accessor 指向 `(L,p)` | 拒绝，列出索引名；先 `DROP INDEX` |
| `ALTER LABEL DROP PROPERTY p` | 同上；p 是 PK | 拒绝；先删索引 / 不允许删 PK |
| `ALTER RELATIONSHIP ADD/DROP p` | T 上任何引用 p 的索引 | 拒绝，列出索引名 |
| `CREATE LABEL ... PRIMARY KEY` | 索引名冲突 | 报错；不会留下半建状态 |
| `DROP INDEX` | 异步清理 | 与 schema DDL 串行；删完后再做属性 DDL |

为什么 ADD 也要检查索引：弱索引 `ON (n.p)` 的取值会随“p 被声明为 L 的列”而变化，
旧索引条目不再与弱读语义一致；必须先删索引，后续可重建设。

---

## 9. 观测与运维

- `SHOW SCHEMA TASKS`：当前图的异步任务；客户端轮询直到 `COMPLETED` / `FAILED`。
- 日志：任务 id、目标、扫描/删除行数、冲突数量、耗时、失败原因。
- 计数：`scanned_vertices` / `scanned_edges` / `purged_rows` / `conflicts` / `waited_pins_ms`。
- 失败：
  - ADD 校验冲突 → `FAILED`，schema 不变，给出冲突数量/样例。
  - ADD drain 超时 → 任务保持 `DRAINING`，marker 不撤；新事务可写新属性，旧事务被拦截。
  - DROP drain 超时 → 发布前保持 `DRAINING`（schema 仍保留 p），发布后保持 `PUBLISHING`
    （新事务看不到 p）；marker 都不撤，直到 G2 前的旧 pin 排空。
  - DROP purge 失败/超时 → 任务保持 `PURGING`，schema 已删除，数据留待重试。
- 限制：
  - `prop_id` 是 `uint16`，单标签/类型最多 65535 个槽位（含 tombstone）；耗尽时 ADD 报错。
  - 一个图同时只允许一个 schema DDL 任务；与索引构建/清理共享队列。
  - 长时间旧事务会延迟 ADD/DROP 完成；DDL 返回“已调度”，不阻塞客户端事务。

---

## 10. 测试与验收

### 10.1 fail-before / 回归

- ADD 冲突：
  - `CREATE (n:Person)`；`SET n.age = 30`（弱值）；`ALTER LABEL Person ADD PROPERTY age INTEGER`
    → 任务 `FAILED`，`DESCRIBE LABEL Person` 不含 age，`n.age` 仍返回弱值；`n::Person.age` binder 报错。
  - 清理弱值后重试 ADD → 成功；新 `SET n::Person.age` 可写，`n.age` 返回该值。
- ADD 并发：
  - 任务 pending 期间 `SET n.age` / `SET n:Person` → `SchemaChangeInProgress`；
  - 旧事务在 marker 安装前写入弱值并提交 → 任务扫描到并失败；
  - 任务开始后（含旧事务）写 p → marker 拦截；G2 发布后新事务正常写入。
- ADD 多标签冲突：
  - 顶点同时持有 L 和声明 p 的 M → ADD L.p 任务失败（即使 M.p 为 NULL）；
  - pending 期间 `SET n:L`（n 持有 M）或 `SET n:M`（n 持有 L）被拦截；
  - `CREATE (n:L:M)`（M 声明 p）被拦截；清理标签后重试成功。
- 边 ADD：
  - pending 期间 `CREATE ()-[:T {p: 1}]->()` / `SET r.p` 被拦截，不能隐式加成 `ANY`；
  - 旧事务在 barrier 前写 p → 等其结束后重新检查；若 p 已被隐式加成 `ANY`，任务失败；
  - 干净数据上发布后，新写入按声明类型校验。
- DROP：
  - 有值/无值/有索引/是 PK 四种场景；
  - 跨标签强 accessor 依赖：`CREATE INDEX ... FOR (n:Other) ON (n::L.p)` 存在时，
    `ALTER LABEL L DROP PROPERTY p` 必须被拒绝；先 `DROP INDEX` 后成功；
  - `DESCRIBE` 在 G2 发布后隐藏（任务返回 `scheduled` 时可能尚未发布）；purge 完成后物理行不存在；
  - 重新 ADD 同名属性得到新 `prop_id`，旧数据不可见；
  - marker 安装前已经提交的 p 写 → DDL drain 后再发布删除，写随列删除；
  - 任务开始后（含旧事务）写 `n.p` / `SET n::L.p` → `SchemaChangeInProgress`；
    `SET n.p = null` / `REMOVE n.p` 允许；G2 后写 `n.p` 落到其余家（通常是 `__anon__`），
    不会被本次 purge 删除；
  - G1 事务（pin 在 G1）在 G2 之后写 p → marker 拦截，直到其结束；任务 `COMPLETED` 后不再有
    旧 pin、也不再有 L.p 写入；
  - DDL 任务重启恢复；purge 中断后重启继续；
  - 边类型 DROP pending 期间 `CREATE ()-[:T {p:1}]->()` / `SET r.p` 被 marker 拦截；
    G2 后 DML 隐式扩列报 `PropertyDropped`，DDL ADD 后可写。
- 类型校验：
  - `CREATE` / `MERGE` / `SET` / `SET +=` / `SET =` / 边 / batch 各路径的错误类型；
  - `ANY` 接受任意值；`NULL` 允许；`INTEGER→FLOAT` 精确转换；`FLOAT→INTEGER` 拒绝；
  - 失败时无部分写入。
- CREATE：
  - 空标签/空关系类型；多列；复合 PK；`IF NOT EXISTS` 一致/不一致；
  - PK 唯一索引可用于批量导入/边端点解析；重复 PK 被拒；
  - 已自动建出的空标签/类型的行为。
- `SHOW SCHEMA TASKS` 状态迁移与错误可见性。

### 10.2 验证级别

- 开发期：`cypher_parser_tests`（新 parser）、`query_executor_tests`、`index_e2e_tests`、
  `test_loader_integration` 的定向用例；
- L2：全量 `query_executor_tests` + `optimizer_tests`（类型/属性改动可能影响计划）、受影响 TCK 子集；
- L3：全量 TCK / ASan 交给 CI；
- loader：重新导入 LDBC sf0.1，确认 schema DDL/类型校验不破坏装载与 21 条查询。

### 10.3 分阶段

| 阶段 | 内容 |
|---|---|
| P0 | `SchemaDdlParser` + `SchemaDdlStatement` + `CREATE LABEL`/`CREATE RELATIONSHIP` + 严格类型名 + 文档 |
| P1 | 写路径类型校验（含 batch/loader）+ `ANY` + 错误分类 |
| P2 | 异步任务框架 + generation barrier + pending marker + ADD（标签歧义扫描、边 ADD）+ `SHOW SCHEMA TASKS` |
| P3 | tombstone + DROP 逻辑删除 + 物理 purge + 恢复/重试 + 边 DROP 防复活 |
| P4 | 文档/TCK/loader 收口；性能与长稳 |

---

## 11. 风险与回退

| 风险 | 缓解 |
|---|---|
| ADD 扫描大标签耗时，期间 p 写入/SET n:L 被拒 | 异步任务 + `SHOW SCHEMA TASKS`；明确可重试错误；文档说明 |
| 旧事务长时间不结束，ADD/DROP 延迟 | 任务保持 pending；配置等待超时；不阻塞 DDL 返回 |
| 元数据格式变更导致旧库不可读 | 明确不兼容；测试库重建/重新导入 LDBC |
| tombstone 让 `properties.size()` 增长，`uint16` 耗尽 | 监控/报错；不回收 id（硬约束） |
| 类型校验破坏既有测试/loader | 先做 fail-before；批量路径复用同一 validator；性能 A/B |
| 空数组当前被转成 monostate | 类型校验前先修 `valueToPropertyValue` 的空数组语义 |
| 边 DML 隐式扩列复活已删属性 | tombstone 名检查 + `PropertyDropped` 错误 |
| 异步任务与索引构建竞争 | 同一图串行队列；DDL 前检查索引依赖 |
| DROP 要等旧写事务 drain，期间对目标属性的写入被 marker 拦截 | 异步任务 + `SHOW SCHEMA TASKS`；等待超时保持 `DRAINING`，marker 不撤 |
| `ANY` 被滥用导致类型失控 | 仅普通列；禁止 PK；文档标注逃生口 |

回退：

- 代码层可整体 revert；未执行过 DROP PROPERTY 的库可直接回到旧代码（但元数据格式已变，
  需要重建）。
- DROP PROPERTY 的物理数据不可恢复；测试数据重新导入。
- 不提供旧 schema 格式的降级读取。

---

## 12. 多副本预留（未来：单写多读 / Raft，数据不分片）

> 本节是未来多副本架构的约束清单，不属于本期实现。假设是 **单写多读、使用 Raft**：
> Raft leader 是唯一写者，follower 按日志 apply 后提供读；每个副本持有全量数据。

数据不分片会让 DDL 免去跨分片 2PC，Raft 也让“谁写、按什么顺序写”变得明确；但**不会免去
副本间的一致性问题**。现在就应该守住下面这些约束，避免异步 DDL 的语义在复制层被破坏。

### 12.1 Raft 下的 DDL 顺序（最关键的一点）

Raft 下，**schema 变更本身是一个有序日志 entry**；DDL 的生效点是“该 entry 被 leader 提交
并在副本 apply”。因此 schema entry 的顺序必须和写命令的顺序一致；**不能采用“先发布删除、
再等旧事务”**——旧事务在删除 entry 之后提交的写命令会排在 DDL 后面，state machine 已经
看不到该属性。

本设计选择 **pre-drain**（DROP 已按 §6.3 改成和 ADD 对称的流程）：

```text
BeginDdlTask + marker → barrier G1 → wait 旧写事务 → 发布删除 G2 → wait G1 pin → purge
```

删除 entry 之前不会再有旧事务写目标属性；marker 拦截后续写入；Raft 日志里不会出现“DDL 后又写
已删列”的命令。另一种方案是写命令携带 schema version/目标 `(label, prop)`，在 apply 时
发现元素已删除就返回 `SchemaChanged`，但对兼容新增不友好，更适合索引构建等大操作。

ADD 与 DROP 都采用第一种；迁移到 Raft 时主要把 barrier/publish/task 状态做成 Raft entry，
而不是本地 meta 写入。

一个 Raft 下的 DDL 生命周期大致是：

```text
Client → Leader:
  precheck → propose BeginDdlTask (Raft) → committed → 返回 scheduled
Leader task:
  ADD:  marker + barrier G1 → drain old pins → validate → propose PublishAdd (G2)
        → committed/applied → drain G1 pins → propose CompleteTask
  DROP: marker + barrier G1 → drain old pins → propose PublishDrop (G2)
        → committed/applied → drain G1 pins → purge → propose CompleteTask（leader + 本地重放）
Follower:
  按日志顺序 apply；schema version = applied index 对应的版本；
  不执行 DDL、不排队 DDL task，只提供该版本上的读。
```

### 12.2 Raft group 粒度与读副本

- **Raft group 粒度**：可以每图一个 Raft group（DDL/故障隔离更好，但组数多），也可以整库一个
  group（日志全局有序、实现简单，但所有图的 schema 变更串行）。这需要和 GraphManager /
  catalog 一起定；如果每图一组，跨图 DDL 没有原子性需求，反而简单。
- **读副本**：follower 在 `applied_index` 上服务读；`DESCRIBE`/binder 必须用该 index 对应的
  schema，而不是本地最新 meta。DDL 后读 follower 需要 `wait for applied_index >= X` 或
  路由到 leader；`SHOW SCHEMA TASKS` 应以 leader 为准（follower 可返回 `NotALeader` 或
  只报告本地 apply 状态）。
- **leader 变更**：DDL task 记录必须随 Raft 状态机复制；新 leader 按 term/index 接管 pending
  task，旧 leader 被 term/lease fence。客户端重试要用 task id 做幂等。
- **日志压缩/快照**：Raft snapshot 必须包含 schema、tombstone、`next_prop_id`、DDL task
  record 和（逻辑删除后的）数据状态；不能只靠重放全部 DDL entry，否则新副本/恢复可能复活
  已删列。

### 12.3 Raft 下的其他约束

1. **schema 变更和数据变更同一条 Raft log**：`ALTER/CREATE/DROP` 的提交点必须是一个 Raft log
   index；所有副本按同一顺序 apply。不能在 leader 上只改本地 meta，再异步“补发” schema。
2. **只有 leader 执行/排队 DDL**：follower 收到 DDL 返回 `NotALeader` 或转发；DDL 任务要有
   leader epoch/term 的 fencing，旧 leader 在失去租约后不能继续 publish/purge。
3. **ID/版本由 leader 分配并复制**：`prop_id`、tombstone、`next_prop_id`、schema generation
   都必须由日志确定；follower 不能各自 `bump` 或分配，否则同一逻辑 schema 的 id 会分叉。
4. **follower 有 `applied_schema_version`**：`DESCRIBE`/binder 用“已应用到本副本的 schema
   版本”，不能读本地 meta 超前于数据。客户端在 DDL 后读 follower 时，需要支持
   “wait for schema_version >= X”或强制读 leader 的语义。
5. **DDL task 记录也要复制**：ADD/DROP 的 task record、generation、marker 所需信息必须随
   schema 变更一起持久化/复制；leader 故障后新 leader 能续跑或安全回滚，旧 leader 被 fence。
6. **purge/backfill 要么走日志，要么可确定性重放**：
   - 物理复制：把属性行删除/索引条目作为日志记录复制，follower 不做独立决策；
   - 逻辑复制/本地重放：task 必须幂等、可重入，按 `(label_id, prop_id, generation)` 确定目标；
     新副本 bootstrap 时必须带上 schema/tombstone，不能把已删列的数据“复活”。
7. **长读/旧快照与 purge**：leader 的 `waitNoPinsOlderThan` 只覆盖本机事务；follower 上的长读
   快照可能仍需要旧列数据。要么延迟物理 purge 到所有副本的最老快照推进，要么用 MVCC/快照
   保留策略；不能只按 leader 的 pin 判断。
8. **索引构建状态要可复制**：`CREATE INDEX` 的 BUILDING/PUBLIC 状态、回填进度、失败态在
   副本间必须有明确语义。是 leader 构建后复制条目，还是各副本本地回填，需要单独拍板；
   不能出现 leader 已 PUBLIC、follower 仍 BUILDING 却对外声称一致的情况。
9. **DDL 的持久化/确认级别**：schema change 至少要在 quorum 上提交后才对客户端确认
   “scheduled/durable”；否则 leader 故障可能丢 DDL，而客户端已经看到成功。具体同步/异步
   复制级别要和 RPO/RTO 一起定。
10. **备份/恢复包含 schema task 与 tombstone**：否则恢复后会重新出现已删除属性，或留下
    半完成的 ADD/DROP。
11. **可观测性**：除 `SHOW SCHEMA TASKS` 外，需要暴露 leader epoch、日志位置、每个副本的
    `applied_schema_version`、复制延迟、任务在各副本的 apply 状态。
12. **故障测试**：在每个阶段 kill leader（validation/publish/drain/purge）、旧 leader 复活、
    副本长时间落后、follower 长读快照、bootstrap 新副本、备份恢复；验证不重复 DDL、不复活
    已删数据、不出现 schema 分叉。

**不需要照搬 F1 的完整状态机**：F1 的 per-element `delete-only`/`write-only` 是为了解决
“无全局成员、不同 server 不同时间切换”的问题；EuGraph 是单机按图 schema，未来多副本也可以
用“单一有序日志 + 每副本原子应用 schema version + 事务 schema pin”来实现。中间状态只需
保留在 **DDL 任务/marker** 这一层，不需要让每个元素在查询层有独立的可见性状态。真正需要
从 F1 借的是：schema lease/fencing、兼容的中间阶段、以及“变更期间所有副本都能继续读写”的
目标，而不是照抄它的状态数量。

---

## 附录 A：DROP LABEL / DROP RELATIONSHIP（后续，不在本期）

存储侧已有物理清理，handler 尚未暴露；设计成与本期 DROP PROPERTY 同构的异步 DDL 即可：
逻辑隐藏 → 等旧 pin → 物理清理 → 完成。以下是既有存储分析，保留供后续实现参考。

### A.1 DROP LABEL

涉及表：

| WT 表 | 用途 | 清理方式 |
|---|---|---|
| `table:label_fwd_{id}` | 标签正向索引 | 整表 drop |
| `table:vertex_data` | 标签记录 + 属性（全局表） | 按 `label_fwd` 枚举 vid，删 `{vid}{0x00}{label}` 与 `{vid}{0x01}{label}` 前缀 |
| `table:vertex_existence` | 顶点存在表 | 不删；顶点本身保留 |

流程：扫描 `label_fwd` → 逐 vid 删标签记录和属性 → drop `label_fwd_{id}`。读取侧删完后
自然查不到该标签；同顶点其他标签不受影响。元数据侧需要 tombstone（`GraphSchema::deleted_labels`
已预留/未接线）。

### A.2 DROP RELATIONSHIP

| WT 表 | 用途 | 清理方式 |
|---|---|---|
| `table:etype_{id}` | 边类型索引 | 整表 drop |
| `table:eprop_{id}` | 边属性 | 整表 drop |
| `table:edge_index` | 全局邻接索引（key 含 label_id） | 按 etype 枚举边，逐条删 |
| `table:vertex_data` | 邻接缓存（kind 0x02/0x03） | 按端点 state 删缓存 key |

流程：扫描 `etype` 收集 `(src,dst,edge_id)` → 按 src/OUT、dst/IN 清理 `vertex_data` 缓存或
`edge_index` → drop `etype` + `eprop`。读取侧删完后自然查不到。元数据侧
`deleted_edge_labels` 已预留/未接线。

### A.3 与本期共用的部分

- 异步任务框架、task record、`SHOW SCHEMA TASKS` 状态机；
- generation barrier / pin drain；
- 索引依赖检查（先 DROP INDEX）；
- 逻辑删除 → 物理清理 → 重启恢复。

DROP LABEL 还需要额外处理：顶点可能在删除后仍持有其他标签；`vertex_existence` 保留；
边端点引用/主键索引的级联语义需要单独设计。

---

## 附录 B：与隐式 DDL 的关系

- 顶点 DML **不扩列**：未声明键写 `__anon__`（`strong-weak-hybrid.md` 的当前语义）。
- 边 DML 允许对已存在类型隐式扩列（#317 的结论），新增列类型通常是 `ANY`；
  本设计只在“已 tombstone 的属性名”上禁止复活。
- `CREATE (n:NewLabel)` 仍会自动建空标签；`CREATE ()-[:NEW]->()` 仍会自动建空关系类型。
  这些隐式创建的 schema 对象可以后续用 `ALTER ... ADD PROPERTY` 加列。
- 显式事务内的隐式 schema 新增与事务 pin 的已知问题（同事务后续语句看不到新元素）不在本期修复；
  作为独立的 schema overlay / 事务可见性工作跟踪。

---

## 附录 C：源码入口

| 层 | 位置 |
|---|---|
| DDL parser | `src/query/parser/index_ddl_parser.*`、`database_ddl_parser.*`（新增 `schema_ddl_parser.*`） |
| 执行入口 | `src/query/executor/query_executor.cpp`（index DDL 同层） |
| 元数据 | `src/storage/meta/async_graph_meta_store.*`、`meta_codec.*` |
| 数据清理 | `src/storage/data/i_async_graph_data_store.hpp`、`sync_graph_data_store.*` |
| schema 版本/pin | `src/storage/session/schema_generation_tracker.hpp`、`schema_pin.hpp` |
| 类型/值 | `src/common/types/graph_types.hpp`、`src/query/physical_plan/operator/property_value_convert.hpp` |
| 现有索引异步构建 | `src/storage/index/index_build_service.*`、`index_builder.cpp` |

相关文档：

- [strong-weak-hybrid.md](../features/strong-weak-hybrid.md)：强/弱空间、家、读写的当前语义。
- [metadata-service-design.md](metadata-service-design.md)：meta store / GraphSchema。
- [index_design.md](index_design.md)、[online-index-build-design.md](online-index-build-design.md)：索引与异步构建。
- [kv-encoding.md](kv-encoding.md)：属性/标签 KV 编码。
- [cypher-syntax.md](../query/syntax/cypher-syntax.md)：语法参考（本设计落地后同步）。
