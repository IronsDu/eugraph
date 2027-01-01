# 环境变量参考

> 状态：当前。最后核验：2026-12-26，main `117c63b8`。

> 运行期环境变量的统一入口。代码中的变量名集中定义在
> [`src/common/config/env_vars.hpp`](../../src/common/config/env_vars.hpp)；
> 新增运行期变量时，请同时更新本页和该头文件。

环境变量在进程/语句启动时读取。标注“启动时”的变量修改后需要重启 server；
标注“每条语句”的变量对之后的语句生效。

## 1. 诊断与 trace

| 变量 | 取值 | 读取点/范围 | 作用 | 开销/注意 |
|---|---|---|---|---|
| `EUGRAPH_OP_TRACE` | 非空 | 每条语句的 `QueryContext` | 每个物理算子输出 `[op-trace]` 行，语句结束输出树 | 每个算子多一层协程和计时；大结果集日志量很大 |
| `EUGRAPH_IO_TRACE` | 非空 | `AsyncGraphDataStore` 实例/语句 | 语句结束输出 IO dispatch、WT search/search_near 计数 | 计数器为原子操作；只在计数非零时输出 |
| `EUGRAPH_PLAN_DEBUG` | 任意值 | 物理规划 | 输出 `[PLAN]` 物理算子树和 slot layout | 只在 `planBound` 路径输出；Cascades 路径可能看不到 |
| `EUGRAPH_PRED_DEBUG` | 任意值 | 物理规划完成后 | 输出 `[PRED]` 每个 Filter 的谓词描述 | 只覆盖 Filter；每个谓词一行 |
| `EUGRAPH_DPL_DEBUG` | 任意值 | requirements 收集 | 输出 `[DPL]` 每个 slot 的物化需求 | 用于解释为什么整顶点被物化；只应在排查时开启 |

这些开关默认关闭。不要在生产常开，也不要用开启 trace 时的 wall time 做性能基准。

## 2. 查询/执行调优

