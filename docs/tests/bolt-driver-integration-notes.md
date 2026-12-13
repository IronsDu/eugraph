# Bolt 驱动集成测试：设施说明与已知缺陷排查记录

> 状态：当前测试设施 + 历史排查记录。最后核验：2026-12-13，main `07c82af9`。

> 适用：`bolt_python_driver_integration_tests` / `bolt_java_driver_integration_tests` /
> `bolt_js_ws_driver_integration_tests`（三个官方驱动兼容性测试）。
> 本文记录**测试设施**约定与一次完整排查的根因链，避免后续重复踩坑。
>
> **历史记录（2026-10）**：第二节保留当时的事务句柄/账本 API 名（`commitTran`、`txns_`、
> `INVALID_GRAPH_TXN` 等）用于说明根因；这些机制已在会话池重构中**删除**，当前会话/事务模型见
> [storage/session-cursor-pool-design.md](../storage/session-cursor-pool-design.md)。不要把本节
> 的 API 名当作现行接口。

## 一、测试设施约定

### 驱动版本矩阵

| 驱动 | 覆盖版本 | 矩阵入口 |
|---|---|---|
| Python | 4.4.12、5.20.0 | `tests/bolt/test_python_driver_matrix.py` |
| JS（WebSocket） | 4.4.11、5.20.0、6.2.0 | `tests/bolt/test_js_driver_matrix.py` |
| Java | **4.4.3**、5.28.x（自动发现当前镜像的 patch 版本） | `tests/bolt/test_java_driver_matrix.py` |

Java 的 4.4.3（Bolt 4.4）默认从 Maven Central 下载到
`build/java_driver_jars/`；5.28.x 使用 `NEO4J_JAVA_DRIVER_LIB_DIR` 指向的
Neo4j 发行版 jar（按 `neo4j-java-driver-5.28.*.jar` 自动发现，避免 CI 镜像
patch 版本漂移导致矩阵硬编码失败）。两者都运行 `tests/bolt/TestJavaDriver.java` 的同一套
连接/CRUD/类型/路径/部分 PULL 用例。

| 约定 | 说明 |
|---|---|
| 每个驱动测试**独占端口组** | CMake 为三者分别指定 `BOLT_PORT/THRIFT_PORT`（17690/17691/17692 + 19090/19091/19092） |
| 三者**互斥 + 独占**运行 | `RESOURCE_LOCK "bolt_driver_port"` + `RUN_SERIAL TRUE`（JVM/Node/多版本驱动对并发敏感） |
| 包装脚本**必须**： | ① 就绪等待足够长（ASan 构建慢，现为 **180s**）；② **失败时保留 `WORK_DIR`**（内含 `bolt-server.log`）；③ **退出码必须传播**（`cleanup()` 末尾 `exit $rc`，否则 trap 里 `rm -rf` 成功会把脚本退出码覆盖成 0 ⇒ **谎报成功**）；④ 内层测试加**硬超时** + 服务端 `setsid` **独立进程组**并按组清理（否则孙进程继承 ctest 的 stdout/stderr 管道 ⇒ **ctest 在测试超时后仍无限阻塞**） |
| Java 驱动的 jar | 5.28.x 由 CMake 按 **glob `neo4j-java-driver-5.28.*.jar`** 探测（**不要钉死小版本**）；4.4.3 由矩阵测试下载/缓存，覆盖 Bolt 4.4 协议 |
| 测试数据隔离 | 测试自带 `DROP DATABASE` + `CREATE DATABASE`（py/js）；**每次运行也可用唯一库名**（前缀区分驱动，如 `bolt_py_<uuid>`）以避免与残留/并发互相干扰 |

### Bolt 4.4 / c10 null 行：LeftJoin 批量化输出列类型

2026-11-08 用 LDBC 官方 Java driver（内置 neo4j-java-driver 4.4.3）跑 c10 时，
`commonInterestScore` 为 null。用 Python/Bolt 5 直接查同一 query/参数也能看到：

```text
row 1: personId=null, personFirstName=null, ..., commonInterestScore=0
```

