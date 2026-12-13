# 查询引擎设计

> 状态：当前。最后核验：2026-12-13，main `07c82af9`。
> 返回：[engine/README.md](README.md) · [docs/README.md](../../README.md)

---

## 概述

查询引擎将 Cypher 文本翻译为可执行的物理算子树，通过协程异步执行。

设计目标：
1. **计算层不阻塞**：folly 协程驱动，IO 等待时让出 CPU
2. **IO 与计算分离**：存储引擎调用通过 `IoScheduler` 调度到 IO 线程池
3. **列存批量流水线**：`DataChunk`（默认 1024 行/块）减少协程切换
4. **编译期类型解析**：Binder 阶段完成符号解析和类型推断，消除运行时字符串查找

运行时执行细节见 [execution-model.md](execution/execution-model.md)。

---

## 执行流水线

```
Cypher 查询文本
    → CypherQueryParser: 字符串 → AST (Statement)
    → Binder: AST → BoundStatement (语义绑定，符号解析，类型推断)
        ├── Catalog: label/property 解析
        ├── FunctionRegistry: 函数签名匹配
        └── BindContext: 变量→列索引映射，属性需求收集
          （此时表达式中的变量引用为 BoundVariableRef，使用变量名）
    → ColumnResolver: BoundVariableRef → BoundColumnRef (名称→列索引)
        └── 遍历 BoundLogicalPlan 和 BoundExpression，将变量名解析为列索引
    → QueryOptimizer: Columbia 风格 Cascades RBO（规则化逻辑优化）
        ├── Memo: Group + GroupExpr 多表达式存储
        ├── TaskQueue: OptimizeGroup / OptimizeExpr / ApplyRule 任务驱动
        └── FilterPushdownRule: Filter 下推到 Expand / Sort / Skip / Limit / Distinct 下方
    → PhysicalPlanner::planBound: BoundLogicalPlan → PhysicalOperator 树
        ├── tryBoundIndexScan: Filter(LabelScan) + 可索引谓词 → IndexScanPhysicalOp
        ├── tryBoundEdgeIndexScan: Filter(Expand) + 可索引谓词 → EdgeIndexScanPhysicalOp
        ├── 延迟属性物化：Scan/Expand 后通过 dispatchProjectionExtract 插入 ProjectionExtractPhysicalOp（融合点/边属性抽取 + Project 语义）
        └── ID 解析，存储引用绑定
    → QueryExecutor: 协程管道执行 (Pull-based 火山模型，AsyncGenerator<DataChunk>)
```

---

## 一、Catalog（目录系统）

`src/query/catalog/`

Catalog 管理所有数据库对象的命名空间和元数据，为 Binder 提供查找服务。在 `QueryExecutor::prepareStream` 中从 `IAsyncGraphMetaStore` 加载，每次查询加载最新元数据。

```cpp
class Catalog {
public:
    void load(map<LabelId, LabelDef>, map<EdgeLabelId, EdgeLabelDef>);
    const LabelDef* lookupLabel(const string& name) const;
    const LabelDef* lookupLabel(LabelId id) const;
    const EdgeLabelDef* lookupEdgeLabel(const string& name) const;
    const PropertyDef* lookupProperty(LabelId lid, const string& prop_name) const;
    // ...
};
```

---

## 二、类型系统

`src/query/planner/bound_type.hpp`

```cpp
enum class BoundTypeKind {
    BOOL, INT64, DOUBLE, STRING,
    VERTEX_REF, EDGE_KEY, PATH_TOPOLOGY, // 拓扑阶段（Scan/Expand 输出）
    VERTEX, EDGE, PATH,                  // 语义阶段（Enricher/Read 升级后）
    LIST, MAP,
    DATETIME, TIME, DURATION, ANY, NULL_TYPE
};

struct BoundType {
    BoundTypeKind kind;
    std::unique_ptr<BoundType> element_type;   // 仅 LIST 使用
    std::unique_ptr<BoundType> map_value_type; // 仅 MAP 使用

    static BoundType Bool(), Int64(), Double(), String();
    static BoundType Vertex(), Edge(), Path(), Any(), Null();
    static BoundType List(BoundType element);
    static BoundType Map(BoundType key, BoundType val);
    static BoundType DateTime(), Time(), Duration();

    int implicitCastCost(const BoundType& target) const; // -1=不可转换, 0=精确匹配
};
```

**ANY 类型语义**：弱类型属性访问 `n.name` 跨多标签收集候选类型，若全部一致则推断为具体类型，否则为 `ANY`。强类型访问 `n::Person.name` 直接查找确定类型。

---

## 三、Function Registry（函数注册表）

`src/query/function/`

### FunctionDef

每个注册函数包含元数据和执行回调：

```cpp
struct FunctionDef {
    string name;
    vector<BoundType> arg_types;
    BoundType return_type;
    bool is_aggregate;
    bool has_variadic_args;

    // 标量函数执行回调（逐值，兼容保留）
    using ScalarFn = function<Value(const vector<Value>&)>;
    ScalarFn scalar_fn;

    // 批量标量函数回调（逐列处理，一次处理 DataChunk 整列数据）
    using BatchScalarFn = function<void(const vector<const Column*>& args, Column& result, size_t count)>;
    BatchScalarFn batch_scalar_fn;

    // 聚合函数回调（状态工厂 + 累积 + 终结）
    using AggInitFn     = function<unique_ptr<AggStateBase>()>;
    using AggUpdateFn   = function<void(AggStateBase&, const vector<Value>&)>;
    using AggFinalizeFn = function<Value(const AggStateBase&)>;
    AggInitFn agg_init;
    AggUpdateFn agg_update;
    AggFinalizeFn agg_finalize;

    int matchCost(const vector<BoundType>& call_arg_types) const; // 重载解析
};
```

### FunctionRegistry

支持同名函数重载，`lookup()` 按参数类型进行代价最小匹配：

```cpp
class FunctionRegistry {
    void registerBuiltins();
    const FunctionDef* lookup(const string& name, const vector<BoundType>& arg_types) const;
    const vector<FunctionDef>* lookupAll(const string& name) const;
    void registerFunction(FunctionDef def);
};
```

### 内置函数注册表

| 函数 | 参数类型 | 返回类型 | 聚合 | 状态类 |
|------|---------|---------|------|--------|
| `id(Vertex)` | Vertex | Int64 | 否 | — |
| `id(Edge)` | Edge | Int64 | 否 | — |
| `nodes(Path)` | Path | List\<Vertex\> | 否 | — |
| `relationships(Path)` | Path | List\<Edge\> | 否 | — |
| `length(Path)` | Path | Int64 | 否 | — |
| `count(*)` | — | Int64 | 是 | `CountState` |
| `sum(Int64)` | Int64 | Int64 | 是 | `Int64SumState` |
| `sum(Double)` | Double | Double | 是 | `DoubleSumState` |
| `avg(Int64)` | Int64 | Double | 是 | `AvgState` |
| `avg(Double)` | Double | Double | 是 | `AvgState` |
| `min(Any)` | Any | Any | 是 | `MinState` |
| `max(Any)` | Any | Any | 是 | `MaxState` |
| `collect(Any)` | Any | List\<Any\> | 是 | `CollectState` |
| `percentileDisc(Int64, Double)` | Int64, Double | Int64 | 是 | `PercentileDiscState` |
| `percentileDisc(Double, Double)` | Double, Double | Double | 是 | `PercentileDiscState` |
| `percentileCont(Int64, Double)` | Int64, Double | Double | 是 | `PercentileContState` |
| `percentileCont(Double, Double)` | Double, Double | Double | 是 | `PercentileContState` |

> 注：聚合函数 `agg_update` 接收参数向量（`const std::vector<Value>&`），以支持 `percentileDisc(value, p)` 这类多参数聚合。单参数聚合（count/sum/avg/min/max/collect）从 `args[0]` 取值。

聚合状态类（`src/query/function/aggregate/`）继承 `AggStateBase`，提供 `add()` 和 `finalize()` 方法。

---

## 四、Bound Expression（绑定后表达式）

`src/query/planner/bound_expression/`

BoundExpression 将符号引用解析为具体索引/指针，每个节点带有确定的返回类型。与 AST Expression 的区别：AST 是语法树（名称为字符串），BoundExpression 是语义树（名称已解析为索引/指针）。

