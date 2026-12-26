# 已知缺陷待办

> 排查 complex-10 正确性缺陷过程中**顺带确认**、但与 complex-10 **无关**的既有缺陷。
> 每条都附最小复现或代码位置，可直接开工。
>
> 来源复盘见 Git 历史。
>
> **状态总览（更新至 2026-12-26）**：
>
> | # | 缺陷 | 状态 |
> |---|---|---|
> | 1 | 反向关系模式不匹配 | ✅ 已修复（回归测试 `ReverseRelationshipPatternMatchesForward`） |
> | 2 | 关联变量类型硬编码 `Vertex()` | ✅ 已修复（保留真实类型） |
> | 3 | 按 slot 反查变量名歧义 | ✅ 已修复（correlation 显式携带名字） |
> | 4 | Apply/SemiJoin 共用 CorrelatedSource 列集合 | ⏳ 待办（性能/表示；当前正确） |
> | 5 | CSV loader 同名多文件列索引越界 | ✅ 已修复；类型并集遗留已由 DDL 校验覆盖（缺单测） |
> | 6 | 测量陷阱：CPU 频率漂移 | 📝 记录（测量纪律） |
> | 7 | 客户端长连接被断开 | ✅ 已修复（2026-09-26） |
> | 8 | `CREATE INDEX` 回填 SIGSEGV / 空索引 | ⚠️ SIGSEGV 未复现；回填已重写；loader 侧校验待补 |
> | 9 | 解析器下标后属性访问 | ✅ 已修复（2026-11-11） |
> | 10 | TCK runner 假绿/超时不收敛 | ✅ (a)(b) 已修复（PR #337 已合并）；(c) 是测试约定 |
> | 11 | PROFILE + 并发崩溃 | ✅ 已修复（2026-11-12） |
> | 12 | `DISTINCT`/`LIMIT` 顺序（#335 根因） | ✅ 已修复（2026-11-29） |
> | 13 | 零或多跳 VLE lowering 丢谓词 | ✅ 已修复（2026-11-29） |
> | 14 | dynamic-key IndexJoin 缺 source key 列导致规划失败（#345） | ✅ 已修复（#345 / PR #380，2026-12-13） |
> | 15 | 批量导入 RPC 超时/断连后的重复边风险（#392 后续） | ⏳ 待办（需幂等标识） |
> | 16 | 批量导入失败的首个 WT_ROLLBACK 丢失，loader 收到 Unknown/22 不重试 | ✅ 已修复（adjacency 写路径未经过 GraphSession 粘错；Issue #401） |
>
> 新会话的待办入口见 [roadmap.md](optimizer-roadmap.md) §3。

## 1. 反向关系模式不匹配 —— 已修复/不再复现（2026-11-29 验证）

**现象**：同一份数据上，正向有结果、反向返回空。

```cypher
MATCH (post:Post)-[:CREATED]->(p:P)   // 有结果
MATCH (p:P)<-[:CREATED]-(post:Post)   // 返回空   ← 缺陷
```

**复现**（单元测试 fixture 规模即可，见 `tests/test_query_executor.cpp` 中
`ListComprehensionPatternPredicate*` 的建图方式）：建 `post -[:CREATED]-> person` 一条边，
两种写法查询同一对节点。

**影响**：所有以 `<-[:R]-` 书写的查询都可能漏结果，属**正确性**问题，优先级高。
本次排查的 fixture 全部改写成正向以绕开它。

**定位起点**：`ExpandPhysicalOp` 的 `direction` 处理与 `Direction::IN` 的扫描方向；
`bindExpand` 中 `LEFT_TO_RIGHT` / `RIGHT_TO_LEFT` 的语义与 `physical_planner` 的 `scan_dir` 换算。

**2026-11-29 验证**：在当前 HEAD 上按同样的 `post -[:CREATED]-> person` 形状复测，正向 /
反向 / 无向三种写法都命中同一条边；新增回归
`QueryExecutorTest.ReverseRelationshipPatternMatchesForward` 固化该形状。原缺陷已被后续
的 Expand 方向/扫描换算修复，本条目保留作历史记录。

## 2. 关联变量注册类型硬编码 `Vertex()` —— 已修复（2026-11-29）

**位置**：`src/query/planner/binder/bind_match.cpp`，`bindExistsSubPlan` 注册
`extra_corr_vars` 处（约 1314 行）。

```cpp
ci.name = var_name;
ci.type = BoundType::Vertex();     // 硬编码：对 LIST / EDGE 等类型不成立
```

**影响**：当被关联的变量不是顶点（例如外层列表推导的列表、边）时类型错误，
下游 `Unwind` 等算子按错误类型读取。实测：`posts`（LIST）被注册成 VERTEX。

**修法**：类型取自 `saved_ctx.symbols` 中该变量的真实类型，回退到 `Vertex()`。