根因在 `LeftJoinPhysicalOp::executeBatch`：批量化路径用
`ljMakeChunk(left_kinds.size() + right_output_types_.size())` 创建输出 chunk，
但所有列都声明为 `ANY`，而单行路径会按左右两侧的真实 `BoundTypeKind` 建列。
c10 的 `OPTIONAL MATCH (friend)<-[:HAS_CREATOR]-(post)` 走批量路径时，
左列（friend/city/person）在部分行被写成 null，随后 `collect`/Aggregate
产生一个 null friend 分组；Java driver 对 `friend.id` 调 `asLong()` 就抛
`Cannot coerce NULL to Java long`。

修复：`ljMakeChunk` 接收 typed kind 列表，批量输出按 `left_kinds` +
`right_output_types_` 建列，与单行路径一致。验证：

- 同 query `MATCH (friend:Person) OPTIONAL MATCH ... WITH friend, collect(post)`
  从 `1529 groups / 1528 non-null` 恢复为 `1528 / 1528`；
- c10 Python/Bolt 5 与 Java/Bolt 4.4 均不再出现 null friend；
- `EUGRAPH_LJ_BATCH=0`（关闭批量）原本就是正确的，说明问题只在批量输出列。

c1 的 null 不是同一问题：c1 结果里存在 `[[null,null,null]]` 组织三元组，
LDBC driver 的 `asOrganization` 不处理 null tuple；c14 的 connection terminated
是 c1/c10 handler 抛出异常后 driver 关闭 executor 的级联，c14 单独跑是正常的。
三者的共同测试入口是 Java matrix；c10 的 engine 修复让 Bolt 4.4 路径不再返回 null。

## 二、一次排查的根因链（2026-10，非索引缺陷）

**现象**：全新服务端上 **第一遍 29/36 失败** ✗、**第二遍 35/36 通过** ✓；断言形如 `assert 0 == 1`（记录为空）。
**注意**：这**不是** `Path` 兼容性问题，也**不是**测试数据污染（单独跑/整文件跑/重复跑均可通过或失败，取决于服务端状态）。

**逐层判据与结论**：

1. **提交结果被丢弃** ✗ —— `bolt_session.cpp`（自动提交、显式 COMMIT）与 `eugraph_handler.cpp`（Thrift 流）
   都 `co_await …commitTran(…)` 而**不看返回值**（对照 `query_executor.cpp` 是检查的）⇒ 存储出错时
   **静默丢写入**（数据丢失级）。**已修**：三处一律检查，失败即回 `FAILURE DatabaseError` / 抛异常 ⇒
   客户端能看到 `Transaction commit failed (storage engine error)`。
2. **不是 WT 提交失败** ✗ —— 日志中 `WiredTiger commit failed` 计数 = 0 ⇒ 走的是
   `SyncGraphDataStore::commitTransaction` 里"句柄不在 `txns_`"的**静默 `return false`** 分支。**已加诊断**。
3. **句柄本身为空** ✓✓ —— 诊断显示 `handle=0x0`（`INVALID_GRAPH_TXN`）⇒ 语句写入**从未进入事务**
   ⇒ 自然不落库。**根因方向确定**：**新建数据库后的语句路径使用了空事务句柄**。
4. **`beginTransaction` 未报错** ✗ —— `Failed to open transaction session` / `Failed to begin transaction`
   计数均为 0 ⇒ 要么 begin 从未被调用，要么其结果未被使用。**下一步观测点**：语句开始处打印
   `txn` 与图/store 解析结果。

**另一条独立缺陷**：`DROP DATABASE` 在**锁外**关闭三个 store（`graph_manager.cpp` 注释自述
"release the lock before blocking close"），而在飞协程可能仍持有该图实例 ⇒ WT 连接被并发使用 ⇒
`__conn_close … failure during close` + **WT_PANIC** + `disabling further writes`（此后进程内写入全部丢失）。
**修法**（与在线索引构建同款）：**先关闸（拒绝新使用）→ 等在飞使用归零 → 再关连接**。

## 三、最终根因（两个缺陷叠加，2026-10 结案）

**结论：三个驱动测试本身没有问题；失败是"环境层磁盘耗尽"叠加"产品层静默吞掉提交失败"造成的。**

### 3.1 环境层：`/tmp`（tmpfs）被撑满 ⇒ WT PANIC

日志铁证：

```
connection: __wt_turtle_update, 761: WiredTiger.turtle: fatal turtle file update error: Disk…
connection: the process must exit and restart: WT_PANIC
[error] Failed to open meta store for graph 'wire_…' at …/graph_1/meta
[error] RUN failed … 'CREATE DATABASE wire_…' error='Failed to open graph instance: …'
```