```
BoundExpression = variant<
    BoundLiteral,           // 字面量 + 类型
    BoundColumnRef,         // 列索引 + 类型（零拷贝引用 DataChunk 列）
    BoundVariableRef,       // 变量名 + 类型（Binder 产出，ColumnResolver 解析为 BoundColumnRef）
    BoundParameter,         // $param（已弃用：Binder 阶段直接替换为 BoundLiteral）
    BoundPropertyRef,       // 属性访问（prop_id + 类型，支持多候选）
    BoundLabelCast,         // n::Label 转型
    BoundBinaryOp,          // 二元运算 + 结果类型
    BoundUnaryOp,           // 一元运算 + 结果类型
    BoundFunctionCall,      // FunctionDef 指针 + 类型化参数
    BoundList,              // 列表字面量
    BoundMap,               // Map 字面量
    BoundCase,              // CASE WHEN
    BoundSubscript,         // list[index]
    BoundSlice,             // list[from..to]
    BoundAllExpr,           // ALL(x IN list WHERE pred) — 全称量化
    BoundAnyExpr,           // ANY(x IN list WHERE pred) — 存在量化
    BoundNoneExpr,          // NONE(x IN list WHERE pred) — 全称否定量化
    BoundSingleExpr,        // SINGLE(x IN list WHERE pred) — 唯一存在量化
>;
// 注：EXISTS { pattern } 不在 BoundExpression 树中，而是作为 SemiJoin 逻辑算子处理
// bindExpression 遇到 ExistsExpr 在非 WHERE 上下文时会报错
```

`BoundFunctionCall` 持有 `const FunctionDef*`，求值时调用 `func_def->batch_scalar_fn(args, result, count)` 批量处理整列数据，无需运行时字符串分发。

---

## 五、Binder

`src/query/planner/`

### Binder（查询管线入口）

`Binder` 类将 AST 直接绑定为 `BoundLogicalPlan`，是查询管线的核心阶段：

1. 接收 `cypher::Statement`（AST）
2. 递归绑定 MATCH/RETURN/WHERE/CREATE/SET/REMOVE 子句
3. 将 `cypher::Expression` → `binder::BoundExpression`
4. 通过 Catalog 解析 label/property → LabelId/PropId
5. 通过 FunctionRegistry 解析函数调用 → FunctionDef 指针
6. 推断表达式返回类型
7. 收集投影下推所需属性信息
8. 为 `BoundBinaryOp`/`BoundUnaryOp` 解析类型特化的批量函数指针（`BinaryBatchFn`/`UnaryBatchFn`）
9. 产出 `BoundStatement`（含 `BoundLogicalPlan` + `BindContext`）

**参数化查询**：Binder 构造时接受 `params: map<string, Value>`。遇到 `$param` 时查表，找到则替换为 `BoundLiteral(value)`，未找到则替换为 `BoundLiteral{}`（null）。参数在 Binder 阶段确定值，优化器可直接看到字面值进行下推优化（如 Filter pushdown）。

`BoundLogicalPlan` 的 root 是 `BoundLogicalOperator`（variant），包含 20 种 BoundXxxOp 类型，定义在 `planner/logical_plan/operator/` 下各自独立的头文件中。所有符号引用已解析为具体 ID，但变量引用此时仍为 `BoundVariableRef`（名称 + 类型），由 ColumnResolver 在 Binder 之后解析为 `BoundColumnRef`（列索引）。

### ColumnResolver（变量名 → 列索引）

`src/query/planner/column_resolver.hpp`

Binder 产出的 `BoundLogicalPlan` 中，表达式变量引用为 `BoundVariableRef`（通过变量名字符串标识）。ColumnResolver 遍历整个 BoundLogicalPlan 和所有 BoundExpression，将 `BoundVariableRef` 替换为 `BoundColumnRef`（列索引）。这是两阶段解析的第二阶段：

```
Binder: AST 变量名 → BoundVariableRef（名称，在 BoundLogicalPlan 中）
ColumnResolver: BoundVariableRef → BoundColumnRef（列索引，直接引用 DataChunk 列）
```

之所以分两阶段而非 Binder 阶段直接确定列索引，是因为 Binder 在递归绑定时尚未知道最终输出 schema。

---

## 六、DataChunk（列存数据块）

`src/query/dataset/data_chunk.hpp`

### Column（单列）

支持三种物理形态：

| 形态 | 用途 | 内存 |
|------|------|------|
| `FLAT` | 标准数组 | 按类型连续存储（vector\<int64_t\> 等） |
| `CONSTANT` | 字面量广播 | 只存一个 Value，所有行共享 |
| `DICTIONARY` | 零拷贝过滤/切片 | 引用另一个 ColumnBuffer + SelectionVector |

```cpp
struct Column {
    BoundTypeKind type;
    VectorForm form;                 // FLAT / CONSTANT / DICTIONARY
    shared_ptr<ColumnBuffer> buffer; // FLAT：自有；DICTIONARY：与源列共享
    SelectionVector dict_sel;        // DICTIONARY：逻辑行 → 物理行
    Value constant_value;            // CONSTANT：广播值
};
```

### DataChunk

```cpp
struct DataChunk {
    vector<Column> columns;
    size_t count = 0;        // 逻辑行数
    SelectionVector sel;     // 逻辑视图（identity 时 count == 逻辑行数）
    static constexpr size_t DEFAULT_CAPACITY = 1024;
};
```

### 按类型直写（typed setter）

`ColumnBuffer` / `Column` 各自提供一套按具体类型的写入接口，**不经过 `Value`**：

| 层 | 接口 |
|----|------|
| `ColumnBuffer` | `setBool / setInt64 / setDouble / setString / setVertexRef / setEdgeKey / setPathTopology / setVertexValue / setEdgeValue / setPathValue / setListValue / setMapValue` |
| `Column` | 同名转发，返回 `bool` |

- **为什么**：`setValue(i, Value(...))` 要构造一个 48 字节的 variant，入口和出口各做一次 alternative 分派；对重型类型还会二次深拷贝载荷（实体拷贝会克隆 `unordered_map<LabelId, Properties>`）。调用方本来就持有具体类型时，这些都是纯开销。**时间类型（DATETIME / TIME / DURATION）仍走 `setValue`**：它们存在 `any_data` 里，而 `any_data` 的元素类型就是 `Value`，没有可直写的 typed vector。
- **拒绝即回退**：只有 `FLAT` 列接受 typed 写入。kind 不符、`DICTIONARY`（共享别人的 buffer，写进去会污染源列）或 `CONSTANT`（读取只认 `constant_value`，写进 buffer 是读不到的隐形写入）时 `Column::setXxx` 返回 `false`，调用方回退到 `setValue`，因此行为在这些路径上不变。
- **越界写会自增长**：typed setter 先 `ensureRow(i)`（必要时扩 typed vector 与 validity 位图，再置位）。旧行为是 `setValid()` 对越界位静默不写 —— 数据进去了、行却读回 NULL。
- **单列行追加**：`DataChunk::appendVertexRefRow(Column& out, VertexId vid)` 供"输出只有一列 VERTEX_REF"的扫描算子使用。列引用由调用方提到行循环外（行内不再做 `columns[0]`），但**每次重建 chunk 后必须重新绑定**：`co_yield` 会把 `columns` 整个 move 走，旧引用当场悬空；而对引用赋值是拷贝赋值、不是重新绑定。仓库里的扫描算子用"填满即吐批 → 重建 → 回到作用域顶部重新绑定"或 `resetChunk()` 内重新 `emplace` 的方式保证这一点。
- **多列行追加（算子内联，不加接口）**：输出多列的算子（目前只有 `edge_index_scan`）**不需要** `DataChunk` 上的新接口，直接在行循环里对已知列调用 `setVertexRef` / `setEdgeKey` 即可。要点有三：
  1. **列布局在计划期就定死**：planner 按 `src? → dst? → edge?` 的顺序把**被绑定的**变量压进 `output_schema`（同步构建 `output_types`），所以某个变量的列号会因前面的变量缺席而前移（只绑 dst 时它就是 0 号列）。算子必须按同一顺序写，不能假定恒为 0/1/2。
  2. **分派放在行循环外**：绑定情况对整个执行期是常量，于是按 7 种组合在循环外分派、每种组合一个专门的行循环，行内不再有任何 `if`。实测（-O2，3 列形状）直写 **7.3–8.3 ns/行**、零分配，而走 `setValue` 是 **17.2–17.8 ns/行**（每行多构造 48 字节 variant、并在列类型上重新分派）；只绑一列时直写到 **4.1 ns/行**，可见"分派到具体列组合"本身也是收益。
  3. **为什么不能退回 `appendRow`**：它需要 `std::vector<Value>`，每行一次堆分配 + 1..3 次扩容，且只有 `const&` 重载，`std::move` 进去仍是逐元素拷贝。原形状实测 **50.3 ns/行、3.00 分配/行**。
  列由 `setSchema` 建立（恒为 `Column::flat`，kind 来自 planner 给定的变量类型），因此 typed 写入必然成功，调用点不再需要"拒绝就回退 `setValue`"的分支（那会让"不该发生的事"看起来像是预期路径）。
- **判据**：`tests/test_data_chunk.cpp` 的 `DataChunkRowAppend.TypedRowMatchesAppendRowForEveryColumnCombination`（与 `appendRow` 逐列等价）与 `TypedRowAppendDoesNotAllocate`（4096 行零分配；同文件另有一个对照用例证明该计数器真能观察到分配，避免"计数器没生效所以恒 0"的假绿）。

### SelectionVector

