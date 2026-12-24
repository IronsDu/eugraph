# Aggregate Typed Execution

> 状态：当前设计。
> 本文内容：Aggregate typed 执行与聚合状态 spill 接口。

## Aggregate typed 执行

> 目标：把 AggregatePhysicalOp 从「每行构造 `std::vector<Value>`，再走
> `std::function<void(AggStateBase&, const std::vector<Value>&)>`」改成
> 「每 chunk 求值一次 typed 列，按行传递列视图，函数指针回调」。

### 1. 问题与证据

旧实现的形状（`src/query/physical_plan/operator/aggregate_physical_op.cpp`）：

```cpp
std::vector<std::vector<std::vector<Value>>> chunk_arg_vals(aggregates_.size());
// [aggregate][row][argument]
...
std::vector<Value> vals = std::move(chunk_arg_vals[i][r]);
agg.func_def->agg_update(*state.agg_states[i], vals);
```

同时 group key 也先落成 `std::vector<std::vector<Value>> chunk_gk_vals`，再逐行
拼 `Row`。这带来四类固定开销：

1. 每个 aggregate × 每个 row × 每个 argument 一个 `std::vector<Value>` 头；
2. 每个 argument 一次 `Column::getValue`（variant 构造），即使调用方只需要
   `int64_t`/`double`；
3. `agg_update` 是 `std::function`，每行一次类型擦除间接调用；
4. group key 在进入 hash map 前多一次 `Value` 中转。

LDBC/profile 中 `AggregatePhysicalOp` 在 complex-10/14 一类查询里占比可达两位数，
且大头是分配与 Value 往返，不是聚合算术本身。

### 2. 设计目标与非目标

**目标**

- 聚合参数在 chunk 级只求值一次，按列持有；行循环不再构造参数容器。
- 聚合回调不再使用 `std::function`；聚合函数是 captureless 函数指针。
- `sum`/`avg` 的数值参数走 typed payload；`count`/`min`/`max`/`collect`/
  `percentile` 保留 `Value` 语义（混合 int/double、实体表示不能被 typed 列归一化），
  但不再经过参数 `vector<Value>`。
- null / `count(*)` / DISTINCT / 复杂聚合替换的语义保持原样。

**非目标（本轮不做）**

- 不改 KV 布局、不加二级索引。
- 不引入 intra-query 并行或手写 SIMD。
- 不做跨 group 的批量 update/selection vector（DuckDB `aggregate_update_t` 的
  batch 形态）；本轮先把“每行参数容器 + 每参数 Value”消掉。批量化留到 A/B
  证明 update 循环仍是主瓶颈后再做，避免一次改两个变量。
- 不重写 `FunctionDef` 的标量 `FunctionFn`（仍是 `std::function`，与聚合路径无关）。

### 3. 核心接口

`src/query/function/function_def.hpp`：

```cpp
struct AggregateInput {
    // 非拥有视图：指向本 chunk 已求值好的参数列。
    std::span<const Column* const> args;
    size_t row = 0;
};

using AggInitFn = std::unique_ptr<AggStateBase> (*)();
using AggUpdateFn = void (*)(AggStateBase&, const AggregateInput&);
using AggFinalizeFn = Value (*)(const AggStateBase&);
```

- `Column` 在 `function_def.hpp` 中保持前置声明；`AggregateInput` 只存指针，
  不让低层函数定义头依赖 `data_chunk.hpp`。
- 函数指针代替 `std::function`：注册处的 captureless lambda 可隐式转换；
  这也和 DuckDB `AggregateFunctionCallbacks` 用函数指针的形态一致。
- `AggregateInput` 是 **call-scoped view**：列和 span 由调用方在 update 调用期间
  持有；聚合状态不得保存该视图。

### 4. 算子执行结构

`AggregatePhysicalOp::executeChunk` 的新流水线：

```
每个 child chunk:
  1. evaluator.resetForChunk()
  2. 求值 group key 表达式 -> std::vector<Column> key_columns
  3. 对每个真实 aggregate:
       求值每个 argument 表达式 -> std::vector<Column> arg_columns[a]
       复杂聚合不建参数列；count(*) 仍有一列 literal-null 参数，
       update 回调忽略它，null 跳过标志在 chunk 级预计算
  4. 逐行:
       从 key_columns 取 Value 组 Row key
       find/create GroupState
       对每个 aggregate:
         null / count(*) / DISTINCT 策略（与原实现同一判定）
         AggregateInput{arg_ptrs[a], row}
         agg_update(*state, input)
  5. 逐 group finalize，输出 FLAT DataChunk
```

