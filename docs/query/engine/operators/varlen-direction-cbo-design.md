# VLE 方向/锚点的 Cascades 规则化

> 状态：2026-12-13，PR #370 已合并；Phase 1（基础）已实现；
> Phase 2（OR 谓词拆分组合）、Phase 3（path/edge 反转、统计）另开。
> 相关：[optimizer-next-steps.md](../optimizer/optimizer-next-steps.md) §3 R1、
> [physical-planner-residue-audit.md](../../../archive/query/engine/physical-planner-residue-audit.md) §2.4、
> [known-defects-todo.md](../../known-defects-todo.md) §13、
> [shadowed-name-slot-identity-design.md](../optimizer/shadowed-name-slot-identity-design.md)。

## 1. 问题

"从哪一端开始走可变长路径"是**访问路径选择**，不是逻辑语义，也不是 lowering 细节。
当前实现处在一个尴尬位置：

- binder 把方向写进 `BoundVarLenExpandOp.direction`；
- 2026-09 的 physical lowering 曾把 VLE 反向重写、直接替换整棵子树，丢掉了已经下推的
  源侧谓词（short-6 从 1 行变 3,055,774 行，c9 从 1.7s 变 25.7s），该重写已删除；
- c12 由 `SplitVarlenOrByIndexRule` 这条宏规则救回：它自己拼 `UnionAll`、自己选索引、
  自己用 `cost_cardinality_hint` 造成本。它能跑，但**不可组合**：
  - 不能和 join 顺序、allow-set 剪枝、前缀/range probe 等规则组合；
  - `logical_exprs.size() == 1` 的单表达式门禁很脆弱；
  - 成本是规则局部约定，LogProp 看不到选择性；
  - 反向分支必须再套一个 `Project` 还原列序，而 `Project` 的 local cost 是整份输出
    基数，纯方向候选在 CBO 里**永远不划算**（不是方向贵，是 Project 替方向买单）。

结论：需要把"方向 + 锚点"作为一等的 Cascades 决策：逻辑等价候选、descriptor、统一
LogProp 成本、physical 只 lowering。

## 2. 不变量

| # | 不变量 | 说明 |
|---|---|---|
| I1 | 无 path/edge 输出时，VLE 结果多重集与遍历方向无关 | 每条路径反转得到双射；因此同一 group 内 forward/reverse 候选的 `LogProp.cardinality` 必须相同，否则 group 共享 LogProp 的成本会互相污染 |
| I2 | 逻辑输出 schema 固定为 binder 列序 `[src, dst, ...]` | 方向只决定 child 提供哪一端、新引入哪一端；父算子的列引用不因方向改变 |
| I3 | 方向/锚点是 optimizer descriptor，physical 只按 descriptor lowering | `anchor_at_destination` 由规则设置；physical 不重新判断方向，也不替换子树 |
| I4 | 反向候选只能替换"无源侧谓词/索引的 plain 单 label LabelScan" | 源侧谓词/索引留在 VLE 之上或原 child 中，结构上杜绝 short-6 丢谓词 |
| I5 | 谓词不丢 | Phase 1 的构造保留完整父 `Filter`（即使 anchor child 已消费同一谓词）；不靠"谓词被消费"来省 Filter |

Phase 1 不覆盖：`path_variable`、`edge_variable`、`prev_edge_var`、`bound_edge_list`、
`shortestPath` / `allShortestPaths`。这些一律不产候选，forward 计划逐字不变。

## 3. 设计

### 3.1 descriptor

`BoundVarLenExpandOp` 增加一个 optimizer-owned 字段（参与 clone/eq/hash）：

```cpp
/// true: 该表达式描述同一 pattern 的"反向遍历"——规则交换 src/dst 变量与 slot，
/// direction 写反向后的遍历方向。因此 src_variable 是锚点（pattern destination，
/// 由 child 绑定），dst_variable 是到达端（pattern source）；dst_label_ids 是到达端
/// label 过滤。逻辑输出仍是 binder 列序（physical 输出 [reached, anchor]）。
/// 由 GenerateVarLenDestination* 规则设置，physical 只读；forward 候选恒为 false。
bool anchor_at_destination = false;
```