标记有效行，不物理重整数据。`is_identity = true` 时表示恒等选择（所有行有效），无需分配数组。

```cpp
struct SelectionVector {
    vector<uint32_t> indices;
    size_t count = 0;
    bool is_identity = true;
};
```

### 重型值类型由共享指针持有

`Value` 里的**重型类型**是句柄（`shared_ptr`），而非内联对象：

```cpp
using Value = std::variant<std::monostate, bool, int64_t, double, std::string,
                           VertexRef, EdgeKey, PathTopology,
                           VertexValuePtr, EdgeValuePtr, PathValuePtr,   // 句柄
                           DateTimeValue, TimeValue, DurationValue,
                           ListValuePtr, MapValuePtr, BytesValuePtr>;    // 句柄

template <typename T> using ValPtr = std::shared_ptr<T>;
template <typename T, typename... Args> ValPtr<T> mk(Args&&...);         // 唯一构造入口
```

**动机**：此前每次拷贝 `Value` 都会深拷贝其载荷 —— `VertexValue` 持有
`unordered_map<LabelId, Properties>` 与 `std::set`，`ListValue`/`PathValue` 持有 variant 数组，
`MapValue` 持有 `(string, variant)` 数组。值在算子间每经过一行就要付一次这个代价。
改为句柄后，拷贝是**引用计数递增**；`ColumnBuffer` 的类型数组（`vertex_data` 等）也存句柄。

#### 两条不变量（改动本模块前必须遵守）

1. **句柄永不为空**：所有构造都经 `mk<T>(...)`。这是读取处**不需要判空**的前提。
2. **载荷发布后视为不可变**：共享之后原地修改会透过所有副本可见。
   `evalDynamicPropertyRef` 的惰性富化是唯一例外，它在**私有副本**上做富化
   （这正是它改造前的语义 —— 当时那句赋值本身就在拷贝 `VertexValue`）。

#### 空句柄 == null

`reserve()` 只为槽位分配句柄，**不发布载荷**；而
`std::holds_alternative<ListValuePtr>` 对**空句柄也为真**。因此：

* `isNull(Value)` **把空句柄视为 null** —— 这是全引擎空值判断一致的关键，
  否则空槽位会被当成列表解引用（曾在 TCK 下打崩服务）；
* `Column::getValue` 对空句柄返回 `Value{}`，直接读缓冲的少量快速路径自行判空。

#### 相等性与哈希必须同时按载荷

句柄化之后，**任何依赖 variant 内建 `operator==` 的比较都会退化成比指针**。
以下四处必须走载荷（已修）：

| 位置 | 后果（未修时） |
|------|----------------|
| `valueEquals` | 顶点/边/字节落到 `a == b`，同实体不同句柄判为不等 |
| `ValueHash` | 重型类型分支不再匹配，全部哈希为 0 |
| `RowEqual` | DISTINCT 不再去重 |
| 聚合的 per-group distinct 集合 | `unordered_set<Value, ValueHash>` 的相等来自 `std::equal_to`：同实体哈希相同、比较不等，**两行都留下** |

`ValueHash` 与 `ValueContentEqual` 需成对使用；`ListValue`/`PathValue`/`MapValue` 的
`operator==` 递归走 `valueEquals`，而非直接比较元素。

---

## 七、Bound Logical Plan（绑定后逻辑计划）

`src/query/planner/logical_plan/operator/`

每个算子类型定义在独立的头文件中（满足物理设计原则：最小化依赖，每个文件单一职责）。

`BoundLogicalOperator` 是一个 variant，包含 16 种算子。"子节点"通过 variant 值嵌入（非 unique_ptr），形成递归的算子树。

### 算子类型（20 种）

| 算子 | 定义文件 | 说明 | 子节点 |
|------|---------|------|--------|
| `BoundSingletonOp` | `bound_singleton_op.hpp` | 单行空数据源 | — |
| `BoundCorrelatedSourceOp` | `bound_correlated_source_op.hpp` | EXISTS 子计划叶子，提供外层关联变量 | — |
| `BoundScanOp` | `bound_scan_op.hpp` | 全顶点扫描 | — |
| `BoundLabelScanOp` | `bound_label_scan_op.hpp` | 按标签扫描顶点 | — |
| `BoundExpandOp` | `bound_expand_op.hpp` | 从顶点展开邻居（支持多类型过滤） | 嵌入 `BoundLogicalOperator child` |
| `BoundVarLenExpandOp` | `bound_varlen_expand_op.hpp` | 变长邻接展开（`[*min..max]`） | 嵌入 `BoundLogicalOperator child` |
| `BoundFilterOp` | `bound_filter_op.hpp` | 过滤行 | 嵌入 `BoundLogicalOperator child` |
| `BoundProjectOp` | `bound_project_op.hpp` | 投影/重映射列 | 嵌入 `BoundLogicalOperator child` |
| `BoundAggregateOp` | `bound_aggregate_op.hpp` | 聚合 + 分组 | 嵌入 `BoundLogicalOperator child` |
| `BoundSortOp` | `bound_sort_op.hpp` | 排序 | 嵌入 `BoundLogicalOperator child` |
| `BoundSkipOp` | `bound_skip_op.hpp` | 跳过前 N 行 | 嵌入 `BoundLogicalOperator child` |
| `BoundDistinctOp` | `bound_distinct_op.hpp` | 去重 | 嵌入 `BoundLogicalOperator child` |
| `BoundLimitOp` | `bound_limit_op.hpp` | 限制行数 | 嵌入 `BoundLogicalOperator child` |
| `BoundCreateNodeOp` | `bound_create_node_op.hpp` | 创建顶点 | — |
| `BoundCreateEdgeOp` | `bound_create_edge_op.hpp` | 创建边。`label_id` 和 `label_name` 均为 `optional`（边类型可能不存在，binder 不修改数据库，仅标记）。`pending_props` 记录尚未解析的属性名→表达式映射，留给物理算子执行时按名解析。 | — |
| `BoundSetOp` | `bound_set_op.hpp` | 设置属性/标签 | 嵌入 `BoundLogicalOperator child` |
| `BoundRemoveOp` | `bound_remove_op.hpp` | 移除属性/标签 | 嵌入 `BoundLogicalOperator child` |
| `BoundDeleteOp` | `bound_delete_op.hpp` | 删除顶点/边（DETACH 可选） | 嵌入 `BoundLogicalOperator child` |
| `BoundPathBuildOp` | `bound_path_build_op.hpp` | 组装路径变量 | 嵌入 `BoundLogicalOperator child` |
| `BoundUnwindOp` | `bound_unwind_op.hpp` | 列表展开为行（UNWIND） | 嵌入 `BoundLogicalOperator child` |
| `BoundBinaryJoinOp` | `bound_binary_join_op.hpp` | 二元 Join（Cross/Inner/Left） | 嵌入 `BoundLogicalOperator left` + `right` |
| `BoundUnionOp` | `bound_union_op.hpp` | 查询合并（UNION / UNION ALL）。`all` 字段区分去重/不去重模式 | 嵌入 `BoundLogicalOperator left` + `right` |

> **开发注意：新增 Variant 类型的检查清单**
>
> `BoundLogicalOperator` 是 `std::variant`，新增算子类型时，除 variant 定义外，以下位置必须同步更新：
>
> 1. `opt_rule.hpp` 的 `OptNodeType` 枚举 — 添加对应的节点类型
> 2. `opt_rule.cpp` 的 `nodeTypeFromVariantIndex()` 映射数组 — 添加 variant index → 枚举的映射
> 3. `column_resolver.cpp` 的 `resolveOperator()` — 添加 `std::visit` 分支（递归处理子节点）
> 4. 所有 `std::visit` 访问 `BoundLogicalOperator` 的位置（`binder.cpp` 的 `applyProjectionPushdown`、`memo.cpp`、`physical_planner.cpp` 的 `planBoundOperator`）
> 5. 本项目禁用 `-Wno-error`——漏更新导致 `unused-function` 或越界会直接编译失败或 ASAN 崩溃

**符号表**：`Binder` 通过 `BindContext` 维护变量→列索引映射，MATCH 中每个变量分配列索引（在 `BoundScanOp::column_index` / `BoundLabelScanOp::column_index` 等字段中）。表达式中的变量引用在 Binder 阶段为 `BoundVariableRef`（变量名），经 `ColumnResolver` 解析为 `BoundColumnRef`（列索引）。

**模式变量类型检查**：`Binder::registerPatternVariable` 是模式变量注册的统一入口，负责检查类型兼容性。图类型（VERTEX、EDGE、PATH）互斥——同一变量不能同时是两个不同的图元素类型，也不能从标量类型（INT64、DOUBLE、STRING 等）转为图类型。类型兼容性由 `isCompatibleForPatternUse` 判定：

- 相同 `BoundTypeKind` → 兼容（合法的变量重引用，复用已有列索引）
- 双方均为非图类型（标量）→ 依赖 `implicitCastCost`，允许隐式转换（如 INT64→DOUBLE）
- 一方为图类型、另一方不同 → 冲突。若新绑定为 PATH 赋值（`p = ...`）报 `VariableAlreadyBound`，若为 node/rel 位置报 `VariableTypeConflict`

