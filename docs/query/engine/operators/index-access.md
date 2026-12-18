# 索引方向、IndexProbe 与 DynamicIndexJoin

> 状态：当前设计。
> 本文内容：索引方向（ASC/DESC）、IndexProbe operator and rule split、Dynamic IndexJoin：单次 Source 消费。

## 索引方向（ASC/DESC）

> 范围：索引 accessor 的逐列 ASC/DESC、IndexProbe 与 DynamicIndexJoin；CBO 成本化与
> c9/LDBC 优化属于后续工作。实现决策见 §11.1，验证见 §11.2。
>
> 关联：[vle.md](vle.md)、

### 0. 决策摘要

- 索引 accessor 支持逐列 `ASC|DESC`，默认 `ASC`，语义对齐 PostgreSQL/MySQL 8：
  `CREATE INDEX idx FOR (n:Message) ON (n.creationDate DESC, n.id ASC)`。
- 复合索引支持混合方向；正向扫描即得到 `(a DESC, b ASC)` 的顺序。
- **不做兼容/迁移**：无用户、无历史数据；改索引编码/元数据后重新导入 SF1/SF0.1
  并重建索引即可。不写双格式读取、不写迁移脚本。
- 索引 PR 只做索引层：DDL/metadata、编码、builder/maintenance、scan cursor、
  物理 IndexScan、SHOW/EXPLAIN、测试。**CBO 的 order/index selection 不在这个 PR**。
- 为避免 DESC 索引被尚未方向感知的优化器错误使用，索引 PR 在 index selection 里
  **跳过任何带 DESC accessor 的索引**；ASC 索引行为不变。优化器阶段再解除该 guard。
- c9 方向性索引：`(creationDate DESC, id ASC)`；索引 PR 负责可创建、可正确
  equality/range/scan；优化器阶段再把它用于 streaming TopN + friend lookup。

### 1. 目标与非目标

**目标（索引 PR）**

1. DDL 支持 `ASC/DESC`，默认 `ASC`；vertex/edge 二级索引均支持。
2. 索引元数据/目录/SHOW INDEXES/EXPLAIN 携带方向。
3. 方向感知的 key 编码，支持复合混合方向；ASC 分量的编码保持现有语义。
4. 索引 builder、insert/update/delete、compaction、drop 全部方向感知。
5. equality / range / prefix / composite scan 的方向语义与测试。
6. 物理 `IndexScanPhysicalOp` 支持方向（正向扫描，无 reverse cursor）。
7. 重新导入 SF1/SF0.1 并重建索引的路径与验证。
8. 完整测试覆盖，包括现有 ASC 查询的 0 回归。

**非目标（不在本设计范围）**

- CBO 的 `indexProvidedOrder`/`findPhysProp`/streaming Sort/TopN/cost；
- `GenerateIndexScan` 的方向感知条件/range 选择；
- c9 的 friend lookup/rule/cost、c9 order-driven 的 order-driven early stop；
- reverse cursor（ASC 索引倒读）——不作为本设计 需求；需要单独提案；
- `NULLS FIRST/LAST` 语法（保持现有 null 排序语义，见 §4）；
- 唯一/PK 索引的 DESC（见 §3 的明确范围）。

### 2. 不做兼容 / 重新导入

- 没有外部用户和历史数据；索引 key 编码/元数据可以直接改。
- 不实现双格式读取、不写 schema/索引迁移；不保留旧 key 的兼容分支。
- 当前实现：
  1. 重新导入 SF1/SF0.1 数据（现有 benchmark 导入脚本）；
  2. 按 benchmark 的索引定义重建索引（含新的方向索引）；
  3. 运行 21 条 LDBC 与索引/全量测试。
- 旧数据目录只需重新导入；索引编码版本可以 bump；不需要读旧索引。
- 索引 PR 的测试数据全部从空库创建；不依赖旧 key。

### 3. DDL 与元数据

#### 3.1 语法

```sql
CREATE INDEX idx_msg_date_id FOR (n:Message) ON (n.creationDate DESC, n.id ASC)
CREATE INDEX idx_person_name FOR (n:Person) ON (n.firstName)          -- 默认 ASC
CREATE INDEX idx_edge FOR ()-[r:KNOWS]-() ON (r.creationDate DESC)
```

- 每个 accessor 后可选 `ASC` / `DESC`，缺省 `ASC`；
- 非法 token/重复方向/空 accessor 明确报错；
- `SHOW INDEXES` 展示 `(property ASC|DESC, ...)`；`EXPLAIN` 的 IndexScan
  details 也展示方向。

#### 3.2 数据模型

