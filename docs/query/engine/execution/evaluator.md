# 表达式求值 / Evaluator

> 状态：当前（合并文档）。最后核验：2026-12-13，main `07c82af9`。
> 本页由该主题此前的多篇设计记录合并而成；历史推导见 Git 历史与相关 PR。


## Prefetch 设计

> 状态：当前。最后核验：2026-12-13，main `07c82af9`。

> [当前实现] 参见 [README.md](../../README.md) 返回文档导航

### 1. 问题

拓扑阶段（Scan / Expand / VarLenExpand / ShortestPath）产出的 `VertexValue` 可以只有
`id`，属性需要按需从存储补齐；`startNode(edge)` / `endNode(edge)` 还会在表达式求值
过程中新造一个裸顶点。旧实现把“补齐”放在 `ExpressionEvaluator::evalPropertyRef` /
`evalDynamicPropertyRef` 内部，用 `folly::coro::blockingWait` 现场读存储：

```cpp
auto labels  = folly::coro::blockingWait(store->getVertexLabels(vid));
auto props   = folly::coro::blockingWait(store->getVertexProperties(vid, lid));
auto ldef    = folly::coro::blockingWait(meta->getLabelDefById(lid));
```

这带来三个问题：

1. **计算线程被阻塞**：表达式求值发生算子的 `executeChunk()` 里，`blockingWait`
   把算子线程按住等 IO，违背 IO/Compute 分离；
2. **阻塞点在求值器内部**：`IoScheduler` 真正跨线程后，`blockingWait` 的 continuation
   会停在 Storage IO 线程，算子线程与存储线程的归属变得不可预测；
3. **N+1**：每个裸顶点、每个 label、每次动态属性访问都可能各发一次 IO；`__anon__`
   旁路还会额外逐点查询。

### 2. 设计：算子边界的两阶段

#### 2.1 prefetch（异步，唯一 IO 点）

`ExpressionEvaluator::prefetch(exprs, chunk)` 是协程，在 `evaluate()` 之前运行：

1. **扫描 chunk**：遍历所有列的值（递归进入 `ListValue` / `MapValue` / `PathValue`），
   收集 `properties.empty()` 的 `VertexValue` id，并收集出现过的 label / edge-label id；
2. **批量加载**：一次 `IAsyncGraphDataStore::batchGetVertexData(ids)`；每个请求 id 都写入
   缓存（存储没有返回的 id 也写入空条目，用于区分“已加载但为空”和“未 prefetch”）；
3. **标签定义**：对缓存数据中不在 `EvalContext.label_defs` / `Catalog` / 本地缓存里的
   label，异步 `getLabelDefById`；edge label 同理；
4. **dry pass（合成实体）**：对包含 `startNode` / `endNode` 的表达式，先同步求值一次，
   求值器把“缓存中不存在的裸顶点 id”记录到 `prefetch_pending_ids_`（而不是发 IO）；
   批量加载这些 id 后重试，最多 3 轮。这样 `MATCH ()-[r:KNOWS]->() RETURN
   startNode(r).name` 这种端点不在 chunk 列里的查询也能覆盖；
5. **`__anon__`**：若表达式含动态属性访问，异步解析一次 `__anon__` label id 并缓存。

#### 2.2 evaluate（同步，零 IO）

`evaluate` / `evaluatePredicate` 保持同步 API（算子调用点不需要全部改成协程），但
`evalPropertyRef` / `evalDynamicPropertyRef` 只读：

- 裸顶点：查 `prefetched_vertex_data_`；未命中则 `missingPrefetchCount()++` 并返回
  NULL，**绝不回退到 blocking IO**；
- label/edge-label：只查 `EvalContext.label_defs` / `Catalog` / prefetch 填入的缓存；
- 动态属性：`propIdFor` 只查上述缓存；`__anon__` 只读 prefetch 解析好的 id。