`bindNodePattern` 和 `bindRelationshipPattern` 通过 `registerPatternVariable` 注册/检查节点和关系变量；varlen 展开和路径构建中的直接符号表写入也改为先检查后写入。`skip_register` 路径（correlated MATCH）同样进行类型检查，防止 `WITH 123 AS a MATCH (a)--()` 之类误用。

**无 RETURN 子句时的输出**：当查询不含 `RETURN` 时（如 `CREATE`、`SET`、`DELETE` 等纯写操作），Binder 在逻辑计划根部追加空 `BoundProjectOp`（投影表达式数组为空）。物理计划顶层为空 `ProjectPhysicalOp`，产出 0 列 DataChunk，但仍遍历 child 触发副作用。这符合 TCK 语义——写操作不输出数据。

**RETURN + ORDER BY 管线顺序**：`ORDER BY` 在 `ProjectOp` 之前执行（物理管线：child → Sort → Project）。这样 ORDER BY 表达式可以引用原始 child 列（如 `r.id`，其中 `r` 是 EdgeValue）。当 ORDER BY 引用 RETURN 别名（如 `RETURN id(n) AS x ORDER BY x`）时，Binder 将别名替换为原始 RETURN 表达式重新绑定；非聚合 RETURN 使用与 WITH 相同的 `order_by_alias_subs_` 机制，因此 `RETURN n.num AS n ORDER BY n + 2` 也能正确解析。

**RETURN / WITH 隐式列名**：无 `AS` 的列名来自 AST `ReturnItem.source_text`（ANTLR TokenStream 原始文本），保留书写时的大小写与空白；`expressionToString` 只作为语义匹配/聚合分组键使用。

**RETURN \* / WITH \* 顺序**：按变量名**字典序**展开；`RETURN *` 跳过 `__anon_*` 内部变量，作用域无可展开变量时报 `NoVariablesInScope`；`WITH *` 保留匿名变量以携带行上下文。

**聚合物理布局**：`AggregateOp` 的输出列固定为「全部 group key 在前，全部 aggregate 在后」；Binder 聚合分支先收集全部项再分配物理列索引，避免 item 书写顺序导致列错位。

**SKIP / LIMIT**：字面量在编译期校验；参数与无变量常量表达式在物理算子运行时求值并校验（保证负值/浮点参数按 TCK 语义在 runtime 报错）。`LIMIT` 达到限制后仍会继续消费 child，确保上游写操作副作用完整执行。

**CREATE 列索引顺序**：在 `bindCreate` 中，dst node 在 edge 之前绑定，使列索引顺序为 (start_node, dst_node, edge)，与物理执行管线一致（CreateNode → CreateNode → CreateEdge，edge 列始终追加在最后）。

### Cypher 子句映射

| Cypher 子句 | 逻辑算子 |
|-------------|----------|
| `MATCH (n)` | `AllNodeScanOp` |
| `MATCH (n:Label)` | `LabelScanOp` |
| `MATCH (n:Label{prop: val})` | `LabelScanOp` + `FilterOp` |
| `MATCH (a)-[r:TYPE]->(b)` | `ExpandOp`（子节点为 a 的 scan） |
| `MATCH (a)-[*2..3]->(b)` | `VarLenExpandOp`（子节点为 a 的 scan） |
| `MATCH p = ...` | `PathBuildOp` |
| `WHERE pred` | `FilterOp` |
| `RETURN items` | `ProjectOp`（无聚合）/ `AggregateOp`（有聚合） |
| `RETURN expr`（无 MATCH） | `SingletonOp` + `ProjectOp` |
| `RETURN ... ORDER BY` | `SortOp`（在 `ProjectOp` 之前执行，可引用原始列） |
| `RETURN ... SKIP N` | `SkipOp` |
| `RETURN ... LIMIT N` | `LimitOp` |
| `RETURN DISTINCT ...` | `DistinctOp` |
| `CREATE (n:Label)` | `CreateNodeOp`（无 `RETURN` 时输出 0 列） |
| `CREATE (a)-[r:TYPE]->(b)` | `CreateEdgeOp`（同上） |
| `SET n:Label` / `SET n.prop = val` | `SetOp` |
| `REMOVE n:Label` / `REMOVE n.prop` | `RemoveOp` |
| `DELETE n` / `DETACH DELETE n` | `DeleteOp` |
| `UNWIND expr AS var` | `UnwindOp` |
| `UNION / UNION ALL` | `BoundUnionOp`（`all` 字段区分去重/不去重；UNION 时物理计划额外附加 `DistinctPhysicalOp`） |

---

## 八、物理计划

### 物理算子接口

物理算子只有列存接口，且是纯虚：

```cpp
class PhysicalOperator {
    virtual AsyncGenerator<DataChunk> executeChunk() = 0;
};
```

早期的行式接口 `execute() -> AsyncGenerator<RowBatch>` 与两座桥
（`executeViaChunk` / `rowBatchToDataChunk` / `dataChunkToRowBatch`）在全部算子都原生
产出 `DataChunk` 后删除：它们已无调用点，只让每个算子白写一个 override。

### 物理算子列表

| 物理算子 | 持有的额外信息 | DataChunk 特性 |
|----------|---------------|---------------|
| `AllNodeScanPhysicalOp` | `IAsyncGraphDataStore&`, label 定义 | 输出 `VertexRef`（VERTEX_REF），拓扑阶段。流式：不限标签走 `createAllVertexScanCursor`，多标签 k 路归并去重（vid 升序） |
| `LabelScanPhysicalOp` | `IAsyncGraphDataStore&`, `LabelId` | 输出 `VertexRef`（VERTEX_REF），拓扑阶段 |
| `IndexScanPhysicalOp` | `IAsyncGraphDataStore&`, `LabelId`, `prop_id`, `ScanMode` | 输出 `VertexRef`（VERTEX_REF） |
| `EdgeIndexScanPhysicalOp` | `IAsyncGraphDataStore&`, `EdgeLabelId`, `prop_ids` | 输出 `VertexRef` / `EdgeKey` / `VertexRef` |
| `ExpandPhysicalOp` | `IAsyncGraphDataStore&`, `optional<vector<EdgeLabelId>>`, Schema | 输出 `VertexRef` / `EdgeKey` / `VertexRef`（拓扑类型）。语义升级由 wrap 管线完成 |
| `VarLenExpandPhysicalOp` | `IAsyncGraphDataStore&`, `optional<vector<EdgeLabelId>>`, `min_hops`, `max_hops`, Schema | DFS + 边唯一性。输出 `VertexRef`（dst）、`PathValue`（path 列）、`List<EdgeValue>`（edge list 列）。path 列内部已加载 labels |
| `ShortestPathPhysicalOp` | `IAsyncGraphDataStore&`, `optional<vector<EdgeLabelId>>`, `min_hops`, `max_hops`, direction, Schema | 独立于 VarLenExpand。`shortestPath` 双向 BFS；`allShortestPaths` 前向 BFS 枚举等长路径。输出 `PathValue` |
| `ProjectionExtractPhysicalOp` | `IAsyncGraphDataStore&`, `ColumnSpec[]`, label 名映射 | 融合点/边属性抽取 + Project 语义。7 种 ColumnSpec：Passthrough / LoadVertexProp / LoadEdgeProp / LoadVertexLabels / LoadEdgeType / ConstructVertex / ConstructEdge。替代旧的 VertexPropertyExtract / EdgePropertyExtract / EdgePropertyRead 三个算子 |
| `PathElementPropertyReadPhysicalOp` | `IAsyncGraphDataStore&`, 变量名, `col_idx` | 拓扑→语义升级：`PathTopology` → `PathValue`（加载元素属性和标签）。仅保留用于 PathBuild 路径，当前全量加载，待按需优化 |
| `FilterPhysicalOp` | `BoundExpression` 谓词, Schema | DICTIONARY 共享 child buffer |
| `ProjectPhysicalOp` | `BoundExpression` 投影项列表 | FLAT columns |
| `AggregatePhysicalOp` | `FunctionDef*` 聚合, `BoundExpression` 分组键 | FLAT output |
| `SortPhysicalOp` | `BoundExpression` 排序键 | FLAT output |
| `SkipPhysicalOp` | `int64_t skip` | DICTIONARY 调整 selection |
| `DistinctOp` | — | DICTIONARY hash set 去重 |
| `LimitPhysicalOp` | `int64_t limit` | DICTIONARY 截断 selection |
| `CreateNodePhysicalOp` | `IAsyncGraphDataStore&`, `IAsyncGraphMetaStore&`, `pending_props` | 逐行创建：child 每行触发一次创建，动态 VID（`meta_.nextVertexId()`），`__anon__` 轻量 prop_id 分配，输出 = child 列 + 新顶点列 |
| `CreateEdgePhysicalOp` | `IAsyncGraphDataStore&`, `IAsyncGraphMetaStore&`, `src_col_idx_`/`dst_col_idx_` | 逐行创建：child 每行触发一次创建，动态 EID（`meta_.nextEdgeId()`），src/dst VID 从 DataChunk 列解析，输出 = child 列 + 新边列 |
| `CreateEdgeLabelPhysicalOp` | `IAsyncGraphMetaStore&`, `IAsyncGraphDataStore&`, 标签名, 属性名列表, 共享的 `name_to_id`/`defs` 映射 | 运行时创建边类型：写元数据 → 创建 WT 数据表 → 重载定义同步本地映射 → 透传子算子输出 |
| `AlterEdgeLabelPhysicalOp` | `IAsyncGraphMetaStore&`, 标签名, 新属性名列表, 共享的 `defs` 映射 | 运行时为已有边类型添加缺失的属性列 → 重载定义 → 透传子算子输出 |
| `SetPhysicalOp` | `IAsyncGraphDataStore&`, `IAsyncGraphMetaStore&`, items（含 `strong_mode`, `resolved_label_id`, `resolved_prop_id`） | 便捷模式：运行时推断目标标签；强模式：直接写入指定标签 |
| `RemovePhysicalOp` | `IAsyncGraphDataStore&`, items（含 `strong_mode`, `resolved_label_id`, `resolved_prop_id`） | 便捷模式：删除所有匹配标签的属性；强模式：删除指定标签的属性 |
| `DeletePhysicalOp` | `IAsyncGraphDataStore&`, targets, detach | child 原样 yield，detach 时先扫描并删除邻边 |
| `ForeachPhysicalOp` | `BoundExpression list_expr`, `input_columns`, `element_column`, body 子计划, 其 `CorrelatedSourcePhysicalOp*`, child | 逐行求值列表，对每个元素把（外层相关列 + 元素）注入 body 的 `CorrelatedSource` 并**排空** body（副作用发生、输出行丢弃），最后把 body 发布过的实体按 id 回灌到外层行（同查询后续读得到新值），输入行原样透传 —— 基数不变 |
| `PathBuildPhysicalOp` | 路径变量名, 元素列名列表 | 复制 child 列 + 新建 PATH FLAT 列 |
| `CrossProductPhysicalOp` | 左/右 child PhysicalOperator, 左/右 Schema | 嵌套循环笛卡尔积：左输入 DICTIONARY + 右输入 DICTIONARY |
| `UnionPhysicalOp` | `bool all`, 左/右 child PhysicalOperator | 顺序 yield 左子算子所有 chunk，再 yield 右子算子所有 chunk。UNION（`all=false`）时由 planner 在外层包裹 `DistinctPhysicalOp` 去重 |