| 变量 | 默认值 | 读取点 | 作用 | 备注 |
|---|---:|---|---|---|
| `EUGRAPH_OPTIMIZER_FORCE_RBO` | 关闭 | 优化器 | 值为 `1` 时跳过 CBO，强制 RBO 计划 | A/B 诊断用 |
| `EUGRAPH_SHARED_PREFIX_OFF` | 关闭 | 优化器 | 值为 `1` 时禁用 pattern-comprehension shared-prefix fork 候选 | 同二进制交错 A/B 用；结果不变，只影响计划选择 |
| `EUGRAPH_SHARED_ANCHOR_EXPAND_OFF` | 关闭 | optimizer/rules | 值为非空时禁用共享锚点 Expand 链重排候选（`GenerateSharedAnchorExpand`） | 同二进制交错 A/B 用；结果不变，只影响计划形状 |
| `EUGRAPH_FIXED_CHAIN_ANCHOR_OFF` | 关闭 | optimizer/rules | 值为非空时禁用至少两跳的固定长度 Expand 链目的端锚定反向候选（`GenerateFixedChainDestinationAnchor`） | 同二进制交错 A/B 用；结果不变，只影响计划形状 |
| `EUGRAPH_SHARED_PREFIX_DEBUG` | 关闭 | 优化器 | 值为任意非空时输出 shared-prefix 规则的候选/放弃原因 | 诊断用；只影响日志 |
| `EUGRAPH_ENDPOINT_HOIST_OFF` | 关闭 | 优化器 | 值为 `1` 时禁用 `startNode(r).id`/`endNode(r).id` 的 post-CBO 提升 | A/B 诊断；结果不变 |
| `EUGRAPH_ENDPOINT_REF_OFF` | 关闭 | 优化器 | 值为 `1` 时禁用 `startNode(r).p`/`endNode(r).p` 的 `Project(EndpointRef)` + `ProjectionExtract` 显式加载路径，回退旧 prefetch | A/B 诊断；结果不变 |
| `EUGRAPH_PREFETCH_ENFORCE` | 关闭 | 执行器 | 值为 `1` 时，仍需要 prefetch 兜底的表达式直接报 `PrefetchCoverage` 错误 | 删除 prefetch 前的 coverage 门禁；测试/CI 用 |
| `EUGRAPH_VLE_OR_SPLIT_OFF` | 关闭 | 优化器 | 值为 `1` 时禁用 index-anchored VLE OR split 候选（`SplitVarlenOrByIndex`） | 同二进制交错 A/B 用；结果不变，只影响计划选择 |
| `EUGRAPH_TOPN_BOUNDARY_OFF` | 关闭 | 优化器/执行 | 值为 `1` 时禁用 TopN 动态边界下推（P9a，Expand producer） | 同二进制交错 A/B 用；结果不变，只影响执行路径；设计见 [order-topn.md](../query/engine/operators/order-topn.md) §9 |
| `EUGRAPH_VLE_REVERSE_OFF` | 关闭 | 优化器 | 值为 `1` 时禁用 VLE 目的端反向候选（`GenerateVarLenDestinationAnchor` / `GenerateVarLenDestinationProbe`） | 同二进制交错 A/B 用；结果不变，只影响计划选择；设计见 [vle.md](../query/engine/operators/vle.md) |
| `EUGRAPH_VLE_PATH_TOPOLOGY_OFF` | 关闭 | optimizer/normalization | 值为非空时禁用只被 `length(path)` 或安全 `nodes(path)` quantifier 观察的 VLE 命名路径拓扑化及未使用匿名 edge-list 的跳过，回退完整 `PathValue` 物化 | 同二进制交错 A/B/回退；结果不变，只影响执行表示；EXPLAIN/PROFILE 显示 `pathTopology=1` / `edgeList=skipped` |
| `EUGRAPH_VLE_PATH_NODE_FILTER_OFF` | 关闭 | optimizer/rules | 值为非空时禁用 `ALL(n IN nodes(path)[1..-1]/nodes(path) WHERE 属性谓词)` 的 VLE 路径节点谓词下推候选，保留 Filter 与按需 prefetch | 同二进制交错 A/B/回退；结果不变，只影响计划选择；EXPLAIN/PROFILE 显示 `pathFilter=1`；设计见 [vle.md](../query/engine/operators/vle.md) |
| `EUGRAPH_VLE_PATH_PATTERN_QUANTIFIER_OFF` | 关闭 | optimizer/normalization | 值为非空时禁用路径节点 pattern quantifier（`ALL(p IN nodes(path)/nodes(path)[1..-1] WHERE EXISTS(...))`）的恒真剪枝，保留 Filter 与 PatternComprehensionApply | 同二进制交错 A/B/回退；结果不变，只影响计划形状；生效时 EXPLAIN/PROFILE 显示 `pathTopology=1`（path 仅剩 length 消费者时）；设计见 [vle.md](../query/engine/operators/vle.md) |
| `EUGRAPH_VLE_ENDPOINT_PRUNE_OFF` | 关闭 | optimizer/normalization | 值为非空时禁用 VLE 唯一 endpoint（重复不敏感 DISTINCT 聚合）裁剪 descriptor，回退全路径枚举 | 同二进制交错 A/B/回退；结果不变；EXPLAIN/PROFILE 显示 `endpointPrune=1` |
| `EUGRAPH_VLE_ROOT_PREFETCH_OFF` | 关闭 | physical_plan：VLE 执行 | 值为非空时禁用 read-only VLE 根输入源点的邻接批量预取，回退逐源点扫描 | 同二进制交错 A/B/回退；结果不变；EXPLAIN/PROFILE 的 `rootPrefetch=1` 消失 |
| `EUGRAPH_VLE_ROOT_PREFETCH_ROWS` | 256 | physical_plan：VLE 执行 | 单个根源点邻接预取批次的输入行窗口；只影响执行批量/预取窗口，不改变输出顺序和路径多重性 | 0/非法值回退默认；同二进制交错 A/B 可调；PROFILE 显示 `rootPrefetch=1, rootBatches=..., rootSources=...` |
| `EUGRAPH_VLE_GROUPED_DISTINCT_OFF` | 关闭 | optimizer/normalization | 值为非空时禁用“group key 唯一确定一侧且 endpoint pair 唯一”时的冗余 `count(DISTINCT)` 消除 | 同二进制交错 A/B/回退；结果不变；EXPLAIN 中 `count DISTINCT(...)` 恢复出现 |
| `EUGRAPH_AGG_PROP_DEFERRAL_OFF` | 关闭 | optimizer/extraction | 值为 `1` 时禁用 Aggregate 边界的 flat-property 延迟物化 | 同二进制交错 A/B 用；结果不变，只影响物化位置 |
| `EUGRAPH_INDEX_ORDER_OFF` | 关闭 | optimizer/framework | 值为 `1` 时禁止 `ChosenPlan.provided_order` 让 Sort 走流式 ordered 路径 | 同二进制交错 A/B 用；结果不变，只影响执行路径 |
| `EUGRAPH_EXPAND_PREDICATE_PUSHDOWN_OFF` | 关闭 | optimizer/analysis | 值为 `1`/`true` 时禁用 Filter 目标属性谓词向 Expand 下推 | A/B 诊断；结果不变，只关闭冗余预过滤 |
| `EUGRAPH_EXPAND_PUSHDOWN_GUARD_MIN` | 1024 | Expand 执行 | 无属性统计时运行期采样的最小行数；采样通过率 >80% 后对剩余 chunk 关闭预过滤 | 0 或非法值回退默认；只影响执行策略，结果不变 |
| `EUGRAPH_FORK_SPOOL_MAX_ROWS` | 8000000 | PatternComprehensionFork 执行 | 单个 outer batch 的 anchor spool 行数上限；超过则 fail-fast 报错 | 防止无界 batch 物化；仅限制单批锚点行数 |
| `EUGRAPH_LJ_BATCH` | 512 | LeftJoin 执行 | 相关 LeftJoin 的批大小；0 关闭批处理 | 建议 <1024；会受 chunk capacity 影响 |
| `EUGRAPH_SJ_BATCH` | 512 | SemiJoin 执行 | 相关 SemiJoin 的批大小；0 关闭批处理 | 仅相关列可批处理时生效 |
| `EUGRAPH_SJ_PROBE_MEMO_OFF` | 关闭 | SemiJoin 执行 | 值为非空时禁用 read-only `EXISTS` probe 的每语句结果 memo，恢复逐行 probe | 同二进制交错 A/B/回退；结果不变；EXPLAIN/PROFILE 的 `probeMemo=1` 标记消失 |
| `EUGRAPH_SJ_PROBE_MEMO_MAX_ENTRIES` | 65536 | SemiJoin 执行 | 单个 SemiJoin operator 的 EXISTS probe memo 条目上限；超过后新 key 直接 probe、不插入；memo 仅在 read-only 语句启用并计入 query/global MemoryTracker | 0 或非法值回退默认；只影响执行缓存与内存，结果不变 |
| `EUGRAPH_CACHE_MAX_EDGES_PER_SOURCE` | 16384 | Expand 执行 | 单个 source 的邻接缓存上限；超过则绕过 | 0 或非法值回退默认 |
| `EUGRAPH_PROBE_MAX_EDGES_PER_SOURCE` | 16384 | Expand 集合探针 | 单个目的端可物化的邻接边上限；超过则回退批量精确 seek | 0 或非法值回退默认；结果不变 |
| `EUGRAPH_PROBE_MAX_CACHED_EDGES` | 262144 | Expand 集合探针 | 探针缓存的总边预算；超过后未缓存目的端回退批量精确 seek | 0 或非法值回退默认；结果不变 |
| `EUGRAPH_EXPAND_INPUT_ROWS` | 128 | Expand 执行 | 输入 staging 切片的最大行数；上限 4096；输出侧行预算见 [expand.md](../query/engine/operators/expand.md)（#354） | 只控制切片拷贝/缓冲追加粒度；单次展开批大小由 `EUGRAPH_EXPAND_BATCH_ROWS` 控制 |
| `EUGRAPH_EXPAND_BATCH_ROWS` | 1024 | Expand 执行 | 输入缓冲中一次展开批处理的最大行数；上限 4096 | 0/非法值回退默认；放大到 1024 可摊薄 per-batch 扫描/过滤开销；仍受输入切片上限约束 |
| `EUGRAPH_EXPAND_OUTPUT_BUDGET` | 131072 | Expand 执行 | 单个 Expand 输出 chunk 的行预算；上限 1,048,576；`0` 关闭并回退到 128 行切片旧路径（同二进制 A/B/回退开关） | 行边界优先；单行 degree 超预算时该行单独成 chunk（允许超预算，不截断）；见 [expand.md](../query/engine/operators/expand.md) |
| `EUGRAPH_EXPAND_EDGE_SCAN_EXT_OFF` | 关闭 | optimizer/analysis | 值为非空时关闭 full-edge-scan 的命名源端点/有向目标标签扩展，只保留旧的匿名源、无目标标签资格 | 同二进制交错 A/B/回退；结果不变，只影响访问路径/计划形状 |
| `EUGRAPH_EXPAND_LIMIT_HINT_OFF` | 关闭 | physical_plan：Expand 执行 | 值为非空时普通 Expand 不消费祖先 LIMIT 的 row bound，恢复其完整输出 chunk；full-edge-scan 既有 limit 行为不变 | A/B/回退；结果不变，只影响输出 chunk 粒度 |
| `EUGRAPH_LABEL_PREDICATE_PUSHDOWN_OFF` | 关闭 | optimizer/normalization | 值为非空时禁用 `PushLabelPredicateNormalization`（正标签 `v:Label` 规范化吸收到源 LabelScan / Expand dstLabels） | A/B/回退；结果不变，只影响计划形状 |
| `EUGRAPH_LABEL_MEMO_MAX_VIDS` | 65536 | Expand 目的端标签过滤 | 扫描路径按算子 memo 的 vid 总预算；仅只读语句启用，写语句逐 chunk 重扫；超过预算后该标签不缓存、逐 chunk 重扫 | 0 或非法值回退默认；只影响缓存，结果不变 |
| `EUGRAPH_EXPAND_DST_LABEL_MEMO_OFF` | 关闭 | Expand 目的端标签过滤（fetch 路径） | 值为非空时禁用只读语句中按算子实例维护的 destination label 成员 memo，恢复逐 chunk fetch | 同二进制 A/B/回退；结果不变；PROFILE 的 `dstLabelMemo=1` 消失；仅只读语句启用 |
| `EUGRAPH_EXPAND_DST_LABEL_MEMO_MAX_ENTRIES` | 1048576 | Expand 目的端标签过滤（fetch 路径） | 单个 Expand 的 destination label 成员 memo 条目上限；每条按 64 B 计入 query/global MemoryTracker；超过条目或内存预算后停止插入、保留已有条目并继续逐 chunk fetch | 0 或非法值回退默认；只影响执行缓存与内存，结果不变；仅只读语句启用 |
| `EUGRAPH_PE_COALESCE_DEDUP_OFF` | 关闭 | physical_plan：ProjectionExtract 执行 | 值为非空时禁用 `ProjectionExtractPhysicalOp` 的 `LoadVertexPropCoalesce` / `ConstructVertex` 批内去重、只读查询期有界缓存（上限 `1,000,000` 条，仅只读语句、每算子独立、查询结束释放）及 `Passthrough` 零拷贝列共享 | 同二进制交错 A/B/回退；结果不变；PROFILE 显示 `coalesceDedup=0/1, coalesceRows=..., coalesceLookups=..., coalesceCacheHits=...` |
| `EUGRAPH_LABEL_MEMBERSHIP_PATH` | `label_fwd` | storage：批量标签成员判定 | `label_fwd`（默认）对每个 required label 精确探测 `label_fwd_{id}`；`summary` 走旧的 `vertex_summary` 全标签读取 | 同二进制 A/B/回退；结果不变，只影响 storage 访问路径；不读取/解码完整的 label 集合 |
| `EUGRAPH_CBO_STATS_FIX_OFF` | 未设置（修正启用） | optimizer/analysis | 值为 `1`/`true` 时禁用标签感知属性选择性、唯一索引等值、Expand/VLE/Project 标签传播、IndexProbe 反查度数、Expand 的 dst-label 基数上限 | A/B 诊断；只影响基数估算/计划选择；结果不变 |
| `EUGRAPH_CBO_V2_OFF` | 未设置（修正启用） | optimizer/analysis | 值为 `1`/`true` 时禁用第二轮估计修正：NDV、probe-join join-key 与多键等值 Join 选择率 | A/B 诊断；只影响基数估算/计划选择；结果不变 |
| `EUGRAPH_ORDERED_PROBE_OFF` | 关闭 | optimizer/rules | 值为 `1` 时禁用 order-driven probe-join 候选（并穿过 prefix TopN 早停路径） | A/B 诊断；结果不变，只影响计划形状；设计见 [ordered-probe-and-count-decorrelation.md](../query/engine/optimizer/ordered-probe-and-count-decorrelation.md) |
| `EUGRAPH_BOUND_DST_JOIN_OFF` | 关闭 | optimizer/rules | 值为非空时禁用 bound-dst Expand 的独立边扫描 HashJoin 计划候选 | A/B 诊断；结果不变，只影响计划形状；设计见 [expand.md](../query/engine/operators/expand.md) |
| `EUGRAPH_DECORRELATE_COUNT_LEFT_JOIN_OFF` | 关闭 | optimizer/rules | 值为 `1` 时禁用 `Aggregate(..., count(x))` over correlated `LeftJoin` 的逻辑去相关候选 | A/B 诊断；结果不变，只影响计划选择；设计见 [ordered-probe-and-count-decorrelation.md](../query/engine/optimizer/ordered-probe-and-count-decorrelation.md) |
| `EUGRAPH_CVP_CACHE_MAX_ROWS` | 65536 | CorrelatedVertexProbe 执行 + extraction 成本 guard | 右子计划 cache 的行数上限；当前 chunk 超过上限即禁用 cache，进入 left-batch fallback。同时作为 CVP 右锚点属性迟物化的成本阈值：只有普通单标签 LabelScan 的 label 基数大于此值才把属性加载移到 CVP 上方，避免 high-fanout 小 anchor 每次匹配重复加载 | 0/非法值回退默认；只影响 cache/回退与属性加载位置，结果不变 |
| `EUGRAPH_CVP_MAX_BUFFERED_MATCHES` | 65536 | CorrelatedVertexProbe 执行 | 右子计划溢出后，left-batch fallback 累积匹配行的上限；超过即丢弃缓冲并回退旧的逐 left-row 重扫路径 | 0/非法值回退默认；限制峰值内存，结果不变 |
| `EUGRAPH_CVP_LEGACY_FALLBACK` | 关闭 | CorrelatedVertexProbe 执行 | 值为 `1` 时，右子计划超过 cache 上限后恢复逐 left-row 重扫右子计划 | 同二进制 A/B/回退；结果不变 |
| `EUGRAPH_INDEX_BACKFILL_BATCH` | 20000 | 索引回填 | 索引回填事务的行数；上限 1,000,000 | 0 或非法值回退默认 |
| `EUGRAPH_INDEX_PIN_WAIT_TIMEOUT_MS` | 0 | 索引构建 | SCAN 前等待旧 schema pin 的上限；0=无限等待 | 超时索引置 ERROR，不扫描数据 |
| `EUGRAPH_HASH_JOIN_MAX_BUILD_ROWS` | 1000000 | 查询规划 | 通用 HashJoin 构建侧最大估算行数；0=禁用 HashJoin | 超限回退 CrossProduct+Filter；运行期超限报错避免 OOM。去相关 count-left-join 与 bound-dst 候选可由 optimizer descriptor（`allow_build_spill`）在正预算下绕过该行数上限并走运行期 spill；0 仍为硬禁用。见 #419 |
| `EUGRAPH_HASH_JOIN_FLAT_OFF` | 关闭 | HashJoin 执行 | 值非空时改用旧的 chained `std::unordered_map` 后端；默认使用 `folly::F14FastMap` | 同二进制 A/B/回退用；结果不变，只影响执行实现；PROFILE 以 `table=f14` / `table=chained` 标识实际后端 |
| `EUGRAPH_QUERY_MEMORY_BYTES` | 1073741824（1 GiB） | 启动时（server 配置，覆盖 JSON `query.memory.limit`） | 单语句已接入算子工作集的硬上限；整数字节或 size 字符串（如 `1GiB`）；0=不限 | 阶段 0 已接入 Sort/Aggregate/Distinct/HashJoin/DynamicIndexJoin；超限报 `MemoryLimitExceeded` |
| `EUGRAPH_GLOBAL_QUERY_MEMORY_BYTES` | 4294967296（4 GiB） | 启动时（server 配置，覆盖 JSON `query.memory.global_limit`） | 进程内全部语句合计的工作集硬上限；0=不限 | 多图共享；超限报 `MemoryLimitExceeded` |
| `EUGRAPH_SPILL_DIR` | `<data_dir>/spill` | 启动时（server 配置，覆盖 JSON `query.spill.dir`） | spill 临时文件根目录 | Sort / HashJoin / DynamicIndexJoin / Distinct / Aggregate 已使用；临时文件按语句清理 |
| `EUGRAPH_SPILL_MAX_BYTES` | 8589934592（8 GiB） | 启动时（server 配置，覆盖 JSON `query.spill.max_bytes_per_query`） | 单语句 spill 临时文件峰值上限；0=不限 | Sort / HashJoin / DynamicIndexJoin / Distinct / Aggregate 已使用；超峰值报 `MemoryLimitExceeded` |
| `EUGRAPH_SPILL_OFF` | 未设置 | 启动时（server 配置） | 值为 `1` 时禁用 spill；`0`/未设置保持 JSON 配置 | 所有已接入算子生效；关闭后超预算报 `MemoryLimitExceeded` |
| `EUGRAPH_PATH_COUNT_CACHE_MAX_ENTRIES` | 1,048,576 | PathCount 执行/优化器资格 | 每个 PathCount 算子的 `VertexId -> outdegree` 缓存与 destination-label 成员缓存的各自上限；0 禁用缓存；optimizer 的 labeled cache-fit gate 也读取该配置 | 超限后不再插入，改为重新计算；结果不变；0 时带 destination label 的 PathCount 融合关闭 |
| `EUGRAPH_PATH_COUNT_LABELED_OFF` | 关闭 | optimizer/rules | 设置时禁用“最终 hop 带 destination label 过滤”的 PathCount 融合，回退普通 Expand/Filter/Aggregate；不影响原有未带 dst label 的 PathCount 融合 | 同二进制 A/B/回退；结果不变；EXPLAIN/PROFILE 中带 `dstLabels` / `edgeReuse=impossible` 的 PathCount 消失 |
| `EUGRAPH_AGGREGATE_ENTITY_TYPED_OFF` | 关闭 | physical/aggregate | 设置时禁用 count/collect 实体参数的 typed 列与实体专用 DISTINCT 集合，回退 Generic Value 路径 | 同二进制 A/B/回退；结果不变；PROFILE 的 `distinctKinds` 回退为 `Generic` |
| `EUGRAPH_NUMA_BIND` | 关闭 | 线程创建（启动时） | 值为 `1` 时启用 NUMA 绑定 | 单 NUMA 节点上是 no-op；绑定失败有日志 |