关键点：

- `chunk_arg_vals` 和 `chunk_gk_vals` 删除；参数列只在 chunk 级存在。
- 每行不再构造 `std::vector<Value> vals`；`AggregateInput` 只是两个字段的 view。
- `count(*)` 在 chunk 级预计算标志，不在行循环里反复做
  `holds_alternative<BoundLiteral>`。
- `DISTINCT` 仍需一个 `Value` 作为去重 key（hash set 的键），但它只针对
  `args[0]`，不再为所有参数构造 Value。
- 复杂聚合（`func_def == nullptr`，内部 aggregate 替换）保持原路径；它只发生在
  输出阶段、每 group 一次，不在热行循环里。

### 5. Typed 访问

`Column` 增加：

```cpp
int64_t getInt64(size_t i) const;
double  getDouble(size_t i) const;
```

- INT64 列直接读 `int64_data`；DOUBLE 列直接读 `double_data`；
- INT64/DOUBLE 交叉读取做与 `setValue` 一致的数值转换；
- ANY 列回退到 `getValue` 后取 variant；非数值类型返回 0，和旧
  `Int64SumState::add`/`DoubleSumState::add` 对非匹配类型“忽略”的语义一致；
- null 由算子统一跳过，typed accessor 不重复做 null 分支。

聚合状态：

- `CountState`：只 `++value`；
- `Int64SumState::add(int64_t)`、`DoubleSumState::add(double)`、`AvgState::add(double)`；
- `MinMaxState`/`PercentileState`：继续接收 `Value`，因为语义本身需要通用比较/存储；
- `CollectState`：typed 标量参数直接按列类型写 `ListValue`（见 §9.1），非标量回退
  `getValue`；不再先攒 `std::vector<Value>` 再整体复制；
- `PercentileState::capturePercentile` 从 `args[1].getValue(row)` 取，值/百分位
  参数都走列视图。

### 6. Null / DISTINCT / count(*) 不变量

与原实现逐条对齐：

- `count(*)`：`has_variadic_args && arguments[0]` 是 null literal；不建参数列，
  不跳过 null，每行 `++count`。
- 其他聚合：`args[0]` 为 null 时跳过；例外是 binder 显式设置
  `keeps_nulls && !distinct` 的内部 collect（pattern/list comprehension 需要保留
  null 投影）。普通 `collect(x)` 过滤 null（TCK Aggregation5）。
- `DISTINCT` 永远跳过 null（即使 `keeps_nulls`）；去重键是 `args[0]`。
- 空输入 + 无 group key：仍输出一行 `agg_init` + `agg_finalize` 的默认值。
- 复杂聚合：内部 aggregate 先 finalize，再作为 substitution 求值外层表达式。

### 7. 与 DuckDB 的对应关系

参考 `F:\code\duckdb\src`（只借鉴结构）：

- DuckDB 参考：`src/include/duckdb/function/aggregate_function.hpp`：聚合回调是函数指针
  （`aggregate_update_t` 等），不是 `std::function`；
- DuckDB 参考：`src/execution/aggregate_hashtable.cpp`：输入先求值成 `Vector`，再按 group
  状态更新；
- DuckDB 的 `aggregate_update_t` 是 batch（`Vector inputs[], count`）。本设计
  先采用 row view，保留后续升级为 batch 的空间；不为了“像 DuckDB”而一次引入
  selection vector 和 group-row 缓冲。

### 8. 测试与验证

- `tests/test_query_executor.cpp` 的 `QueryExecutorAggTest`：count/sum/avg/
  min/max/distinct/group by/empty input/order by/skip limit；
- 新增 typed 专项：
  - `UNWIND range(1, 3000)` 的 sum/avg/count：跨多个 chunk；
  - int64 与 double 混合的 sum/avg；
  - null 的 `sum`/`count(x)`/`count(*)`/`collect`；
  - 多 group key + 多 chunk；
  - 复杂聚合 `size(collect(...))` 回归。