### 各算子执行逻辑

**Scan**：通过 `AsyncGenerator<vector<VertexId>>` 异步扫描，逐批加载 `VertexValue`（属性+标签）。

**IndexScan**：由物理优化阶段从 `Filter(LabelScan)` 推导产生，支持等值和范围扫描。

**EdgeIndexScan**：由 `Filter(Expand)` 推导产生（单类型时）。边索引 value 包含邻接信息，可直接产出 src/dst/edge 列。

**Expand**：对输入的每一行调用 `scanEdges(src_id, dir, label_filter, edge_scratch_)`，每条边产生一行输出。`edge_scratch_` 是算子的成员 vector，跨行/跨批复用；generator 每批最多 4096 条，内存不随 degree 线性增长。输入列以 DICTIONARY 形式共享给子算子。dst 顶点和边的属性由下游 `ProjectionExtractPhysicalOp` 按 `PlanRequirements` 统一延迟加载（见 [延迟属性物化](operators/projection-extract-design.md)）。

> 2026-10-29：批量路径现在按输入 chunk 预解析一次 `row_src_ids`，并直接把
> `VertexRef` / `EdgeKey` 写入输出 `ColumnBuffer` 的 typed data，不再逐边经过
> `Value` + `Column::setValue`。c5/c9/c14 本地约再降 5–8%。


**Filter**：`VectorizedEvaluator` 求值 BoundExpression 谓词，DICTIONARY 选择向量标记有效行。

**Project**：`VectorizedEvaluator` 求值 BoundExpression 投影项，写入新 FLAT 列。

**Aggregate**：阻断算子——按 group key 哈希分组，通过 `FunctionDef` 的 `agg_init/agg_update/agg_finalize` 回调执行聚合。支持 `count`/`sum`/`avg`/`min`/`max` + `DISTINCT`。全局聚合无输入时输出一行（count=0）。

**Sort**：阻断算子——全量物化子算子输出到内存，`VectorizedEvaluator` 预计算排序键，`std::sort` 排序后分批 yield FLAT DataChunk。

**Distinct**：`unordered_set<Row, RowHash, RowEqual>` 去重，DICTIONARY 选择向量标记首次出现的行。

**Skip/Limit**：DICTIONARY selection 调整，不物理拷贝数据。

**CreateNode/CreateEdge**：通过 `co_await store_.insertVertex/insertEdge` 异步写入。逐行创建：child 返回的每一行触发一次创建操作。动态 ID 分配：所有 VertexId 通过 `meta_.nextVertexId()`、EdgeId 通过 `meta_.nextEdgeId()` 运行时分配，不再 planner 预分配。child 列保留：输出 DataChunk = child 列 + 新创建的实体列（VertexValue/EdgeValue）。写入前检查唯一约束，写入后维护索引条目。

**CreateNode __anon__ 路径**：顶点属性不在任何标签 schema 中时（`pending_props`），通过 `meta_.getOrCreateAnonPropId()` 轻量路径回退到 `__anon__` 标签，不再需要 `AlterVertexLabelPhysicalOp`。首次执行时自动创建 `__anon__` 标签（若不存在）并注册属性。

**CreateEdgeLabel / AlterEdgeLabel（运行时 DDL）**：当 binder 检测到 CREATE 语句引用了不存在的边类型或属性时，不会在绑定阶段修改数据库（binder 只检测并标记），而是在物理计划中插入 `CreateEdgeLabelPhysicalOp` 或 `AlterEdgeLabelPhysicalOp`。这两个算子先完成元数据变更和 WT 数据表创建，再执行子算子的实际边写入操作。`CreateEdgePhysicalOp` 执行时通过 `pending_props` 按属性名解析 pid（因为 pid 在 DDL 算子执行后才分配）。

### PhysicalPlanner

`src/query/physical_plan/planner/physical_planner.hpp`

唯一入口为 `planBound(BoundLogicalPlan&, IAsyncGraphDataStore&, IAsyncGraphMetaStore&, PlanContext&)`。`PlanContext` 携带 label/edge_label 映射（不再包含 ID 分配器，所有 VertexId/EdgeId 由运行时动态分配）。每个算子的 `planBoundOperator()` 返回 `output_schema` + `output_types`。

**运行时 DDL 自动插入**：处理 `BoundCreateEdgeOp` 时，planBound 根据 `label_name` 和 `pending_props` 字段决定是否插入额外的物理算子：
- `label_name` 有值（边类型不存在）→ 插入 `CreateEdgeLabelPhysicalOp`（携带属性名列表），一次性创建边类型及其属性
- `label_id` 有值但 `pending_props` 非空（边类型存在但缺少属性）→ 插入 `AlterEdgeLabelPhysicalOp`，为已有边类型添加属性列
- 插入的 DDL 算子先于 `CreateEdgePhysicalOp` 执行，确保边写入时 schema 已就绪

**`__anon__` 标签跳过 ALTER**：处理 `BoundCreateNodeOp` 时，不再插入 `AlterVertexLabelPhysicalOp`（该算子已删除）。所有顶点的 `pending_props` 通过 `CreateNodePhysicalOp` 内部的 `getOrCreateAnonPropId()` 轻量分配 prop_id，自动回退到 `__anon__` 标签。边属性的 ALTER 仍通过 `AlterEdgeLabelPhysicalOp` 处理。

**SET/REMOVE 双模式**：planBound 直接传递 binder 的 `strong_mode`、`resolved_label_id`、`resolved_prop_id`、`prop_name` 到物理算子。强模式使用已解析的 ID 精确操作；便捷模式在运行时根据节点实际标签推断目标。

**索引扫描优化**（已接入 planBound 管线）：
- `Filter(LabelScan)` + 可索引谓词 → `tryBoundIndexScan()` → `IndexScanPhysicalOp`
- `Filter(Expand)` + 可索引谓词 → `tryBoundEdgeIndexScan()` → `EdgeIndexScanPhysicalOp`
- 可索引谓词的值可以是 literal，也可以是**只含 literal 的数值表达式**：参数在 Binder 里已经
  变成 `BoundLiteral`，`bind_expression` 对 `+` / `-` / `*` 的 int64/double 字面量做常量折叠
  （溢出、除零、字符串拼接不折叠，保持运行时语义）。这让 update-7 的
  `Message.id = $replyToPostId + $replyToCommentId + 1` 走 `IndexScan`，而不是 286k 全扫描。