`ExpressionEvaluator::missingPrefetchCount()` 是诊断/测试钩子。测试在跑完相关查询后断言
它为 0；非 0 表示某个 operator 漏调 `prefetch`，会在结果里表现为 NULL（而不是偷偷阻塞）。

#### 2.3 调用点

每个“按 chunk 求值”的算子在 `evaluate` 前调用一次 `prefetch`：

| 算子 | 预取表达式 |
|------|-----------|
| Filter | predicate |
| Project | 所有 item.expr |
| Aggregate | group keys + 所有 aggregate arguments |
| Sort | 所有 sort key |
| Unwind / Foreach | list_expr |
| Set | 所有 value expr |
| CreateNode | label_prop_exprs_ + resolved_pending_ |
| CreateEdge | prop_exprs_ + resolved_pending |
| Delete | 所有 target.expr |
| Merge | start/end/edge prop filters + pending props + ON CREATE/ON MATCH value expr；SET item 在 merged_chunk 上单独 prefetch |

`Limit` / `Skip` 的变量无关表达式在空 chunk 上求值，不涉及图数据，不调用 prefetch。
`PathElementPropertyRead` 仍走自己的 `batchGetVertexData` 批量加载路径，不经求值器。

### 3. 缓存语义

- 缓存按 `ExpressionEvaluator` 实例生命周期**累加**：同一个算子的多个 chunk、以及
  Merge 对合成 chunk 的 prefetch 不会丢掉输入 chunk 的条目；
- 存储返回的 id 全部落缓存（含空条目），因此“顶点存在但没有属性”不会被误判为
  “未加载”；
- 写算子只在写入前读取输入值；跨算子的新数据由下游算子自己的 evaluator 重新 prefetch。
  如果未来出现“同一 operator 内写后复读同一裸顶点”的语义，必须在该算子内清空/刷新
  缓存（当前测试/TCK 未覆盖到这种场景）。

### 4. 验证

- `QueryExecutorTest.ShortestPathEndpointPropertiesTriggerPrefetch`
- `QueryExecutorTest.ShortestPathEndpointDynamicPropertyTriggersPrefetch`
- `QueryExecutorTest.StartNodePropertyWithoutEndpointColumnPrefetches`
  （端点不在 chunk 列里，专门覆盖 dry pass）
- 上述测试均断言 `ExpressionEvaluator::missingPrefetchCount() == 0`
- 全量 `query_executor_tests`（603 用例）、`evaluator_typed_tests`、RPC 集成、
  后续 TCK 回归

### 5. 相关文件

- `src/query/evaluator/expression_evaluator.hpp`
- `src/query/evaluator/expr/eval_prefetch.cpp`
- `src/query/evaluator/expr/eval_property.cpp`
- `src/query/physical_plan/operator/*.cpp`（prefetch 调用点）
- `src/query/planner/bound_expression/bound_expression_walk.hpp`（共享的表达式 child 遍历）


## 临时对象复用与分配优化

> **状态**：已落地第一批（P0/P1），后续项见 §8。
> **日期**：2026-11-03。
> **范围**：`ExpressionEvaluator` 及其在物理算子中的生命周期；不改 KV 布局、不加二级索引、不做
> intra-query 并行、不写手写 SIMD。
> **动机**：查询执行已经有 `DataChunk` / `ColumnBuffer` / `SelectionVector` 的列式外壳，但
> 表达式路径仍有 per-call、per-row、per-element 的临时对象构造；在 compute-heavy 查询上
> 这些分配会放大成可观的 CPU/allocator 成本。

---

### 1. 现象与证据