**修复**：`bindExistsSubPlan` 的 `extra_corr_vars` 注册改为
`BoundType::clone(saved_it->second.type)`（`saved_it` 已用于取 outer slot），
LIST/EDGE 关联变量不再被当成顶点；`query_executor_tests` 696/696（含 c10 形状的
`ListComprehensionPatternPredicateAcrossWith`）。

## 3. 按 slot 反查变量名存在歧义 —— 已修复（2026-11-29）

**位置**：`bind_match.cpp` 构建 `BoundCorrelatedSourceOp` 的循环（约 1309 行）。

```cpp
for (const auto& [outer_slot, sub_slot] : correlation) {
    for (const auto& [name, info] : ctx_.symbols) {   // unordered_map，顺序不确定
        if (sub_slot == info.slot_id) { source.variables.push_back(name); break; }
    }
}
```

**问题**：一个 slot 上可能坐着**多个名字**（如 `__exists_saved_N` 与其保存的原变量），
反查命中哪个取决于哈希顺序。

**修法**：让关联条目**显式携带变量名**（`Correlation` 增加 `right_var`），彻底不做反查。
这与 AGENTS.md 的 `VariableId = SlotId` 红线一致：手上有 slot 就不该回头按名字查。

**修复**：`bindExistsSubPlan` 内部维护与 `correlation` 平行的 `correlation_names`，
四个 `emplace_back` 点（preset corr / start var / saved chain endpoint / extra corr var）
同时压入变量名；`BoundCorrelatedSourceOp` 构造直接用携带的名字（不再遍历
`ctx_.symbols` 找 slot 匹配），构造结果与 unordered_map 迭代顺序无关。
`query_executor_tests` 696/696。

## 4. Apply 与 SemiJoin 对同一 `CorrelatedSource` 的列集合需求冲突（待办：性能/表示）

**现象**：`PatternComprehensionApply` 需要 source 暴露 `[循环变量, 列表]`；
`SemiJoin`（嵌套 EXISTS）需要 source 暴露 `[friend, __exists_saved_N]`。
二者**共用同一个 `BoundCorrelatedSourceOp` 构造**（`bind_match.cpp:1309`），
所以任何单一列集合都无法同时满足。

**实测**：把 `__exists_*` 从 `source.variables` 过滤掉 → `PatternPredicateTwoNodes`、
`NotBarePatternExpressionInReturn`、`NestedExistsWithCorrelatedPropertyFilter` 三个测试失败。

**修法方向**：不改列集合，而是让 `PatternComprehensionApplyPhysicalOp` 按
**右子计划实际引用的 slot**（`rr.slot_layout`）决定注入集合，
`correlation` 仅作为「slot → 外层列」的查找表。

## 5. CSV loader：同名关系类型多文件时列索引越界 —— 已修复；遗留项已由 DDL 校验覆盖

**现象**：导入 LDBC sf0.1 时边加载中途 `SIGABRT`：

```
stl_vector.h:1253: vector<int>::operator[]: Assertion '__n < this->size()' failed
```

**根因**：`buildEdgeTypeSchemas` 以 **edge type** 为键复用 schema，同类型的多个文件共享
`schema.properties`（各文件属性的**并集**），而 `loadOneEdgeFile` 的 `prop_cols` 来自**当前文件**表头，
逐行循环用一方索引另一方。命中 LDBC 映射里被声明多次的 5 个类型：
`HAS_CREATOR`、`HAS_TAG`、`IS_LOCATED_IN`、`REPLY_OF`、`LIKES`。

**已修**：commit `bafeaaae`（PR #203 已合并）—— 属性改为按**列名**在当前文件内解析。

**遗留**：该修法只解决越界，未验证「同名多文件属性并集」在**属性类型不一致**时是否仍正确。
**2026-11-30 复核**：`createEdgeLabels` 已按名合并并对同名不同类型抛
`edge property 'X' on type 'Y' declared with conflicting types`（顶点侧同样有校验），
因此类型不一致会在装载 DDL 阶段被拒绝，不会静默混用；缺一个专门的回归测试。

## 6. 测量陷阱：CPU 频率会降到 ~33%

**现象**：本机（AMD Ryzen 7 5825U）`lscpu` 的 `CPU(s) scaling MHz` 会显示 33–34%，
此时**同一二进制**的 complex-7 比全频时慢约 2 倍（pid 933：min 8.4ms → 15.8ms）。

**教训**：跨时间比较性能前必须确认当前频率，否则会把功耗状态误判成代码回归
（本次排查中就因此误判过一次）。性能结论一律用**同二进制交错 A/B**。

## 7. 客户端长连接会被断开 —— 已修复（2026-09-26）

**现象**：单个 bolt 连接连续执行若干次后，客户端报 `Failed to read from defunct connection`；
**服务器未崩溃**（仍在监听、日志正常、内存充足）。服务端日志为
`[bolt] read error: AsyncSocketException: ReadCallback::getReadBuffer() returned empty buffer`。