- `Unwind(list) + Filter(CrossProduct(..., LabelScan))` 上形如
  `right_var.prop = unwind_var` 的等值条件，会改写成 `Apply(left=Unwind,
  right=IndexScanValues)` 的**逐行索引探测**：每个 unwind 行只 seek 一次，而不是扫全 label。
  `IndexScanValues` 对重复 key 是逐值拼接（不去重），`Apply` 丢弃无匹配行，与
  `CrossProduct + Filter` 的多重性/空匹配语义一致。LDBC update 的
  `UNWIND $tagIds AS tagId MATCH (t:Tag {id: tagId})` 因此不再为每个 tag 扫 16,080 行。

可索引谓词提取通过 `collectBoundConditions()` / `tryExtractBoundCondition()`，支持等值和范围条件。

**Unwind**：对输入的每个 DataChunk，通过 `VectorizedEvaluator` 求值列表表达式得到每行的列表值。遍历每个列表元素，复制输入列并设置 UNWIND 变量列，产出展开后的行。空列表和 NULL 跳过该行。累积到 `DEFAULT_CAPACITY`(1024) 行后 yield 一个 DataChunk。

---

## 九、表达式求值

`src/query/evaluator/expression_evaluator.hpp`

`VectorizedEvaluator` 对 `BoundExpression` 求值，直接操作 DataChunk 列数据，无运行时字符串查找。

### 求值分发

| BoundExpression 类型 | 求值方式 |
|---------------------|---------|
| `BoundLiteral` | 写入 CONSTANT 列 |
| `BoundColumnRef` | 零拷贝引用 `input.columns[column_index]` |
| `BoundBinaryOp` | 递归求值左右操作数，通过 `BinaryBatchFn` 类型特化函数指针批量处理整列 |
| `BoundUnaryOp` | 递归求值操作数，通过 `UnaryBatchFn` 类型特化函数指针批量处理整列 |
| `BoundPropertyRef` | 从 VertexValue/EdgeValue 列提取指定 prop_id。EdgeValue 结构字段（`id`、`src_id`、`dst_id`、`label_id`）通过 `property_name` 字段识别，直接返回 int64_t |
| `BoundDynamicPropertyRef` | 遍历 VertexValue 所有标签的属性定义，按名字符串匹配（用于未注册属性和 `__anon__` 兜底） |
| `BoundFunctionCall` | 调用 `func_def->batch_scalar_fn(args, result, count)` 批量处理 |
| `BoundLabelCast` | 递归求值内部表达式 |
| `BoundQuantifierExpr` | `evalQuantifierExpr()`：为 list 中每个元素构建临时单行 DataChunk 求值 where_pred |

### 聚合函数执行

`AggregatePhysicalOp` 通过 `FunctionDef` 聚合回调执行：

1. 每个 child chunk 求值 group key 和每个 aggregate 的参数表达式，参数落到 typed `Column`
   （图实体等可能跨拓扑/语义阶段的类型用 ANY，避免表示变化丢失）；
2. `agg_init()` → 为每个分组创建独立状态对象（继承 `AggStateBase`）；
3. 每行构造 `AggregateInput{args, row}`（非拥有列视图）→ `agg_update(state, input)` 累积；
4. `agg_finalize(state)` → 输出最终结果。

回调是 captureless 函数指针，不是 `std::function`；null/count(*)/DISTINCT 策略集中在算子中。
详见 [aggregate-typed-execution-design.md](operators/aggregate-typed-execution-design.md)。

---

## 十、QueryExecutor

### 编排流程

```
1. IndexDdlParser::tryParse() → 若为索引 DDL，handleIndexDdl，short-circuit
2. parse: 字符串 → AST（EXPLAIN 已内置于语法规则）
3. 加载元数据: listLabels() + listEdgeLabels() → 构建 Catalog + FunctionRegistry
4. bind: AST → BoundLogicalPlan（Binder 语义绑定，符号解析，类型推断）
5. optimize: QueryOptimizer 优化 BoundLogicalPlan（Filter 下推等规则）
6. 取会话租约 + begin_read/begin_write + for_session(session)
7. planBound: BoundLogicalPlan → PhysicalOperator（ID 解析，存储引用绑定）
8. 若 EXPLAIN: 收集物理算子 toString，rollback，返回
9. executeChunk: AsyncGenerator<DataChunk> 由调用方 drain
```

### 流式执行

`prepareStream()` 执行步骤 1-9 后，将 generator + 事务打包为 `shared_ptr<StreamContext>` 返回，由 handler 层流式消费并提交事务。

详细见 [execution-model.md](execution/execution-model.md) 和 [transaction-model.md](execution/transaction-model.md)。

---

## 十一、运行时类型

### Value

```cpp
using Value = variant<monostate, bool, int64_t, double, string,
                      VertexRef, EdgeKey, PathTopology,        // 拓扑阶段
                      VertexValue, EdgeValue, PathValue,       // 语义阶段
                      DateTimeValue, TimeValue, DurationValue, ListValue, MapValue>;
```

### DataChunk / Column（见第六节）

### Row / Schema（兼容层）

```cpp
using Row = vector<Value>;       // 位置式，列索引对应 Schema
using Schema = vector<string>;   // 列名列表
```

`Row` 保留作为兼容层，用于 DDL/EXPLAIN 结果输出和最终结果转换（经
`wrapRowsToChunkGenerator` 转成 `DataChunk`）。`RowBatch` 已删除。

---

## 十二、已知限制与后续规划

### 已知限制

- **投影下推仅支持点查**：存储层通过逐属性 `getVertexProperty` 点查实现 projection，未利用 prefix scan 批量获取
- **Expand N+1 模式**：Expand 算子逐顶点调用 `getVertexLabels` + `getVertexProperties`，未批量预取
- **WITH 后 MATCH 独立变量（已支持）**：`MATCH ... WITH ... MATCH (newVar) RETURN ...` 通过 `BoundBinaryJoinOp`（JoinType::Cross）+ `CrossProductPhysicalOp` 实现笛卡尔积语义。右孩子可以是任意算子链（Scan → Filter → Expand）。
- **WITH 后 MATCH 混合模式（部分支持）**：`MATCH (x:X), (a)-->(b)` 中同时包含独立扫描和关联扩展的模式暂不支持。
- **WITH 作为首个子句（已支持）**：`WITH 1 AS x RETURN x` 通过 `BoundSingletonOp` 提供单行空数据源。
- **数组属性存储不完整**：`CREATE ({prop: [1,2,3]})` 或 `SET n.prop = [...]` 中，列表值经 evaluator 求值后未能正确转换写入 `PropertyValue`（影响所有数组类型：int64/double/string/temporal）。单值属性（标量+时间类型）存储正确。根因在 `valueToPropertyValue` 的 ListValue→PropertyValue 转换链中，`CreateNodePhysicalOp` / `SetPhysicalOp` 执行管道的列类型传递存在问题。时间数组的编解码基础设施（ValueCodec TAG 0x0B-0x0D、PropertyValue variant 扩展）已就位。
- **PropertyValue variant 索引依赖**：时间数组类型追加在 variant 末尾（索引 11-13），以保持向后兼容（`MetadataCodec::encodePropertyValue` 使用 `value.index()` 作为序列化标签）。向 variant 中间插入新类型会破坏已有数据的可读性。长期应改为显式标签编码。
- **MetadataCodec 时间数组编码缺失**：`encodePropertyValue` 的 `std::visit` 未处理时间数组变体类型——会写入索引标签但无数据载荷（静默丢失）。该路径仅用于 DDL 默认属性值，运行时数据走 `ValueCodec`。
- **valueToPropertyValue 列表转换假设同构**：通过首个元素类型判断整个列表类型，混合类型列表（如 `[1, 'a']`）静默返回空 PropertyValue。
- ~~**Thrift PropertyType 未扩展时间数组**~~：✅ 已修复。`thrift::PropertyType` 新增 `DATETIME_ARRAY=11` / `TIME_ARRAY=12` / `DURATION_ARRAY=13`；`PropertyValueThrift` 新增对应数组字段；`propertyTypeToThrift` / `thriftToPropertyValue` 完整支持转换。

### 待实现

