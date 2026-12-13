# Extraction expression lowering 落点设计（R12-3）

> 状态：2026-12-02 **已评审并落地**：方案 B（`src/query/lowering/`）已实施；
> `normalize*` 依职责留在 extraction；Q2 宽度作为后续独立 PR（待办）。R12-1/R12-2 已完成；
> 本文只决定 `slot_lowering` 移出 `optimizer/extraction` 后的落点与职责划分，**不改代码**。
> 关联：[optimizer-next-steps.md](../../../query/engine/optimizer/optimizer-next-steps.md) §3.1 R12-3、
> [module-responsibilities.md](../../../query/engine/module-responsibilities.md) §2.1、
> [projection-extract-design.md](../../../query/engine/operators/projection-extract-design.md)。

## 1. 目标与非目标

目标：

- `physical_plan/planner` 不再调用 `optimizer::lowerXXX`（验收：planner 不依赖 extraction lowering）；
- expression lowering 从 optimizer 移出，optimizer 只保留“决定 PE 列/边界”的事实与计划；
- 落点单一、依赖方向可画出来、没有循环。

非目标（本阶段不做）：

- 不改 lowering 的行为、调用顺序、输出列；
- 不改 slot ownership / EXPLAIN 语义；
- Q2 `__fwd_*` 宽度收敛作为后续独立 PR（见 §6）。

## 2. 现状

R12-2 时的 `src/query/optimizer/extraction/slot_lowering.{hpp,cpp}`（已按本设计移出）包含：

| 函数 | 输入 | 副作用 | 调用点 |
|---|---|---|---|
| `lowerEdgeUniquenessRefs` | `NameSlotMap` | 把 `__edge_unique` 的 EDGE 实参改成 EDGE_KEY 源槽 | `PhysicalPlanner::planBound/planChosen` phase 0，**requirements 收集之前** |
| `lowerPredicateRefs` | `NameSlotMap` | 把 `x IN list` 的实体操作数改成 VertexRef/EdgeKey 源槽 | 同上 |
| `lowerAliasPassthrough` | `PEPlans`、`NameSlotMap`、`AliasSlotMap` | 给 Project 追加 `__fwd_*` 内部列，写 `ProjectionCarriers` | phase 3，**buildExtractionPlans 之后、lowerColumnIndices 之前** |
| `lowerColumnIndices` | `PEPlans`、`SlotResolver` | 把 `BoundPropertyRef` / 实体 ref 改写成 PE slot 的 `BoundColumnRef` | phase 4，**computeMaterializationBoundaries 之前** |
| `describeBoundExpression` | `BoundExpression` | 仅格式化（`EUGRAPH_PRED_DEBUG` dump） | `planBound` 调试分支 |

调用序列（两条路径相同）：

```text
lowerEdgeUniquenessRefs / lowerPredicateRefs   ← 需求收集前，减少 whole-object demand
collectAliasSlotMap → collectPlanRequirements → buildExtractionPlans
lowerAliasPassthrough                          ← 追加 alias 转发列
lowerColumnIndices                             ← 表达式改写为 PE slot
computeMaterializationBoundaries               ← 需要 alias-resolved refs，仍在 lowering 之后
planBoundOperator / compileOperatorTree
```

问题：

- lowering 在 `optimizer/extraction`，但由 physical planner 调用；`planner 不依赖 extraction lowering` 的验收无法成立；
- `slot_lowering.cpp` 的依赖混合了“需求 shaping”（不需要 PEPlans）与“PE slot 改写”（需要 PEPlans），职责不同却共用一个文件；
- 若直接整体搬到 physical，`lowerEdgeUniquenessRefs/lowerPredicateRefs` 会变成“physical 在需求收集前改逻辑树”，与 physical 只消费 descriptor 的边界冲突。

## 3. 职责划分（决定）

先按“这个改写会不会改变 PE 需求/计划”切，而不是按文件切：