- 反向候选的 `src_variable`/`dst_variable` **是遍历语义**：src = 锚点、dst = 到达端；
  这与既有 `FilterPushdown` 等规则"child 绑定 src、dst 是新引入列"的假设一致，
  因此源侧谓词不会被错误下推到锚点子树（short-6 类问题的结构防线）。
- `dst_label_ids` 在反向候选里是**到达端**（pattern source）的 label；锚点 label 由
  child 的 label scan / index scan 约束。
- `src_column_index`/`dst_column_index` 保留 binder 值作为元数据；输出列序由
  physical lowering 按 binder schema 构造（[reached, anchor]），不依赖这两个字段，
  避免 join 右侧的列偏移 remap 与交换索引冲突。

### 3.2 成本模型（方向无关 + 锚点比例）

目标：forward 估计**逐字不变**，反向与 forward 共享同一份"总路径数"，只在锚点
选择性上缩放；不需要规则自带 hint、不需要 in-degree 统计。

```text
E_paths = |pattern_src_label| × Σ_h avgdeg^h        // 沿用现有公式，h 上限 4
output  = E_paths × (input.card / |anchor_label|)   // anchor = child 提供的那一端
```

- forward：`|pattern_src| = |anchor| = child 的 label 数`，化简即
  `input.card × Σ avgdeg^h`，与今天逐字一致；
- 反向、整表 anchor：`input.card = |dst label|` → `output = E_paths`，与 forward 相同；
- 反向、index probe anchor：`input.card = probe rows` → `output = E_paths × 选择率`；
- `avgdeg` 取 `catalog.getAvgOutDegree(edge_label)`（pattern 方向的每源平均度）；
  缺失时用 `Σ edge_count / |pattern_src_label|`；再缺省 `kDefaultAvgOutDegree`。
  反向不需要 in-degree：总路径数方向无关，缩放只乘锚点比例。

实现：把 `deriveVarLenExpand` 与 `deriveCandidateCardinality` 里两份 VLE 估计合并为
`LogPropDeriver::estimateVarLenRows(op, input_card)`；`cost_cardinality_hint` 仍优先
（兼容既有 OR split 候选），但新规则不再设置 hint。

VLE 的 local cost 保持 `output` 不变：方向差异全部由 anchor child 的访问路径成本体现
（小锚点端更便宜）。`input.card` 启动项留到 Phase 3，用同机 A/B 决定，不先拍常数。

### 3.3 规则集（小组件，可组合）

| 规则 | 层级 | 产出 | 不做什么 |
|---|---|---|---|
| `GenerateVarLenDestinationAnchor` | exploration，VLE group | `VLE(anchor_at_destination=true, child=LabelScan(dst label))`，输出列序不变 | 不选索引、不算成本、不碰父谓词；对 `anchor_at_destination=true` 的表达式不再产出（防递归） |
| `GenerateVarLenDestinationProbe` | exploration，Filter group | `Filter(原谓词) → VLE(anchor_at_destination=true) ← 新 group [Filter(dst 侧可下推谓词) → LabelScan(dst)]` | 索引/前缀/range 由既有 `GenerateIndexScanRule` 在 anchor group 内独立选择；父 Filter 完整保留（I5） |
| `ImplVarLenExpand` | 实现 | 按 descriptor 产出物理候选 | 不判断方向 |
| `SplitVarlenOrByIndex` | Phase 1 保留 | OR 专用 union 候选 | 单表达式门禁改为"定位唯一 forward VLE"；Phase 2 重组 |
| `PruneVarlenOrFilters` | 保留 | allow-set 剪枝候选 | 同上 |

组合性：