- `IndexPropertyAccessor`（parser）增加 `bool ascending = true;`
- `IndexAccessorDef`（schema/catalog）增加 `bool ascending = true;`
- `IndexDef` 通过 `accessors` 携带方向；`prop_ids` 仍按 accessor 顺序；
  **edge 索引也写 `accessors`**（`is_strong=false`，与 `prop_ids` 同序），
  方向只有一个来源；`createEdgeIndex` 保留为全 ASC 的兼容入口，内部走
  `createEdgeIndexWithAccessors`；edge 表名/扫描仍用 `prop_ids`（不变）；
- schema/meta 的序列化/反序列化包含方向；
- index id/unique/state/encoding_version 不变逻辑，但 encoding_version 可以提升
  （不做旧版本读取）；当前非唯一索引 v2，唯一索引 v3。

#### 3.3 范围限制（设计决策，不是阶段）

- **唯一索引 / PK 索引保持 ASC**：它们主要用于身份/等值查找与边引用，
  方向对访问路径没有收益，先避免改动 edge reference/PK lookup 的编码假设。
  DDL 对 `UNIQUE`/PK 指定 DESC 时返回明确错误。
- 二级（非唯一）vertex 索引和 edge 索引支持方向。
- 如果后续确实需要唯一 DESC 索引，再单独提案；不在本设计内留下半支持状态。

### 4. Key 编码

#### 4.1 现有编码

`IndexKeyCodec::encodeSortableValue` 已经是 order-preserving ASC 编码：

```text
null: 0x00
bool: 0x01 + 0/1
int64: 0x02 + sign-flipped big-endian
double: 0x03 + sign-flipped big-endian
string: 0x04 + escaped bytes + 0x00 0x00
```

`encodeIndexKey(values, entity_id)` = 各分量 ASC 编码 + 8 字节大端 entity_id。

> 上面的 entity_id 后缀布局只适用于**非唯一 v2**。唯一索引（含 PK）使用 v3：
> key = 索引值编码，value = 8 字节 entity_id + payload；详见
> [index_design.md](../../../storage/index_design.md) 的「唯一索引布局」。

#### 4.2 方向编码

- ASC 分量：保持现有编码字节不变；
- DESC 分量：对**该分量的整个 ASC 编码**按字节取反（包括类型 tag、string
  的 escape/终止符）；
- 复合 key：按 accessor 顺序拼接 `encode(value_i, direction_i)` + entity_id；
- entity_id 后缀保持大端 ASC，作为同 key 的 tie-breaker；排序语义只由显式
  accessor 决定。需要确定性 tie 时，把第二列显式加入索引（c9 的 `id`）。

**为什么按分量取反**：order-preserving 编码的字节序 = 值序；逐字节取反后
字节序 = 值序的逆序，且复合拼接后仍然可字典序比较。不能只反转整个 key
（那会把所有分量都变成 DESC），也不能靠 cursor 反向（混合方向做不到）。

#### 4.3 Null / 类型 / 排序

- null 在 ASC 中排最前（0x00）；DESC 取反后排最后。本设计不引入
  `NULLS FIRST/LAST`，文档与测试固化该行为。
- 可索引/有序类型沿用现有规则（int/float/bool/string；数组不可索引；
  temporal 等沿用 `orderablePropertyType` 的现有约束）。
- 同值 tie 由 entity_id ASC 决定；用户可见顺序只保证 accessor 列。

### 5. 扫描与 cursor

#### 5.1 正向扫描

方向编码后，索引表的**正向**字典序就是 accessor 顺序（混合方向）。
不需要 reverse cursor；`IndexScanPhysicalOp` 正向扫描即可。

#### 5.2 equality / range / prefix

- equality：所有分量按各自方向编码后做精确前缀；
- range：value-space 的 lower/upper 经方向编码映射到 key-space：
  - ASC 分量：值序与 key 序一致；
  - DESC 分量：值序反转，因此 value lower/upper 在 key-space 中交换；
- composite：等值前缀 + 首个非等值分量的 range；后续分量仅在等值前缀后
  参与 order；
- prefix：ASC string 沿用现有 prefix cursor；**DESC string 的 prefix 也按
  “编码前缀取反”实现**（取反后的 prefix 仍是复合 key 的字节前缀，匹配集合
  连续）；测试必须覆盖含 0x00 escape 的字符串；
- inclusive/exclusive 语义在 value-space 定义，由统一 helper 转换为
  key-space 边界；不要在多个 lowering/rule 里各自实现。

#### 5.3 API/实现点

- `IndexKeyCodec` 增加 direction-aware 的 encode/prefix/range 辅助；
- `ISyncGraphDataStore`/`AsyncGraphDataStore` 的 index scan API：
  - 增加/传递索引方向（或由 index_id 从 catalog 解析）；
  - equality/range/prefix/composite 的 start/end 构造方向感知；
  - `IIndexScanCursor` 仍是 `next()`；`IndexScanCursorImpl` 的 bound 检查
    使用 key-space，不变；
- `IndexScanPhysicalOp` 接收方向（从 index 定义/descriptor），explain 展示；
- 索引 builder/维护使用同一 codec，保证写入与扫描一致。