| 位置 | 问题 |
|---|---|
| [expression_evaluator.cpp](../../../../src/query/evaluator/expression_evaluator.cpp) `evaluate` | 结果列非同一列时逐行 `getValue`/`setValue`，即使两边类型相同；已有 `Column::copyValueFrom` 未使用 |
| `evaluatePredicate` | 逐行构造 `Value` 再判 bool；BOOL 列可直接读 `bool_data` |
| [eval_function_call.cpp](../../../../src/query/evaluator/expr/eval_function_call.cpp) | 每次函数调用构造 `std::vector<EvalResult>` + `std::vector<const Column*>` |
| [eval_case.cpp](../../../../src/query/evaluator/expr/eval_case.cpp) | 每次 CASE 构造 `std::vector<WhenThenEval>`；逐行 `getValue/setValue` |
| [eval_map.cpp](../../../../src/query/evaluator/expr/eval_map.cpp) | 每次 MAP 构造 `entry_cols`；逐行 `MapValue`/`Value` |
| [eval_property.cpp](../../../../src/query/evaluator/expr/eval_property.cpp) | 行循环内 `std::vector<Value> found`，绝大多数顶点只有 0/1 个候选 |
| [eval_list.cpp](../../../../src/query/evaluator/expr/eval_list.cpp) | 旧实现把 `evaluateInternal(elem, input)` 放在**行循环**里：R 行 × N 元素做 R×N 次整块求值 |
| [eval_list_comprehension.cpp](../../../../src/query/evaluator/expr/eval_list_comprehension.cpp) | 每个元素构造 `DataChunk`、拷贝全部输入列；每个元素 `std::vector<bool>` |
| [eval_quantifier.cpp](../../../../src/query/evaluator/expr/eval_quantifier.cpp) | 同上，每个元素构造 `DataChunk` |
| [eval_reduce.cpp](../../../../src/query/evaluator/expr/eval_reduce.cpp) | 每个元素构造 `DataChunk`；每元素复制/重建 `temp_column_overrides_` |
| [aggregate_physical_op.cpp](../../../../src/query/physical_plan/operator/aggregate_physical_op.cpp) | 每 chunk 构造 `vector<vector<Value>>` / `vector<vector<vector<Value>>>`，再逐行拷入 `Row` |
| `temp_columns_` | `std::deque<Column>` 只 `push_back`，从不复用；Aggregate/Sort 的 evaluator 跨 chunk 复用，池会一直增长 |
| evaluator 生命周期 | Filter/Project 每 chunk 新建；Aggregate/Sort 跨 chunk 复用但不 reset |
| 存储回调 | `scanEdgesCallback` 是 `std::function`，每边一次类型擦除调用（P2） |

旧版 c10 的采样曾显示 **80% 在堆分配/释放**；`evalMap` 的注释记录了
`collect({msg, likeTime})` 从 **28.0M 次分配降到 1.7M**。说明这条线真实存在，但当前版本
已修过一部分，收益必须重新测量。

---

### 2. 设计目标

1. **零语义变化**：NULL/三值逻辑、OPTIONAL、重复行、随机/时间函数、list/map/path 的身份语义
   全部保持；以 21/21 LDBC 结果与 TCK 为准。
2. **reentrant**：函数参数、MAP 条目、CASE 分支、list comprehension/quantifier/reduce 的
   子表达式可以嵌套；scratch 不能互相覆盖。
3. **按作用域复用**：per-query/per-operator 的 evaluator 跨 chunk 复用；per-expression 的
   临时列跨表达式复用；per-element 的临时列跨元素复用。
4. **不引入 per-row 堆分配**：常见单候选/单行路径走栈上对象或列内直写。
5. **可回退**：任何快速路径失败都回退到原 `Value` 路径，行为不变。

---

### 3. 设计

#### 3.1 按求值深度分帧的 scratch

```text
EvalScratch（每个 eval_depth 一帧）
  ├─ arg_results / arg_cols          # evalFunctionCall
  ├─ case_branches                   # evalCase
  ├─ entry_cols                      # evalList / evalMap
  ├─ predicate                       # 单行谓词
  ├─ single_row_chunk                # list comprehension / quantifier / reduce
  ├─ loop_chunk / filtered_chunk     # list comprehension 批量执行（filtered 是 DICTIONARY 视图）
  ├─ filter_sel                      # 批量过滤选择向量（跨 batch 复用容量）
  └─ where_mask                      # 批量 WHERE 结果（跨 batch 复用容量）
```