- anchor child 是一个**普通 group**：label scan、index scan、prefix/range probe、
  Filter 都在里面长出来；方向规则只做等价重写 + descriptor；
- access-path 规则（`GenerateIndexScanRule` / `ResolveIndexProbeRule`）不需要知道 VLE
  的存在；
- 新候选与 forward 候选同属一个 VLE group，CBO 按 child 访问路径成本比较；
- 与 join 顺序、allow-set 剪枝、TopN 等规则互不影响：它们仍作用在自己的 group。

### 3.4 physical lowering

`plan_expand_operators.cpp` 的 VLE 分支新增 anchored 路径：

- 要求 child schema 恰好是 `[src_variable]`（单锚点列，反向候选的 src 就是 pattern
  destination），否则 fail-fast；
- 输出 schema 按 binder 列序 `[dst_variable, src_variable]` = `[reached(pattern src),
  anchor(pattern dst)]`（Phase 1 无 path/edge），layout 按 binder slot 发布；
- 遍历方向直接用 descriptor 的 `direction`（规则已写入反向后的值），physical 不再反转；
- 到达端 label 过滤用 `dst_label_ids`（反向候选里它就是 pattern source label）；
- `VarLenExpandPhysicalOp` 增加 `anchored_output` 参数：现有装配是
  `[child..., reached]`，anchored 模式按 `[reached, child(anchor)]` 写两列；0-hop 恒等
  路径两边都写 anchor 自身。路径/edge 列在 Phase 1 不出现。

EXPLAIN 显示 `VarLenExpand(src=<pattern dst>, dst=<pattern src>, direction=<反向>,
dstLabels=[<pattern src label>], anchor=dst)`，形状即反向标记；父算子的列引用不变。

### 3.5 可观测性 / 回退

- `EUGRAPH_VLE_REVERSE_OFF=1`：同二进制关闭两个方向候选（`condition()` 读取，A/B 用）；
- EXPLAIN：`anchor=dst` + 反转 direction + anchor child 的 `IndexScan/LabelScan`；
- `EUGRAPH_CBO_TRACE=1`：两个候选的 out_card/local/total 可见；
- 候选不选 / 开关关闭时，计划与 main 逐字一致；写计划与 RBO 路径不注入候选
  （`memo.commuteSafe()` 守卫）。读查询若 CBO 没有 winner、退回 RBO，可能选中同一
  group 内的等价反向候选——它同样可执行、结果一致（见 §8 验证）。

## 4. 边界与拒绝条件

两个规则共享同一份 eligibility（`optimizer/analysis/varlen_direction.*`）：

- VLE 的 child group 只有 1 个表达式，且是 **plain 单 label LabelScan**
  （`!index_scan && !index_scan_values && index_id == 0 && index_prop_ids.empty()`）；
- `dst_label_ids.size() == 1`、`!dst_label_missing`；
- `edge_variable` / `path_variable` / `prev_edge_var` 为空、`!bound_edge_list`、
  `!path_handled_by_varlen`；
- `!shortest_path && !all_shortest_paths`；
- `src_variable != dst_variable`，`src_slot_id` / `dst_slot_id` 有效；
- `src_filter_index_id == 0 && dst_filter_index_id == 0`（allow-set 语义不参与）；
- `cost_cardinality_hint < 0`（avoid 与既有 hinted 候选混用）；
- `memo.commuteSafe()`（写计划/共享锚点 comprehension 走 RBO，不注入候选）。

Probe 规则额外要求：Filter 的 top-level AND 合取中至少有一个
`dst.prop <op> literal`（可反向书写），把可下推的 dst 侧合取**重建**成 anchor child 的
`Filter`（ColumnRef 指向 anchor 的本地 0 列，slot 身份不变），父 Filter 保留原谓词。

## 5. 分阶段