### 6. 索引构建与维护

- `IndexBuilder`/build service：按 accessor 方向写 key；
- insert/update/delete：方向感知 key 生成；
- compaction / index state / drop：与方向无关但 key 编码一致；
- unique/PK：保持 ASC（§3.3）；唯一性验证逻辑不变；
- edge index：value 中的 adjacency payload 不变，仅 key 的属性分量方向化；
- 重新导入 SF1/SF0.1 后重建索引；index build 时间记录在验收里。

### 7. 优化器边界（本设计不扩展 CBO）

本设计 **不**改 `indexProvidedOrder`/`findPhysProp`/streaming Sort/TopN/cost，
也不做方向感知的 `GenerateIndexScan`。为避免 DESC 索引被现有（只理解 ASC 的）
访问路径错误使用：

- 在 optimizer/analysis 加一个共享判定 `indexUsableByAscOptimizer`
  （全部 accessor 均 ASC），并在**所有**索引候选收集点使用：`GenerateIndexScan`
  主循环、`IS NOT NULL` 全索引扫描、`ResolveIndexProbe`、`GenerateIndexJoin`
  反链、`varlen_or_conditions::findUsableIndex`、`prune_varlen_or_filters::
  findUsableIndex`。只 guard 一个点不够：`indexProvidedOrder`（order_analysis /
  memo / task / physical_properties）以 `scan.index_id` 为键**无条件假设 ASC**，
  任何一处漏选都会产生错误的顺序声明；
- ASC 索引的现有查询行为/计划/性能必须 0 回归；
- DESC 索引在索引 PR 里通过**直接 index scan API/物理算子测试**验证，
  不通过 CBO 选路；
- 优化器阶段（单独 PR）再做：
  - index condition/range 的方向感知；
  - `indexProvidedOrder` 使用 accessor 方向、`findPhysProp`/streaming Sort/TopN；
  - CBO/cost；解除 guard；
  - c9 的 friend lookup + rule/cost + 早停；LDBC 验证。

guard 是**有意的正确性边界**，不是永久限制；优化器 PR 必须同一提交移除并加
方向索引的选路测试（见 §11.3：已在方向感知优化器阶段移除）。

### 8. 单 PR 工作清单

按模块列出（不是阶段；全部在本设计内完成）：

- **parser/DDL**：`ASC|DESC` 解析、默认值、错误；`IndexPropertyAccessor.ascending`；
- **schema/catalog/meta**：`IndexAccessorDef.ascending`、序列化、clone/eq/hash、
  SHOW INDEXES/EXPLAIN 方向；
- **key codec**：方向编码、prefix/range helper、entity suffix、null/string/
  composite 单测；
- **index builder/maintenance**：写入/更新/删除/compaction/build/drop 方向化；
- **storage scan**：equality/range/prefix/composite 方向化；API/结果测试；
- **physical IndexScan**：方向传递、explain、range/equality/prefix 执行；
- **optimizer guard**：跳过 DESC 索引，ASC 0 回归；
- **数据/benchmark**：SF1/SF0.1 重新导入与索引重建路径；记录 build 时间；
- **测试**：见 §9；
- **文档**：本设计 + docs/README 路由 + 现有 index-ordered scan/order-driven early stop 文档交叉链接。

### 9. 测试与验收

#### 9.1 单测/索引层

- DDL：默认 ASC、显式 ASC/DESC、复合、edge、非法语法、UNIQUE/PK DESC 拒绝；
- metadata：schema 序列化/反序列化、SHOW/EXPLAIN 方向、clone/eq；
- codec：int64/double/bool/string/null 的 ASC/DESC 字节序；含 0x00 的 string；
  composite 混合方向；entity tie；
- builder/maintenance：insert/update/delete/compaction/drop 后 key 可正确扫描；
- scan：equality/range（inclusive/exclusive）/prefix（ASC 和 DESC string）/
  composite 混合；空/单边范围；
- physical IndexScan：方向/range/prefix/explain；
- optimizer guard：DESC 索引不被选；ASC 索引的计划/结果不变。

#### 9.2 E2E / 数据

- 空库创建带方向索引，插入数据后用直接 index scan API 验证顺序/范围；
- 重新导入 SF1/SF0.1，创建 `(creationDate DESC, id ASC)` 索引，记录 build 时间；
- 21 条 LDBC 在 ASC 索引下结果/计划 0 回归（DESC 尚未接入 CBO，查询不选它）；
- 全量 optimizer/executor 测试、格式检查。

#### 9.3 验收判据

- 索引层所有方向/range/prefix/composite 用例通过；
- 现有 ASC 查询计划/结果/性能无回归；
- DESC 索引不被 CBO 错误选择（guard 测试）；
- SF1/SF0.1 可重新导入并重建索引；
- 无兼容/迁移代码；
- CBO/streaming/c9 order-driven 明确不在本设计（避免混入半成品）。