- `eval_depth_` 在 `evaluateInternal` 入口 +1、出口 -1（RAII）。
- `scratch()` 按当前深度取帧，必要时扩容 `scratch_stack_`。
- `scratch_stack_` 必须是 `std::deque`（或其它引用稳定的容器）：外层 comprehension/function
  持有 `EvalScratch&` 期间，内层表达式可能继续增长深度；`std::vector` 扩容会让引用悬空。
- 嵌套表达式使用更深的一帧，不会覆盖外层的 `arg_results` / `entry_cols`。
- `resetForChunk()` 清空各帧的 vector（保留容量），但不销毁 `single_row_chunk` 的列，
  使其 buffer 可跨 chunk 复用。

#### 3.2 临时列池

```text
temp_columns_ : std::deque<Column>   // 指针稳定，evalMap/evalCase 可持有
temp_used_    : size_t
acquireTempColumn(type, n):
  if temp_used_ < temp_columns_.size():
      col = temp_columns_[temp_used_++]
      col.resetFlat(type, n)        // 复用 ColumnBuffer
  else:
      temp_columns_.emplace_back(); col.resetFlat(type, n); ++temp_used_
```

- `ColumnBuffer::reset(type, n)`：保留已分配的 typed vector 容量；前 n 行清零并标 valid；
  与 `Column::flat` 的初始状态一致。
- `Column::resetFlat` 只在 `buffer.use_count() == 1` 时原地复用；共享 buffer（DICTIONARY）
  时分配新 buffer，避免改到别的列。
- `beginExpression()` 在**顶层** `evaluate`/`evaluatePredicate` 开始时把 `temp_used_` 归零；
  嵌套表达式不重置。
- list comprehension / quantifier / reduce 在元素循环里用 `tempMark()`/`resetToTempMark()`
  回收本元素的临时列；mark 取在“本函数自己的结果列/list 列已分配之后”，因此不会覆盖外层
  仍存活的列。

#### 3.3 列级 typed 拷贝

- `evaluate` 优先 `result.copyFrom(source, count)`：
  - 同类型、两边 FLAT：`ColumnBuffer::copyFrom` 直接 `std::copy_n` + validity bitmap；
  - 失败则逐行 `copyValueFrom`（已有），再失败才 `getValue/setValue`。
- `evaluatePredicate` 对 BOOL 列直接读 `bool_data`；CONSTANT bool 直接广播；
  其他类型/形式回退 `Value`。
- `Column::getBool` 只在 BOOL/常量上返回有效值；NULL 返回 false。

#### 3.4 单行 chunk 复用

list comprehension / quantifier / reduce 原来对**每个元素**构造 `DataChunk`、resize columns、
把所有输入列复制成 `Column::constant`。现在：

- 每个求值深度一个 `single_row_chunk`；
- 每个外层行只设置一次输入列常量；
- 元素循环只改 loop/acc/index 这三列（`Column::resetConstant`）；
- `evaluatePredicateOne` 直接在 1 行 chunk 上返回 `std::optional<bool>`，
  不再为每个元素分配 `std::vector<bool>`；
- list comprehension 的 where 与 projection 共享同一个单行 chunk；predicate 的临时列在
  projection 前回收。

#### 3.5 list literal 的 O(R×N) 修复

`evalList` 改为：

1. 每个元素表达式在整块上求值一次，得到 `entry_cols`；
2. 行循环只读 `entry_cols[e]->getValue(row)` 组装 `ListValue`。

从 `R×N` 次整块求值降为 `N` 次，和 `evalMap` 的既有做法一致。

#### 3.6 零散小缓冲

- `evalProperty`：`std::optional<Value> first_found` + `std::vector<Value> extra_found`；
  单候选不分配，多候选才分配。
- `evalFunctionCall` / `evalCase` / `evalMap`：全部改用 `EvalScratch` 的成员 vector，
  `clear()` 复用。