- MERGE 执行
- Inner/Left Join（`BoundBinaryJoinOp` 已预留 `JoinType::Inner/Left`）— ~~Left Join~~ 已通过 `BoundLeftJoinOp` + `LeftJoinPhysicalOp` 实现 OPTIONAL MATCH
- 列表拼接 `+` 的 LIST_CONCAT 绑定
- `RETURN *` 变量展开
- DDL 异步执行（DdlWorker 后台线程）
- 崩溃恢复（索引 DDL 状态恢复）
- `properties(vertex/edge)` / `keys(map)` 函数 ✅ 已实现
- **`properties(Edge)` + 普通 Expand**：✅ 已通过 `ProjectionExtractPhysicalOp`（LoadEdgeProp / ConstructEdge spec）实现边属性延迟加载，`properties(r)` 对定长 `(a)-[r:TYPE]->(b)` 中的边正常工作。
- **MapValue RPC 序列化**：`MapValue` 序列化为 JSON 字符串通过 `ResultValue::map_json`（Thrift union 字段 9）传输。需注意：修改 `proto/eugraph.thrift` 后运行 `thrift1 --gen mstch_cpp2 -o src/ proto/eugraph.thrift` 重新生成代码，并用 `sed 's|"proto/gen-cpp2/|"gen-cpp2/|g'` 修正 include 路径。
- **`properties()`/`keys()` 的全属性需求**：由优化器 `requirement_collector` 生成
  `MaterializationReq.need_props`，进入根 `PhysProp`，再由 `PropertyExtract`
  Enricher/extraction 决定属性加载；Binder 不再直接写 scan 的
  `label_prop_ids`。

### 待优化：边属性邻接存储

**设想**：扩展 `CREATE EDGE LABEL` 语法，允许指定哪些属性列随邻接关系存储在 KV 的 value 中。

**动机**：当前边属性存储在独立的边属性表中。变长查询的逐跳属性过滤（如 `[:REL*1..5 {status: 'active'}]`）每跳都需要额外 IO 回查属性。如果高频过滤属性直接存储在邻接 KV 的 value 中，可以消除随机 IO。

**现状**：变长查询通过额外 IO 回查方式完成属性过滤。此优化需存储层配合，优先级低于变长查询核心功能。

---

## 变长邻接查询（VarLen Expand）

`BoundVarLenExpandOp`（逻辑算子）+ `VarLenExpandPhysicalOp`（物理算子）实现 `(a)-[r:TYPE*min..max]->(b)` 变长邻接模式。

### 逻辑算子：BoundVarLenExpandOp

定义于 `src/query/planner/logical_plan/operator/bound_varlen_expand_op.hpp`。

| 字段 | 类型 | 说明 |
|------|------|------|
| `src_variable` / `src_column_index` | string / uint32 | 起点变量名及列索引 |
| `dst_variable` / `dst_column_index` | string / uint32 | 终点变量名及列索引 |
| `edge_label_ids` | `vector<EdgeLabelId>` | 边类型过滤；空 = 全部类型 |
| `direction` | `RelationshipDirection` | OUT / IN / BOTH |
| `min_hops` / `max_hops` | int64 | `max=-1` 表示无上界 |
| `dst_label_prop_ids` | `unordered_map<LabelId, vector<uint16>>` | 目标顶点投影下推 |
| `path_variable` / `path_column_index` | string / uint32 | 命名路径变量（可选） |
| `path_handled_by_varlen` | bool | 为 true 时跳过 PathBuildOp 创建 |
| `edge_variable` / `edge_column_index` | string / uint32 | 命名边变量 → `LIST<EDGE>`（可选） |
| `edge_prop_filters` | `unordered_map<EdgeLabelId, vector<pair<uint16, PropertyValue>>>` | 逐跳边属性过滤 |
| `child` | `BoundLogicalOperator` | 子算子（通常为 Scan） |

### 物理算子：VarLenExpandPhysicalOp

定义于 `src/query/physical_plan/operator/varlen_expand_physical_op.hpp`。

**遍历算法**：DFS + 显式栈。`StackFrame` 记录当前顶点、深度、预取邻边列表、边索引、入边信息。每步：

1. 检查边是否重复（`visited_edges` per-source-row，含 src_id/edge_label_id/dst_id/edge_id）——保证**路径内边唯一性**
2. 检查边属性过滤条件——不满足则 `continue`
3. 若 `next_depth >= min_hops`，emit 一条结果（含路径/边列表）
4. 若未达深度上限（或 unbounded），扫描邻边、顶点循环检测（线性扫描 stack）、入栈

**输出列顺序**：`[child cols...] [dst_vertex] [path?] [edge_list?]`

**Identity path**（`min_hops=0`）：DFS 前额外 emit 一行：
- `dst` = `src`（相同顶点），`path` = PathValue 仅含起点，`edge_list` = 空 ListValue
- `max_hops=0` 时跳过边扫描和 DFS

**Undirected**：通过 `MergedEdgeScanCursor` 合并 OUT + IN 两个方向的扫描结果。

**边属性过滤**：DFS 中逐跳 `co_await getEdgeProperties()` 检查 `{prop: value}` 条件，不满足则剪枝。

**Filter 下推控制**：`FilterPushdownRule` 禁止 Filter 通过 VarLenExpand 下推——filter 可能引用算子产出的 path / dst / edge 列。

**顶点循环检测**：对 unbounded（`max_hops < 0`）或未达 max 深度的遍历，线性扫描 stack 检查候选邻点是否已在当前路径中。

### 路径谓词

`BoundAllExpr` / `BoundAnyExpr` / `BoundNoneExpr` / `BoundSingleExpr` 四种 BoundExpression（`bound_quantifier_expr.hpp`），支持 `ALL/ANY/NONE/SINGLE(x IN list WHERE pred)` 语法。

关键实现决策：

- **循环变量作用域在 Binder 处理**：绑定 `where_pred` 前将循环变量临时注册到 `BindContext`（分配真实 column_index），绑定后移除。`where_pred` 中的循环变量自然解析为 `BoundColumnRef`，无需修改 ColumnResolver 的核心逻辑。
- **运行时求值**：`VectorizedEvaluator::evalQuantifierExpr()` 为 list 中每个元素构建临时单行 DataChunk（input columns + loop var column），走正常 `evaluateInternal` 路径求值 `where_pred`。不修改 `BoundVariableRef`/`BoundColumnRef` 的现有求值分支。
- **量词语义**：遵循 Cypher 标准——ALL 空列表→true，ANY 空列表→false，NONE 空列表→true，SINGLE→恰好一个元素满足。
- **嵌套量词与 ANY 类型**：当列表元素类型为 ANY（如路径元素），`resolveBinaryBatchFn` 的 ANY-type fallback 必须对算术与比较一致使用 `generic*Batch` 变体。`genericMulBatch/genericAddBatch` 通过 `numericPair` 产生 double 结果，若比较算子用 `int64Lt/Gt` 等只接受 int64_t 的变体，会在运行时因类型不匹配返回 null，导致嵌套谓词（如 `any(y IN ... WHERE 2*x+y > 20)`）全部误判为 false。
- `BoundList` 求值同步修复（此前落入 evaluator 的 catch-all else，返回空列）。

### 已知限制（VarLenExpand 特有）

- **LIMIT 不参与 DFS 剪枝**：DFS 先穷举当前 source vertex 的所有路径才输出，LIMIT 在后续 pipeline 截断。超级节点（100 条边）上 `[*2]` 会产生 ~10k 中间结果，此时 LIMIT 无法提前终止遍历。
- **混合固定+varlen 链 + 命名路径**：`p = (a)-[:X]->(b)-[:Y*2..3]->(c)` 不支持（Binder 阶段拒绝）。
- **边属性过滤仅支持字面常量**：`{prop: value}` 中 value 必须为字面量（int/string/bool/double），不支持表达式或变量引用。
- **中间顶点属性加载**：DFS 构建 PathValue 时为所有顶点调用 `getVertexLabels()` 填充 `labels`（使 `nodes(p)` 结果能正确显示标签）。属性由下游 `PathElementPropertyReadPhysicalOp` 填充（当前全量加载，待优化为按需加载——见 [ProjectionExtract 按需属性物化设计](operators/projection-extract-design.md) PathElementPropertyRead 小节）。终点 dst 的属性由 `ProjectionExtractPhysicalOp` 按需加载。
- **多 MATCH + VarLenExpand 未实现**：当前不支持多条 MATCH 子句中包含变长邻接的组合（属于多 MATCH + JOIN 的通用待实现项）。

## 物化边界：LIMIT 与 Filter

### LIMIT 边界（LateMaterialize）

`LateMaterializePhysicalOp` 只能放在 **LIMIT 之后**，并且被延迟的列不得被 LIMIT
之前的算子（Sort / Filter / Aggregate / Join 条件）读取。

- 合法：`LIMIT(Project(...))` → `Project(LateMaterialize(LIMIT(...)))`；
  只被 RETURN 使用、不参与 Sort/Filter 的列延后到 20 行。
- 非法：Filter 与 Sort 之间插入 `LateMaterialize` 来延迟 **Sort key**。
  该位置没有 LIMIT，sort key 仍是占位值，Sort 会按占位值选出错误的 Top-N。
- 2026-10-25 已移除 filter-boundary split：LDBC c9 曾因此返回错误的 Top-20
  （旧 161.7 ms 作废，修复后 187.2 ms）。详见
  [ldbc-c5-c9-plan-analysis.md](../../archive/query/ldbc-c5-c9-plan-analysis.md)。

### Top-N（2026-12-08）