1. **需求 shaping（决定留在 optimizer/extraction）**
   - `lowerEdgeUniquenessRefs` / `lowerPredicateRefs` 在 requirements 收集前把引用降为 topology 形式，
     目的是避免无谓的 `need_whole_vertex/edge`；它们不读 PEPlans、不分配 slot，改变的是“物化需求”。
   - 归属：`optimizer/extraction/requirement_normalization.{hpp,cpp}`（从 `slot_lowering` 拆出），
     函数改名为 `normalizeEdgeUniquenessRefs` / `normalizePredicateRefs`，避免与 lowering 混淆。
   - 这样 R12-3 只移动真正的 lowering，不把“需求决策”赶到 physical。

2. **PE slot lowering（决定移出 optimizer）**
   - `lowerAliasPassthrough` / `lowerColumnIndices`：输入是已经决定好的 `PEPlans`/alias map，
     输出是可直接实例化的 bound tree；不改变候选/成本/边界，属于机械 lowering。
   - 迁移目标见 §4。

3. **诊断格式化（决定移出 lowering）**
   - `describeBoundExpression` 只服务 `EUGRAPH_PRED_DEBUG` 的 physical planner dump；
     建议放到 `physical_plan/planner/bound_expression_debug.{hpp,cpp}`，不占 lowering 模块职责。

## 4. 落点方案对比

### 方案 A：`src/query/physical_plan/lowering/`

- 优点：不新增顶层模块；physical planner 直接调用，调用顺序不变。
- 缺点：
  - physical 的职责是 “ChosenPlan/descriptor → PhysicalOperator（schema/layout/表达式编译）”；
    本 lowering 改写的是 **bound logical tree**，不是物理算子，容易让 physical 再次承担“改逻辑树”；
  - physical_plan 已经很大，再加一个 lowering 子层，边界更模糊；
  - “planner 不依赖 extraction lowering”只是换成“planner 依赖 physical lowering”，问题被藏进同一模块。

### 方案 B（采用，2026-12-02）：新建 `src/query/lowering/`

```text
src/query/lowering/
  slot_lowering.{hpp,cpp}      # lowerAliasPassthrough / lowerColumnIndices
  （可选）README.md
src/query/optimizer/extraction/
  requirement_normalization.{hpp,cpp}   # lowerEdgeUniquenessRefs / lowerPredicateRefs
  ...（plan_data/slot_resolution/requirements/pe_plan_builder/materialization_boundary 不变）
src/query/physical_plan/planner/
  bound_expression_debug.{hpp,cpp}      # describeBoundExpression
```

- 优点：
  - 层名即职责：optimizer 决定，lowering 机械改写，physical 实例化；
  - `planner 不依赖 extraction lowering` 可以直接 grep 证明（planner include `query/lowering/`，不再 include extraction 的 lowering 头）；
  - 后续 Q2 宽度与 R12-3 的其他 lowering 收敛有明确归属，不会继续堆在 extraction。
- 缺点/成本：新增一个模块目录与 CMake 源；`lowering` 仍依赖 extraction 的数据契约（`plan_data`、`slot_resolution`、`plan_walk`），
  这是“lowering → optimizer 数据”的只读依赖，方向可接受（physical 也这样依赖 extraction 数据）。

### 方案 C：留在 `optimizer/extraction`，仅改名/加注释

- 不满足 R12-3 的“移出 optimizer”验收；`planner 不依赖 extraction lowering` 仍不成立。否决。

## 5. 目标依赖图

```text
optimizer/extraction/plan_data.hpp
optimizer/extraction/slot_resolution.hpp
optimizer/extraction/plan_walk.hpp
        ↑（只读数据/遍历契约）
query/lowering/slot_lowering.{hpp,cpp}
        ↑
physical_plan/planner/physical_planner.cpp

optimizer/extraction/requirement_normalization.{hpp,cpp}  ← 仍在 requirements 之前调用
physical_plan/planner/bound_expression_debug.{hpp,cpp}     ← 仅调试 dump
```

约束：

- `query/lowering` 不 include `physical_plan/`，也不 include `optimizer/rules|framework`；
- `optimizer/` 不 include `query/lowering`；
- `physical_plan/planner` 允许 include `query/lowering` 与 extraction 的数据/需求头。