- `evalReduce`：`temp_column_overrides_` 每行安装一次，不再每元素复制 map。

#### 3.7 evaluator 生命周期

- Filter/Project/Unwind：evaluator 提到 chunk 循环外，每 chunk `resetForChunk()`；
- Aggregate/Sort：已有跨 chunk evaluator，补 `resetForChunk()`；
- `resetForChunk` 清理 prefetch 缓存、pending ids、临时列使用计数、overrides；
  保留临时列池/列 buffer 容量。

#### 3.8 list comprehension 批量执行状态复用

`[x IN list WHERE pred | proj]` 在列表 ≥256 元素时按 64k 一块求值；块级状态全部挂在
`EvalScratch` 上，跨 batch / outer row 复用：

- `loop_chunk`：每 batch 复用列与 buffer。`loop_type == INT64` 时用
  `Column::resetFlatUninitialized` + 直接写 `int64_data`（`fillInt64LoopColumn`），跳过
  `setValue` 的 variant dispatch 和 `resetFlat` 的全批清零；非 INT64 类型仍走
  `resetFlat` + `setValue` 原路径。
- `filtered_chunk`：不再为过滤物化 ANY 列。loop 列用 `Column::dict(loop_buffer, filter_sel)`
  建零拷贝 DICTIONARY 视图，其余输入列保持 CONSTANT；这样 projection 仍看到 INT64 loop
  列，可以走 typed kernel（此前 ANY 列会把 `x * 2` 打回 `int64MulBatch` 的逐行 Value 路径）。
- `filter_sel` / `where_mask`：容量跨 batch 复用；selection 在统计 selected 的同一遍生成，
  不再先计数再重建。batch 开始时清空 `filtered_chunk.columns`，释放 DICTIONARY 视图对
  loop buffer 的 `shared_ptr`，保证下一次 `resetFlatUninitialized` 能独占复用 buffer。
- `[x IN list | x]`（无 WHERE）：直接共享源 `ListValuePtr`，不复制元素 vector。Value 发布后
  不可变；`Column::borrowList()` 的非 const 版本有 `use_count() == 1` 守卫，会拒绝共享
  payload 的 mutable borrow。
- `range()`：精确 `reserve` + 计数循环（用 `__int128` 判断长度、int64 计数写入），消除
  几何扩容的 20 次分配和约 100MB 搬移。
- 语义边界：filtered_chunk 只在单次 projection 期间存活，不跨 batch；DICTIONARY 只读；
  scratch 按 `eval_depth` 隔离，嵌套推导使用更深一帧。

---

### 4. 不变量

1. 任何 `Column*` / `EvalResult` 在存活期间，其对应的 `temp_columns_` 槽位不得被回收。
   - 顶层 `beginExpression` 只在没有外部引用时回收；
   - 嵌套的 `tempMark` 只在“本函数自己的结果列已分配”之后取；
   - 因此嵌套 mark ≥ 外层存活列的下标。
2. `single_row_chunk` 按深度隔离；外层 chunk 不会被内层求值覆盖。
3. `resetForChunk` 只在 `eval_depth_ == 0` 时调用；算子负责不在协程中途调用。
4. `ColumnBuffer::reset` 只对独占 buffer 调用；共享 buffer 走新分配。
5. 所有快速路径都可回退；快速路径失败不能改变结果。

---

### 5. DuckDB 参考（只借鉴结构，不复制代码）

DuckDB 的向量化执行里，以下模式和本设计同构（本次核对了
`F:\code\duckdb\src`，只借鉴结构，不复制代码）：

- DuckDB 参考：`src/common/types/data_chunk.cpp` + `Vector` + `SelectionVector` 的列式批次；
- DuckDB 参考：`src/execution/expression_executor/`（`execute_function.cpp`、`execute_case.cpp` 等）
  按表达式节点持有可复用的 `ExpressionState`，不在每行重新构造参数容器；