**根因**：`BoltConnection::getReadBuffer()` 只在读缓冲为空时重置，但 `processMessage()`
消费完一条消息就返回，**半条消息的残留字节**让 `length()` 极少归零；而 `trimStart()`
只推进数据指针、不回收前面的空间。偏移于是前进到 64 KiB 末尾，`tailroom()` 归零，
folly 抛 `returned empty buffer` 并断连。耗尽时间只取决于**每次执行的字节数**：
实测 `RETURN 1`（约 78 B/次）第 ~840 次断、`RETURN '<1.5 KB>'`（约 1560 B/次）第 ~41 次断
（≈ 64 KiB ÷ 每次字节数）。

**修法**：`getReadBuffer()` 在 `tailroom()` 低于阈值时**回卷**缓冲区（把未消费残留搬进
新分配缓冲区）。设计与实测见 [service/neo4j-bolt-protocol.md §11](../service/neo4j-bolt-protocol.md)。

**影响（修复前）**：基准脚本需每轮新建连接，否则会把「连接断开」误判为「服务器崩溃 / 查询超时」；
官方 LDBC driver 不会为每条语句重连，因此跑到 60–100 次操作时**整个 run 被
`ServiceUnavailableException` 打断**——这是"跑完整官方 benchmark"的前置缺陷。

**验证**：`TestConnectionLifetime`（4 个用例）在修复前的二进制上失败、修复后通过；
`scripts/repro_bolt_connection.py`（直接压单/多连接，基准脚本做不到）4 并发 × 300 次全过；
官方 driver（4 线程 / 200 操作）完成且服务端零 read error。

## 8. `CREATE INDEX` 回填阶段 SIGSEGV，并留下空索引

> **2026-10-20 状态**：当前分支**未复现**——`CREATE INDEX idx_message_id FOR (n:Message) ON (n.id)`
> 正常完成并回填，short-4/5/6/7 点查 1.2–1.7 ms（见
> [benchmark §9.1](../benchmark/ldbc-snb-sf0.1-comparison.md)）。下面保留 2026-09 的根因分析。
>
> **2026-11-30 更新**：回填已重写为 `storage/index/index_builder` 的 SCAN+FINALIZE
> （分批事务、准入闸门、PUBLIC/ERROR 相位、进度/取消；DDL `co_await runIndexBuild`），
> 失败不会留下“可用但为空”的 ONLINE 索引；loader 的 RPC 超时已可配（`--rpc-timeout`）。
> 剩余待办：**loader 装载结束后的索引可用性校验**（存在且点查命中），以及任何 benchmark
> 读数前先证明目标标签索引可用。

**现象**：在 135k–287k 行的大标签上执行 `CREATE INDEX` / `CREATE UNIQUE INDEX`，服务端日志：

```
[handler] Created vertex index 'idx_msg_cd' (id=12) on Message.(creationDate)   ← 报"成功"
*** Signal 11 (SIGSEGV) received by PID 56168 (pthread TID ...) (code: address not mapped to object), stack trace: ***
```

即 **catalog 元数据先提交、回填时崩溃**，随后服务端无响应。

**后果链**（本轮实测）：
1. catalog 里留下**定义为空**的索引：`CALL db.indexes()` 能列出该索引，但它没有条目；
2. 本应走索引的点查退化为全标签扫描：
   `MATCH (m:Message {id: 3})` **946 ms**（索引完好时 4 ms）、`Post{id}` 461 ms、`Comment{id}` 495 ms；
   而小标签（≤16k 行）回填能在超时内完成，点查仍是 1 ms —— 于是故障表现为**只在大表上慢**；
3. LDBC 的短查询（short-4/5/6/7）全部是 `Message{id}` 点查，因此在坏实例上比 neo4j 慢 5–14×，
   在好实例上比 neo4j 快 52–180×。**索引状态不核对，性能结论就会整体反向**。

**loader 侧的放大因素**：
* `src/program/shell/rpc_client.cpp:47` 的 `channel->setTimeout(30000)` 被 loader 共用，
  大表回填超过 30 s 即 `TTransportException: Timed out`；
* `csv_loader.cpp:782` 对该失败**只 log warn 后继续**，`loader_main.cpp` 也不校验索引是否可用，
  于是"加载成功"的实例可能带着一堆空索引。

**待办**：
1. 查回填路径的 SIGSEGV 根因（崩溃在 `Created vertex index` 之后、异步栈上）；
2. catalog 与回填改成一个事务/两阶段：回填成功后才可见，避免留空索引；
3. loader 的 DDL 超时改为可配置（或对建索引用更长超时），并在加载结束做
   "索引存在且点查命中"的校验，失败即报错退出；
4. 重测 benchmark：任何 `MATCH (... {id: ...})` 类读数前，先证明目标标签的索引可用。

## ASan TCK：深 CREATE 栈溢出（2026-10-28，已修复）

**现象**：ASan TCK 在 `Create4.feature` 的 `[2] Many CREATE clauses` 崩溃，
栈顶显示 `ColumnBuffer::~ColumnBuffer()` 的 SEGV，因此最初被误判为内存生命周期问题。