### 10. 对 c9 / c9 order-driven 的后续影响

索引 PR 合并后：

1. （可选，需 c9 早停时）重新导入数据后显式创建
   `CREATE INDEX idx_Message_creationDate_id FOR (n:Message) ON (n.creationDate DESC, n.id ASC)`；
   不创建时 c9 仍按旧计划运行；
2. 优化器阶段把 `(creationDate DESC, id ASC)` 的 provided order 接入
   `findPhysProp`/streaming TopN；
3. c9 的候选计划变成**正向混合索引 + friend lookup + streaming TopN/早停**，
   不再需要 reverse cursor 或 partial-order TopN tie 特判；
4. c9 的 110 条候选/2,089 friends 数据仍是 阶段 0 证据，不是常量；cost/fallback
   在优化器阶段实现。

### 11. 风险与未决问题

- **编码反转**：string escape/终止符、null、double、类型 tag 的逐字节反转
  必须与 order-preserving 语义一致；用 property-based/边界测试覆盖。
- **range 边界**：value-space 到 key-space 的映射要集中在 codec/helper，
  不能让 optimizer/lowering 各自实现；DESC 分量 lower/upper 交换。
- **prefix DESC string**：取反 prefix 的连续性/escape 边界要专门测试。
- **unique/PK**：本设计 限 ASC；若需要 DESC 唯一索引，单独提案（涉及 edge
  reference/PK lookup）。
- **索引 build 时间**：SF1 3M 顶点上新建复合索引要记录；benchmark 数据重建
  流程要文档化。
- **guard 的移除**：优化器 PR 必须同时移除 guard 并补方向选路测试，避免
  “DESC 索引永远不被选”变成隐性负债。
- **null 排序**：本设计 固化 ASC-first/DESC-last；如果未来需要 NULLS FIRST/LAST，
  单独设计。

### 11.1 实现备注（2026-12-11，索引 PR）

- **方向编码**：`IndexKeyCodec` 增加按分量方向的 encode/equality/prefix 重载；
  DESC = 整段 ASC 编码逐字节取反（含类型 tag、string escape/终止符）。entity_id
  后缀始终 ASC。
- **range 映射唯一入口**：`IndexKeyCodec::encodeRangeBounds(equality_prefix,
  lower, lower_inclusive, upper, upper_inclusive, directions)`，DESC 分量交换
  value 上/下界；排他下界补 8×0xFF 越过该值全部 entity_id，包含上界补 8×0xFF。
  `IndexScanCursorImpl::Spec` 无需新增字段（正向扫描 + key-space 比较不变）。
- **prefix**：`encodePrefix(value, ascending)` 对 DESC 取反后仍是复合 key 的
  字节前缀；`STARTS WITH` 的 prefix 编码在 async 层完成，cursor 仍收原始字节。
- **写入**：`VertexIndexEntry`/`EdgeIndexEntry`/`IndexWriteItem`/`IndexBuildSpec`
  携带方向；DML 维护、批量装载、builder、delta 写（`putDeltaEntry`）共用同一份
  方向表，避免写/扫不一致。
- **读取**：物理 `IndexScan`/`EdgeIndexScan` 在构造时用已有的
  `schema_ + index_id_` 解析 `IndexDef` 方向（physical 只消费 descriptor，
  不做策略判断）；legacy `index_id == 0` / label+prop 表视为 ASC。
- **`IndexScanValuesPhysicalOp`**（dynamic-key 探测）仍按 ASC：它的所有 index_id
  来自被 guard 的规则，PR 内不可能指向 DESC 索引；优化器阶段随 guard 一起解除。
- **`encoding_version` 保持 2**：本次不改 ASC key 字节；metadata codec 增加
  accessor 方向字节本身已使旧库不可读（无 magic/版本头，不做旧格式读取），
  无需再 bump 版本号（bump 还要改 6 处 `== 2` 判定，无安全收益）。
- **SHOW INDEXES**：`property` 列渲染为 `prop ASC|DESC, ...`（列数不变，
  loader 只按位置读第 0/4 列）；TCK 自建 feature 已同步。
- **UNIQUE/PK**：DDL 对 `UNIQUE` 索引出现 DESC accessor 直接报错；PK 唯一索引
  由 loader 用 ASC `CREATE UNIQUE INDEX` 建立，不受影响。
- **benchmark**：验证期在 `ldbc-sf01-composite.schema.json` 增加过
  `(creationDate DESC, id ASC)` 索引；现该索引**不随 schema 默认 `pre_statements` 创建**，
  需要 c9 早停时按需显式 `CREATE INDEX`（性能影响见 benchmark 文档 §2 注）。

### 11.2 验证