- `FlatVector`/`DictionaryVector`/`ConstantVector` 的形式区分，等价于我们的
  FLAT/CONSTANT/DICTIONARY；
- 算子拥有自己的执行状态，批间复用；表达式求值按 vector 而不是按 row。

本设计不引入 DuckDB 的完整 vectorized executor，只把“scratch 复用 + 列级 typed copy +
单行 chunk 复用”移植到现有 evaluator。

---

### 6. 测试

- 新增 `EvaluatorScratchTest`：
  - `ReusesTempColumnsAcrossEvaluations`：同 evaluator 连续 evaluate，`tempColumnCapacity` 不随次数增长；
  - `CopyFromColumnRefPreservesNulls`：typed copy 保持 NULL/值；
  - `PredicateBoolFastPathPreservesNulls`：BOOL 快路径保持 NULL→false；
  - `ListLiteralEvaluatesElementsOncePerChunk`：list literal 结果逐行正确；
  - `ResetForChunkKeepsCapacityStable`：跨 chunk reset 后容量不增长。
- 列表推导批量执行（2026-12-08）新增：
  - `ListComprehensionRangeReservePreservesValues`：range 的 step/空/负步长结果不变；
  - `ListComprehensionLargeIdentitySharesSource` / `LargeFilteredIdentityKeepsOrder`：共享/过滤后顺序与值；
  - `ListComprehensionLargeTypedProjection`：INT64 `%`/`/` 投影与 DICTIONARY 过滤视图；
  - `ListComprehensionLargeProjectionRunsOnlyForSelected`：被 WHERE 过滤的元素不触发投影异常；
  - `ListComprehensionBatchReuseAcrossOuterRows`：多 outer row 复用 batch scratch 后互不污染；
  - `ListComprehensionOverUnwindPassThroughList`：UNWIND 的 NULL_TYPE 常量列必须回退 `getValue` 读 list；
  - `EvaluatorTypedKernelTest.Int64/DoubleModAndDiv*`：typed DIV/MOD 的 NULL、选择向量、除零、
    `INT64_MIN % -1` / `/ -1` 语义；
  - `ListComprehensionTypedLoopColumnAndFilteredProjection`：typed loop 列的 int/double/NULL/
    不支持类型强转与过滤投影。
- 既有：`evaluator_typed_tests`、`query_executor_tests`（含 list comprehension / reduce /
  pattern comprehension 用例）、全量 ctest + TCK。
- 本轮已跑：`evaluator_typed_tests` 30/30；`query_executor_tests` 的
  list comprehension / reduce / quantifier 过滤组 7/7；全量 `query_executor_tests`
  **609/609**。全量 ctest/TCK 待提交前补跑。
- 性能：同机交错 A/B；重点 c7/c10/c14/c3；用 allocation counter / GDB 采样确认
  `operator new` / `malloc` 热点下降；不看存储受限的 c5/c9 判断 evaluator 收益。

---

### 7. 风险

| 风险 | 缓解 |
|---|---|
| 临时列被提前复用，指针悬空 | 只在顶层/显式 mark 回收；测试覆盖嵌套 list/map/case/reduce |
| 单行 chunk 的列状态残留 | 每行重设输入列；每元素重设 loop/acc/index；NULL 语义测试 |
| `ColumnBuffer::reset` 改到共享 buffer | `use_count()==1` 检查；共享时新分配 |
| list literal 一次求值改变随机函数语义 | 函数在整块上仍按行产生值；与 `evalMap` 既有语义一致；TCK |
| 内存保留（池只增不减） | 池上限由“单表达式最大临时列数”决定；不做无限增长 |
| 性能收益被存储/计划淹没 | 先 A/B + allocation counter；不承诺端到端倍数 |

---

### 8. 后续

1. ~~Aggregate typed 路径~~：已落地（chunk 级 typed 参数列 + `AggregateInput` 行视图 +
   captureless 回调），见 [aggregate-typed-execution-design.md](../operators/aggregate.md)。