| 阶段 | 内容 | 验收 |
|---|---|---|
| **Phase 1（本 PR）** | I1 成本估计、descriptor、canonical 输出、两个 exploration 规则、gate 修正、env、单测/执行器测试、文档 | 21 条 LDBC EXPLAIN 逐字不变（新候选未胜出时）；c12 warm 145–150 ms 不变、4 行；`mon_fwd` 型查询 252→≤70 ms；`all_fwd` 方向 A/B；short-6 1 行；边界全部不产候选；`EUGRAPH_VLE_REVERSE_OFF` 回原计划 |
| **Phase 2** | OR split → 通用谓词拆分规则（`UnionAll(Filter(src 侧), Filter(dst 侧 + NULL 语义 residual))`），每个分支由 Phase 1 规则优化；退役 OR split 的硬编码 branch 与 hint | c12 计划由通用规则组合产生；21 条 A/B 无回退；EXPLAIN 无反向 Project |
| **Phase 3** | path/edge 反转（`reverse_output` descriptor）、shortestPath、join/correlated 锚点、`input.card` 启动项、P3 统计/直方图 | 每项独立 A/B + semantic 对照 |

## 6. 影响面 / 兼容性 / 回滚

- **外部兼容面**：不触碰 Bolt / KV 编码 / grammar / TCK 基线；Cypher 语义不变（I1）；
- **计划面**：forward 的 LogProp 与 local cost 数学上不变；新增候选只影响满足
  eligibility 的 VLE（源侧 plain label scan、目的端单 label），以 21 条 LDBC + 29 条
  EXPLAIN 逐字 diff 验证；
- **跨层字段**：`anchor_at_destination` 必须同步 `cloneBoundLogicalOperator`、
  `operator_eq/hash`、requirements/PE、lowering、explain，并加 clone 回归
  （AGENTS §5.3）；
- **回滚**：`EUGRAPH_VLE_REVERSE_OFF` 运行时关闭；单 commit revert；RBO/写计划不受影响。

## 7. 被否证的替代方案

1. **反向候选 + `Project` 还原列序（最小改法）**：CBO 给 Project 记 `input_card`
   （= VLE 输出基数），forward 没有这个 Project；即使方向本身更便宜，候选也永远输。
   实测/推演见 §1 与 `all_fwd`（208 ms vs 63 ms 的真实方向收益在成本模型里体现不出来）。
2. **保留 physical lowering 反向重写**：会替换子树、丢源侧谓词/索引（short-6、c9），
   属于计划形状决策，禁止放在 physical。
3. **规则自带 `cost_cardinality_hint` 的宏规则**：不可组合、成本不可解释；Phase 2 退役
   OR split 的 hint。
4. **只做无索引目的 label 全扫描反向（不做 canonical 输出）**：Project 成本问题同上，
   候选永远不划算；必须先把列序成本问题解决。

## 8. 验证计划

- L0：`check-format.sh --fix`、构建、`optimizer_tests` / 定向 `query_executor_tests`；
- L1：SF1 `eugraph-data-sf1-fix` 上 21 条 A/B（`EUGRAPH_VLE_REVERSE_OFF` 交错）、
  29 条 EXPLAIN diff、c12 / `mon_fwd` / short-6 单条；
- L2：全量 `optimizer_tests`、`query_executor_tests`、受影响 TCK 子集、LDBC 21 条与
  neo4j 逐行对照；
- L3：交给 CI（ASan TCK / required checks）。

## 9. 与现有文档的关系

- `optimizer-next-steps.md` R1：本文是其设计展开；Phase 1 完成后更新状态，
  Phase 2 完成后关闭 R1；
- `physical-planner-residue-audit.md` §2.4 记录的"删除 physical 反向重写"：本文是该
  决策的规则化落地；
- `shadowed-name-slot-identity-design.md` §2.5：继续使用 rule-owned hint 的既有候选，
  本文新候选不使用 hint，待 Phase 2 统一；
- `module-responsibilities.md`：方向/锚点归属 optimizer，physical 只 lowering。