**根因**：109 个嵌套 CREATE 子句对应 109 层 CREATE 算子协程；ASan 的 redzone
放大每帧后，默认 8 MiB 线程栈在深层执行/销毁时耗尽。非 ASan 构建帧更小，不触发。

**修复**：

- `tests/tck/run_tck.py` 在启动 server 的 `preexec_fn` 中把 `RLIMIT_STACK` soft limit
  提升到 64 MiB（hard limit 仍生效）；
- 不是修改 DataChunk/ColumnBuffer 的所有权，也没有改动生产执行语义。

**验证**：

- ASan `Create4.feature`：**2/2 passed**；
- ASan 全量 TCK：**3905/3957 passed、0 failed、0 sanitizer 报告、801 s**；
- Release 全量 TCK：1306/1306 passed。

ASan TCK 现在是绿色门禁。

## 9. 解析器不接受「下标表达式后接属性访问」（`posts[0].id`）—— 已修复（2026-11-11）

**状态**：已修复。`propertyExpression` 改为 `atom postfix*`，新增
`postfix : DOT name | LBRACK (expression? RANGE expression? | expression) RBRACK`；
`listExpression` 只保留 `IN` 谓词。生成代码由 `bash scripts/gen-grammar.sh` 重新生成
（连续两次生成 sha256 一致，未手改生成文件）。

**现象**：`l[0].id` 报 `CypherSyntaxError: UnexpectedSyntax`，而 neo4j 接受同样写法。
本轮补 TCK 时由 neo4j 对照发现（`size([...])` 列表元素守卫测试原计划用 `posts[0].id`）。

**最小复现**（无需数据）：

```cypher
WITH [{id: 1}] AS l RETURN l[0].id AS x          // eugraph: SyntaxError；neo4j: 1
WITH [{id: 1}] AS l RETURN (l[0]).id AS x        // eugraph: 1（可用写法）
WITH [1, 2] AS l RETURN l[1] AS x                // eugraph: 2（纯下标没问题）
WITH {a: 1} AS m RETURN m['a'] AS x              // eugraph: 1（map 下标没问题）
WITH [{id: 1}] AS l RETURN l[0]['id'] AS x       // eugraph: 1（下标后接下标没问题）
```

**根因**（语法层）：`grammar/CypherParser.g4`

```antlr
atomicExpression
    : propertyOrLabelExpression (stringExpression | listExpression | nullExpression)* ;
propertyExpression
    : atom (DOT name)* (COLONCOLON labelCast)? ;
atom : ... | parenthesizedExpression | functionInvocation | symbol | ... ;
```

下标 `[0]` 属于 `atomicExpression` 的后缀，而 `.name` 只在 `propertyExpression` 里、
并且其基座 `atom` 不包含「已下标表达式」。所以 `l[0]` 之后不能直接接 `.id`；
`(l[0])` 是 parenthesized atom，才能继续 `.id`。`l[0]['id']` 能过是因为第二个 `[` 仍是
`listExpression` 后缀。

**影响**：Cypher 兼容性缺口；`posts[0].id` 这类写法在 LDBC/用户查询和 TCK 里很常见。
本轮 TCK 用 `head(posts).id` 绕开，但用户查询会直接报语法错误。

**修法（已实施）**：把后缀链统一到 `propertyExpression`：

```antlr
propertyExpression
    : atom postfix* (COLONCOLON labelCast)? ;
postfix
    : DOT name
    | LBRACK (expression? RANGE expression? | expression) RBRACK
    ;
listExpression
    : IN propertyOrLabelExpression
    ;
```

这样 `[0]` 和 `.id` 属于同一条 postfix 链，`l[0].id`、`l[0][1]`、`l[0].id[1]`、
`[1,2][0]` 都按 `(l[0]).id` 的语义解析；`IN` 仍由 `atomicExpression` 的中缀处理，
`a IN b[i]` 的下标自然绑定到 RHS。改 `.g4` 后用 `bash scripts/gen-grammar.sh`
重新生成，生成代码 diff 与语法改动一致。

**验证**：

- `cypher_parser_tests`：**93/93**，新增 `SubscriptThenPropertyPostfixChain`（覆盖
  `l[0].id`、`(l[0]).id`、`l[0]['id']`、`l[0][0].id`、`l[0..1]`、`m['a']`、
  `l[0] IN [1,2]`、`l[0].id + 1`）；修复前该测试报 `SyntaxError: UnexpectedSyntax`；
- `query_executor_tests`：**641/641**，新增 `SubscriptThenPropertyAccess`（3 条真实查询）；
- TCK `expressions/list` + `expressions/graph` + `clauses/match`：**627/627 场景、
  2401/2401 步骤**通过；
- 生成器幂等：连续两次生成后 5 个生成文件 sha256 一致；`scripts/check-format.sh` 通过；
- neo4j 对照已在 issue 中确认（`l[0].id` / `(l[0]).id` / `l[0]['id']` 均为 1）。