2. ~~存储 scan callback 去 `std::function`~~：已落地（`folly::FunctionRef`），见
   scan-callback-design.md。
3. ~~typed 比较 kernel 补全~~：已落地（INT64/DOUBLE EQ/NEQ、BOOL 三值 AND/OR/XOR、
   STRING EQ/NEQ 快路径、`__edge_unique` 原生 kernel），见
   value-copy-audit.md。
4. ~~join/apply 的 typed 相关列与结果平移~~：已落地（`CorrelatedSource::setRowFromChunk`
   + 结果列 `copyValueFrom`）。
5. **typed GROUP BY key / Sort/Materialize 的 Row 物化**：Aggregate 每行构造 `Row` key；
   Sort 全量路径与 Materialize 缓存整行 `Value`；属于下一步的批量/列式化。
6. **编译器自动 SIMD**：在 typed path 和分配问题解决后，用连续内存/简单循环让 `-O3`
   自动向量化；不写 intrinsics。
7. **intra-query 并行**：morsel-driven；高风险，另行设计。

完整审计、代码位置与 LDBC 证据见 value-copy-audit.md 与
[comparison §3.10](../../../benchmark/ldbc-snb-sf0.1-comparison.md)。


## 表达式求值不发起 IO

Status: 设计（未实施）。本文记录问题、证据、目标不变量与分阶段落地方案。

### 问题

当前"取属性"这件事可以发生在**表达式求值内部**：

- `PropRef` / `DynamicPropertyRef` 的求值会访问存储（`ExpressionEvaluator`
  持有 `EvalContext.store`）；
- 为了兜住这种按行读取，求值器里还有一整套**投机预取**：`prefetch()` 的 dry
  pass、`prefetched_vertex_data_` 缓存、`needsPrefetchRec`、`prefetchHits /
  misses / missingPrefetchCount`；
- 于是"哪里发生了 IO"既不在计划里、也不在算子边界上，而是藏在表达式里 +
  预取启发式里。

这带来三个具体后果：

1. **计划不可解释**：`EXPLAIN`/`PROFILE` 看不到属性读取；要回答"这 18 万次读是
   谁发的"只能靠插桩（本轮就是这么做出来的）。
2. **性能不可控**：预取是投机性的，可能读多（见下），也可能读少（miss 时静默
   返回 NULL）。
3. **失败静默**：预取缺失时求值器把属性当 NULL，而不是报错或回退——结果错得
   很安静。

### 本轮的三条实证（都是隐藏 IO 的直接后果）

| 现象 | 根因 | 修法 | 收益 |
|---|---|---|---|
| `startNode(r).id` 每行一次存储读（~307k 次） | 合成顶点无属性 → 动态属性访问发起 IO | 提升成列（每个 `r` 算一次） | −18% |
| 分支 `b.id` 读 152k 次 | `LoadVertexPropCoalesce` 按行读、不去重 | 按 chunk 去重 + 查询级缓存 | −6% |
| 分支 Filter 读 ~180k 次、822 ms | **预取扫描 chunk 的全部图列**，把每行的匿名 Comment/Post 也读了 | 只扫表达式实际引用的列 | −40%（1.67 s → 1.0 s） |

第三条尤其说明问题：谓词只需要一个端点比较，却因为"表达式可能读属性"而把整行
的顶点都取了出来。修完之后两个分支 Filter 的 `wtSearchNear` 归零。

### 目标不变量

> **表达式求值只读 chunk 里的列，绝不访问存储。**
> 任何属性读取都必须由一个显式算子（`ProjectionExtract` / 未来的
> `LoadProperty`、`LoadDynamicProperty`）物化成列，IO 归属该算子。

推论：

- 表达式成为纯函数（无副作用、可重复求值、可重排/CSE/跨算子移动/向量化）；
- `EXPLAIN` 里每一笔 IO 都能追到算子；
- 预取机制（dry pass、缓存、miss 计数）整体消失。

### 边界与取舍