- **构建**：`build/release`，`-j1`/`-j2` 低优先级。本机 14 GB 内存，`-j8` 并行构建期间
  两次整机假死（内核日志无 OOM/hung-task 记录）；低并行度构建峰值约 5.8 GB，正常。
- **SF0.1 重导**（新目录 `eugraph-data-direction-sf01`，schema
  `ldbc-sf01-composite.schema.json`）：**327,588 顶点 / 1,477,965 边 / 286,744 Message**，
  数据加载 32.8 s；18 个索引全部 PUBLIC（含验证用的 `creationDate DESC, id ASC`；
  该索引现已从 schema 默认 `pre_statements` 移除，按需显式创建）。
  - DESC 复合索引 DROP+CREATE 重建 **2.42 s**；ASC 单列 `creationDate` 参考 1.82 s。
  - 21 条 LDBC 结果对照 `neo4j-local`（Bolt 8687，327,588/286,744/1,528 计数逐项一致）：
    **21/21 语义一致**（ORDER-TIE 按同多重集）。
- **SF1 重导**（新目录 `eugraph-data-direction-sf1`，同一 schema）：
  **3,181,724 顶点 / 17,256,038 边 / 3,055,774 Message**，数据加载 367.7 s；
  18 个索引全部 PUBLIC（含验证用方向索引；现从 schema 默认 `pre_statements` 移除）。
  - DESC 复合索引重建 **27.81 s**；ASC 单列 `creationDate` 参考 21.37 s。
  - 21 条 LDBC 结果对照 `neo4j-sf1`（Bolt 8688，计数逐项一致）：**21/21 语义一致**。
- **测试**：`index_codec_tests` 25、`index_e2e_tests` 100 passed/1 skipped（stress 需
  `EUGRAPH_INDEX_STRESS=1`）、`query_executor_tests` 762、`optimizer_tests` 231、
  `index_store_tests` 19、`index_write_applier_tests` 14、`index_write_router_tests` 10、
  `index_build_service_tests` 8、`index_runtime_tests` 25、`database_ddl_tests` 42、
  `catalog_tests` 25、`eugraph_tests` 114、`loader_integration_tests` 43，全部通过。
- **TCK 子集**：`string-index-boundaries` 6/6；`show-indexes` 1 scenario 失败
  （state `BUILDING` vs `PUBLIC`，**main 基线同样失败**，属异步 DDL 状态可见性既有问题）；
  `property-ownership/03-index` 8 失败，与本仓库文档记录的既有 8 个失败一致
  （async DDL 返回文案 + 属性所有权断言，均不在本设计 改动路径）。
- **ASC 计划回归**：未单独做 plan dump A/B——ASC 分量编码字节不变，optimizer 侧 guard
  对全 ASC 索引恒为真（等价原行为）；现有 ASC 计划断言（equality/prefix/`IS NOT NULL`
  全索引扫描）与 TCK 子集全绿。跨构建同数据 A/B 不可行：元数据格式变更后旧数据目录
  无法被基线 binary 打开。
- **未跑**：L3 ASan/UBSan、全量 TCK（交 CI 门禁）。

### 11.3 优化器阶段（方向感知选路，本设计）

- `optimizer/analysis` 成为 **index provided order 的唯一实现**：
  `indexProvidedOrder` 读 `IndexDef.accessors[].ascending`，按分量方向产出
  `OrderKey{..., ascending}`；等值前缀仍被跳过（常量分量不参与顺序）。
  原先 `framework/memo.cpp` / `framework/task.cpp` 的两份重复实现已删除，
  `physical_properties` 不再传递未使用的 `descending` 参数。
- **移除 6 处 ASC-only guard**（`indexUsableByAscOptimizer`）：`GenerateIndexScan`
  （主循环 + `IS NOT NULL` 全扫描）、`ResolveIndexProbe`、`GenerateIndexJoin`、
  `varlen_or_conditions` / `prune_varlen_or_filters` 的 `findUsableIndex`。
- **复合索引前缀 range**：允许 range 落在**第一个非等值分量**上、后续分量不约束
  （只提供顺序），条件全部被消费时才丢弃 Filter。这是 c9 `(creationDate DESC, id ASC)`
  + `creationDate < maxDate` 形状能被选中的前提。
- **方向解析下沉到物理层**：`IndexScan`/`EdgeIndexScan`/`IndexScanValues`（dynamic-key）
  以及 VarLenExpand/ShortestPath 的 OR-filter probe 均用
  `GraphSchema::findIndexById` + `indexAccessorDirections` 解析方向后传给 storage；
  physical 只消费 `IndexDef`，不重新判断选路。
- **派生标签的弱 accessor**：`Message` 这类派生标签自身没有 properties，弱 accessor
  解析不到 prop id 时，provided order 产出 **weak property key**（按属性名+slot 匹配），
  否则 SF1 上 c9 形状的流式顺序永远不会命中（会静默回退 heap TopN）。