## 6. Q2 宽度（后续独立 PR）

现状：`lowerAliasPassthroughOp` 对每个转发实体的每个 PE 派生列都追加 `__fwd_<alias>_<kind>`；
当 Project 已有显式 item（如 `message.id AS postOrCommentId`）时，该转发列与显式列重复，
Q2 的 EXPLAIN/物理布局因此变宽（Q2 本身 1.7ms，不是性能问题）。

收敛方向（只做可证明等价）：

1. 先复现：在 `EUGRAPH_PLAN_DEBUG`/EXPLAIN verbose 下抓到 Q2 的 `__fwd_message_*` 与显式列的对应关系；
2. 跳过已被显式 `ProjectItem` 覆盖的 PE 列：在 `lowerAliasPassthroughOp` 追加前，
   检查该 Project 是否已有 item 的表达式解析到同一个 PE prop slot；
3. 若显式 item 的输出槽能作为下游 carrier，则复用（`ProjectionCarriers` 已承载该映射）；
   不能证明等价时保持现状（不做冒险的 object 化）；
4. 验收：Q2 仍 3 行、1.7ms 量级；EXPLAIN 宽度下降；29 条 EXPLAIN + 结果 0 diff。

## 7. 迁移步骤（行为不变）

1. **本次机械迁移（已完成，本 PR）**：
   - 新建 `query/lowering/slot_lowering.{hpp,cpp}`（namespace `eugraph::lowering`），搬 `lowerAliasPassthrough`/`lowerColumnIndices` 及其内部 helper；
   - `requirement_normalization.{hpp,cpp}` 承接 `lowerEdgeUniquenessRefs`/`lowerPredicateRefs`
     并改名为 `normalizeEdgeUniquenessRefs`/`normalizePredicateRefs`（留在 extraction，namespace 不变）；
   - `bound_expression_debug.{hpp,cpp}` 承接 `describeBoundExpression`；
   - 更新 `physical_planner.{hpp,cpp}`、CMake、测试 include；删除旧 `slot_lowering`；
   - 不改变任何函数体与调用顺序。
2. **后续 Q2 宽度（待办）**：按 §6 单独实现、单独验证。

## 8. 验收（本次迁移）

- `optimizer_tests` / `query_executor_tests` / `ctest --preset release -E 'tck_tests|bolt_|web_console'` 与当前 main 同数全绿；
- 29 条 LDBC interactive EXPLAIN 逐字 0 diff；
- `grep -rn "lowerAliasPassthrough\|lowerColumnIndices" src/query/physical_plan/planner` 只指向 `query/lowering/`；
- `grep -rn "lower[A-Z]" src/query/optimizer/extraction` 不再命中 lowering（需求 shaping 已改名为 `normalize*`）；
- `optimizer/` 不再包含 lowering 实现；
- `./scripts/check-format.sh` 通过，无新增编译警告。

## 9. 风险与回退

- 风险：include/namespace 迁移的机械错误；测试 include 遗漏；`plan_walk` 仍由 extraction 提供，
  但它是两阶段共享的遍历契约，不视为反向依赖。
- 回退：单个 PR revert 即可（无数据/格式迁移，行为不变）。
- 兼容性：内部模块调整，无外部 API/Bolt/KV/Thrift 影响。

## 10. 决策记录（2026-12-02）

1. **落点：方案 B**（新建 `src/query/lowering/`）。理由：层名即职责，planner 不再依赖 extraction lowering，
   physical 不改写逻辑树。
2. **`lowerEdgeUniquenessRefs` / `lowerPredicateRefs` 留在 extraction**，迁入 `requirement_normalization`，
   改名 `normalizeEdgeUniquenessRefs` / `normalizePredicateRefs`。依据职责：它们在 requirements 收集前改变
   物化需求，不消费 PEPlans、不分配 slot，属于 extraction 的需求 shaping，不是 physical lowering。
3. **Q2 宽度独立后续 PR**；本 PR 只做机械迁移（行为不变）。