> GitHub issue: https://github.com/IronsDu/eugraph/issues/303

## 10. TCK 对照测试基础设施：默认路径静默空跑、超时只覆盖启动、夹具复用节点 —— (a)(b) 已修复（2026-11-29，PR #337 已合并）

**来源**：为本轮 4 项优化补 TCK 时实际踩到的问题（非产品语义缺陷，但会导致「验证看起来通过、其实什么都没跑」）。

**(a) `run_tck.py` 默认 `--features features` 会静默跑 0 个场景**

仓库根没有 `features/`；不传 `--features` 时命令行是 `tck_tests features`，tck_tests 以
`0 scenarios / exit 0` 结束，`run_tck.py` 仍打印完成并把 exit code 当成功：

```text
[run_tck] Running: .../tck_tests features
0 steps
[run_tck] tck_tests finished in 0.0s (exit=0)
[run_tck] tck_tests exit code: 0 (ignored)
```

**修法**：默认值改为 `third_party/openCypher/tck/features` + `tests/tck/features-eugraph`；
或在启动前校验每个 feature 路径存在，并在解析到 0 个场景时以非 0 退出。

**已修复（2026-11-29，`fix/tck-runner-false-green`）**：默认 features 改为相对**仓库根**
解析 `tests/tck/features-eugraph` 与 `third_party/openCypher/tck/features`；启动 server 前
校验每个路径存在（缺失 → exit 2，不启动 server）；解析到 0 个场景时打印
`ERROR: 0 TCK scenarios executed` 并以 exit 1 失败。实测：空目录 → exit 1（此前 exit 0）。

**(b) `--timeout` 只用于等待 server 启动，不限制场景执行**

`run_tck.py` 里 `--timeout` 只传给 `wait_for_server()`。本轮全量 TCK 跑到 **36 分钟、
约 2380/3906 场景**仍未结束（无输出、无进度），只能手工 kill；`--timeout 60` 对卡住的
场景不起作用。

**修法**：增加 `--scenario-timeout`（或对 tck_tests 进程的整轮 wall-clock 上限）与定期
进度输出；超时场景记失败而不是拖垮整轮。

**已修复（2026-11-29）**：新增 `--tck-timeout SECONDS`（默认 0 = 不限制）作为 tck_tests 的
整轮 wall-clock 上限；到期 terminate/kill 子进程，打印最后开始的场景
（`=== Scenario N (graph: ...) ===`）并以 exit 1 失败。`--timeout` 仍是 server 启动超时，
帮助文本已注明二者区别。逐场景超时受限于上游 cucumber runner，暂未实现（需要时可在
runner 侧加）。实测：`--tck-timeout 15` → 15.0s 终止、报告 Scenario 16、exit 1。

**(c) 对照夹具约定：同一逻辑节点必须 MATCH 复用，期望值先由 neo4j 产出（不是引擎缺陷）**

第一版夹具用两次 `CREATE (:TckT {id: 10})` 想表达「同一个 tag」，实际建成了两个同
`id` 属性的不同节点，导致 pattern 匹配为 0；neo4j 对照立刻暴露。正确写法是先
`CREATE (t10:TckT {id: 10})`，后续用 `MATCH (t10:TckT {id: 10})` 复用。

约定：**TCK/对照 feature 的期望值必须先在本机 neo4j 上跑同一组 `CREATE` + 查询得到**，
再写入 feature；共享节点一律 `MATCH` 复用，不要用相同属性值重复 `CREATE`。
本轮新增的 `correlated-endpoint-and-size-list-regressions.feature` 即按此流程产出
（14/14 场景、84/84 步骤通过）。两次 `CREATE` 相同 `id` 属性得到两个不同节点，neo4j 同样如此
（`id` 只是普通属性，没有隐式唯一性），所以这不是引擎问题。

> GitHub issue: https://github.com/IronsDu/eugraph/issues/304

## 11. PROFILE + 并发查询崩溃（堆损坏 / SIGSEGV）—— 已修复（2026-11-12）

**现象**：对服务端并发执行查询、其中至少一条走 `PROFILE` 时进程崩溃，两种签名：

- `free(): chunks in smallbin corrupted` / `corrupted size vs. prev_size`，SIGABRT，
  栈落在 Bolt PackStream 值路径（`vector<PackStreamValueStorage>` / `_Hashtable<std::string, ...>` 析构）；
- SIGSEGV，栈顶 `pinStorageOpCounters(StorageOpCounters*)` ← `AsyncGraphDataStore::beginSession`。

**最小复现**：3–4 条连接循环普通查询 + 1–2 条连接循环 `PROFILE` 同一查询（SF1、Release 构建），
**main 基线二进制同样在数秒内崩溃**（Issue #310 记录了两份日志）。不带 PROFILE 的 4 连接
普通负载跑 150–180 s 不崩。