- 测试：provided order 方向单测（DESC / 混合 / 等值前缀 / hand-built fallback /
  派生标签 weak key）、`ORDER BY` 方向匹配时无 Sort/heap TopN、方向不匹配时回退有界排序、
  DESC 等值选路、`IS NOT NULL` 全扫描方向、dynamic-key 扫描方向与 EXPLAIN `directions`。
- 验证（2026-12-12）：
  - `optimizer_tests` 234、`query_executor_tests` 762、`index_e2e_tests` 104+1skipped；
  - SF0.1 21 条 LDBC 对 `neo4j-local`：**21/21**；SF1 对 `neo4j-sf1`：**21/21**；
  - SF1 c9 访问形状 `creationDate < maxDate ORDER BY creationDate DESC, id ASC LIMIT 20`：
    计划为 `Limit → IndexScan(directions=[DESC, ASC], mode=range)`（无 Sort/heap TopN）；
    `EUGRAPH_INDEX_ORDER_OFF=1` 回退 `TopN`，两者结果逐行一致。

### 12. 参考实现点

- DDL：`src/query/parser/index_ddl_parser.*`、`IndexDdlStatement`；
- schema：`src/common/types/graph_types.hpp`（`IndexAccessorDef`/`IndexDef`）、
  `src/storage/meta/async_graph_meta_store.*`；
- 编码：`src/storage/kv/index_key_codec.*`；
- 构建/维护：`src/storage/index/index_builder.*`、`index_maintenance.hpp`；
- 扫描：`src/storage/data/sync_graph_data_store.*`、`async_graph_data_store.hpp`、
  `IIndexScanCursor`；
- 物理：`src/query/physical_plan/operator/index_scan_physical_op.*`、
  `plan_scan_operators.cpp`；
- 优化器 guard：`GenerateIndexScan`/index candidate 收集处（仅加跳过 DESC 的
  正确性 guard，不做方向选路）。

## IndexProbe operator and rule split

> 判定仍缺 catalog 元数据（见 §6）。

### Purpose

`Filter(Expand)` access paths need an index probe on the Expand destination.
The probe and the anchor subtree are separate concerns:

- the probe answers `IndexScan(target) -> Expand(target -> source)`;
- the anchor is the complete existing left pipeline (VLE, location filters,
  DISTINCT, ...).

A single rule must not re-select that anchor, and a shape rule must not choose
an index.

### Operators

```text
BoundIndexProbeOp        leaf probe descriptor (index range + one edge step)
BoundIndexProbeJoinOp    two child groups:
                           child_groups[0] = anchor (complete left subtree)
                           child_groups[1] = probe group (BoundIndexProbeOp leaf)
```

`BoundIndexProbeJoinOp` 的 inline `anchor` / `probe` 字段只是 `copyIn`/`copyOut`
的树传输（memo 内以 child group 为准）；`probe` 同时是 copyOut 回填描述符的
fallback。clone 保留 probe 描述符，anchor 由 child group 恢复。

### Rules

```text
rules/logical/generate_index_probe   R1: Filter(range on Expand.dst.prop) over Expand
                                        -> new probe group + ProbeJoin candidate
rules/logical/resolve_index_probe    R2: IndexProbe -> IndexProbe with catalog index
                                        (probe group only)
rules/physical/impl_rules            R3: ImplIndexProbe / ImplIndexProbeJoin tags
```

- **R1 只做形状**：不读 catalog（不选索引）、不算 cost、不选 winner；anchor 直接引用
  Expand 的 child group，不重新推导扫描。谓词的每个顶层 AND conjunct 必须落在同一个
  目标变量/属性上，否则不产生候选（不允许丢谓词）。范围必须是**有界区间**（或等值）：
  单边界 range 可能扫掉几乎整个 label，而当前没有索引分布统计，宁可保留通用计划
  （见 physical-planner-residue-audit J8）。
- **R2 只细化 probe group**：命中 `IndexProbe` 时按 catalog 解析 `index_id` /
  `index_prop` / label，新的探测描述符仍留在同一个 group。它看不到也不修改 anchor。
- **R3 只产 tag**：`ImplIndexProbeJoin` 手动构造 `required_input_mat`：anchor 输入继承
  group 需求，probe 输入为空（range 谓词已被描述符消费，不能让 Enricher 包住描述符叶子）。

### Physical lowering

`PhysicalPlanner::planIndexProbeJoin` 只消费已选定的 descriptor：

1. 用 `planBoundOperator` 原样 plan anchor child group；
2. 把 probe 描述符合成为普通算子树
   `Expand(src=target, dst=<unique alias>, direction=reverse(descriptor.direction),
   child=LabelScan(index_scan, index_id, range))`，复用既有 Expand/LabelScan 的
   label filter、方向、layout 与 PE dispatch；
