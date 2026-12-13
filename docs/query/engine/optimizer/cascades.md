# Cascades 优化器与框架契约

> 状态：当前（合并文档）。最后核验：2026-12-13，main `07c82af9`。
> 本页由该主题此前的多篇设计记录合并而成；历史推导见 Git 历史与相关 PR。
> 各节保留原设计记录的日期/状态；当前状态以页首“当前”与代码为准。
> 本页内容：Cascades 优化器、Optimizer 架构与 Columbia 迁移。


## Cascades 优化器

> 相关模块：Optimizer、Binder、PhysicalPlanner、QueryExecutor
> 源码：`src/query/optimizer/`
> 分层与 Columbia 迁移审计：见本文后半部分
>
> **2026-11-30 状态**：CBO 已默认启用（`extractChosen` 成功即执行 chosen plan，RBO 只作
> fallback）；文末“CBO standalone 未启用”是 2026 年中的历史状态。全对象 Enricher 的
> alias/整对象问题已由“`need_entire` 只在查询输出链声明”从根因解决（不再需要
> Enricher→RBO gate，见 `roadmap.md` §1 与 Issue #338 的 c14 讨论）。

---

### 一、背景与动机

查询执行管线为 `Binder → QueryOptimizer → PhysicalPlanner`，优化器插入位置在 `query_executor.cpp` 的 `binder.bind()` 之后、`physical_planner.planBound()` 之前。

引入优化器解决的问题：

1. **Filter 位置不合理**：`MATCH (n:person)-[]->(m) WHERE n.firstName = 'Mahinda' RETURN p` 生成的计划为 `LabelScan → Expand → PathBuild → Filter`，谓词只依赖 LabelScan 产出的列，应在 Expand 之前过滤
2. **缺少可扩展的优化框架**：之前的 `applyProjectionPushdown` 硬编码在 Binder 中，无法系统化地添加新规则

#### 为何选择 Cascades 框架

图查询的模式匹配优化本质是搜索空间枚举问题——同一语义的查询可能对应多种逻辑计划（不同展开起点、不同 Filter 位置、不同 Join 顺序）。Cascades 框架适合此场景：

- **Memo** 以 Group 为单位组织等价计划，天然支持搜索空间的紧凑存储和去重
- **Task 驱动**将优化过程分解为可调度、可剪枝的细粒度任务，为代价敏感的搜索策略留出空间
- **Rule 接口**将"匹配什么"和"如何变换"解耦，新增规则无需修改框架代码

#### 参考来源