**根因**：算子 trace 用 **thread-local 裸指针**保存“当前算子的计数器 / 父记录”
（`tls_storage_op_counters`、`tls_current_op_trace`），在 `executeChunkTracedImpl()` 协程里
启动时保存一次、每次 yield/析构时恢复。但协程会**在 compute 线程池的不同线程上恢复**，
traced generator 也可能在语句的 `QueryContext` 释放**之后**才析构；此时恢复动作把
**已销毁**的记录指针装到某个线程的 TLS 上。只有 PROFILE 会安装非空计数器，所以只有
PROFILE + 并发触发。之后任意一次 `dispatch()` 用 `raw->weak_from_this()` 取 shared_ptr
就是 use-after-free（`pinStorageOpCounters`），或者 `recordWtSearch()` 写入已释放对象，
表现为堆损坏 / SIGSEGV。

**修法**（最终形态：compute 侧不再使用 TLS）：

1. **算子上下文改为「语句作用域」状态**：`QueryContext` 持有 `StorageProfileState`
   （当前算子计数器槽位）与 `current_op_trace`；traced 算子每次 resume 安装自己的值、
   每次 suspend 还原调用方的值；`AsyncGraphDataStore::dispatch*` 只从该槽位取
   `shared_ptr`（回退语句级 `profile_counters_`）。语句只由一个协程执行 ⇒ 普通成员字段足够，
   **不存在跨线程保存/恢复**；计数器与记录都由语句上下文持所有权，协程晚于语句析构也不 UAF。
2. **TLS 只保留给 IO 线程上严格嵌套的 `StorageOpMetricsScope`**（构造/析构都在同一个
   dispatch lambda 内，不跨挂起点），并配持有所有权的伴随变量
   （`tls_storage_op_counters_owner`）；头文件写明「不得从可挂起的协程代码安装」。
3. 同步 store 的 `recordWt*` 热路径不变（仍读裸指针镜像）；evaluator 侧的
   prefetch 计数改为显式传入语句当前计数器（`eval_ctx_.store->currentStorageCounters()`）。

**验证**：4 条普通连接 + 2 条 PROFILE 连接混合压测 160 s（约 16k 次操作）**零崩溃、零错误**
（修复前同负载数秒内必崩）；c4/c10/c1/c2 混合 60 s 无错误；`query_executor_tests` 644/644、
`optimizer_tests` 124/124、`eugraph_tests` 113/113（含 2 个所有权用例）；PROFILE 计划树与
逐算子在位计数（`scanRows`/`wtSearchNear`/`ioDispatches`）与修改前逐项一致。

> GitHub issue: https://github.com/IronsDu/eugraph/issues/310

## 12. `DISTINCT` 与 `LIMIT` 的执行顺序颠倒（#335 的根因）—— 已修复（2026-11-29）

**现象**：`RETURN/WITH DISTINCT ... LIMIT n` 在去重前取前 n 行，导致结果行数少于应有值；
当 n 行内只有 1 个不同值时只返回 1 行。与数据集无关，纯语义错误。

**最小复现 / neo4j 对照**（同一查询，无需建图）：

```text
UNWIND [1,1,1,2,3,4] AS x RETURN DISTINCT x LIMIT 3
neo4j   : [1, 2, 3]
eugraph : [1]                 ← 缺陷

UNWIND [1,1,1,2,3,4] AS x RETURN DISTINCT x SKIP 1 LIMIT 2
neo4j   : [2, 3]
eugraph : [1]
```

SF1 上的实际影响：`MATCH (p:Person {id:933})-[:KNOWS*1..2]-(f:Person) ... WITH DISTINCT f LIMIT 10`
之后的 `collect(f)` 只收集到 1 个元素（`size(fs)=1`），于是
`MATCH (f)<-[:HAS_CREATOR]-(m:Message)` 只统计一个人的消息（repro2：23，而非同集合无
collect/UNWIND 时的 370）。#335 的 c9 形状即由此派生；c9 本身的行数已由后续重构恢复（20 行），
但这个语义缺陷仍在。

**根因**：binder 把修饰符按 `Sort → Project → Skip → Limit → Distinct` 叠成
`Distinct(Limit(Skip(Project)))`；openCypher/neo4j 的语义是 DISTINCT 属于 projection，
LIMIT 在去重之后，即 `Sort → Project → Distinct → Skip → Limit`。

**定位起点**：`src/query/planner/binder/bind_return.cpp` 的 4 处
`if (ret.skip) / if (ret.limit) / if (ret.distinct)` 块（`bindReturn` 的 aggregate /
non-aggregate / `RETURN *` 三条路径与 `bindWith`），以及同文件注释
"child → Sort → Project → Skip → Limit → Distinct"。改法：先建 `Distinct`，再 `Skip`、`Limit`；
排序在 Project 之下（Sort 先于 Project），去重保序即可保持 ORDER BY 结果。

**影响面 / 风险**：Cypher 语义变更（T2）——所有 `DISTINCT + LIMIT/SKIP` 查询的结果行会变多
（变为正确值）。需要同步跑的验证：`query_executor_tests`、TCK `clauses/return`、`clauses/with`、
`expressions/list`（DISTINCT 与 LIMIT 组合的 TCK 场景极少，当前基线没有覆盖这个组合，
这也是缺陷长期未被发现的原因）。