3. 在该 source 变量上做 `HashJoin`：anchor 为 build 侧，index stream 为 probe 侧；
   probe 侧 join 列使用唯一 alias，避免与 anchor 的同名 SlotId 冲突。

`materializeChosen` 对 ProbeJoin 只展开 anchor 子树，probe 描述符从 probe group 的
chosen plan 取回。

### Invariants

- probe 描述符不含 anchor；
- ProbeJoin anchor 来自 existing Group，规则不重新推导扫描；
- ProbeJoin 是 **CBO-only 候选**：RBO 提取（`Memo::copyOut` 单参）跳过
  ProbeJoin 逻辑表达式，写查询/无 CBO winner 的计划不会落到未解析的 probe；
- R1 与 join commute 共用保守边界（`commuteSafe`）：写计划/PatternComprehensionApply 不注入
  access-path 候选；
- rules 不算 total cost、不选 winner；
- physical planner 只 lowering 已选的 ProbeJoin/IndexProbe，不做 access-path 选择；
- 任何规则不得按 query id / 具体 ID / label 名特化。

### 可观测性

EXPLAIN 直接显示合成后的计划，例如 c3：

```text
HashJoin | build=left, keys=[friend = index_probe_source]
  <anchor: VLE -> city -> NOT city IN cities -> DISTINCT>
  Expand(src=message, dst=index_probe_source, labels=[HAS_CREATOR], direction=OUT)
    IndexScan(variable=message, label=Message, mode=range,
              range=[start..end], index=idx_Message_creationDate)
```

`index_probe_source` 列即 probe join 的标记。

### 6. 已知边界：无标签目标变量的覆盖判定

R2 目前只解析「目标变量有显式 label」的 probe（`(message:Message)`）。原因：

- c3 原文 `(friend)<-[:HAS_CREATOR]-(message)` 的目标变量无标签，
  `SlotSemantics.vertex_labels=[]`，`Expand.dst_label_ids=[]`；
- 属性 `creationDate` 的 property candidates 是 `Comment/Forum/Person/Post`，
  不含 `Message`；catalog 里 `Message#23` 与 `Post#24` 两个 creationDate 索引都是
  weak accessor；
- 选 `Message` 索引依赖「Post/Comment 顶点同时带 Message 标签」这个导入期
  `derived: ["Message"]` 约定，而 `GraphSchema`/`EdgeLabelDef` 没有持久化
  派生标签或边端点标签。

因此无标签目标保持 unresolved，不会猜 label（旧实现按 `label_name_to_id("Message")`
硬编码的路径已删除）。补齐所需的元数据：

1. loader 持久化派生标签（Post/Comment ⊂ Message）；
2. loader 持久化边端点标签（HAS_CREATOR src = Comment/Post）；
3. Binder 用边端点收窄无标签端点变量的候选 label，R2 用派生标签判断覆盖。

在此之前，c3 保持 forward `Filter(Expand)` 计划（结果正确，1 行）。