本设计参考 [Columbia Optimizer](https://github.com/yongwen/columbia)（Portland State University / Oregon Graduate Institute）的核心架构，使用现代 C++（`std::unique_ptr`、`std::variant`、`std::vector`、`std::deque`）重新实现，不采用 Columbia 的 MFC 风格 C++。

| Columbia 组件 | 本项目对应 | 参考价值 |
|---|---|---|
| SSP | `Memo` | Memo 以 Group + GroupExpr 组织等价表达式 |
| M_EXPR | `GroupExpr` | 算子数据与子节点分离，用 GroupId 引用子节点 |
| RULE + BINDERY | `OptRule` | 四段式规则接口：topMatch → condition → substitute |
| PTASKS | `TaskQueue` + 3 种 Task | Task 驱动的优化循环 |
| LEAF_OP | `PatternNode`（空 children） | Pattern 中的子树通配符 |

---

### 二、整体管线

```
Binder → QueryOptimizer (Cascades) → PhysicalPlanner
```

```
                               ┌──────────────────┐
                               │  QueryOptimizer │
                               └────────┬─────────┘
                                        │
                ┌───────────────────────┼───────────────────────┐
                │                       │                       │
         ┌──────▼──────┐        ┌──────▼──────┐        ┌──────▼──────┐
         │   copyIn    │        │   optimize  │        │   copyOut  │
         │ (树 → Memo) │        │ (Task驱动)  │        │ (Memo → 树)│
         └─────────────┘        └─────────────┘        └─────────────┘
```

集成方式（`query_executor.cpp`）：

```cpp
// 2.5. Logical optimization
// projection pushdown 是 optimizer 的 pre-Cascades pass，binder 只记录语义引用
optimizer::QueryOptimizer query_optimizer;
query_optimizer.optimize(bound_stmt->plan, ctx->catalog.get());
```

---

### 三、核心数据结构

#### 3.1 Memo（搜索空间）

```cpp
// memo.hpp
using GroupId = uint32_t;
using ExprId = uint32_t;

class Memo {
public:
    GroupId copyIn(BoundLogicalOperator& op);     // 树 → Memo
    BoundLogicalOperator copyOut(GroupId root_gid); // Memo → 树

    GroupExpr* findDuplicate(const GroupExpr& expr);
    GroupId mergeGroups(GroupId g1, GroupId g2);
    GroupExpr* insertExpr(unique_ptr<GroupExpr> expr, GroupId target_group);
    GroupExpr* createGroupWithExpr(BoundLogicalOperator op, vector<GroupId> child_groups);

    Group& getGroup(GroupId id);
    GroupExpr& getExpr(ExprId id);

private:
    vector<unique_ptr<Group>> groups_;
    vector<unique_ptr<GroupExpr>> exprs_;
};
```

- `copyIn`：递归地将逻辑算子树自底向上插入 Memo，每个算子对应一个 Group + GroupExpr
- `copyOut`：从 Memo 中提取优化后的计划。当前为 RBO 策略，取每个 Group 中最后加入的逻辑表达式
- `findDuplicate`：线性搜索同 Group 内类型相同、子 Group 相同的表达式，用于去重
- `mergeGroups`：将两个等价 Group 合并（大 ID 合入小 ID）

#### 3.2 Group（等价表达式集合）

```cpp
class Group {
public:
    explicit Group(GroupId id);
    GroupId id;
    vector<ExprId> logical_exprs;
    vector<ExprId> physical_exprs;  // CBO 阶段使用
    bool explored = false;
    bool optimized = false;
};
```

#### 3.3 GroupExpr（算子数据 + 子 Group 引用）

```cpp
class GroupExpr {
public:
    GroupExpr(ExprId id, GroupId group_id, BoundLogicalOperator op, vector<GroupId> child_groups);

    ExprId id;
    GroupId group_id;
    BoundLogicalOperator op;       // child 字段在 Memo 中闲置
    vector<GroupId> child_groups;  // 子节点通过 GroupId 引用
    uint32_t rule_mask = 0;        // 已应用规则位掩码

    void markRuleFired(int rule_idx);
    bool canFire(int rule_idx) const;
};
```

核心设计：**算子数据与子节点分离**。`BoundLogicalOperator` 的 `child` 字段在 Memo 中闲置，子节点通过 `child_groups`（GroupId 列表）引用。`rule_mask` 为位掩码，每个规则对应一个 bit，防止重复触发。

---

### 四、规则系统

#### 4.1 PatternNode

```cpp
enum class OptNodeType {
    Scan, LabelScan, Expand, Filter, Project, Aggregate,
    Sort, Skip, Limit, Distinct, CreateNode, CreateEdge,
    Set, Remove, PathBuild, Unwind, BinaryJoin, LeftJoin,
    SemiJoin, Union
};

struct PatternNode {
    OptNodeType type;
    vector<PatternNode> children; // 空 = 子树通配符（匹配任意子树）
};
```

空 `children` 表示叶子通配符，匹配任意子树。例如 `PatternNode{Filter, {{}}}` 表示匹配 Filter 算子且有一个子节点（子树任意）。

#### 4.2 OptRule 基类

```cpp
class OptRule {
public:
    virtual ~OptRule() = default;
    virtual string name() const = 0;
    virtual PatternNode pattern() const = 0;

    bool topMatch(const GroupExpr& expr) const;  // O(1) 类型匹配
    virtual bool condition(GroupExpr& expr, Memo& memo) const;       // 条件检查
    virtual vector<unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const = 0; // 生成替代
    virtual int promise() const;  // 优先级：0 = 跳过，越高越先执行
};
```

四段式规则接口：

| 阶段 | 方法 | 作用 |
|------|------|------|
| 快速匹配 | `topMatch()` | 比较算子类型，O(1) |
| 条件检查 | `condition()` | 检查 schema、穿透性等前提 |
| 生成替代 | `substitute()` | 构建新的 GroupExpr 列表 |
| 优先级 | `promise()` | 控制规则调度顺序 |

`condition()` 和 `substitute()` 接受非 const `GroupExpr&`，因为规则需要移动算子数据（`BoundExpression` 含 `unique_ptr` 成员，不可拷贝）。

#### 4.3 RuleSet

```cpp
class RuleSet {
public:
    void addRule(unique_ptr<OptRule> rule);
    const vector<unique_ptr<OptRule>>& rules() const;
};
```

注册规则时自动分配 `index()`，与 `GroupExpr::rule_mask` 配合使用。

---

### 五、Task 驱动优化

#### 5.1 五种 Task

```
OGroupTask(GroupId, ContextId)
  → CBO: search_circle 检查
  → case 3 (未优化): 创建 null-plan winner，对 Group 内【每个】逻辑 GroupExpr
    推 OExprTask(explore=false)；last_ flag 给最后压栈的那个（最后弹出，
    它的 ~OExprTask 负责收尾）。Columbia 原版只对 first logical expr 推
    O_EXPR，依赖 transformation rule 合流性——我们的 FilterPushdown 不合流
    （Filter→Expand 后没有任何规则能从其他 expr 到达这个新 Expand），
    所以必须遍历全部，参见第九节 Phase 4 修复说明。
  → case 4 (已优化、新 context): 对所有 physical mexpr 推 OInputsTask
    (尚未实现，目前 case 3 路径覆盖了主要场景)

EGroupTask(GroupId, ContextId)
  → 防 re-entrancy：exploring/explored 标志
  → 对 first logical expr 推 OExprTask(explore=true, last=true)

OExprTask(ExprId, explore)
  → 收集 canFire + topMatch + (explore 时排除 isImplementation) 的规则
  → 按 promise 降序排列
  → 逆序压栈（保证最高 promise 的规则先弹出、先触发，匹配 Columbia
    O_EXPR::perform 的 while(--moves>=0) 压栈顺序）
  → last_ flag 给最低 promise 的那条（最后弹出、最后触发，负责收尾）
  → 对所有 child_groups 推 EGroupTask（explore=true 链路）

ApplyRuleTask(RuleIdx, ExprId, explore)
  → canFire / condition 检查
  → substitute 生成新 GroupExpr（可能多个）
  → dispatch 去重：isPhysical ? findPhysDuplicate : findDuplicate
  → 新 expr 的 rule_mask 初始为 0（Columbia 用 Rule->get_mask() 设置
    subsumption mask；我们尚未引入 subsumption 概念，新 expr 不继承
    source 的已触发规则，避免跨算子类型的误抑制）
  → explore=true → 推 OExprTask(new, explore=true)
  → explore=false → 推 OExprTask(new, explore=false) 或 OInputsTask(physical)
  → last_ 通过 is_first_new 透传给首个新 expr 的后续 task

OInputsTask(ExprId, ContextId)
  → 无状态单次扫描：检查全部输入的 winner
    - 全部 done → 计算总代价 + 局部代价，更新 winner
    - 有输入未就绪 → re-push self + 为每个未就绪且未优化的输入推 OGroupTask
    - 有输入已优化但无 winner → 不可能计划，终止
  → 零 arity（叶子）：直接用 findLocalCost 注册 winner
  → 与 Columbia 多次触发版本（InputNo/PrevInputNo/LocalCost/InputCost[]）
    的取舍：实现更简单，代价是每次重入多 O(arity) 次 winner 查询；图查询
    plan arity 通常 1-2，开销可忽略
```

#### 5.2 优化循环

```cpp
void QueryOptimizer::optimize(BoundLogicalPlan& plan) {
    initRules();
    auto root_gid = memo_.copyIn(plan.root);

    TaskQueue queue;
    queue.push(std::make_unique<OGroupTask>(root_gid));

    while (!queue.empty()) {
        auto task = queue.pop();
        task->perform(memo_, rules_, queue);
    }

    plan.root = memo_.copyOut(root_gid);
}
```

`TaskQueue` 使用 `std::deque` 实现栈式（LIFO）调度，与 Columbia 一致。`OGroupTask` 先处理子 Group（bottom-up），确保每个 Group 被优化时其子 Group 已经完成优化。

#### 5.3 Bottom-up 优化保证

Bottom-up 由 `OInputsTask` 在 costing 阶段驱动，而非 `OGroupTask` 显式递归：

1. `OGroupTask::perform` search_circle 检查后，对 Group 的**每个** logical expr 推 `OExprTask`（last_ flag 给最后一个，让清理逻辑单次触发）
2. `OExprTask` 收集规则后推 `ApplyRuleTask`，对未 explored 的 child group 推 `EGroupTask`
3. 实现 rule 把 logical expr 转成 physical expr 后，`ApplyRuleTask` 推 `OInputsTask`
4. `OInputsTask::perform` 发现某个输入 Group 没有 winner 且未优化时，re-push 自己 + 推 `OGroupTask` 给该输入；栈式调度保证子 Group 的 winner 先算出，再回到父 Group 继续 costing

LIFO 顺序保证了 `Filter → PathBuild → Expand → LabelScan` 这种链式结构中 LabelScan 先被 costing，自底向上累加代价。

---

### 六、FilterPushdown 规则

#### Pattern

```
Filter(LEAF)  — 匹配有一个子节点的 Filter
```

#### 策略：单步下推

每次规则触发将 Filter 向下穿透一层。对于多层可穿透算子，Task 循环会为新生成的 GroupExpr 再次触发规则，直到 Filter 到达不可穿透的算子上方。

#### 可穿透性

| 算子 | 可穿透 | 原因 |
|------|--------|------|
| Expand | ✅\* | 保留已有列，新增边/目标顶点列 |
| VarLenExpand | ✅\* | 保留已有列，新增 dst/path/edge 列 |
| PathBuild | ✅\* | 保留已有列，新增路径列 |
| Filter | ✅ | 不改变 schema |
| Sort / Distinct | ✅ | 不改变 schema |
| Skip / Limit | ❌ | `Filter(Limit)`、`Filter(Skip)` 交换会改变截断/跳过语义 |
| Aggregate | ❌ | 改变 schema |
| Project | ❌ | 可能丢弃所需列 |
| LabelScan / Scan | ❌ | 叶子节点，Filter 停在此上方 |

\* 标记的算子会**引入新变量**（如 Expand 的 `edge`/`dst`、PathBuild 的 `path`）。
对于这些算子，下推条件由 `condition()` 中的"引用-新引入重叠检查"决定：

1. 收集 Filter 谓词中引用的所有列名（`collectColumnNames`）
2. 收集子算子**新引入**的变量名（`introducedVariableNames`）——注意：不是算子输出的全部列，只含算子**自己制造**的列。Expand 输出 n/edge/b，但只引入 edge 和 b（n 是从子算子透传的）
3. 若两者有交集，则**禁止下推**——谓词引用了尚未定义的新变量

**不变量**：Filter 谓词只能引用其输入 chunk 中已存在的列。若引用了算子 O 新引入的变量，推到 O 下方会因列缺失导致悬空引用。

**具体例子**：

查询 `MATCH (n:Person)-->(b) WHERE b.age > 18 RETURN n, b`

- Expand 输入 chunk: `{n}`；输出 chunk: `{n, edge, b}`
- `introducedVariableNames(Expand)` = `{edge, b}`（不含 n，n 是透传的）
- `collectColumnNames(b.age > 18)` = `{b}`
- 交集 `{b} ∩ {edge, b}` = `{b}` ≠ ∅ → **禁止下推**

查询 `MATCH (n:Person)-->(b) WHERE n.age > 18 RETURN n, b`

- `introducedVariableNames(Expand)` = `{edge, b}`
- `collectColumnNames(n.age > 18)` = `{n}`
- 交集 `{n} ∩ {edge, b}` = ∅ → **允许下推**。n 在 Expand 之前就存在，推到 Expand 下方 n 列仍在 chunk 里，谓词不依赖 Expand 的新变量，语义等价。

#### substitute 过程

```
输入:  Filter(ChildOp(X))
输出:  ChildOp(Filter(X))

1. 从原 Filter 移出 predicate
2. 从子 GroupExpr 移出 child_op 和 grandchild_groups
3. 创建新 Group: Filter(predicate) + grandchild_groups
4. 创建新 GroupExpr: ChildOp → [新 Filter Group]
5. 新 GroupExpr 插入原 Group（与原 Filter 等价）
```

#### 示例

```
输入:  Filter → PathBuild → Expand → LabelScan
步骤1: PathBuild → Filter → Expand → LabelScan  (穿透 PathBuild)
步骤2: PathBuild → Expand → Filter → LabelScan  (穿透 Expand)
输出:  PathBuild → Expand → Filter → LabelScan
```

---

### 七、文件结构

```
src/query/optimizer/
├── framework/                # Cascades 搜索核心
│   ├── memo.{hpp,cpp}        # Memo, Group, GroupExpr, Winner
│   ├── task.{hpp,cpp}        # Task/Queue 与各阶段 Task
│   ├── opt_rule.{hpp,cpp}    # OptRule, PatternNode, RuleSet
│   ├── cbo.hpp cost_model.* log_prop.* physical_expr.*
│   └── operator_eq.* operator_hash.* chosen_plan.hpp
├── analysis/                 # 只读分析
│   ├── requirement_collector.*  # VarRequirements (Enricher)
│   └── materialization_req.hpp
├── extraction/               # PE 决策 + slot/表达式 lowering
│   └── projection_extraction.{hpp,cpp}
├── rules/
│   ├── logical/              # FilterPushdown, EdgeUniquenessPushdown
│   └── physical/             # Impl*Rule
└── query_optimizer.{hpp,cpp}  # copyIn → tasks → CBO extract / RBO fallback
```

测试：`tests/test_optimizer.cpp`

---

### 八、扩展方向

| 规则 | 类型 | 描述 |
|------|------|------|
| FilterPushdown | RBO | 已实现——将 Filter 下推到 Scan 附近 |
| ExpandReorder | RBO | 改变模式匹配的展开起点 |
| ProjectionPruning | RBO | 消除无用列 |
| IndexScanSubstitution | Implementation | Filter(LabelScan) → IndexScan |
| EdgeIndexScanSubstitution | Implementation | Filter(Expand) → EdgeIndexScan |
| CostBasedExpandOrder | CBO | 基于统计信息选择最优展开顺序 |

扩展方式：继承 `OptRule`，在 `QueryOptimizer::initRules()` 中注册即可，框架代码无需修改。

CBO 扩展需要增加 `E_GROUP` Task（探索子 Group 的所有等价表达式）和 `O_INPUTS` Task（递归优化物理输入并累计代价），Group 内增加 Winner 结构按物理属性缓存最优物理计划。Task 驱动循环不变，只是注册更多规则、Task 种类更丰富。

---

### 九、Columbia 全面对齐路线图

参考来源：`/home/dodo/code/fuck/columbia/cpp/`（特别是 `tasks.cpp`）。整体目标：让优化器真正做代价敏感的搜索，而不是退化为 RBO。共分四期，每期可独立交付，编译/测试均通过。

#### 已完成

**Phase 1 — 内容感知的哈希与相等性（已完成）**

修复 Columbia `SSP::FindDup` + `OP::operator==` 对应物缺失导致的去重错误。原本 `Memo::computeHash` 仅按 variant 索引 + child_groups 哈希，两个内容不同的同型算子（如不同 `label_ids` 的两个 `BoundLabelScanOp`）会被错误合并，`MATCH (a), (b)` 退化为自连接。

- 新增：`operator_hash.{hpp,cpp}`、`operator_eq.{hpp,cpp}`，覆盖全部 25 种算子与全部表达式变体
- `Memo::computeHash` 改为接收 `const BoundLogicalOperator&`，混入算子内容
- `Memo::findDuplicate(op, child_groups)` 在桶内调用 `equalBoundLogicalOperator` 二次确认
- `copyOut` 改用 `cloneBoundLogicalOperator`（原 `std::move` 在共享子树下会让第二个父节点拿到空 variant）
- 测试：`MemoContentHash_*` 7 例，覆盖相同/不同 label_ids、相同/不同变量、Filter 谓词相等性、共享子树 copyOut

**Phase 2 — CBO 管线（已完成）**

让 CBO 真正跑起来：根 context 构造、O_INPUTS 多次触发、winner-based copyOut。

- `query_optimizer.cpp` — 构造根 `Context{PhysProp{}, Cost::infinity()}`，`OGroupTask` 带 `root_ctx_id`，收尾走 `copyOut(root_gid, PhysProp{})`
- `memo.{hpp,cpp}` — 新增 `copyOut(GroupId, const PhysProp&)`：按 PhysProp 查 winner，命中走 winner.plan，未命中回退 RBO
- `task.cpp` — `OInputsTask::perform` 重写为 Columbia 多次触发模式（`input_no_`/`prev_input_no_`/`input_cost_[]`）；`OGroupTask` 重置 `changed`；`~OExprTask` 检查 `group.changed` 决定是否标记 winner done
- `Group::newWinner` 移除错误的 `changed = true`（代价更新不应触发表达式变更标记）
- 测试：`CBOPlumbingTest.*` 5 例，验证 context 创建、winner 流程、多层 plan、copyOut 回退

**Phase 3 — 代价模型 + 逻辑属性（已完成）**

给 Group 一份 cardinality/schema 估计，给物理算子预定义代价公式。

- 新增 `log_prop.{hpp,cpp}` — `ColumnInfo`（variable/column_index/type_kind/label_ids）+ `LogProp`（cardinality/columns/valid）+ `LogPropDeriver` 访问器，覆盖全部 25 种算子，filter 谓词选择性估计（索引 0.01 / 默认 0.1 / 范围 0.3）
- 新增 `cost_model.{hpp,cpp}` — `PhysicalOpTag` 枚举（20 种）+ `findLocalCost`：Scan=output_card、Filter=input_card、HashJoin=build+probe、NLJoin=left×right、Sort=n·log₂(n)
- `catalog.{hpp,cpp}` — 统计访问器 `setLabelStats`/`setEdgeLabelStats`/`getVertexCount`/`getAvgOutDegree`/`hasIndex`，独立于 `LabelDef` 避免破坏序列化
- `memo.{hpp,cpp}` — Group 新增 `log_prop_`/`log_prop_valid_`/`parents_`，懒推导 `getLogProp()` + 递归失效 `invalidateLogProp()`，`insertExpr`/`mergeGroups` 触发失效
- `query_optimizer.{hpp,cpp}` — `optimize()` 接受可选 `const catalog::Catalog*`
- 测试：`LogPropTest.*` 11 例（cardinality/schema/懒推导/失效传播）+ `CostModelTest.*` 7 例（公式验证）

#### 待实施（Phase 4 — 端到端管线已接通，CBO 物理选择已生效）

##### Phase 4 — 实现规则把物理算子接入 Memo

**当前状态**：基础设施 + 端到端管线全部实现（PhysicalExpr、ChosenPlan、GroupExpr 物理 support、19 个实现规则、Memo hash/equality/copyOut dispatch、`PhysicalPlanner::planChosen`、`query_executor` planChosen 分支），46/46 optimizer 测试通过，384/384 query_executor 测试通过，CBO 选出的物理 plan 已在实际查询执行中生效。

**已完成的改动**：
- 新增 `physical_expr.{hpp,cpp}` — `PhysicalExpr{PhysicalOpTag tag, BoundLogicalOperator source}` + `hashPhysicalExpr`/`equalPhysicalExpr`/`clonePhysicalExpr`
- 新增 `chosen_plan.hpp` — `ChosenPlan{tag, op, children}` 树（header-only）
- 新增 `rules/impl/impl_rules.{hpp,cpp}` — 19 个实现规则：Singleton、CorrelatedSource、Scan、LabelScan、Filter、Project、Expand、VarLenExpand、Sort、Limit、Skip、Distinct、Aggregate、PathBuild、Unwind、BinaryJoin、LeftJoin、SemiJoin、Union。每个 override `isImplementation() → true`，`substitute` 克隆源逻辑算子到 PhysicalExpr
- `memo.{hpp,cpp}` — `GroupExpr` 新增 `is_physical_` + `unique_ptr<PhysicalExpr> phys_op_` + 物理构造函数；`computePhysHash`/`findPhysDuplicate` dispatch；`extractChosen(GroupId, PhysProp)` 递归提取 ChosenPlan；`copyOut` 对物理 winner 用 `physOp().source`
- `task.cpp` — `ApplyRuleTask` dispatch dedup on `isPhysical`；`OInputsTask` 重写为无状态单次扫描（检查所有输入 winner，未就绪则 push O_GROUP + re-push self）
- `query_optimizer.{hpp,cpp}` — `initRules` 注册 19 个 impl 规则 + FilterPushdownRule；`optimize` 调用 `extractChosen` 并返回 `std::unique_ptr<ChosenPlan>`（nullptr = 无 winner；executor 持有，`plan.root` 仍是 RBO 回退树）
- `bound_logical_plan.{hpp,cpp}` — 新增 `unique_ptr<ChosenPlan> chosen` 字段（PIMPL 模式，out-of-line 特殊成员函数）；新增 `bound_logical_plan.cpp` 放析构函数
- `cost_model.{hpp}` — PhysicalOpTag 新增 `Singleton`、`CorrelatedSource`
- `physical_planner.{hpp,cpp}` — 新增 `planChosen(const ChosenPlan&, ...)`：内部 `materializeChosen` 把 ChosenPlan 树克隆为 `BoundLogicalOperator` 树（处理 unary `child` 与 binary `left`/`right`），然后委托 `planBoundOperator` 复用全部算子分派
- `query_executor.cpp` — `optimize` 后优先调用 `planChosen`；失败/`chosen == nullptr` 时回退 `planBound`；planChosen 失败走 `spdlog::warn` 而非中断查询
- `CMakeLists.txt` — 注册 `physical_expr.cpp`、`impl_rules.cpp`、`bound_logical_plan.cpp`

**已修复的关键 bug**：
1. **`OptRule::topMatch` 对叶子 pattern 误判**（`opt_rule.cpp`）：原实现在 pattern 为叶子（无 children）时直接返回 true，导致 `ImplCorrelatedSourceRule`、`ImplSingletonRule` 等叶子规则在任何算子上都能触发，污染 group。改为始终比较 root type
2. **零 arity OInputsTask 代价计算**（`task.cpp`）：原实现用 `Cost(0.0)` 注册 winner，使所有叶子算子免费，扭曲下游比较。改为调用 `findLocalCost(tag, group_lp, {})`，LabelScan cost = cardinality
3. **`OGroupTask` 仅对首个 logical expr 推 O_EXPR**（`task.cpp`）：Columbia 原版只对 first logical expr 推 O_EXPR，依赖 transformation rule 的合流性（任何 expr 出发都能通过规则替代到达等价集合）。但我们的 `FilterPushdownRule` 不合流：Filter → Expand 后，没有任何规则能从其他 expr 到达这个新 Expand。导致 E_GROUP 期间新增的 logical expr 永远收不到 optimize 模式的 O_EXPR，其 ImplRule 不会触发，代价永远算不出。修复：`OGroupTask::perform` 遍历 group 的全部 logical_exprs，对每个推 O_EXPR（last_ flag 给最后一个）。参照 Columbia case (4)（已优化 group 在新 context 下重算时对全部 physical expr 推 O_INPUTS）的写法

**当前 planChosen 设计说明**：因为当前每个 impl rule 与一种逻辑算子 1:1 对应（substitute 把源算子整体克隆到 `PhysicalExpr::source`），ChosenPlan 的 `op` 字段变体类型即决定物理算子分派，无需根据 `tag` 分支。未来引入"一逻辑算子多物理算子"（如 BinaryJoin → HashJoin/NLJoin）时，`planChosen` 内需要按 `tag` dispatch；当前实现把这条路径预留好——`materializeChosen` 只重建结构、不做算子分派，分派仍走 `planBoundOperator` 的 visitor。

**测试覆盖**（`tests/test_optimizer.cpp`，51 例）：
- 原有 39 例全部保留（Memo / FilterPushdown / MemoContentHash / CBOPlumbing / LogProp / CostModel）
- 新增 `ImplRule_*` 3 例：LabelScan/Filter 规则 substitute 产物校验、`topMatch` 拒绝不匹配根类型
- 新增 `ChosenPlan_*` 4 例：单 LabelScan plan、Filter→LabelScan 链、materialize 往返、Filter(Expand(LabelScan)) 三层 plan
- 新增 `FrameworkPropertyTest` 5 例：copyIn/copyOut 结构保持、deep plan 收敛、dedup 不变性、确定性、winner 引用合法性

**后续修复（框架正确性对齐）**：
- `Memo::copyOut(gid, prop)` 子节点递归改用 `copyOut(child_gid, PhysProp{})`（先前是无 prop 版本，命中 winner 后子树会回退 RBO，使 plan.root 与返回的 ChosenPlan 结构不一致）

#### ✅ 已完成（Phase B — Cascades PhysProp + Enforcer 框架）

把 Columbia 的 Enforcer 模式接入 Cascades，让优化器能在代价搜索过程中识别"拓扑形 → 语义形"的属性升级需求并按需插入 Enricher enforcer。这是早期 physical operator 审计中 demand-driven Enricher 设计的优化器侧基础（历史记录见 Git 历史）。

**当前状态**：数据结构、RequirementCollector、O_INPUTS 的物化感知路径、Memo 的 enforcer 插入 API 全部就位。

**CBO standalone 模式未启用**：基于 `PhysicalOpTag` + `insertEnricherEnforcer` 的 CBO 路径已搭建但未激活，实际执行管线走 **RBO 路径**（`PhysicalPlanner::planBound` 中 `dispatchProjectionExtract` 直接构建统一的 `ProjectionExtractPhysicalOp`）。

**关键组件**：
- `materialization_req.hpp` — `MaterializationReq{need_labels, need_props}` + `merge`/`intersect`/`satisfies`
- `requirement_collector.{hpp,cpp}` — 从 BoundExpression/BoundLogicalOperator 树收集物化需求
- `cbo.hpp` — `PhysProp` 新增 `VarRequirements materializations_`，`satisfies(provider, required)` 语义
- `memo.{hpp,cpp}` — `Group::requirements` 自动填充，`getSatisfyingWinner` 选择满足 prop 的最优 winner
- `task.cpp` — `OInputsTask` 物化感知：按 `required_input_mat` ∪ context materializations 选择 child winner

#### 已知 Columbia 框架差距（待办，非正确性 bug）

逐条核对 Columbia `tasks.cpp` / `expr.cpp` / `rules.cpp` 后确认的五项差距，按"是否影响正确性 / 当前规则集是否触发"分级：

| # | 项 | 判定 | 当前影响 | 触发条件 |
|---|-----|------|---------|---------|
| 1 | `copyOut(gid, prop)` 子节点递归不走 winner | **已修复**（正确性 bug） | — | — |
| 2 | `O_GROUP::perform` case 4（已优化 + 新 context 重算）缺失 | 仅剪枝缺失 | 单 context 用法永不触发 | 引入按 PhysProp 需求优化（如 ORDER BY 要求 sorted）时触发 |
| 3 | `O_INPUTS::perform` 上下界收紧缺失 | 仅剪枝缺失 | 性能，不影响正确性 | 总是（搜索空间更大） |
| 4 | `BINDERY` 多 binding 枚举 | 仅覆盖度问题 | 当前规则集 pattern 简单，无漏匹配 | 引入多 join 顺序探索等复杂 transformation rule 时 |
| 5 | Rule subsumption mask 缺失 | 仅剪枝缺失 | 当前规则间无 subsumption 关系 | 引入 Columbia-style join commutativity / associativity 规则群时 |

补 #2-#5 的时机：等真用到对应场景（多 context 优化、复杂 transformation rules）再做，现在补属于 YAGNI。

**算子级推迟项**：sort 强制规则（`OrderBy → Sort` 配合属性传播）、索引选择、真正的 BINDERY 多绑定、替代物理算子（HashJoin/NLJoin 区别于 CrossProduct）。引入替代算子时 `ImplBinaryJoinRule` 需同时发射多个 `PhysicalExpr`、`planChosen` 需按 `tag` 分派。

#### 全面 Columbia 对齐核对（已完成）

逐文件对照 Columbia 源码目录 `/home/dodo/code/fuck/columbia/cpp/` 与本目录，确认框架**正确性层**已完全对齐，剩余差距全部是能力增强而非正确性 bug。

**控制流层（tasks.cpp / rules.cpp / query.cpp / cat.cpp）** — 100% 覆盖 Columbia 五种 Task 与调度规则：
- ✅ PTASKS LIFO 栈 + Last flag 传播
- ✅ O_GROUP search_circle 4 case（memo.cpp:866-906 完整实现 const/winner/first/re-optimize）
- ✅ O_EXPR promise 排序 + 子节点 E_GROUP 派发
- ✅ APPLY_RULE substitute → dedup → explore/optimize 分支派发
- ✅ E_GROUP exploring/explored 去重
- ✅ RULE 基类接口（pattern / top_match / promise / condition / substitute）
- ✅ Catalog 统计接口
- ✅ QUERY 顶层入口流程

**数据结构层（ssp.cpp / group.cpp / mexpr.cpp / expr.cpp / physop.cpp / logop.cpp / cm.cpp / item.cpp）** — 核心骨架完整：
- ✅ SSP ↔ Memo（FindDup / HashTbl / MergeGroups / CopyIn / CopyOut / extractChosen）
- ✅ GROUP 状态机（exploring/explored/optimizing/optimized）+ Winner's circle（额外：parents_ 集合做 LogProp 失效传播）
- ✅ M_EXPR ↔ GroupExpr（rule_mask / child_groups / hash）
- ✅ LOG_PROP ↔ LogProp（cardinality + schema + 列信息）
- ✅ ITEM ↔ operator_hash/operator_eq（内容感知 hash/equality）
- ⚠️ PHYS_PROP — 当前仅 SortOrder（any/asc/desc），Columbia 有 Order × Keys × KeyOrder + InputReqdProp 传播。要 sort-aware CBO 时再补。
- ⚠️ CM — 当前单值 Cost，Columbia 有 CPU/IO/mem 多维常量。要更精确 cost 时再补。
- ⚠️ ITEM::FindLogProp — 表达式级 selectivity 估算缺失，当前用默认常量。要精确 Filter 选择率时再补。

**结论**：优化器框架主体与 Columbia 对齐，但后续核对发现若干正确性差距（Filter 穿透 LIMIT/SKIP、mergeGroups 哈希未重建、ApplyRule Last 收尾缺失、hash/eq 漏字段、多变量 materialization 需求传播与 Enricher 链错误）。这些问题的清单、根因、进度与验证用例统一记录在 Git 历史，本节历史结论以该路线图为准。`wcol.cpp`（Windows GUI）、`supp.cpp`（hash 工具）、`expr.cpp`（EXPR 树节点）属于 Columbia 内部实现细节，已被 eugraph 用 std::unordered_map / BoundLogicalOperator 内嵌树替代，无需对齐。

**测试覆盖**（`tests/test_optimizer.cpp`，61 例）：
- 数据结构 / 行为单元测试 46 例（Memo / FilterPushdown / MemoContentHash / CBOPlumbing / LogProp / CostModel / ImplRule / ChosenPlan）
- `FrameworkPropertyTest` 5 例：copyIn/copyOut 结构保持、deep plan 收敛、dedup 不变性、确定性、winner 引用合法性
- `SearchCircleTest` 4 例：search_circle 4 case（首次/winner 满足/winner 太贵/null winner + 宽松 UB）
- `PatternMatchTest` 3 例：topMatch 仅检查 root、topMatch 忽略 pattern.children、impl rule pattern 形状契约
- `TaskQueueTest` 1 例：LIFO 顺序 + 空 queue 返回 nullptr
- `GroupMergeTest` 2 例：mergeGroups 后 child_groups 引用重路由、logical_exprs 取并集

#### 关键文件

每期都会动的文件：

- `src/query/optimizer/memo.{hpp,cpp}`
- `src/query/optimizer/framework/task.cpp`（Phase 2/4）
- `src/query/optimizer/query_optimizer.cpp`（Phase 2/4）
- `src/query/optimizer/framework/cbo.hpp`（Phase 3）
- `src/query/physical_plan/planner/physical_planner.cpp`（Phase 4）

#### 复用现有代码

- `cloneBoundLogicalOperator`（`memo.cpp:341-543`）—— 哈希/相等性/LogProp 访客的字段清单蓝本
- `cloneBoundExpression`（`memo.cpp:557+`）—— 表达式对应物
- `PhysicalPlanner::planBound`（`physical_planner.cpp:555`）—— 实现规则族参考
- `OptRule::isImplementation()`（`opt_rule.hpp:85`）—— 已声明，实现规则 override 为 `true`

#### 验证策略

每期完成后：

1. `cmake --build build -j$(nproc)`
2. `ctest --test-dir build -j4 -E tck_tests`（全量单元测试，目前 700 例）
3. 新增单元测试按期归类加入 `tests/test_optimizer.cpp`
4. Phase 4 额外跑端到端冒烟：小计划优化 → `ChosenPlan` 由 `PhysicalPlanner` 消费 → `query_executor_tests` 跑同一条 query → 结果与 RBO 路径一致


## Optimizer 架构与 Columbia 迁移

> 状态：当前（框架契约）。最后核验：2026-12-13，main `07c82af9`。
> 本文记录 layer contract、目录布局与 Columbia 迁移缺口；详细规则框架见
> 详见本文“Optimizer 架构与 Columbia 迁移”一节。

### 1. Layer contract

| Layer | Responsibility | Must not do |
|---|---|---|
| Binder | AST → logical operators; names/scopes/types; collect semantic references | choose filter placement, scan property lists, join order |
| analysis/ | read-only plan/expression analysis | mutate plans |
| normalization/ | pre-memo invariants/annotations (join conditions, correlated-probe strategy, join safety) | produce Cascades alternatives or use cost |
| rules/ | equivalent-plan alternatives (Columbia `RULE`) | mutate the source expression |
| framework/ | memo, tasks, rule matching, CBO, cost/log properties | know query semantics |
| extraction/ | PE demand, slot allocation, expression lowering | be a transformation rule |
| physical planner | physical operators, access paths, PE dispatch | re-run logical optimization |

The binder now emits one global `__edge_unique` predicate. The optimizer rule
`EdgeUniquenessPushdownRule` recognises a fixed-length Expand chain and
produces the per-hop prefix alternative. It skips filters whose
`BoundFilterOp::uniqueness_scope` is `CorrelatedSubplan` (the right side of a
`PatternComprehensionApply`): there the global filter is cheaper and prefix
placement can disturb property-enforcer placement (complex-14 is the
regression case). The scope is logical-operator metadata, not Memo context, so
clone/equality/hash include it and the Memo remains context-free.

Property demand is modelled as a Cascades **required physical property**:
`QueryOptimizer` derives `VarRequirements` from the logical plan, puts them
in the root `PhysProp`, and lets `OInputsTask` insert `VertexPropertyExtract` /
`EdgePropertyExtract` / `PathPropertyExtract` enforcers. `materializeChosen`
folds the enforcer's `enrich_output` into the topology source's
`label_prop_ids` / `edge_prop_ids`, which the physical planner then consumes.
The former projection-pushdown pass is removed. The RBO fallback derives
property reads from expressions during projection extraction; the CBO path uses
`PhysProp`/Enforcer.

### 2. Directory layout

See [src/query/optimizer/README.md](../../../../src/query/optimizer/README.md).

- `framework/` — memo/tasks/rules/CBO.
- `analysis/` — `requirement_collector` + materialization model；`index_condition`
  （可索引条件/range 合并）、`property_demand`、`plan_analysis`、`plan_refs`
  （PlanRefIndex / 引用计数）、`slot_refs`（slot 引用遍历）、`endpoint_hoist`
  （只读事实：pattern comprehension 端点谓词可提升为 driving UNWIND 之上的一对列；
  不发 slot、不改计划）。
- `extraction/` — 按职责拆分为：`plan_data.hpp`（纯数据契约）、`slot_resolution`
  （SlotResolver/canonical slot/alias map/名字提取）、`requirement_normalization`
  （requirements 收集前的需求 shaping：`normalize*Refs`）、`requirement_collection`
  （per-slot demand、source types、topology-only guard）、`pe_plan_builder`
  （PE 列计划 + internal PE slot 分配）、`endpoint_hoist_plan`（endpoint-id hoist 的
  internal slot 分配 + 列计划）、`materialization_boundary`
  （pre-LIMIT/deferred 与逐节点边界）、`slot_representation`
  （slot → 运行期 `BoundType`）。依赖方向：data ← resolution ←
  {requirement_normalization, requirement_collection, materialization_boundary} ←
  pe_plan_builder；analysis/explain 只依赖 `plan_data.hpp`。
- `lowering/` — `slot_lowering.{hpp,cpp}`：`lowerAliasPassthrough` /
  `lowerColumnIndices`；`endpoint_hoist_lowering`：消费 extraction 的
  `EndpointHoistPlan`（driving UNWIND 上加 Project、补 correlation/pattern source、
  改写端点谓词；slot 在 extraction 分配）；只做机械改写，不产生候选、不比成本；
  `physical_plan/planner` 调用它，optimizer 不依赖它。
- `normalization/` — `NormalizationPipeline`：`JoinConditionNormalization`、
  `JoinSafetyNormalization`、`AnnotateCorrelatedEndpointProbeNormalization`、
  `AnnotateEndpointProbeNormalization`（endpoint-probe 语义事实）；
  这些是 memo 前的不变量/标注，不参与 alternative 搜索。
  **契约**：`JoinConditionNormalization` 只做语义规范化——把 Filter 下 Cross/Inner join 的
  等值谓词挂到 `join_conditions` 并保留 Filter 残差，**不选择 join 算法、不比较成本**；
  `join_conditions` 是 CBO 的事实输入，算法/tag 由 Impl 规则产出、由成本模型选 winner。
  **策略属性**：会改变执行策略但依赖运行期数据的标志（`build_left`、`batch_shortest_path`）
  是 `PhysicalExpr`/`ChosenPlan` 属性，由 Impl 规则产出、lowering 只转发；logical operator
  不再携带策略字段（P3 把 `batch_shortest_path` 从 `BoundVarLenExpandOp` 移出）。
  **join key**：`join_conditions` 就是 key descriptor（EQ 语义 + 两侧表达式）；Impl 规则先校验
  形状，lowering 只按 child layout 解析列，不做“列 → label/property”反解（E1）。
- `rules/logical/` — `FilterPushdown`、`EdgeUniquenessPushdown`、`PathCountFusion`、
  `JoinCommute`、`JoinAssociate`、`GenerateIndexScan`、`GenerateIndexJoin`、
  `GenerateIndexProbe`、`ResolveIndexProbe`、`PruneExpandEdgeLabels`、
  `PruneVarlenOrFilters`、`PatternComprehensionSharedPrefix`（stacked pattern
  comprehension 的共享前缀 fork 候选，纯结构等价 + CBO 选择）；不包含按 LDBC
  label/关系名特判的规则。
- `rules/physical/` — implementation rules.
- `post_cbo/` — removed (2026-11-28, P4): the shared-anchor fork rewrite it
  contained. **Correction (2026-11-30)**: the “0 ms” A/B was measured on an
  already-degraded build (781 vs 784 ms); the same-machine comparison now shows
  c14 586.7 → 863.1 ms (1.47×, [Issue #338](https://github.com/IronsDu/eugraph/issues/338)).
  The rule-based replacement landed 2026-12-02
  (`PatternComprehensionSharedPrefixRule` + `PhysicalOpTag::PatternComprehensionFork`);
  the post-CBO rewrite stays deleted.

### 3. Columbia mapping and gaps

Implemented:

- `Memo` / `Group` / `GroupExpr` / `Winner` / `Context`;
- rule matching (`OptRule::pattern/condition/substitute`), rule masks, task
  queue with exploration/optimization phases;
- `LogProp`, `CostModel`, physical properties, materialization Enrichers;
- logical→physical implementation rules;
- CBO chosen-plan extraction with RBO fallback.

Deliberately not yet implemented (framework supports adding them):

- general join-order enumeration/reordering rules；
- 通用 HashJoin 只覆盖可落到已有列的等值 join（Filter+CrossProduct）；构建侧是 CBO
  候选属性（`build_left`），成本含预算可行性（超过 `EUGRAPH_HASH_JOIN_MAX_BUILD_ROWS`
  或估计为 0 → 不可行，由 CrossProduct 兜底）；运行期算子仍有硬上限；lowering 解析
  失败已改为 fail-fast（不再静默回退）；
- general projection/column-pruning rules (projection pushdown is currently a
  deterministic pass, not a memo rule);
- aggregate/distinct pushdown rules;
- ~~full CBO for every full-object Enricher~~（2026-11-29 已解决：`need_entire` 只在
  查询输出链声明，中间 `WITH` 转发按 VertexRef 传递；CBO 路径不再需要“整对象 Enricher
  → RBO”回退，c4 1143 → 42 ms）。

Known framework debt:

1. Two requirement models (`VarRequirements` for logical Enrichers and
   `PlanRequirements` for PE) traverse expressions separately. They have
   different output contracts, so they are kept in `analysis/` and
   `extraction/` rather than merged; sharing the AST walk is a future cleanup.
2. R12-1 moved the extraction data contracts to `plan_data.hpp`; R12-2 split
   requirement collection, PE plan building, materialization boundaries and
   slot resolution into their own units; R12-3 moved expression lowering to
   `query/lowering` (planner no longer depends on extraction lowering). The
   remaining extraction unit is `requirement_collection` (demand facts), which
   is intentionally separate from `analysis/requirement_collector`.
3. Mandatory normalizations are now separated into `normalization/` rather than
   being hidden as rules. `OptRule::substitute` still cannot rewrite nested
   child-group metadata; extending Memo with a child-group normalization API
   would let `JoinConditionNormalization` become a true rule if desired.
4. RuleSet registration is explicit in `initRules`; `QueryOptimizer::addRule`
   is the extension hook for experiments (one optimizer instance per query).

### 4. Verification

- `query_executor_tests`: focused uniqueness/property tests pass;
  full suite must be rerun after the layout/rule change.
- TCK `Match7`/`Match8` and LDBC result/benchmark checks are required before
  merging.