- 全量 `query_executor_tests`（当前基线 609）必须保持全绿。
- 性能判据：同二进制、交错顺序 A/B；不在没有数据/服务环境时宣称倍数。

### 9. 实现与验证

- `query_executor_tests` **614/614**，包含新增的跨 chunk / double / null+collect /
  多 group / 复杂聚合用例；`count(DISTINCT m)` 与 `WITH DISTINCT m` 的一致性回归通过。
- TCK **3930/3983**；唯一失败是既有 temporal `Temporal2 [6]` 时区用例，52 个 undefined
  step；受影响 aggregate/mutation/precedence 子集 178/178。
- 新增 `tests/tck/features-eugraph/aggregate-typed-regressions.feature`（6/6）：
  `count(DISTINCT vertex)` vs `WITH DISTINCT`、动态属性 sum、混合数值 max/min、
  普通 collect 过滤 NULL、list/pattern comprehension 保留 NULL 投影。
- `data_chunk_tests` 20/20（`CellAccess` 3/3）。
- 关键坑 1：图实体在拓扑阶段是 `VERTEX_REF`、语义阶段是 `VERTEX`；强制 typed 列会让
  表示不匹配的写入只置 validity 位而 payload 为空，`count(DISTINCT m)` 因此退化成 1。
  现在 `count/min/max/collect/percentile` 一律 ANY。
- 关键坑 2：`UNWIND [1, 2.0, 5]` 的静态元素类型可能是 DOUBLE，但运行时仍是 int/double
  混合；给 `max` 建 DOUBLE 列会把 5 归一化成 5.0（TCK Aggregation2 [5]）。只有
  `sum`/`avg` 的数值参数允许 typed 列，因为它们的算术语义本来就做数值提升。
- 尚未做：per-group batch update（selection vector）、typed group key hashing、同二进制性能 A/B。
- 2026-11-04 LDBC 读基准（Release，全量预热稳态）：complex 合计 637.0 ms vs neo4j
  269.8 ms；本次优化的的绝对值/剩余候选见
  [comparison §5.8](../../../benchmark/ldbc-snb-sf0.1-comparison.md) 与 §3.10。

#### 9.1 第二批：typed DISTINCT / global fast path / batch collect

**背景**：`count(DISTINCT x % 1000)` / `collect(DISTINCT x % 1000)` 在 1M 行上
约 82 ms，`collect(x)` 约 57 ms，neo4j 约 28–30 ms。

**第一批之后仍存在的成本**（perf + 分配计数器）：

- DISTINCT 每行把 `args[0].getValue(row)` 包成 48B `Value` 再进
  `unordered_set<Value>`；全局聚合（无 GROUP BY）仍每行构造空 `Row` 并做一次 hash 查找。
- `collect` 先 `vector<Value>` 增长（约 100MB 搬移），finalize 再复制 48MB 进
  `ListValue`，每行走一次函数指针 + 一个 `Value`。
- 聚合参数列只对 sum/avg typed；`count/collect/min/max` 参数保持 ANY，表达式求值
  和 `Column::setValueImpl` 走 variant。
- `UNWIND` 的输出元素列是 ANY，导致下游 `x % 1000` 退回 `int64ModBatch`。

**改动**：

1. **参数列 typed 规则**：INT64/BOOL/STRING 的聚合参数一律 typed；DOUBLE 只允许
   sum/avg/count（算术或只看 null/相等），collect/min/max/percentile 的 DOUBLE 参数
   保持 ANY——`merge(INT64, DOUBLE)` 会把混合 CASE/字面量绑成 DOUBLE，但运行时仍可能
   是 int，typed 列会把它变成 5.0。
2. **全局聚合快路径**：无 GROUP BY 时只维护一个 `GroupState`，不再为每行构造 `Row`
   和查 hash map。
3. **`AggregateDistinctSet`**：按参数列类型选择 `unordered_set<int64_t/double/bool/string>`；
   实体参数在物理 planner 解析出实际列表示后也会使用实体专用集合（见 9.2），
   容器/ANY/表示未解析的实体才回退 `Value` 集合；generic 集合使用 numeric-aware hash
   （int64 按 `double` 哈希），修复 1 与 1.0 在 DISTINCT 中因 hash 不同而不去重的 old bug，
   与 `ValueContentEqual`/neo4j 对齐。