机制：数据目录放在 `/tmp`（**tmpfs，7.5G**）；调试残留（`/tmp/vbench` 1.5G + `/tmp/bolt-test-*` 各约 1G）
把 tmpfs 用满 ⇒ WiredTiger 连 `WiredTiger.turtle` 都写不进去 ⇒ **库级 PANIC** ⇒ 之后任何
`open_session`/`create table`/`open cursor` 全失败（`error -31804`、`error 122`）⇒
`CREATE DATABASE` 打不开图实例或产生**半成品图** ⇒ 直接解释：

* 驱动测试**第一遍 28–29/36 失败** ✗、**第二遍 36/36 通过** ✓ —— 第二遍时上一轮的库已被 fixture
  的 `DROP DATABASE` 清掉、空间被释放 ✓；
* 现场各种怪象：`label_fwd_4: error 22`、`error -31804`、`handle=0x0`、`Device or resource busy`。

**硬性规定（写入 AGENTS.md §四「测试环境约定」）**：**禁止把测试数据目录放在 tmpfs 上** ✗
（`/tmp` 默认即 tmpfs）—— 用 `TMPDIR=<磁盘目录>` 或显式数据目录，并保证数 GB 余量 ✓。

**处置**：清理 `/tmp` 残留（`rm -rf /tmp/vbench/* /tmp/bolt-test-* /tmp/eugraph_rpc_test_*`），
并**不要把大数据目录放在 tmpfs**（本仓库测试默认 `WORK_DIR=$(mktemp -d)` 即在 `/tmp`，
跑驱动测试前先 `df -h /tmp` 确认余量 ✓）。

### 3.2 产品层：提交失败被静默吞掉（已修 ✓）

`bolt_session.cpp`（自动提交、显式 COMMIT）与 `eugraph_handler.cpp`（Thrift 流）此前
`co_await …commitTran(…)` 而**丢弃返回值** ⇒ 磁盘满导致提交失败时，客户端看到的却是"语句成功"、
数据没落库（**静默丢数据**，最严重的一类）✗。**已修为**：空句柄（只读/无事务）按无提交跳过 ✓，
非空且提交失败 ⇒ 明确回 `FAILURE DatabaseError` / 抛异常 ✓（判据：客户端必须看到错误 ✓）。

### 3.3 产品层：`DROP DATABASE` 未排空就关连接（已修 ✓）

`GraphManager::dropGraph` 在锁外关闭 store；在飞协程可能仍持有该图 ⇒ 并发使用同一 WT 连接 ⇒
`__conn_close … failure during close` ⇒ PANIC。**已修**：新增 `GraphUsageGate`（两阶段准入 +
`close()` + `waitDrained()`），`GraphManager::acquireGraph` 在 shared_lock 内完成准入、
`GraphService::resolveGraph` 返回**租约**并在协程帧内持有，
`dropGraph` 改为 **关闸 → 等在飞归零（10s）→ 再关连接** ✓。

### 3.4 最终验收（本分支，`build/bolt-fix`）

| 判据 | 结果 |
|---|---|
| `CREATE DATABASE` → 写入 → 读回 | **1** ✓ |
| `DROP DATABASE` 后日志 `WT_PANIC` | **0** ✓ |
| Python 驱动测试连续两遍 | **36 passed / 36 passed** ✓ |
| ctest 三个驱动测试 | **3/3 Passed**（py 6.06s / java 5.61s / js_ws 4.94s）✓ |

## 四、与当前模型的关系

* `GraphUsageGate` **仍在使用**：`GraphService::GraphLease` 持使用租约，`StreamContext::graph_guard`
  让图活到流销毁；DROP 仍走“关闸 → 等归零 → 关连接”。
* 事务提交的 `bool` 契约已由 `GraphSession::commit()` 的 `TxnOutcome` + `StickyError` 取代：
  提交失败会毒化会话且不会被静默忽略。当前模型见
  [session-cursor-pool-design.md](../storage/session-cursor-pool-design.md)。
* 本文件记录的是**排查方法与设施约定**（端口组、日志保留、退出码、进程组、磁盘余量预检 ✓），
  这些与重构无关、长期有效 ✓。