PathCount 的缓存是**每个算子实例**独立的；并发查询或多个 PathCount 会按算子数量叠加。
邻接计数本身使用流式 `scanEdges`（4096 条/批），不会保留完整超级节点邻接 vector。

## 3. 测试/脚本环境变量

以下变量只由测试脚本或 harness 使用，不属于 server 运行配置：

| 变量 | 使用方 | 作用 |
|---|---|---|
| `EUGRAPH_HOST` / `EUGRAPH_PORT` | TCK steps / `run_tck.py` | TCK 连接地址 |
| `EUGRAPH_BOLT_PORT` | Bolt driver 测试 | 测试 server 的 Bolt 端口 |
| `EUGRAPH_SERVER_BINARY` | Web console 测试 | 指定测试 server 二进制 |
| `EUGRAPH_DRIVER_NODE_CACHE` | Node driver 测试 | Node 依赖缓存目录 |
| `EUGRAPH_DRIVER_VENV_CACHE` | Python driver 测试 | Python venv 缓存目录 |
| `EUGRAPH_TEST_READY_TIMEOUT` | 测试启动脚本 | 等待 server 就绪的秒数 |
| `EUGRAPH_TSAN_DATA` / `EUGRAPH_TSAN_WORK` | `scripts/check_tsan.sh` | TSAN 数据/工作目录 |

`EUGRAPH_ENABLE_WEB_CONSOLE` 是 CMake 编译选项，不是环境变量。

## 4. 新增约定

新增运行期环境变量时：

1. 在 `src/common/config/env_vars.hpp` 添加 `kEnv...` 常量；
2. 业务代码通过该常量调用 `std::getenv`，不要散落字符串；
3. 在本页对应分类补充名称、类型、默认值、读取点和开销；
4. 涉及性能/资源的变量必须说明上限、回退行为和并发放大效应。
