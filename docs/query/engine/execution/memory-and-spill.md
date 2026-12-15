# 内存预算与磁盘溢写（MemoryTracker + Spill）

> 状态：部分实现（阶段 0 + 阶段 1 Sort + 阶段 2 HashJoin）。JSON 配置、MemoryTracker
> 层级/预算、默认预算与目标算子记账、PROFILE 内存字段、Sort 全量排序的外部归并与运行期
> LIMIT 有界堆、requested/granted spill 预算管理、通用 ExternalSorter/SpillableRowStore、
> 启动时遗留 spill 目录清理、HashJoin 的 Grace Hash Join 分区溢写已实现；
> Aggregate / Distinct / DynamicIndexJoin 的 spill 仍待办。
> 本文内容：统一内存记账/预算、磁盘溢写基础设施、Sort / HashJoin / HashAggregate /
> Distinct / DynamicIndexJoin 的溢写路线、观测和验收。
> 关联：[optimizer-roadmap.md](../../../development/optimizer-roadmap.md) P10、
> [Issue #216](https://github.com/IronsDu/eugraph/issues/216)、
> [execution-model.md](execution-model.md)、
> [index-access.md](../operators/index-access.md)、
> [order-topn.md](../operators/order-topn.md)、
> [profile.md](profile.md)、
> [configuration.md](../../../program/design/configuration.md)。

> 阶段 0 已实现：`MemoryTracker` / `MemoryReservation`、查询/进程两级预算、
> Sort/Aggregate/Distinct/HashJoin/DynamicIndexJoin 的大状态记账、默认 1 GiB / 4 GiB /
> 8 GiB 配置、PROFILE 内存字段（C++ profile + Bolt/Web eugraph 扩展）。
>
> 阶段 1 已实现：`SpillContext` / `SpillFile`（按语句目录、配额、RAII 清理、异步 IO）、
> 覆盖全部运行时 `Value` alternative 的 `RuntimeValueCodec`、长度前缀记录读写、
> requested/granted 的 `SpillMemoryManager`（`SpillMemoryState`）、`ExternalSorter` /
> `SpillableRowStore`、Sort 全量排序的 run 写出与 k 路归并、运行期 LIMIT 的窗口有界堆，
> 以及 `GraphManager` 启动时的遗留 spill 目录清理；`QueryProfile` / Bolt 增加语句级与
> 算子级 spill 汇总字段。
>
> 阶段 2 已实现 HashJoin：build 侧超出预算时切换 Grace Hash Join，build/probe 按 join
> key 分区写入 `SpillableRowStore`（输入各消费一次、null key 过滤），逐分区构建 hash
> table；单分区仍超预算时按下一级 hash 递归再分区，超过递归深度报明确
> `MemoryLimitExceeded`。DynamicIndexJoin / Aggregate / Distinct 的 spill 尚未实现。

## 0. 决策摘要

- **先做统一 MemoryTracker/预算，再按算子接 spill**。没有可信的字节账本，
  spill 的触发时机、全局上限、强制预算测试都无法定义。
- **spill 是运行期执行机制**：只在预算压力下由算子把自己的状态外部化。它不改变
  计划形状、descriptor、输出 schema，不做按查询文本/label/id 的特判。如果后续
  CBO 要按 spill 成本选择计划，那是 optimizer 的候选/成本改动，不能放进
  physical planner 或算子内部。
- **覆盖 5 个状态型算子**：Sort（全量排序及运行期 LIMIT 路径的修正）、HashJoin
  build 侧、HashAggregate 分组状态、Distinct、DynamicIndexJoin。流式算子不接
  spill；单行/列表本身的输出膨胀不用 spill 掩盖。
- **MemoryTracker 形态参考现有系统**：采用 ClickHouse 的层级 tracker / 当前与峰值 /
  硬上限结构，以及 DuckDB 的 spill reservation（`TemporaryMemoryManager`）思路；
  不在 v1 引入 allocator hook、线程未跟踪内存或超限选杀查询（见 §4.1）。
- **分阶段交付**：0 配置 + 记账/预算/观测 → 1 spill 基础设施 + Sort → 2 HashJoin +
  DynamicIndexJoin → 3 HashAggregate + Distinct → 4 统一收口/性能/兼容。每个阶段
  独立可回退。
- **默认预算已定稿**：单语句 1 GiB、进程全局 4 GiB、单语句 spill 临时文件峰值
  8 GiB；spill 默认开启，默认目录 `<data_dir>/spill`。可由 JSON 配置文件或环境变量
  覆盖（配置设计见 [configuration.md](../../../program/design/configuration.md)）；
  显式设 0 关闭对应上限，用于回滚/诊断。默认值从阶段 0 起生效。
- **兼容策略**：旧 `EUGRAPH_HASH_JOIN_MAX_BUILD_ROWS` 的交接、以及无 `ORDER BY`
  算子的输出顺序仍需单独确认（见 §10）。没有 spill 能力的算子超预算时明确报
  `MemoryLimitExceeded`，不让内核 OOM 决定查询结果。

## 1. 问题与证据

本次只做了只读代码审计；没有做运行时 OOM 复现或压测量化。下面是源码层面的确定事实。

### 1.1 当前的无界状态

| 算子/路径 | 代码事实 | 风险 |
|---|---|---|
| `Sort` 全量排序 | [sort_physical_op.cpp:33](../../../../src/query/physical_plan/operator/sort_physical_op.cpp#L33) 把所有输入行复制进 `all_rows`，并在每行上追加求值后的 sort key；输入耗尽后 `std::sort` | 无预算，`ORDER BY` 无 `LIMIT` 时峰值随输入线性增长 |
| `Sort` 的运行期 LIMIT 路径 | [sort_physical_op.cpp:34](../../../../src/query/physical_plan/operator/sort_physical_op.cpp#L34) 为回读保留所有输入 `chunks`，同时保留 `chunk_keys` 和逐行 `refs` | 有 LIMIT 提示也不按 LIMIT 有界；参数化 `LIMIT $n` 保留 `Sort` + runtime limit hint（[order-topn.md:100](../operators/order-topn.md#L100)），正好经过这里 |
| `Aggregate` 分组 | [aggregate_physical_op.cpp:157](../../../../src/query/physical_plan/operator/aggregate_physical_op.cpp#L157) 的 `unordered_map<Row, GroupState>` 保存全部 group；[aggregate_physical_op.cpp:302](../../../../src/query/physical_plan/operator/aggregate_physical_op.cpp#L302) 另外保存 group 顺序 | group 基数无上限 |
| `Aggregate` 的 collect / DISTINCT | [collect_function.hpp:18](../../../../src/query/function/aggregate/collect_function.hpp#L18) 的 `CollectState` 把全部元素保存在一个 `ListValue` 里；每个 group 还有 DISTINCT 集合 | `collect` / `count(DISTINCT ...)` 的组内状态无上限 |
| `Distinct` | [distinct_physical_op.cpp:11](../../../../src/query/physical_plan/operator/distinct_physical_op.cpp#L11) 的 `unordered_set<RowDigest>` | 行数无上限；Digest 紧凑，但行数仍然无界 |
| `HashJoin` build 侧 | [hash_join_physical_op.cpp:79](../../../../src/query/physical_plan/operator/hash_join_physical_op.cpp#L79) 把所有 build 行物化成 `Value`；[hash_join_physical_op.cpp:88](../../../../src/query/physical_plan/operator/hash_join_physical_op.cpp#L88) 只在行数达到上限时抛错 | 预算按行不按字节；宽行可在到 1,000,000 行之前先耗尽内存（默认来自 [cost_model.cpp:201](../../../../src/query/optimizer/framework/cost_model.cpp#L201)） |
| `DynamicIndexJoin` | [dynamic_index_join_physical_op.cpp:66](../../../../src/query/physical_plan/operator/dynamic_index_join_physical_op.cpp#L66) 的 source 行和 distinct key 全在内存；[dynamic_index_join_physical_op.cpp:80](../../../../src/query/physical_plan/operator/dynamic_index_join_physical_op.cpp#L80) 的 `max_build_rows` 同样只按行 | 有 SpillableRowStore 路线但没有实现（[index-access.md:587](../operators/index-access.md#L587)） |
| `LeftJoin` / `SemiJoin` 批处理 | [left_join_physical_op.cpp:223](../../../../src/query/physical_plan/operator/left_join_physical_op.cpp#L223) 和 [semi_join_physical_op.cpp:212](../../../../src/query/physical_plan/operator/semi_join_physical_op.cpp#L212) 会把右侧输出完整物化进内存 | 左侧批大小有上限（512），右侧没有 |
| VLE 邻接缓存 | [varlen_expand_physical_op.cpp:182](../../../../src/query/physical_plan/operator/varlen_expand_physical_op.cpp#L182) 的 `adjacency_cache` / `dst_label_cache` 没有上限 | 密集图或大源集合会持有访问过的顶点邻接 |
| Bolt PULL 响应 | [bolt_session.cpp:708](../../../../src/service/bolt/bolt_session.cpp#L708) 把本次 PULL 的所有记录追加进 `response`；`PULL {n:-1}` 表示无上限（[bolt_session.cpp:710](../../../../src/service/bolt/bolt_session.cpp#L710)） | 协议层结果缓冲独立于算子；结果越大风险越高 |

[execution-model.md:274](execution-model.md#L274) 已经记录“Sort/Aggregate 是阻断算子……
当前无溢写磁盘机制”；[optimizer-roadmap.md:109](../../../development/optimizer-roadmap.md#L109) 的 P10 是待办。
源码中没有统一的 MemoryTracker；只有零散的 row/entry 上限：
`HashJoin` / `DynamicIndexJoin` 的 `max_build_rows`、`EUGRAPH_FORK_SPOOL_MAX_ROWS`
（默认 8,000,000 行，见 [pattern_comprehension_fork_physical_op.hpp:79](../../../../src/query/physical_plan/operator/pattern_comprehension_fork_physical_op.hpp#L79)）、
`Materialize` / `CorrelatedVertexProbe` 的 64K 行缓存上限
（[materialize_physical_op.hpp:41](../../../../src/query/physical_plan/operator/materialize_physical_op.hpp#L41)、
[correlated_vertex_probe_physical_op.hpp:43](../../../../src/query/physical_plan/operator/correlated_vertex_probe_physical_op.hpp#L43)）、
ShortestPath 的 1M 边缓存 / 100k 路径上限
（[shortest_path_physical_op.cpp:62](../../../../src/query/physical_plan/operator/shortest_path_physical_op.cpp#L62)、
[shortest_path_physical_op.cpp:556](../../../../src/query/physical_plan/operator/shortest_path_physical_op.cpp#L556)）、
PathCount 的 1M entry 缓存（[path_count_physical_op.cpp:21](../../../../src/query/physical_plan/operator/path_count_physical_op.cpp#L21)）。

### 1.2 为什么只加“行数上限”不够

1. **行宽不固定**：一行可以带长字符串、列表、map、路径、整顶点/边。`collect` 的
   单行可以比普通行大几个数量级；`HashJoin` 的 1,000,000 行预算可能在远低于
   该行数时就 OOM。
2. **行数上限只保护自己**：它不包含算子缓存、批处理右表、输出缓冲，也不跨并发
   会话求和。Bolt 的流在两次 PULL 之间保留整棵算子树
   （[bolt_session.cpp:716](../../../../src/service/bolt/bolt_session.cpp#L716)），
   多条打开但暂停的流会各自持有内存。
3. **行数上限不是治理**：超限只能抛错，合法查询会失败；无法知道整个进程还剩多少
   预算，也无法给 spill 一个统一的触发口径。

### 1.3 哪些问题不能靠 spill 解决

- **单行输出本身无界**：`collect(...)`、`[x IN ... | ...]` 列表推导、VLE 的
  `PathValue`/`EdgeValue` 列表、`allShortestPaths` 的路径枚举。若语义要求一行包含
  巨大列表，写入磁盘后仍要在某个时刻构造它；当前协议也没有“单行流式传输”能力。
- **协议缓冲**：Bolt/Thrift 的结果序列化缓冲不在算子状态里，需要分页/响应字节
  上限；`PULL {n:-1}` 不会因为算子 spill 而自动变小。
- **缓存类状态**：VLE 邻接缓存、Materialize 缓存等可以直接停止缓存并回退到
  重扫描，不需要落盘；它们需要的是预算和退路。

## 2. 目标与非目标

**目标**

1. 为一条语句建立统一的字节级内存账本，并为进程建立跨语句上限；算子只在
   账本的预算内累积状态。
2. 对可溢出的状态型算子，在预算不足时把状态写到临时磁盘文件，释放内存后继续，
   查询结果不因是否 spill 而改变（顺序口径见 §3.4）。
3. 对不可溢出的路径，超预算时返回明确、可定位的错误；不让内核 OOM killer 决定
   进程命运。
4. spill 不重新执行上游、不重复执行写副作用；取消、错误、回滚和进程重启后都能
   清理临时文件。
5. 提供可观测性（算子和语句的峰值/发生量）和可强制的小预算测试；未达预算的查询
   行为不变，超预算从内核 OOM 变为明确错误。
6. 预算/溢写配置通过 JSON 配置文件与现有 CLI/env 机制配置，优先级和校验见
   [configuration.md](../../../program/design/configuration.md)。

**非目标**

- 不做每查询并行、Exchange/Morsel、跨查询资源公平调度；这些是 P11 或更后续的
  资源管理议题。
- 不改 WiredTiger cache、loader、索引构建、网络协议；它们的内存和本次账本分开。
- 不把流式算子改造成 spill；不给单行列表/路径输出提供流式协议。
- 不在 v1 引入 CBO 的 spill 成本或改变 HashJoin/DynamicIndexJoin 的计划选择；
  spill 只是已选计划的一种运行期执行方式。
- 不按查询文本、query id、label 名、关系名或单条 benchmark 做特判。
- 不做配置热加载、配置中心/远程配置或按图独立配置；JSON 配置先覆盖 server 启动
  参数与 query memory/spill，loader/shell 和现有其它调优 env 不迁入。

## 3. 归属与不变量

### 3.1 归属层

| 对象 | 归属 | 说明 |
|---|---|---|
| `MemoryTracker` / `MemoryReservation` | 执行基础设施，拟放在 `query/physical_plan/memory/`（规划中） | 只做记账、预留和预算检查；不做计划或算子选择 |
| spill 文件、编解码、row store、外部排序 | 执行基础设施，拟放在 `query/physical_plan/spill/`（规划中） | 不写 WiredTiger 表，不进入存储事务 |
| 进程级预算/临时目录配置 | `GraphManager` 持有并注入 `QueryExecutor::Config` | 所有图实例共享同一份全局预算 |
| 语句级预算/临时文件上下文 | `StreamContext` / `QueryContext` | 与取消、PROFILE、算子生命周期绑定 |
| JSON 配置文件 | `program/server`（schema/校验）与 `common/config`（通用 JSON 辅助） | 设计见 [configuration.md](../../../program/design/configuration.md)；只影响启动参数和预算，不参与查询计划 |
| 各算子的溢写算法 | 各 `physical_plan/operator` 实现 | 仅根据运行期预算和自身状态触发，不猜计划形状 |
| 计划/成本 | `optimizer` | 如以后把 spill 计入 cost/feasibility，必须走规则/候选/成本，不在 physical 里重判 |
| 展示 | `PROFILE`（算子/语句指标）；不改 `EXPLAIN` 语义 | `EXPLAIN` 仍展示计划，不承诺运行期一定 spill |

判断句：**“是否 spill、何时 spill”是运行期执行细节；“用哪种 join/scan/物化形状”
仍是 optimizer 的决定。** 本设计不新增“先验 spill 计划”；同一个算子实例在输入
不大时走内存快路，输入大时走 spill 路径，输出列和行集合相同。

### 3.2 不变量

1. **源只执行一次**：spill 不得通过重跑 source 来恢复状态。`DynamicIndexJoin`
   的 source 单次消费契约不变（[index-access.md:520](../operators/index-access.md#L520)）。
2. **写副作用只发生一次**：含写算子的计划不能被 spill 重放；spill 只能持有没有
   副作用的中间结果。
3. **先销毁算子/关闭文件，再结束事务**：临时文件句柄不能活在已关闭的事务之后；
   取消、错误和回滚路径必须释放预算、关闭并删除 spill 文件。
4. **不阻塞等待全局内存**：pull-based 模型里阻塞等别的查询释放预算可能死锁。
   预算不足时优先 spill；无 spill 能力则立即报错。
5. **临时文件可回收**：正常结束、提前 `LIMIT`、客户端断连、查询取消、写失败、
   磁盘满和进程崩溃后，都必须不留下永久占用磁盘的文件（崩溃由启动清理兜底）。
6. **不改 Cypher 语义**：null、DISTINCT、collect 的 null 保留、三值逻辑、
   `ORDER BY` 比较规则和写语义都不因 spill 改变。

### 3.3 内存归属的精度边界

- 账本记录的是**算子拥有的逻辑工作集**（行负载、sort key、hash 表项、group 状态、
  distinct 集合、算子持有的 chunk/缓存、spill 读写缓冲）；不是进程 RSS。
  WiredTiger cache、线程栈、allocator 碎片、网络/协议缓冲、loader 和索引构建
  都不在这本账里，所以配置总预算时必须给它们留出余量。
- `Value` 的 heavy payload 走 `shared_ptr`。同一个 `ListValue`/`VertexValue`/
  `PathTopology` 可能被多个算子或 chunk 同时引用。第一版按**引用者各计一次**
  （保守高估，宁可早 spill 也不低估）；不尝试按 shared ownership 精确拆分。
  后续若发现误触发过多，再引入计数分配器，不在第一阶段做。
- 预算检查按行/chunk/容器增长点进行，不能等到 `std::bad_alloc` 才发现；
  估算函数集中在一处，并和计费点的测试绑定，避免每个算子各自算一套。

### 3.4 “结果逐行一致”的口径

这是兼容性决策，需要开发者确认：

- `Sort`：`ORDER BY` 的比较器结果必须一致；当前全量排序本身不保证相等 key 的
  输入相对顺序，spill 的外部归并也不承诺稳定 tie 顺序，除非输入/输出契约另有规定。
- 没有顺序保证的 `Aggregate` / `Distinct` / `HashJoin` / `DynamicIndexJoin`：
  建议按**多重集**验收；spill 路径可能改变自然输出顺序。需要顺序的断言和查询
  应显式带 `ORDER BY`。
- 若要求 spill 前后保持现有自然顺序（例如 Aggregate 当前的首次出现 group 顺序），
  就必须额外保存序号并做外部合并/排序，会显著增加 v1 成本和复杂度。本文建议
  不承诺，只保证行集合一致。

## 4. MemoryTracker 与预算

### 4.1 参考实现与取舍

参考了 ClickHouse 的 `MemoryTracker` 与 DuckDB 的临时内存管理（链接见 §11）：

| 来源 | 关键机制 | 采用 / 不采用 |
|---|---|---|
| ClickHouse `MemoryTracker` | 以 parent 链组织的层次化 tracker（线程/查询/用户/进程级）；原子记录 current 与 `peak`；soft/hard limit；分配路径用线程本地未跟踪内存与 blocker 防重复；`OvercommitTracker` 在硬超限时选择要中止的超配额查询；`CurrentMetrics` 暴露指标 | **采用**：父子层次、当前/峰值、硬上限、按类统计；查询 tracker 挂在进程 tracker 之下。**不采用 v1**：allocator hook 级追踪、thread-local untracked memory/blocker、user/租户层、overcommit 选杀/等待。我们宁可在预算内 spill，超硬上限直接报错，不中止其它查询 |
| DuckDB `TemporaryMemoryManager` / BufferManager | 每个可溢写状态登记“完全驻留所需字节”与 `reservation`；manager 在 active states 之间动态分配（90% limit、每查询上限、最小 reservation、materialization penalty）；BufferManager/TemporaryFileManager 管临时文件，`temp_directory` / `max_temp_directory_size` 控制位置和容量 | **采用**：spillable 状态的 `requested` vs `granted` reservation 抽象、最小 reservation、多个活跃 spill 状态共享预算（不是先到先得）、临时目录/磁盘上限配置。**不采用 v1**：完整的 cost-based reservation 优化函数（先用简单分配，接口不变）、把 WT cache 纳入同一账本（它仍由 `--wt-cache-size-mb` 单独管理） |

ClickHouse 还按算子暴露 `max_bytes_before_external_sort` /
`max_bytes_before_external_group_by` 这类“超阈值才外部化”的会话设置；本设计不为
每个算子增加一个用户配置项，而是用 query/global 预算 + spill reservation 驱动
所有可 spill 算子，避免配置组合爆炸。

### 4.2 记账层次

```text
GraphManager: process MemoryTracker (硬上限 4 GiB)
  └─ query MemoryTracker (硬上限 1 GiB；parent = process)
       ├─ operator/state MemoryTracker (可选子节点，归属/峰值观测)
       │    └─ MemoryReservation (实际占用字节)
       └─ SpillMemoryManager (per query: requested/granted reservations)
```

- 每个 tracker 记录当前字节、峰值和可选硬上限；`reserve/release` 沿 parent 链累加，
  任何一层超硬上限都失败。query 级在 `prepareStream()` 创建并与 `QueryContext`
  同生命周期；process 级由 `GraphManager` 持有、经 `QueryExecutor::Config` 共享，
  因此同一进程的多张图和所有语句共享全局上限。直接构造 `QueryExecutor` 的单测可
  使用独立 tracker，不引入跨测试共享状态。
- 叶子 tracker 用于把字节归属到算子（PROFILE 可展示），不是每层都设限额。
- 实际占用由算子在容器增长点显式 `MemoryReservation` 计费，不挂 allocator hook，
  也不做线程本地未跟踪内存累积。错误/取消路径依赖 RAII 自动归还，不需要手工回滚。
- 与 ClickHouse 一样记录 current/peak；与 ClickHouse 不同，v1 只有硬上限 + spill
  reservation，没有独立 soft limit，也不在超限后中止别的查询。

**计费方式是显式预留 API，不重载全局 `operator new`/`delete`。** 这里的使用方是
引擎内部的物理算子，不是 Cypher 终端用户。算子在会增长的逻辑状态（Rows/DataChunk、
hash 表项、group 状态、DISTINCT 集合、缓存、spill 读缓冲区）写入前，通过
`MemoryReservation` / `tryGrow` 预留估算字节，成功后才把数据放进容器；
`MemoryTracker` 只做预算和记账，不负责实际分配，也不改变容器的 allocator。

- 不采用全局 `operator new`/`delete` 或 allocator hook 的隐式追踪：全局钩子会把
  WiredTiger、线程栈、日志、序列化/标准库临时对象、后台线程一起记入，且需要
  thread-local 查询上下文 + blocker 才能归属和避免重复计费；跨线程释放和析构/
  日志路径上的分配也不适合抛预算异常。ClickHouse 为此建立了完整机制，v1 不复制
  这套机制。
- 代价是只有被接入的算子状态进入账本，账本是逻辑估算而非精确 RSS，未包裹的小
  对象依靠预算 headroom。所有大状态都必须有计费点和覆盖测试；后续若需要更高精度，
  可以只为可 spill 状态引入 `std::pmr` 计数分配器，或再评估 ClickHouse 式钩子，
  但不做全局 `new`/`delete` 钩子。

概念接口（实现时按仓库风格落文件）：

```cpp
enum class MemoryClass : uint8_t {
    OperatorState,
    Cache,
    SpillBuffer,
    ResultBuffer, // 为后续协议缓冲预留；本轮不接 Bolt
};

class MemoryTracker {
public:
    MemoryTracker(MemoryTracker* parent, size_t hard_limit_bytes); // 0 = 该层不设上限
    bool tryReserve(size_t bytes, MemoryClass kind) noexcept;      // 任一祖先不满足则不记账
    void release(size_t bytes, MemoryClass kind) noexcept;
    size_t used() const noexcept;
    size_t peak() const noexcept;
    size_t limit() const noexcept;
};

class MemoryReservation {
public:
    MemoryReservation(MemoryTracker* tracker, size_t bytes, MemoryClass kind);
    ~MemoryReservation(); // 自动 release
    bool tryGrow(size_t additional_bytes) noexcept; // 失败时不改变已持有额度
    void grow(size_t additional_bytes);             // 失败抛 MemoryLimitExceeded
    void reset() noexcept;
    size_t bytes() const noexcept;
};
```

### 4.3 Spill 预算：requested vs granted

> 阶段 1 已实现本节设计：`SpillMemoryManager` 在活跃 spill 状态之间按 fair-share
> 分配 `granted`，Sort 的 `SpillMemoryState` 以累计输入字节为 `requested`，并在
> `actual + next_row > granted` 或硬预算预留失败时落盘。`actual` 只镜像已有
> `MemoryReservation` 字节，不二次计费；没有可用额度且无法落盘时返回
> `MemoryLimitExceeded`，不阻塞等待其他查询释放内存。

- 每个可 spill 算子向 query 的 `SpillMemoryManager` 注册一个 spill 状态：
  `requested` = 当前输入若全部放内存所需的字节；`granted` = 当前允许驻留的字节。
  算子保证内存驻留不超过 `granted`；超过时按 §6 的算法 spill，直到降回。
- manager 在同一个 query 的活跃 spill 状态之间分配 reservation；多个状态共享
  query/global 预算，而不是“谁先到谁拿走全部”。每个活跃状态至少有一个最小
  reservation，保证单算子能推进；具体公式按活跃状态数和预算确定（参考 DuckDB 的
  `minimum_reservation` 思路）。
- v1 的分配策略保持简单（实现后可按基准替换）：requested 总和在可用预算内时全部
  满足；超预算时优先最小 reservation，再分配剩余额度。DuckDB 的
  materialization-penalty 费用函数作为后续优化。
- reservation 是**上限**，不是另记一笔内存；实际字节只在 §4.2 的 tracker 里记一次，
  避免双重计费。预算剩余量由 query/global tracker 的当前值决定。
- 若无法 spill（`query.spill.enabled=false`、目录不可用、单 key 倾斜无法分区）：
  不能靠 reservation 降内存，直接回到硬上限；超限报 `MemoryLimitExceeded`。这里
  不采用 DuckDB“没有临时目录就不限制内存”的行为，因为 EuGraph 的目标是显式失败
  而不是无界内存。
- Pull-based 模型不阻塞等待其他查询释放内存（见 §3.2）：没有可用额度就 spill，
  不能 spill 就报错。

### 4.4 默认值与配置

默认值已定稿：

| JSON 路径（见 [configuration.md](../../../program/design/configuration.md)） | 环境变量 | 作用域 | 默认 |
|---|---|---|---|
| `query.memory.limit` | `EUGRAPH_QUERY_MEMORY_BYTES` | 语句 | 1 GiB |
| `query.memory.global_limit` | `EUGRAPH_GLOBAL_QUERY_MEMORY_BYTES` | 进程 | 4 GiB |
| `query.spill.max_bytes_per_query` | `EUGRAPH_SPILL_MAX_BYTES` | 语句 | 8 GiB |
| `query.spill.dir` | `EUGRAPH_SPILL_DIR` | 进程 | `<data_dir>/spill` |
| `query.spill.enabled` | `EUGRAPH_SPILL_OFF=1` 可禁用 | 进程 | true |

- 字节字段接受 JSON 整数（字节）或二进制后缀字符串（如 `"1GiB"`），环境变量用
  同样的 size 语法；`0` 表示该维度不设上限。关闭 spill 不关闭预算，溢出会变成
  `MemoryLimitExceeded`。
- `query.spill.max_bytes_per_query` 是单语句**同时存在的临时文件字节峰值**
  （磁盘占用），不是整条查询的累计写入量；累计写入/读取字节作为 PROFILE 统计。
  详见 §5.1。
- 配置在启动时读取：修改 JSON/环境变量需要重启 server；schema、路径解析、校验和
  CLI/env/JSON 优先级见 [configuration.md](../../../program/design/configuration.md)
  （JSON 是持久配置，环境变量覆盖 JSON，显式 CLI flag 覆盖两者）。
- 预算上限与 `--wt-cache-size-mb`（默认 256 MB）是两个账本；server 总 RSS 约等于
  WT cache + 查询工作集 + 协议/序列化缓冲 + allocator 开销。配置时不能把查询预算
  设成等于机器内存。
- 这些变量名/默认值在实现时同步到 `env_vars.hpp` 和
  [environment-variables.md](../../../reference/environment-variables.md)；JSON 字段
  同步到配置文档和 server 使用文档。

### 4.5 触发、释放与错误

1. 算子在增长点调用 `tryReserve` / `tryGrow` / `grow`；计费点覆盖它拥有的容器，
   而不是每一行都做一次无条件 malloc 拦截。非 spillable 路径直接受硬上限约束；
   spillable 路径同时遵守 §4.3 的 `granted` reservation，超 reservation 即触发
   本算子 §6 的落盘策略。
2. 若预算不足且算子可 spill，先按 §6 的算子策略落盘、释放部分状态，再重试；
   若算子不可 spill，或已经 spill 到磁盘/行上限仍不足，抛
   `QueryException(ExecutionFailed, "MemoryLimitExceeded: ...")`（或复用现有
   错误分类机制的同义实现），消息带算子名、请求字节、当前用量、语句/全局上限。
3. 不通过 `std::bad_alloc` 作控制流；也不把“预算不足”改成静默截断结果。
4. 单行/单 chunk 这种不可分割单元本身大于上限时直接报错，不做“允许超预算一行”
   的静默放行；对大列表这类输出本身无界的情况，错误应说明是输出膨胀，而非
   暗示增加内存就能解决。
5. 预算不足**不阻塞**等待其他查询释放内存；理由见 §3.2 第 4 条。

## 5. Spill 基础设施

Spill 不是 OS 换页/swap，也不是把整条查询 dump 到磁盘：算子在 `granted` 不足时，
按自己的算法把**可序列化的中间状态**写成语句私有的临时文件（run/partition）。
写入并释放内存后，算子继续消费输入；需要计算时再顺序读回、归并或逐分区处理。
临时文件不进入 WiredTiger、不参与事务提交。

### 5.1 目录与文件生命周期

- 每条语句在 spill root 下拥有独立子目录（当前实现为 `q-<pid>-<sequence>/`），所有文件属于
  这条语句。文件句柄和文件对象只由该语句的 `SpillContext`/算子持有。
- 正常释放、提前 `LIMIT`、客户端断连、取消、异常、磁盘满：析构/清理路径删除
  语句目录。`GraphManager::init` 在打开服务前清理 spill root 下遗留的 `q-*` 真实目录
  （不跟随 symlink、不删除其他文件），失败记录 warn 但不阻止启动（默认
  `<data_dir>/spill`，默认假设一个 data dir 只由一个 server 进程使用）。
- `EUGRAPH_SPILL_DIR` 指定共享目录时，文档必须明确它需要运维保证不与其他活跃
  server 混用；实现不尝试跨进程协调。
- 写入前检查单语句 `EUGRAPH_SPILL_MAX_BYTES`；`ENOSPC`、只读目录、配额耗尽、
  短读/截断都转成明确的 `SpillIoError`/`MemoryLimitExceeded`，并走查询失败/
  回滚路径；**不能重跑 source 去“恢复”**。
- `EUGRAPH_SPILL_MAX_BYTES` / `query.spill.max_bytes_per_query` 计的是**单语句
  当前同时存在的 spill 临时文件总字节的峰值**（磁盘占用），不是累计写入量。
  每次扩展文件前检查；在不破坏后续计算的前提下可以先删除已消费的 run/partition，
  仍超过峰值上限就明确失败并清理，不静默截断或继续写。累计写入/读取字节只作为
  PROFILE 统计。
- 多个并发语句各有单语句峰值上限，v1 不设进程级 spill 总配额；默认 spill 目录与
  data_dir 位于同一文件系统，磁盘满通过 `ENOSPC` 报错。是否需要进程级配额见
  §10.3。
- 文件 IO 不能阻塞 compute worker：由 `SpillContext` 通过异步/独立文件 IO 执行器
  调度（v1 可复用现有 IO 调度能力或进程内小文件池），算子 `co_await` 结果；
  写/读按 chunk 或 record batch 缓冲，禁止逐行 syscall。当前实现复用现有
  `IoScheduler` 的存储 IO 池（`dispatchOnIoPool`），写/读使用 64 KiB 缓冲。

### 5.2 序列化

- 需要一个能覆盖运行期 `Value` 全部 alternative 的编解码器，而不只是存储层的
  `PropertyValue` codec。必须覆盖：null、bool、int64、double、string、temporal、
  bytes、`ListValue`、`MapValue`、`PathValue`、`VertexRef`、`EdgeKey`、
  `PathTopology`、`VertexValue`、`EdgeValue` 及其嵌套。
- **保留表示形式**：`VertexRef` 不能还原成完整 `VertexValue`，反之亦然；
  `ANY` 列里的 int/double 不能因编码而统一成 double。否则下游的标签、属性访问、
  re-render 或比较语义会发生变化。
- v1 按行记录编码（record = 各 Value 的 tag/payload）；顺序记录自然支持 Sort 的
  run、HashJoin 分区和 RowStore。列式编码、字典压缩、排序 key 的二进制编码留作
  性能优化，不改变本轮语义。
- 文件头包含 magic 和格式版本；短读、越界长度、版本不匹配必须报错。v1 不做跨
  机器/跨版本兼容承诺，临时文件只在本进程读回；当前未写 endianness 字段，
  整数/浮点按本机字节序，若后续加 checksum/跨机器支持，属于内部格式版本演进。
- 编解码 round-trip 测试必须覆盖所有 Value alternative、嵌套容器、null 和表示
  差异；这是 spill 正确性的第一道门。

#### 5.2.1 当前实现（v1 内部临时格式）

- **临时文件与命名**：`q-<pid>-<sequence>/<prefix>-<file-id>.bin`，位于
  `query.spill.dir` 下；`prefix` 当前为 `sort-run`（Sort）或 `row-store`
  （`SpillableRowStore`/HashJoin 分区）。
- **公共记录帧**：`SpillRecordWriter` / `SpillRecordReader`（
  `query/physical_plan/spill/spill_records.*`）使用
  `[u32 payload_len][payload]`，长度不含前缀自身；读写按 64 KiB 缓冲；单记录上限
  1 GiB；截断、超长或尾部不完整报 `SpillIoError`。
- **写入与删除语义**：文件在语句生命周期内是 append-only：文件头只写一次，之后
  只在当前文件尾追加完整记录；写入端不 `lseek` 回写、不 `ftruncate`、不覆盖已有
  记录，`readAt` 使用 `pread` 也不改变写入偏移。删除只发生在整文件/整分区粒度
  （`SpillFile` 析构 unlink、`SpillableRowStore::release(partition)` 删除该分区
  文件、`SpillContext` 析构删除语句目录、启动清理删除遗留 `q-*` 目录）。HashJoin
  重分区时父分区文件整体删除、子分区使用新文件；不会删除文件中的某些记录。
  写入中途失败时查询失败并走清理，不做文件内修补或部分截断。
- **Sort run 文件**（`ExternalSorter`）：16 字节固定头
  `magic="EGSR"(4B) + version=u32(1) + num_cols=u32 + num_keys=u32`；后接按
  comparator 排好序的记录。每条 payload 是 `num_cols + num_keys` 个
  `RuntimeValueCodec` Value，无逐行 schema/列数头（由 run 头决定）；EOF 表示
  run 结束。归并按 `num_cols + num_keys` 解码并用同一 comparator 做 k 路归并。
- **`SpillableRowStore` / HashJoin 分区文件**：8 字节固定头
  `magic="EGRW"(4B) + version=u32(1)`；每条记录 payload 为
  `u32 cell_count` + 连续 `cell_count` 个 Value，因而不同分区/行可有不同列数
  （HashJoin 的 build/probe 分区都使用此格式）。分区在首次写入时才创建文件；
  空分区可以没有文件。`scan` 读端头记录，`release` 删除分区文件，`finalizeAsync`
  刷出全部写缓冲。
- **Value 编码**（`RuntimeValueCodec`）：每个值 1 字节 tag，数值为
  `Value` variant 的 index：

  | tag | 类型 | payload |
  |---:|---|---|
  | 0 | null (`monostate`) | 无 |
  | 1 | bool | `u8` |
  | 2 | int64 | 本机字节序 `i64` |
  | 3 | double | 本机字节序 `f64` |
  | 4 | string | `u32 len + bytes` |
  | 5 | `VertexRef` | `u64 id` |
  | 6 | `EdgeKey` | `u64 id/src_id/dst_id/label_id` |
  | 7 | `PathTopologyPtr` | `u8 presence` + PathTopology（若存在） |
  | 8 | `VertexValuePtr` | `u8 presence` + VertexValue |
  | 9 | `EdgeValuePtr` | `u8 presence` + EdgeValue |
  | 10 | `PathValuePtr` | `u8 presence` + `u32 count` + Value 序列 |
  | 11 | `DateTimeValue` | 结构字段（见下） |
  | 12 | `TimeValue` | 结构字段（见下） |
  | 13 | `DurationValue` | `i64 months/days/seconds/nanos` |
  | 14 | `ListValuePtr` | `u8 presence` + `u32 count` + Value 序列 |
  | 15 | `MapValuePtr` | `u8 presence` + `u32 count` + (string key + Value) 序列 |
  | 16 | `BytesValuePtr` | `u8 presence` + `u32 count` + bytes |

  复合载荷：`VertexValue` 为 `u64 id`、可选 labels（presence + `u32 count` +
  `u64` label ids）、properties（`u32 count` + `u64 label id` + Properties）、
  `u8 deleted`；`EdgeValue` 为四个 `u64`（id/src/dst/label）、可选 Properties
  （presence 标志 + Properties）、`u8 deleted`；`PathTopology` 为五组
  `u32 count + u64[]`（vertex_ids / edge_ids / edge_label_ids / edge_src_ids /
  edge_dst_ids）；`DateTimeValue` 按结构字段顺序写
  `i32 year/nanos/tz_offset_sec`、`u8 month/day/hour/minute/second`、`u8 kind`
  和可选时区名字符串；`TimeValue` 为 `i32 nanos/tz_offset_sec`、四个 `u8`
  字段（hour/minute/second/kind）和可选时区名。Properties 本身是 `u32 count`，每项为 `u8 optional` +
  `PropertyValue` tag/payload。
- **嵌套 `PropertyValue`**：使用自己的 variant index tag 0–14，依次覆盖
  monostate、bool、int64、double、string、`vector<int64>`、`vector<double>`、
  `vector<string>`、DateTime、Time、Duration、`vector<DateTime>`、
  `vector<Time>`、`vector<Duration>`、`vector<uint8_t>`；容器前写 `u32 count`，
  字符串/时区名沿用 `u32 len + bytes`。实现和 round-trip 测试以
  [runtime_value_codec.cpp](../../../../src/query/physical_plan/spill/runtime_value_codec.cpp)
  为准。
- **不变量**：Value 的表示形式必须保持（`VertexRef` 不会还原成
  `VertexValue`，反之亦然；int 不因编码变成 double）；文件是语句内临时数据，
  不创建 WT 表、不参与事务提交；`SpillFile` 析构关闭并 unlink，`SpillContext`
  析构删除语句目录，启动时再清理遗留 `q-*` 目录（§5.1）。磁盘配额按当前
  文件总字节（含文件头）峰值计算，累计读/写字节仅用于 PROFILE。

### 5.3 公共构建块

- 已实现：`SpillFile` / `SpillContext`（RAII 临时文件、按语句目录、配额记账、
  异步 write/read 与短读/IO 错误）、`RuntimeValueCodec`、`SpillRecordWriter` /
  `SpillRecordReader`、`ExternalSorter`、`SpillableRowStore`。
- `ExternalSorter` 负责内存 run → 排序 run 文件 → k 路归并，Sort 已使用；
  `SpillableRowStore` 提供 append(partition, chunk)、finalize、scan(partition)、
  spill(partition)、spilled(partition) 的通用分区行存储（内存/磁盘可替换），
  HashJoin 已接入（流式 `appendRow` 直接写分区文件）；Distinct / DynamicIndexJoin
  尚未接入，不在本阶段改算子计划。
- `SpillMemoryManager` / `SpillMemoryState` 提供 requested/granted fair-share
  预留。所有构建块只做执行期临时数据，不创建 WT 表、不参与事务提交；语句结束后
  文件删除，不影响数据库快照/回滚语义。

## 6. 算子路线

### 6.1 Sort

- **当前实现**：运行期 LIMIT 使用 `O(window)` 行的有界最大堆；`Project` 允许
  Limit hint 穿透，`Sort` 吸收 hint 且不会把 hint 继续传给输入侧（Sort 必须消费
  全部输入）。全量 Sort 通过 `SpillMemoryState` 的 requested/granted；grant 不足或
  硬预算预留失败时触发当前 run 落盘，EOF 后 k 路归并；排序仍使用同一 comparator
  （`cypherCompareValues`、ASC/DESC、NULL 规则）。
- **运行期 LIMIT 路径先修正为真正有界**：`SortPhysicalOp` 的 `limit_hint_`
  只应保留 `LIMIT` 窗口（如涉及 `SKIP`，共享 TopN 的窗口定义）。不能继续保留
  全部 `chunks`。可共享 TopN 的候选/堆实现，或使用 `O(window)` 行的有界堆；
  这是执行层修复，不改变 `Sort` 的计划形状。是否需要把参数化 `LIMIT` 改成
  TopN 计划属于 optimizer 决定，不在本设计中顺手改。
- **全量 Sort 走外部归并**：
  1. 逐 chunk 求值 sort key，在 spill 状态的 `granted` 预算内累积当前 run；
  2. 预算不足时按现有 comparator（`cypherCompareValues`、ASC/DESC、NULL 规则）
     排序当前 run，写成一个有序 run 文件，释放该 run 的账本，继续接收输入；
  3. 输入耗尽后对全部 run 做 k 路归并，按输出 chunk 容量 `co_yield`；
  4. 归并期间只保留每个 run 的当前记录 + 输出 chunk + 小块读缓冲；
  5. 预算不足/磁盘满/取消必须释放已写 run 并清理文件。
- 内存归并排序保证 `ORDER BY` 的比较器语义；相等 key 的 tie 顺序不在保证内
  （建议按 §3.4 确认）。
- 小输入或未命中预算时保持现有内存排序路径，避免 spill 带来的复制/IO 回归。

### 6.2 HashJoin

- **当前实现**：build 在预算内保持内存 hash table 快路径；预算/grant 不足时切换到
  Grace Hash Join：build/probe 按 join key hash 写入 16 个 `SpillableRowStore` 分区
  （null key 在分区前过滤，两侧输入各消费一次），逐分区加载 build hash table 并探测
  probe 分区。单分区仍放不下时使用下一级 hash 递归拆成 16 个子分区，最多 4 层；
  仍超预算（单 key 倾斜或预算过小）报 `MemoryLimitExceeded`。`build_left` 的
  left/right 输出列序保持不变。运行期 `max_build_rows` 行数检查仍暂时保留，
  尚未完全迁移到纯字节预算。
- build 侧能放进预算时保持当前内存 hash table 快路径。
- **超出预算后使用 Grace Hash Join**：
  1. 以 join key hash 为分区键，把 build 行写入 build-partition 文件；
  2. probe 侧也按 join key hash 分区（null key 不参与 join 的语义保持；
     分区前过滤，避免无意义落盘）；
  3. 逐分区加载一个 build 分区进内存 hash table，顺序读对应 probe 分区，
     输出 join 行；当前分区结束时释放账本；
  4. 单分区仍超过预算时递归再分区；哈希不能拆开的单 key 倾斜分区，
     v1 报明确错误（后续考虑 sort-merge/块嵌套循环等倾斜处理）；
  5. probe 侧和 build 侧的输入都只消费一次，不重新执行 source。
- 需要监控 `partition_count`、每分区字节和溢出次数；`build_left` 等策略属性
  继续来自 optimizer 的 descriptor，算子只执行，不重新判断。
- `EUGRAPH_HASH_JOIN_MAX_BUILD_ROWS` 的兼容：CBO 仍用 `joinBuildRowBudget()` 决定
  HashJoin 是否可行（本轮不改计划选择）；运行期转成字节预算后，行数硬报错只在
  显式把内存预算设为 0 时作为兜底保留（见 §10.1）。

### 6.3 DynamicIndexJoin

- 先复用 `SpillableRowStore` 处理 **source 行**：source 只执行一次，按其 join key
  分区落盘；逐分区加载 source hash table，与 index chain 产出的 match 行连接。
  这一步与 [index-access.md:587](../operators/index-access.md#L587) 的路线一致。
- **distinct dynamic key 集合**是第二个无界状态，不能留在“v1 记忆”里静默增长：
  它必须进入预算；超预算时按 key 分区写盘，并按 key 批次执行只读的 index chain，
  match 行再按 join key 路由到分区，与 source 分区汇合。该做法会重复执行 index
  chain（不是 source），实现前必须验证 index chain 是纯读、可重入且每次执行
  不影响结果；若合约不成立，v1 只能对 key 集合报明确预算错误，不能伪造可重入。
- 验收必须断言 source 执行次数为 1、EXPLAIN 仍显示 `DynamicIndexJoin`（无
  `ReexecuteSource`），强制小预算下结果与内存版一致；spill 失败不重执行 source。

### 6.4 HashAggregate

HashAggregate 比 HashJoin 难：聚合状态是算子外部无法解释的 `AggStateBase`，
当前 `FunctionDef` 只有 init/update/finalize（[function_def.hpp:29](../../../../src/query/function/function_def.hpp#L29)），
没有序列化/合并回调。不能像 HashJoin 一样把 hash table 直接写到磁盘再读回。

建议方案（推荐，阶段 3 实施前再确认接口细节）：

1. 给 `FunctionDef` 增加**可选**的 aggregate 状态回调：序列化到 spill record、
   从 record 反序列化、合并两个 partial state。只有实现这些回调的 aggregate
   才允许进入分组状态 spill；未实现的函数超预算时报明确错误，不静默退化。
2. 按 group key 的 hash 分区保存 `GroupState`。预算不足时把若干分区的
   `GroupState`（group key + 各 `AggStateBase` + 各 DISTINCT 集合）序列化落盘、
   释放内存；后续输入按分区继续增量处理，EOF 时按分区读回/合并并 finalize。
   DISTINCT 集合需要同样的序列化/合并能力，不能只覆盖 `AggStateBase`。
3. `collect` / `percentile` 的组内列表/状态可能巨大；它们的状态可以 spill，
   但**最终输出单行**仍可能超过预算，必须单独限制并明确报错。

备选方案（不推荐作为默认）：把求值后的输入行按 group key 分区落盘，EOF 后逐分区
聚合，完全复用 Sort/RowStore。它不改聚合函数接口，但把所有分组查询都变成
输入行落盘；低基数分组（`count(*)`、小 `GROUP BY`）会从 O(groups) 状态退化成
O(input) 临时字节，破坏当前流式聚合的核心优势。仅在没有可行状态接口时才考虑。

### 6.5 Distinct

- 预算内保持现有流式快速路径（输入顺序输出首次出现的行）。
- 超过预算时把已见 digest 集合按 digest 分区写入 spill，并把**切换之后**的输入行
  （含 payload）按相同分区写入 RowStore；EOF 后逐分区加载 digest 集合、扫描该
  分区输入、去重并输出未见过的行。切换前已经输出的行不能重放；同一行必须落到
  同一分区，保证跨分区不会漏判重复。
- 单个分区的 digest 集合仍超预算时递归分区或明确报错；不能把“分区”当作逃避
  预算。输出顺序按 §3.4 的约定验收。

## 7. 不在本轮范围的内存面

这些点已确认有风险，但不由 P10 的算子 spill 解决；后续单独排期、各自补测试：

- **VLE 邻接/标签缓存**：预算上限 + 超限停止缓存并回退逐次扫描；不需要 spill。
- **LeftJoin/SemiJoin 批处理右表物化**：加字节预算，必要时回退逐行相关执行或
  改为分区 spill；不能把右侧无界物化放着不管。
- **PatternComprehensionFork spool、Materialize/CorrelatedVertexProbe 缓存、
  ShortestPath BFS/路径、PathCount 缓存**：现有 row/entry 上限保留；后续把关键
  缓存迁移到统一 tracker，并保留“超限禁用缓存/回退执行”的行为。
- **单行列表/路径/collect 输出膨胀**：需要明确上限或流式协议设计；不是 spill
  能解决的问题。
- **Bolt 单次 PULL 响应缓冲**：服务层分页/响应字节上限；`n=-1` 不应隐含“整结果
  进内存”。与 MemoryClass::ResultBuffer 接口对齐，另开设计/实现。

## 8. 观测与测试

### 8.1 可观测性

在现有 `OpTraceRecord`/`ProfileNode` 上增加（PROFILE 开启时才采集，关闭时零
额外成本）：

- 算子当前/峰值字节（按 `MemoryClass` 区分）、预算命中次数、spill 状态的
  `requested`/`granted` 及调整次数；
- 已写/已读 spill 字节、run 数、分区数、spill 失败/回退次数；
- 语句汇总的查询峰值、全局峰值和当前限额。

阶段 0 已在 C++ `ProfileNode`/`QueryProfile` 与 Bolt 的 `eugraph` 扩展中输出算子内存
峰值/限额命中与语句/全局内存字段；阶段 1 又在 `QueryProfile` 与 Bolt root summary
增加 `spill_files` / `spill_write_bytes` / `spill_read_bytes` / `spill_peak_bytes`
（Bolt root 节点 `args.eugraph`：`querySpillFiles` / `querySpillWriteBytes` /
`querySpillReadBytes` / `querySpillPeakBytes`；最终 SUCCESS 顶层摘要仍为
`spillFiles` / `spillWriteBytes` / `spillReadBytes` / `spillPeakBytes`），
并在算子级 `ProfileNode` 输出 `spill_files` / `spill_write_bytes` /
`spill_read_bytes`（Bolt 节点 `eugraph` map：`spillFiles` / `spillWriteBytes` /
`spillReadBytes`）。Sort 与 HashJoin 已填充算子级数据；requested/granted 状态与
分区数尚未输出。
Thrift/shell 的 `ProfileNode`/`QueryProfile` IDL optional 字段尚未新增，需单独修改
`proto/eugraph.thrift` 并重新生成后再覆盖。

错误消息和日志至少包含：算子名、请求/当前/上限字节、是语句还是全局预算、
spill 是否已开启、临时目录路径（不记录数据内容）。`EXPLAIN` 不增加“一定 spill”
的承诺；spill 是数据相关的运行期行为。

### 8.2 测试矩阵

- `MemoryTracker` 单测：局部/全局限额、RAII 释放、失败不改变已持有额度、
  超预算并发、禁用路径。
- 编解码 round-trip：所有 `Value` alternative、嵌套 list/map/path、null、
  entity 表示保留、截断/非法长度错误。
- 每个算子：强制极小预算触发 spill，与同输入、同 comparator 的内存路径逐行
  对比（按 §3.4 的有序/多重集口径）；断言内存峰值受预算约束、临时文件清空。
- 失败路径：磁盘配额/IO 失败注入、取消、客户端断连、回滚、写查询副作用只执行
  一次、`LIMIT` 提前结束清理。
- 并发：多语句共享全局预算；确保不等待死锁、不吞错误；PROFILE 指标正确。
- 配置：JSON 解析/优先级/路径/size/错误与启动失败（测试矩阵见
  [configuration.md](../../../program/design/configuration.md)）。
- 兼容：输入未超默认预算时走原路径且行为不变；默认预算下的超限行为、显式 0 回退；
  旧 row 预算测试保留。

## 9. 分阶段交付与验收

| 阶段 | 内容 | 验收 |
|---|---|---|
| 0 配置与记账 | JSON 配置文件（`--config`、校验、优先级）、`MemoryTracker` / `MemoryReservation` 层次、GraphManager/QueryContext 接线、PROFILE 观测；只接账本/预算检查，不接 spill；默认 1 GiB / 4 GiB / 8 GiB 生效 | 配置解析/优先级/非法输入单测；输入未超预算时行为/性能不变；超预算返回明确 `MemoryLimitExceeded`（不再 OOM）；计费/观测单测、仓库全量构建、`query_executor_tests` 相关用例通过；文档同步 |
| 1 Spill 基础设施 + Sort | 文件生命周期、Value 编解码、SpillableRowStore/ExternalSorter、requested/granted spill 预算管理；Sort 外部归并；修 Sort runtime-LIMIT 路径的有界性 | 强制小预算 Sort 与内存路径结果一致；运行期 LIMIT 不再保留全部 chunk；取消/失败清理/磁盘上限测试通过；无 spill 时无性能回归；PROFILE 能证明 spill 路径生效 |
| 2 HashJoin + DynamicIndexJoin | Grace Hash Join + 分区/倾斜边界；DynamicIndexJoin 的 source 行 store；按评审确认 dynamic key 集合的 spill 范围 | 分区与强制 spill 结果一致；source 执行一次；`build_left` 等策略仍由 descriptor 透传；旧 `max_build_rows` 语义有迁移文档和测试 |
| 3 HashAggregate + Distinct | Aggregate 状态序列化/合并接口、group 分区 spill；Distinct 分区去重；组内 collect/DISTINCT 输出边界 | 高 group 基数强制 spill 结果一致；低基数查询不因 spill 退化；collect/单行无界时明确错误或按上限策略；测试覆盖状态 encode/decode/merge |
| 4 收口与兼容 | 旧 row 预算的交接与迁移收口、全局 spill 监控（如需）、LDBC 21 条语义对照、受影响 TCK 子集、性能 A/B、配置与使用文档定稿 | 旧预算迁移有文档和测试；默认配置受保护；`EUGRAPH_SPILL_OFF` / 显式 0 回退可执行；所有未执行项如实记录 |

阶段 1 已落地的范围：`SpillContext` / `SpillFile`、`RuntimeValueCodec`、
`SpillRecordWriter` / `SpillRecordReader`、requested/granted 的 `SpillMemoryManager`、
`SpillableRowStore` / `ExternalSorter`、Sort 全量外部归并、运行期 LIMIT 有界堆、
启动时遗留目录清理、Sort 的配置触发 spill 正确性/清理测试，以及 PROFILE 的语句级
和算子级 spill 汇总。阶段 2 已完成 HashJoin 的 Grace Hash Join 分区溢写及
build-left 测试。尚未覆盖：DynamicIndexJoin / Aggregate / Distinct 的 spill、
HashJoin 的 `max_build_rows` 迁移、Thrift/shell 字段、取消路径的专门测试、
无 spill 性能 A/B、磁盘满/IO 注入测试。

每一阶段独立提交/评审和回退；默认预算（1 GiB / 4 GiB / 8 GiB）已在阶段 0 固化，
后续不再有“把默认值从 0 切到有限值”的独立阶段。阶段 0 在未接 spill 前，超预算会
报 `MemoryLimitExceeded` 而不是 OOM，这是本轮确认的预期行为；可用配置/环境变量
调高或设为 0 作为回退。

## 10. 兼容性、回滚与待确认

### 10.1 兼容性

- 默认预算 1 GiB / 4 GiB / 8 GiB、spill 默认开启，自阶段 0 起生效；显式设为 0 可
  关闭对应上限，`EUGRAPH_SPILL_OFF=1` 只关闭落盘。未达预算的查询保持原路径与性能；
  这是本轮确认的用户可见行为变化（原先可能 OOM 的大查询现在得到明确错误或走 spill）。
- `EUGRAPH_HASH_JOIN_MAX_BUILD_ROWS`：阶段 0–1 保持现状；阶段 2 之后它是 CBO 的
  HashJoin 可行性阈值，运行期行数硬错误仅在显式把内存预算设为 0 时保留。**在有限默认
  预算和 HashJoin spill 都可用之前，不得删除运行时 row guard。**
- `DynamicIndexJoin` 的 `max_build_rows` 同理；`EUGRAPH_FORK_SPOOL_MAX_ROWS` 等
  现有参数不删除，迁移到统一字节账本属于后续工作。
- JSON/环境变量的默认值和字段以
  [configuration.md](../../../program/design/configuration.md) 为准；默认值或字段
  改动同样需要评审与文档更新。

### 10.2 回滚

- 台账/预算关闭：两个预算变量设为 0，回到原路径；spill 不触发。
- spill 关闭但预算启用：`EUGRAPH_SPILL_OFF=1`，溢出改为明确错误，用于排查
  spill 正确性或 IO 问题。
- 阶段 0/1/2/3 各自使用独立开关和测试数据；回滚某个阶段的实现不依赖数据迁移。
- 临时目录不受回滚影响；启动清理是幂等的。

### 10.3 待开发者确认的问题（建议方案已写在正文）

默认预算、JSON 配置文件方向和 spill 目录/配额已按本轮确认；以下仍是实现前需要
确认的问题：

1. **输出顺序契约**：建议无 `ORDER BY` 的 Aggregate/Distinct/HashJoin/
   DynamicIndexJoin 只承诺多重集一致，spill 可改变自然顺序；若要保留现有 first-seen
   顺序，需额外外部排序/序号，成本更高。
2. **HashAggregate 接口**：是否接受扩展 `FunctionDef` 的可选 aggregate
   encode/decode/merge 回调（推荐），还是接受输入行分区落盘的降级方案。
3. **DynamicIndexJoin 的 distinct key 集合**：是否在阶段 2 一并实现 key 分区 +
   index chain 重入（推荐，需先验证可重入契约），还是先只做 source 行 spill、key
   集合超预算报错。
4. **进程级 spill 总配额**：当前只有单语句 8 GiB 峰值上限；多个并发查询会叠加，
   且默认 `<data_dir>/spill` 与数据共享文件系统。是否增加
   `query.spill.global_max_bytes`（以及默认值 / 预留磁盘空间策略），需要在阶段 4
   前确认。

## 11. 参考资料

- [Memory Management in DuckDB](https://duckdb.org/2024/07/09/memory-management)
- [No Memory? No Problem. External Aggregation in DuckDB](https://duckdb.org/2024/03/29/external-aggregation)
- [DuckDB TemporaryMemoryManager](https://github.com/duckdb/duckdb/blob/main/src/include/duckdb/storage/temporary_memory_manager.hpp)
- [DuckDB Limits（`memory_limit` / `max_temp_directory_size`）](https://duckdb.org/docs/2.0/operations_manual/limits)
- [ClickHouse MemoryTracker.h](https://github.com/ClickHouse/ClickHouse/blob/master/src/Common/MemoryTracker.h)
- [ClickHouse OvercommitTracker.h](https://github.com/ClickHouse/ClickHouse/blob/master/src/Common/OvercommitTracker.h)
- [ClickHouse `max_bytes_*` 会话设置](https://clickhouse.com/docs/reference/settings/session-settings/max-bytes)
- [ClickHouse `max_memory_usage_*` 会话设置](https://clickhouse.com/docs/reference/settings/session-settings/max-memory-usage)