常量 `LIMIT`（可带常量 `SKIP`）与 Sort 的组合由 CBO 之前的
`optimizer/normalization::AnnotateTopNNormalization` 标注：

```text
Limit[L](Skip[O]?(Project*(Sort(X))))
  => Limit[L](absorbed)(Skip[O]?(absorbed)(Project*(Sort(top_n={L+O, O})(X))))
```

窗口写到 `BoundSortOp::top_n`，LIMIT/SKIP 节点保留但标记 `absorbed_by_top_n`（LIMIT
边界的 LateMaterialize 和 Filter 屏障仍依赖节点）；CBO/Memo 克隆保留标注，lowering
在 Sort 处实例化有界 `TopNPhysicalOp` 并跳过被吸收的节点，不再生成 `Limit(Sort(...))`。
带 `top_n` 的 Sort 同时是 `FilterPushdownRule` 的屏障（避免 `Filter(TopN)` 变成
`TopN(Filter)`）。上面的 LIMIT/Filter LateMaterialize 拆分保持不变（Top-N 只替换
排序侧的物化）。非常量 LIMIT/SKIP、`DISTINCT`、`LIMIT 0` 回退到原 Sort+Limit 路径。
详见 [topn-operator.md](operators/topn-operator.md)。

### Filter 边界（2026-11-29：决策在 optimizer/extraction）

Filter 不增加行数，也不改写 PE 所依赖的 passthrough（VertexRef / EdgeKey）列。因此
**谓词不读、且 Filter 子树内没有任何算子读**的 PE 输出列可以在 Filter 之后再物化。

规划决策（Limit + Filter）统一由
`optimizer/extraction::computeMaterializationBoundaries` 在 alias/column-index lowering
之后计算，结果写入 `SplitPEPlans::limit_deferrals` / `filter_deferrals`（按边界节点索引）；
`physical_plan` 只查表并在边界处实例化 `materializeDeferred`。语义与守卫：

- 候选 = PE 输出 slot − 谓词引用 slot − 子树 `collectOpSlots` 引用 slot − 外层已延迟 slot；
  canonical slot 比较（alias 链）；
- 嵌套边界：LIMIT 边界对其子树**替换**继承集（存活行在 LIMIT 之上物化），Filter 边界**追加**；
- 相关算子右侧（SemiJoin / LeftJoin / PatternComprehensionApply）重置继承集；
- **含 PatternComprehensionApply 的语句整体禁用 Filter 边界**：PC 的 list/unwind/pattern
  管线会消费“没有 slot 引用命名”的表示（如 `collect(post)` 已构造的 post），把 Construct
  移到 Filter 之上会改变 PC 看到的值；
- Project/Aggregate 直接位于 Filter 之上且转发整个实体时不做边界：延迟的 Construct 列会在
  Filter 之上按原 slot 追加，别名读取仍是 NULL（openCypher TCK 的 `WITH other WHERE r IS NULL`
  / TriadicSelection1 回归即此形态）；
- 物化发生在父算子（Sort / Join / Aggregate）规划之前，父算子按追加后的 layout 编译
  （2026-10-25 的失败尝试是把 materialize 放在 Sort 下方、Sort 仍按旧 layout 编译）。

实测（2026-11-29）：29 个 LDBC 查询文件的 EXPLAIN 与改动前逐字一致（0 diff）；7 条
LateMaterialize 查询计划逐条恢复。实现细节见
[late-materialization-design.md](operators/late-materialization-design.md)。

### 实体引用不物化（2026-10-29，已落地）

Cypher 的节点/关系相等是**身份相等**。`valueEquals` 现在把
`VertexRef` / `VertexValuePtr`、`EdgeKey` / `EdgeValuePtr` 都折叠到 id 再比较，
因此 `x IN collect(y)` 在 list 已物化、x 仍是引用时也能正确命中。

在此基础上：

- `lowerPredicateRefs` 在 requirements collection 之前把
  `x IN list` 的 `x` 降到 source `VERTEX_REF` / `EDGE_KEY` 列，membership-only 的变量
  不再产生 Construct 列；
- `lowerEdgeUniquenessRefs` 把 `__edge_unique` 的参数改绑 source `EdgeKey`
  （`edgeUniqueScalar` 接受 EdgeKey，只用 edge id），关系唯一性不再要求构造整条边。

两者都只改变“从哪一列读”，不改变谓词结果；c5 的右子计划因此从
“89,415 行先构造 friend/forum/edge”变成“Expand + Filter，262 行再物化”。

### 关系唯一性逐跳下推与零分配 kernel（2026-11-05，已落地）

固定长度模式的三跳/多跳匹配不能只在全部 Expand 完成后放一个
`__edge_unique`：那会先把所有路径展开出来，再过滤复用边的路径。Binder 现在在每个
fixed-length `Expand` 之后对**当前 pattern part 的前缀**插入唯一性 filter：

```text
Expand e0
Expand e1
Filter edge_unique(e0, e1)
Expand e2
Filter edge_unique(e0, e1, e2)
```

单 pattern、全 fixed-length 的链不再追加一个重复的全局 filter；包含 varlen 或多 pattern
的查询仍保留最终全局 `__edge_unique`，覆盖 varlen edge list 和跨 pattern 的复用。

`edgeUniqueBatch` 对 ≤ 8 个 flat/dictionary `EDGE_KEY` / `EDGE` 参数使用栈数组 +
两两比较，不再为每行建立/清空 `unordered_set`。这消除了 85M 行、每行 3 个 edge 时约
2.5 亿次哈希节点分配/释放；谓词结果与旧实现逐行一致。Filter 的输出是 DICTIONARY，
Expand 追加的 edge 列是 FLAT，fast path 必须同时解析两种物理索引，否则第三跳 filter
会退回哈希路径。

远端 SF0.1 Release 实测（85,350,462 行）：

| 版本 | 耗时 |
|---|---:|
| 优化前 | 109.3–110.8s |
| 逐跳唯一性 + 零分配 kernel | 69.9–72.0s |
| + 链式 Expand 邻接缓存 | 32.5–32.7s |
| + 超级节点保护（单源 16,384 上限） | **30.3–30.8s** |

同一查询 neo4j 约 50s。链式 Expand 缓存只对 read-only 子计划启用：First-hop 的
源点通常各出现一次，不缓存；后续 Expand 若下方（可能隔着 Filter/PE）还有 Expand，
则复用中间顶点已经过滤过的邻接列表。缓存上限 1,000,000 条边/算子，单源上限
16,384 条边；任一上限在构建过程中命中时，当前 chunk 立即放弃缓存并回退到直接
邻接扫描，同时对该算子关闭后续缓存。这样超级节点不会先生成超大的 `fresh` 向量
再被全局 cap 拒绝；缓存命中与否不改变谓词/输出顺序语义。

### 延迟槽必须按 canonical slot 识别

`computeDeferredSlots` 从 RETURN Project 收集的是 canonical slot，而 `PEPlan` 里
`prop_slot_ids` / `coalesce_vertices` / `object_slot_id` 可能仍持有别名链上的原始 slot。
`buildDeferredPlans` 和 `dispatchProjectionExtract` 必须用
`optimizer::getCanonicalSlot(ctx.alias_map, slot)` 做二次匹配；只做裸
`deferred.contains(slot)` 会把本应延迟的列继续在 LIMIT 前物化。
2026-10-28 修复后本地 c5/c9/c14 分别约 276→225ms、184→160ms、138→119ms，
21 条 LDBC 读查询结果哈希与修复前逐条一致。

新增任何物化边界优化，必须同时满足：

1. 行结果与 neo4j 逐行一致（不能只与原路径比较，原路径可能同错）；
2. 被延迟列的所有下游消费者都在边界之后，且不在边界之前的 Filter / Sort / Join 条件里；
3. LIMIT 边界之外不得把 `LateMaterialize(after LIMIT)` 放在 Sort 下方；Filter 边界必须用
   普通 PE，并在父算子规划之前把列追加进 layout。

## GROUP BY / DISTINCT 的 null 容器等价

`valueEquals` 是**三值逻辑**：`null = null` 返回 unknown，列表里只要含 null 也返回 unknown。
这符合 WHERE 谓词语义，但**不能直接用于哈希容器的键等价**——GROUP BY / DISTINCT 需要
一个全等价关系。

因此哈希容器使用独立的 `valueContentEquals`：

- `null` 与 `null` 相等；
- list / map / path 递归比较，元素级 null 视为相等；
- 其他类型仍走 `valueEquals`；
- 必须与 `ValueHash` 保持同一等价类。

LDBC c1 的 `WITH friend, collect(...) AS unis, ... OPTIONAL MATCH ... WITH friend, collect(...) AS companies, unis`
中，`unis = [null]`。旧代码用三值 `valueEquals` 做分组键比较，`[null] != [null]`，每个
workAt 行都新建一个 group，最终同一 friend 出现多行、companies 各只有一条。修复后 c1
15/15 行与 neo4j 一致；TCK 场景 `group by a list containing null` 覆盖该回归。