**修复（2026-11-29，`refactor/index-access-path-optimizer`）**：binder 的四个构造点
（`bindReturn` 的 aggregate / non-aggregate / `RETURN *` 三条路径与 `bindWith`）改为
`Project → Distinct → Skip → Limit`，注释同步；TCK 277/277 通过（`clauses/return` +
`clauses/with` + `expressions/list`），新增回归
`QueryExecutorTest.DistinctAppliesBeforeLimit` / `WithDistinctAppliesBeforeLimit`
（`UNWIND [1,1,1,2,3,4]` 的 RETURN/WITH/SKIP/ORDER BY 组合，期望值与 neo4j 同查询逐行一致）。
`query_executor_tests` 695/695。

> GitHub issue: https://github.com/IronsDu/eugraph/issues/335

## 13. 零或多跳 VLE 的 lowering 反向重写会丢源侧谓词 —— 已修复（2026-11-29）

**现象**：LDBC short-6（`MATCH (m:Message {id: 3})-[:REPLY_OF*0..]->(p:Post) ...`）在 SF1
返回 **3,055,774 行**（应为 1 行），且无任何 Filter 报错；`EXPLAIN` 显示计划从 `p:Post`
全表扫描开始（`VarLenExpand(src=p, dst=m, direction=IN)`），`{id: 3}` 谓词完全消失。

**根因**：physical planner 的 VLE lowering 里有一段“从目的 label 反向重写”的逻辑
（2026-09-10 为 LDBC Q12 加入）：当 `v.child` 是单 label 的 `BoundLabelScanOp` 且
`dst_label_ids` 非空时，把 VLE 的 src/dst 对调，并**直接 `v.child = new_scan` 替换整棵
子树**。此时的 child 可能已经是 `Filter/IndexScan` 下推后的形态（`GenerateIndexScanRule`
把 `Filter(LabelScan(m))` 变成带 `index_scan` 的 LabelScan），替换后源侧谓词与索引被丢弃，
于是反向遍历从目的 label 全表开始。

**修复**：删除该 lowering 重写（它是计划形状决策，属于 optimizer，不是 physical 的职责；
且替换子树本身不安全）。修复后 short-6 = 1 行，计划为
`IndexScan(Message.id=3) → VarLenExpand(src=m, dst=p, OUT)`；新增回归
`VarLenZeroOrMoreKeepsSourcePredicate`（inline + WHERE 两种写法）与
`VleDirectionIsNotRewrittenInLowering`。

**影响与后续**：c12（Q12）在本机从 ~165 ms 变为 ~415 ms（该反向重写原本是它的优化），
c9 则从 ~25.7 s 降到 ~1.7 s（反向重写对 c9 的计划是有害的）。方向选择应作为 optimizer
规则/代价候选重新实现（保持源侧谓词与索引），见
`roadmap.md` §3 待办。

## 14. dynamic-key IndexJoin 在 source 子树不含 key 列时规划失败 —— 已修复（#345 / PR #380，2026-12-13）

**现象**：`GenerateIndexJoinRule` 对 dynamic-key 形状选出 `BoundIndexJoinOp`，但
`PhysicalPlanner::planIndexJoin` 在规划期直接失败，查询与 `EXPLAIN` 都返回
`IndexJoin: key missing`；不是慢，是查询不可用。

**最小复现**（SF1）：

```cypher
EXPLAIN MATCH (p:Person)
WITH p, p.name AS key
MATCH (p)-[:IS_LOCATED_IN]->(c:City)
WHERE c.name = key
RETURN c.name AS n LIMIT 1
```

第二个变体（目标 label 自己有 `name` 索引）同样失败，说明与“跨 label 借索引”无关。

**根因**：`GenerateIndexJoinRule::substitute` 只要谓词另一侧是 `BoundColumnRef` 就令
`dynamic_key = true`、`dynamic_key_variable = col->name`，没有校验该列由 chain 的
source 子树输出；lowering 找不到该列即失败。

**修复**（commit `9d06641d`，PR #380）：

- `chainDbg` 现在把最内层 Expand 的直接 child group 作为 IndexJoin 的 source 子树
  （不再越过其上的 Project/Filter/Distinct 去选底层 scan）；
- `GenerateIndexJoinRule::substitute` 在产候选前检查 `source_variable` 与
  `dynamic_key_variable` 都在该 source 子树的 LogProp columns 中；否则拒绝候选，
  保留 generic forward plan；
- 回归：`GenerateIndexJoinRuleTest.RejectsDynamicKeyMissingFromSourceSchema`
  （以及有效 Project source 候选测试）。提交时复核 `optimizer_tests` 238/238、
  `query_executor_tests` 766/766，两个 #345 复现查询 EXPLAIN/执行均正常。

**影响面**：正确性/可用性（optimizer 规则），不是性能项；与 R8 dynamic-key fallback 收敛相关。