4. **`CollectState` 原地构建**：状态直接持有 `ListValuePtr`，typed 标量直接写
   `ValueStorage`；finalize 返回共享指针，不再复制元素。新增 `AggUpdateBatchFn`
   （DuckDB `aggregate_update_t` 的 batch 形态）：全局、非 DISTINCT 聚合按 chunk 批量
   更新；null 跳过的行集合用可复用的 selection 表示，全 valid 时用 identity。
5. **UNWIND 元素列 typed**：元素类型是 INT64/BOOL/STRING 时，输出列使用对应 typed
   layout，元素写入走 `setInt64/setDouble/setBool/setString`；DOUBLE 仍为 ANY（理由同上）。
6. **chunk 级复用**：聚合参数列、group key 列跨 chunk 复用 buffer；UNWIND 标量输出
   的 chunk 行数从 1024 提到 8192，摊薄 per-chunk 的 schema/列/参数求值成本。

**结果**（同二进制 legacy/fast 交错，3 warmup + 15 轮，min/p50）：

| 查询 | legacy | fast | 加速 |
|---|---:|---:|---:|
| `count(DISTINCT x % 1000)` | 80.2 / 81.4 ms | **25.5 / 25.9 ms** | 3.15× |
| `size(collect(DISTINCT x % 1000))` | 81.0 / 82.2 ms | **25.7 / 26.3 ms** | 3.15× |
| `size(collect(x))`（1M） | 56.6 / 58.6 ms | **25.9 / 27.2 ms** | 2.19× |

对 neo4j（同机交错，15 轮）：count(DISTINCT) 25.3 vs 27.6 ms（0.92×）、
collect(DISTINCT) 25.7 vs 27.8 ms（0.92×）、collect(1M) 26.4 vs 26.2 ms（1.01×，打平）。

**验证**：`query_executor_tests` 736/736；`optimizer_tests` 210/210；受影响 TCK 子集
（aggregation/list/comparison/boolean/mathematical/quantifier/typeConversion/literals/
unwind/match-where）**1278 scenarios / 5024 steps 全部通过**。全量 TCK/ASan 交 CI。

**未做**：GROUP BY 的批量 update（需要 per-group selection）；typed group-key hash；
collect 的元素 vector 仍按几何增长（没有可靠基数 hint）；`WITH DISTINCT` 仍走
`RowHash`，1 vs 1.0 的去重不一致属于独立待办。

#### 9.2 第三批：实体参数 typed DISTINCT（#444）

**背景**：SF10 #18/#19 的 Aggregate self 约 3.4s/3.6s（`count(DISTINCT c)`）。
实体的聚合参数此前固定落到 `ANY`，DISTINCT 走 `GenericSet<Value>`，每行仍构造/哈希
48B `Value`。SF10 #14 的当前计划中，endpoint prune 已经把 `count(DISTINCT p2)`
归一化为分组的 `count(p2)`（EXPLAIN 中不再有 DISTINCT），因此其约 90s 的 Aggregate
self 主要属于 group key / grouped count 路径，不由本批实体 DISTINCT 集合覆盖。

**改动**：

- `AggregateDistinctSet` 增加 `VertexRef` / `Vertex` / `EdgeKey` / `Edge` kinds：
  顶点按 `VertexId`、边按 `EdgeId` 去重；`takeKeys()` 保留原始表示
  （`VertexRef` / `VertexValuePtr` / `EdgeKey` / `EdgeValuePtr`），spill 后可以按相同
  表示重建，不改变 DISTINCT 输出语义。
- 物理 planner 对 direct entity column ref 用 `slot_representations` 解析子计划实际列
  表示，并通过 `AggregateExpr::argument_storage_hints` 传给 Aggregate；只有 `count`
  与 `collect` 接受实体 typed 参数。非 direct ref（如函数返回实体）、表示未知的 graph
  参数、LIST/MAP/PATH/ANY 仍走 `ANY` 与 Generic 回退。
- `Aggregate` 的 PROFILE `details` 增加 `distinctKinds=[...]`，证明实际走的是 typed
  set 还是 Generic；`EUGRAPH_AGGREGATE_ENTITY_TYPED_OFF` 可在同二进制 A/B 中强制
  回退 Generic。