1. **动态属性**（`n.unknownProp`、`startNode(r).id`）无法在计划期拍平成扁平列。
   它们需要一个"动态取属性"算子，输出一列 `ANY`；IO 仍算在算子上。关键是**不要
   把它藏回求值器**。
2. **实体列的属性语义要写死**：要么"`VERTEX`/`EDGE` 列一定带全量属性"（当前
   ctor PE 基本如此，约 2 次读/顶点），要么"实体列只带 id，属性必须显式 Load"。
   前者对现有代码更友好，后者更省读。
3. **批量语义不能丢**：显式算子必须保留按 chunk 批量 + 按 `VertexId` 去重（本轮
   `b.id` 的 A/B 证明批量+去重优于逐行读，也优于投机预取）。
4. **迁移面很大**：所有带表达式的算子（Filter/Project/Aggregate/Sort/Set/Merge…）
   目前都依赖这条隐式兜底。需求侧已经存在（`PlanRequirements` / PE 计划），缺的
   是**覆盖完整性**——本轮卡住的正是"probe 产出的变量没有 PE 计划"这一类缺口。

### 分阶段落地

1. **让它变响**：求值器不再持有 `store`（或只记账不读）；本该 IO 的位置记
   `unplanned_io` 计数、返回 NULL，debug 构建直接 assert。
2. **加校验**：lowering 之后遍历物理树，若某算子表达式里的 `PropRef` /
   `DynamicPropertyRef` 没有被输入列覆盖 → 报错并打印算子与变量名。用它把缺口
   一条条找出来。
3. **补计划**：让所有属性需求都由 PE 显式物化，含动态属性算子。
4. **删机制**：`prefetch()` 全家、`EvalContext.store/meta`、prefetch 计数器；
   验收 = `PROFILE` 里 Filter/Project 的 `wtSearchNear == 0`。
5. **加不变量测试**：任意查询跑完断言"非 IO 算子的存储读 == 0"，防止回潮。

### 验收判据

- 任意查询的 PROFILE 中，表达式算子的 `wtSearchNear` 为 0；
- 与现状等价的查询结果（既有测试 + TCK 全绿）；
- 不得以"预取缓存"替代显式物化：缓存只能出现在 IO 算子内部，用于合并同一批
  顶点读取。

### 已落地：`labels()` 读标签列（2026-11-11，提交 `5d023de8`）

`labels(x)` / `n:Label` 只需要标签集合，却曾只能从**已构造的 VertexValue** 里取标签，
于是需求收集把实参标成"整顶点"，`WHERE m:Comment` 就变成逐行 `ConstructVertex`
（每顶点 3 次存储读：labels + 按标签的属性扫描）。

三处一起改才成立：

1. `rewriteExpr` 把 `labels(x)` 重写成 PE 的**标签列**（`labels_slot_id`，`LIST<STRING>`）；
2. 需求收集只声明 `need_vertex_labels`，并让实参不再经通用递归产生整顶点需求；
3. PE 计划在无整顶点需求时分配 `labels_slot_id`，算子用**一次** labels+values 融合扫描
   同时喂给标签列与 coalesced 属性列。

实测（SF1，同机同数据）：

| 查询 | 指标 | 前 | 后 |
|---|---|---:|---:|
| `WHERE m:Comment AND m.creationDate > 0` | PE dbHits | 25,674 | **8,558** |
| | 墙钟 | 47.8 ms | **24.1 ms** |
| `WHERE m:Comment` | PE dbHits | 25,674 | **8,558** |
| | 墙钟 | 50.4 ms | **13.6 ms** |
| complex-14 | 墙钟 | 1,109 ms | **1,066–1,084 ms**（12 行不变） |

回归：`query_executor_tests` 635/635、`optimizer_tests` 124/124、
`verify_ldbc_results.py` 21/21 语义一致。

这是"表达式不该自己取数、由算子物化"的第一个完整实例，可作为后续把
`type()`、`keys()`、`properties()`、动态属性访问搬家时的模板。