> GitHub issue: https://github.com/IronsDu/eugraph/issues/345

## 15. 批量导入 RPC 超时/断连后的重复边风险 —— 待办（#392 后续）

**现象**：loader 现在只对服务端明确返回的 `BatchInsertError.retryable=true`（WT 已确认
事务未提交）重试。RPC 超时或连接断开时，该批次的真实结果未知：服务端可能已经提交，
也可能仍在执行或稍后提交。当前 loader 选择**不自动重试**并直接失败；用户看到失败后
重跑导入可能重复写入边（顶点主键现在是严格唯一，重跑时重复顶点会失败；但边没有唯一约束）。

**当前处理**：不自动重试未知结果，避免 loader 自己制造重复边；该限制记录在此。

**后续方向**：在协议层增加 batch 幂等标识（batch id + 服务端去重状态，最好持久化），
或让服务端明确返回可安全重试的结果；这属于 T2 协议/存储设计。相关讨论见
https://github.com/IronsDu/eugraph/issues/392 。

## 16. 批量导入失败的首个 WT_ROLLBACK 丢失，loader 收到 Unknown/22 —— 已修复（2026-12-20）

**现象**（2026-12 SF30 导入）：首次用新的 loader 全量导入在
`dynamic/person_likes_post_0_0.csv` 第 9,862,001 行失败。server 日志中可见
`table_put failed on table:edge_index: error -31800`（WT_ROLLBACK），但
`GraphService::batchInsertEdges` 最终返回给 loader 的错误为：

```text
batchInsertEdges label='LIKES' ... failed:
error_class=Unknown, wt_error=22, message=Batch edge-insert transaction failed: WiredTiger error
```

`TxnOutcome`/`StickyError` 的设计要求“首个失败粘住”，但这里首个
WT_ROLLBACK 没有传到 `BatchImportException`，变成了后续的 Unknown/22；loader 因此
没有走重试路径，直接中止了全量导入。受影响的是 4 个并发 batch（不是 CSV 数据错误）。

**根因**：#392/#395 修的是 commit 失败的保留与分类，本次失败发生在更早的数据写入
阶段。`SyncGraphDataStore::insertEdge` 把 `gs.wt_session()` 交给
`insertAdjacencyEdge`，adjacency 写入/删除 helper 又直接调用
`wt::table_put(WT_SESSION*)` / `wt::table_del(WT_SESSION*)`。原始会话重载遇到
`WT_ROLLBACK` 只返回 `false`，无法调用 `GraphSession::fail_from_wt()`；因此首个
`-31800` 没有进入 `StickyError`，批量循环继续执行。随后 WT `commit_transaction`
因事务已带 `WT_TXN_ERROR` 且有修改而返回 `EINVAL(22)`，被归类为 `Unknown`，与日志
`wt_error=22, message=Batch edge-insert transaction failed: WiredTiger error` 完全对应。
首个 `-31800` 并非被 22 覆盖，而是从未传到会话层。

**修复**：用户事务内的 adjacency 写/删路径改为 `GraphSession` 重载，失败统一经
`fail_from_wt()` 粘住并可阻止 commit；insert/delete/promote/state 均检查
WT 返回值，不再吞掉删除或 promote 失败。只读/manage 路径继续使用原始会话重载。
回归测试通过 `wt_table_hooks` 在 put/delete 原语前注入 `WT_ROLLBACK`：

- `WTGraphStoreTest.InsertEdgeAdjacencyWtErrorSticksToSession`
- `WTGraphStoreTest.DeleteEdgeAdjacencyWtErrorSticksToSession`
- `LoaderE2ETest.BatchInsertPreservesAdjacencyWtError`

修复前这些用例失败（会话未粘错、commit 成功、批量导入不报错）；修复后得到
`Rollback/-31800`，`GraphService::batchInsertEdges` 返回可重试的
`BatchImportException`，事务回滚且无部分写入。loader 对 `Unknown` 仍不自动重试。

**跟踪 issue**：[#401](https://github.com/IronsDu/eugraph/issues/401)。

**证据**：`/home/dodo/sf30-opt-import.log`（loader 错误与已提交行进度）、
`/home/dodo/eugraph-sf30-opt-server.log`（`table_put edge_index -31800`）。
后续按 batch 逐行探测已提交集合：LIKES post 已提交 batches 1..4928、4930、
4934..4939，共 9,870,000 行；再用新 loader 补导 18,835,355 行 LIKES post，以及
REPLY_OF / STUDY_AT / WORK_AT 等其余边。数据核验为 88,789,833 顶点 /
540,915,383 边 / 17 索引 PUBLIC。

**影响**：批量导入遇到可重试的 WT rollback 时可能被误报为不可重试并中止；需要人工
按 batch 恢复。与 #15 的“RPC 超时未知结果”不同，这里服务端已经明确知道事务失败。
修复后该路径恢复为可重试，同时保持 `Unknown` 不自动重试（避免重复边）。