> 对应 issue [#355](https://github.com/IronsDu/eugraph/issues/355)。派生 label probe 的原型见
> PR [#356](https://github.com/IronsDu/eugraph/pull/356)（closed，分支
> `perf/c3-derived-label-index-probe`，**未合入 main**）；main 上没有
> `EUGRAPH_DERIVED_LABEL_PROBE` flag，c3 仍走 forward 计划。原型分支上开启后 SF1 c3
> **1475 → 144.5 ms**（同二进制 A/B，1 行值一致）；正式启用前需完成 `SET/REMOVE`
> 派生闭包与 dirty 兜底，见 #355。

### 7. 回退开关

`EUGRAPH_DISABLE_PROBE_RULES=1` 关闭 R1/R2/R3 的注册，把搜索空间恢复到
ProbeJoin 之前（同一二进制做计划 A/B，或线上回退用）。默认开启。

### 8. 实测（SF1，c3 参数 personId=933 / Angola / Colombia）

同一二进制、同一数据、warm 4 轮：

| 形态 | 计划 | 结果 | min |
|---|---|---|---|
| `(message)`（原查询） | forward Expand + 逐行 load creationDate | 1 行（friendId=4607） | **1489.8 ms** |
| `(message:Message)`（诊断，语义等价） | ProbeJoin：range IndexScan + HashJoin | 1 行，内容一致 | **145.6 ms** |

forward 计划的 op-trace 显示 `Expand(friend->message)` 914,399 行、creationDate
PE ~1225 ms self_cpu；probe 形态把该段换成日期窗口 46,680 条索引命中。
带标签版本只是诊断，不是提交的查询特化；无标签版本要拿到同样收益需先完成 §6 元数据。

## Dynamic IndexJoin：单次 Source 消费

> `ReexecuteSource + Apply + HashJoin` 改成单个 `DynamicIndexJoinPhysicalOp`；
> 磁盘 spill 已接入（见 §3），接口按可替换 row store 设计。

### 1. 问题

动态 key 路径需要同一份 source 数据用于两件事：

```text
source rows
  ├─ 构建 join 的 source 侧
  └─ 提取 distinct dynamic index keys
```

旧实现用 `ReexecutePhysicalOp` 再次调用 source：

```text
HashJoin(build=source)
  probe=Apply(
    keyStream = Distinct(Project(Reexecute(source)))
    ...
  )
```

问题：

- `Reexecute` 非 owning，`children()` 为空；
- source 被调用两次；
- 隐式假设 source 可重入/确定；
- 第二次执行没有进入 CBO 成本；
- EXPLAIN 才在后续 PR 中显式暴露这个真实路径。

### 2. 当前实现：DynamicIndexJoinPhysicalOp

```text
DynamicIndexJoin(
  source,                 // owning child
  index_chain,            // IndexScanValues + reverse Expand
  source_key_col,
  dynamic_key_col,
  match_key_col,
  max_build_rows
)
```

执行：

```text
for chunk in source.executeChunk():       // 只执行一次
    for row in chunk:
        hash_table[source_key(row)] = source_payload(row)
        distinct_keys.insert(dynamic_key(row))

index_scan.setValues(distinct_keys)

for chunk in index_chain.executeChunk():  // index probe + reverse expand
    for row in chunk:
        for source_row in hash_table[match_key(row)]:
            emit(source_row, row)
```

不变量：

- `source` 是普通 owned child；
- source 只执行一次；
- 无 `ReexecuteSource`；
- `children()` 同时暴露 source 和 index chain；
- source 行在 `max_build_rows` 内；超限明确报错，不静默重执行。

### 3. 内存与 spill 实现

预算内保持 source map + distinct key map 的内存快路径；预算/grant 不足时复用
`SpillableRowStore` 分区溢写，外部语义和计划形状不变。

统一的 MemoryTracker/Spill 基础设施、文件格式、预算与观测设计见
[memory-and-spill.md](../execution/memory-and-spill.md)。

- source 行和 distinct dynamic key 任意一方超预算时进入分区模式：source 行按 join
  key digest 写入 16 个行分区，dynamic key 按 key digest 写入 16 个行分区。
- EOF 后逐 key 分区去重、设置 `IndexScanValues`、执行只读 index chain；match 行再按
  join key digest 写入 match 分区，与 source 分区按 join key 做逐分区连接。
- 单分区仍超预算时按下一级 hash 递归拆分，最多 4 层；超过限制（单 key 倾斜或预算
  过小）报 `MemoryLimitExceeded`。
- source 只执行一次；index chain 可按 key 批次重复执行，不引入 `ReexecuteSource`。
  规划不因 spill 改变，仍由现有 descriptor 决定 source/index chain。
- `max_build_rows` 行数护栏继续保留；null key 过滤与 source 单次消费契约不变。
- PROFILE 的 `DynamicIndexJoin` 节点输出 `source_passes`、`key_scan_batches` 和
  `null_key_rows`，算子级 spill 字段汇总 source/key/match 分区文件。

验收：小预算强制 spill 结果与内存版按多重集一致；source 执行计数为 1；EXPLAIN 仍
显示 `DynamicIndexJoin`、无 `ReexecuteSource`；失败/提前结束清理临时文件。回归测试
见 `DynamicIndexJoinSpill*`。

### 4. 当前限制

- `max_build_rows` 仍是行数护栏，尚未迁移为纯字节预算；
- CBO 仍使用过渡常数，未计 spill 成本；
- 无 `ORDER BY` 时 match 输出只保证多重集一致；
- 单 key 倾斜或预算过小时明确报 `MemoryLimitExceeded`，不制造可重入/倾斜执行路径。

这些限制由后续统计信息/成本和阶段 4 收口处理。

### 5. 验证

以下为原始 DynamicIndexJoin 单次 source 消费修复的历史验证：

```text
query_executor_tests  687/687 passed
c2/c6/c9 行数      20/10/20
c6 warm            ~13.7 ms
c6 EXPLAIN         DynamicIndexJoin(...), 无 ReexecuteSource
```

本轮 spill 验证（`tests/test_query_executor.cpp`）：

- `DynamicIndexJoinSpillMatchesInMemoryResult`：强制 spill 结果与内存版多重集一致，
  PROFILE `source_passes=1`、`key_scan_batches>1`、`null_key_rows>0`；测试数据包含
  null-name 顶点/边；
- `DynamicIndexJoinSpillTinyBudgetFailsAndCleansFiles`：预算过小时报带
  `DynamicIndexJoin` 上下文的 `MemoryLimitExceeded` 并清理文件；
- `DynamicIndexJoinSpillDisabledStillRejectsOverBudget`：spill 关闭时仍明确报预算错误。
- `DynamicIndexJoinSpillEarlyLimitCleansFiles`：early LIMIT 停止消费后临时文件仍清空。