- 现有 spill 路径继续通过 `takeKeys()` 转换；实体 distinct 的全局/分组 spill 测试与
  内存结果一致。

**SF10 结果**（AMD Ryzen 7 5825U / release server / 8 compute / 4 storage IO /
2 GiB WT cache / `--wt-txn-sync none`；同二进制 on/off，`EUGRAPH_AGGREGATE_ENTITY_TYPED_OFF=1`
为 off；1 warmup + 3 measured 交错，两份独立 SF10 数据拷贝）：

- #18：on min **10.663s** / p50 **10.775s**，off min 12.144s / p50 12.338s
  （**1.14×**）；结果 537020 不变；PROFILE Aggregate self on **1.827s**，
  off 3.161s（**-42%**），on/off `distinctKinds` 分别为 `VertexRef` / `Generic`。
- #19：on min **10.396s** / p50 **10.686s**，off min 11.798s / p50 11.835s
  （**1.13×**）；结果 535286 不变；PROFILE Aggregate self on **1.889s**，
  off 3.273s（**-42%**）。
- #14 当前计划中 endpoint prune 已将 `count(DISTINCT p2)` 归一化为分组的
  `count(p2)`（EXPLAIN 无 DISTINCT，PROFILE 无 `distinctKinds`），因此不属于本批
  entity DISTINCT 集合的适用范围；其约 87s 的 Aggregate self 仍主要是 group key /
  grouped count 成本，留给后续聚合优化。

---

### 10. 风险

- `getInt64/getDouble` 的转换必须与旧 `Value` 路径一致；专项测试覆盖 int64/double/
  null，其他类型由通用 `Value` 聚合覆盖。
- `AggregateInput` 是 view；任何聚合状态不得保存 `args` 指针或 `span`。
- 函数指针不能捕获；注册处的 lambda 必须保持 captureless；否则编译期报错。
- 复杂聚合与空输入路径最容易漏，测试必须覆盖 `size(collect(...))` 和空表。

---

### 11. 聚合状态 spill 接口（阶段 3）

预算驱动的 spill 由 [memory-and-spill.md](../execution/memory-and-spill.md) §6.4
定义；本节记录与 typed 执行直接相关的接口变化：

- `FunctionDef` 增加可选的 `agg_export_state`、`agg_import_state`（接收
  `Value&&` 以 move 大对象）和 `agg_combine_state`。内置 `count/sum/avg/min/max/
  collect/percentileDisc/percentileCont` 都已实现；缺失回调的聚合在需要 spill 时
  报明确错误。
- 默认无 spill 路径继续使用 `AggregateDistinctSet` 的 typed 去重和即时更新；首次
  真正需要 spill 时才把内联 DISTINCT 集合转换成独立 DISTINCT 去重表，之后由表的
  唯一 entry 重建 DISTINCT 聚合状态。`AggregateDistinctSet` 因此增加批量取 key
  与清空的内部方法。
- 多参数 DISTINCT 聚合（目前是 percentile 类）在首次出现时额外保存其余参数，
  当前 fast path 只在 multi-arg DISTINCT 上多保存这一份参数。常量/参数 `p`
  可以连同 DISTINCT 表 spill；无法在计划期判定为常量/参数的 `p`（例如列引用、
  行依赖表达式或 volatile 函数）因为重建时无法保持首次出现顺序，在需要 spill 时
  明确报 `MemoryLimitExceeded`。
- group 状态 spill 只导出非 DISTINCT 聚合状态；DISTINCT 状态从独立表重建，不做
  partial-state merge。多 group leaf 的 DISTINCT 重建合计超预算时会按 group key
  回退再分区；只有单 group 最终状态过大才明确报错。非 DISTINCT percentile 的
  partial combine 保持 `p` 的 spill 顺序和 sticky null `p`。无 `ORDER BY` 时
  `collect` 元素顺序/浮点结合顺序不保证。
- 无 `GROUP BY` 的全局单 group 在 EOF 直接复用内存中的非 DISTINCT 状态，只对
  DISTINCT 表做分区消费，不再让非 DISTINCT 状态经过 group state 导出/导入。
