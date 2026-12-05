# 无标签父 label 的索引 probe（P4）设计

> 状态：已实现，opt-in（2026-12-05）。对应 `optimizer-next-steps.md` P4、`index-probe-operator.md` §6。
> SF1 c3 同二进制 A/B：1475.0 → 144.5 ms（min −90.2%，10.2×），1 行一致；21 条行值一致。
> 目标：让 LDBC c3 这类“无标签端点变量 + 选择性属性范围谓词”的查询走到
> `IndexScan(父 label 的选择性属性) → 反向 Expand → HashJoin`，而不是先展开
> 全部邻居再逐行物化属性。

## 1. 问题与证据（SF1）

- c3 当前 forward 计划：friends 的全部消息 914,399 条逐行 load `creationDate`
  （PE 1242 ms / 914,399 行），日期过滤后仅 13,667 条。总 1485 ms。
- `idx_Message_creationDate` 的日期范围只暴露 **46,680 行**（索引扫描 29.8 ms）。
- 同一二进制、同一数据，把 c3 的 `(message)` 显式标成 `(message:Message)`（本数据语义等价）
  后，现有 R1/R2 生成 ProbeJoin：**145.6–177.9 ms，结果 1 行一致**。
- 阻塞点（`index-probe-operator.md` §6）：目标变量无显式 label；
  `ResolveIndexProbeRule` 只解析“目标 label 恰好 1 个”的 probe；属性
  `creationDate` 的候选是 Comment/Forum/Person/Post；选 Message 索引依赖
  “Post/Comment ⊂ Message”的导入期派生标签约定，而 GraphSchema 没有持久化
  派生标签或边端点标签。

## 2. 归属

| 层 | 改动 | 说明 |
|---|---|---|
| storage/meta + graph | 图级 schema relations sidecar 的读取、校验、放入 `GraphSchema`（仅内存） | 事实，不参与计划选择 |
| query/catalog | 只读访问器：`isDerivedFrom` / `edgeSrcLabels` / `edgeDstLabels` | binder/rules 的事实来源 |
| planner/binder | 无标签端点变量的 **inferred labels**（与显式 label 分开）+ 属性候选收窄 | 只产事实，不改 `labels()` 语义 |
| optimizer/rules | `GenerateIndexProbe` 携带候选集合；`ResolveIndexProbe` 做派生 coverage 并解析索引 | 候选/descriptor |
| physical_plan | 不改；现有 IndexScan/ProbeJoin lowering 只消费 descriptor | — |
| loader | 从 loader schema 写出 relations sidecar（新导入），支持 relations-only | 元数据产生 |

禁止：在 physical 里根据 label 名/查询文本选择索引；按 Message/Post 硬编码。

## 3. Schema relations（不改 MetadataCodec）

MetadataCodec 无版本化（`meta_codec.cpp` 注释：不承担存储兼容），因此不改它。
使用**图级可选 sidecar**：

- 路径：`<server-data-dir>/schema-relations/<graph-name>.json`。
  例：`/home/dodo/code/fuck/eugraph-data-sf1-fix/schema-relations/sf1.json`。
- 格式：
  ```json
  {"version": 1,
   "derived": [{"label": "Post", "parents": ["Message"]},
               {"label": "Comment", "parents": ["Message"]}],
   "edges": [{"label": "HAS_CREATOR", "src": ["Comment", "Post"], "dst": ["Person"]}]}
  ```
- 读取：`GraphManager::openGraphInstanceUnchecked` 在 meta store 打开后读取；校验
  version、label/edge 名字→id、去重；写入 `GraphSchema`（新增字段，仅内存）：
  - `derived_parents: LabelId -> vector<LabelId>`
  - `edge_src_labels / edge_dst_labels: EdgeLabelId -> vector<LabelId>`
- 缺失/坏文件/名字对不上：warn 后忽略；P4 保持关闭，现有行为完全不变。
- 写入：
  - 新导入：loader 已解析 `derived` 与 relationship 的 `src_label/dst_label`；新增
    `--relations-out-dir`（导入结束写出）与 `--relations-only`（只解析 schema 并写出）。
  - 已有图：用 `--relations-only` 或从 loader schema JSON 生成同格式文件。
- 兼容性：不改 KV/Bolt/Thrift/元数据编码；sidecar 可选；旧图不需要重导入。

## 4. 开关与不变量

- `EUGRAPH_DERIVED_LABEL_PROBE`（非空启用，**默认关**），且 sidecar 必须存在。
- 适用条件（文档写明）：loader 导入、且之后未对派生标签做过 label mutation 的图。
  理由：当前 `SET/REMOVE n:Label` 不维护派生闭包；默认关 + opt-in 不改变既有语义。
- 后续 Issue（不在本设计范围）：write-path 强制派生闭包（`SET n:Post` 补 `:Message`、
  禁止/回退移除父 label），完成后再考虑默认开。
- 可观测：`EXPLAIN` 出现 `IndexScan(variable=message, label=Message, mode=range,
  index=idx_Message_creationDate)` + `index_probe_source`；`EUGRAPH_PLAN_DEBUG` 下
  输出 `[DERIVED-PROBE] candidates=... label=... index=...` 一行。
- 回退：unset env / 删除 sidecar；同二进制可做 ON/OFF 计划 A/B。

## 5. Binder：端点收窄

- `ColumnInfo` / `SlotSemantics` 新增 `std::vector<LabelId> inferred_labels`。
- `bindMatch` 在 pattern 绑定完成、`bindWhere`（`bind_match.cpp:1135`）之前插入
  `inferEndpointLabels`：
  - 对无显式 label 的变量，收集其每个关联**单跳 typed edge** 的端点集合
    （边方向决定 src/dst）；多个约束求交；空/冲突则不收窄。
  - 更新 `ctx_.symbols[name].inferred_labels` 与对应 SlotSemantics。
- `bind_expression.cpp` 的属性解析：`source_labels` 为空时用 inferred labels 调
  `lookupPropertyAcrossLabels`，而不是全 catalog；`strong`/`labels()`/`type()` 不变。
- 本阶段只做单跳 typed edge；VLE/OPTIONAL 不收窄（c3 只用 HAS_CREATOR +
  IS_LOCATED_IN 两个单跳边）。

## 6. R2：coverage 解析

- `BoundIndexProbeOp` 新增：
  - `SlotId target_slot`
  - `std::vector<LabelId> target_candidate_labels`
- `GenerateIndexProbeRule` 从 Expand 的 `dst_slot_id` 与 `memo.getSlotSemantics()`
  复制（只复制事实，不重新推导）；同步 `operator_eq.cpp` / `operator_hash.cpp` /
  memo copyIn-copyOut；补 descriptor clone/eq/hash 单测。
- `ResolveIndexProbeRule`：
  - 原“显式单 label”路径不变。
  - 新路径：`target_candidate_labels` 非空时，遍历带 `index_property_name` 的
    PUBLIC、encoding 2、单 accessor 索引（沿用现有 weak accessor 约束）；要求
    **C ⊆ {L} ∪ descendants(L)**（用 `GraphSchema::derived_parents` 的传递闭包）；
    多个 L 取 label 基数最小者。解析后写 `target_label_ids={L}`、`index_id`、`index_prop`。
- c3 预期：C={Post,Comment} → L=Message；生成现有 lowering 可直接执行的
  `IndexScan(Message.creationDate range) → Expand(message→friend) → HashJoin(friends)`。
- 成本：沿用现有 `IndexProbe`/`IndexProbeJoin` 成本；labeled 诊断已证明 CBO 会选择。
  若未选，用 `EUGRAPH_CBO_TRACE`/`EUGRAPH_PLAN_DEBUG` 定位，在 rules 的成本候选内修。

## 7. 测试

- 单测：sidecar 解析/坏文件/名字校验；派生闭包；端点求交；R2 accept/reject
  （候选未覆盖、无索引、多 label、strong accessor）；probe descriptor eq/hash/clone。
- `query_executor_tests`：小图带 relations → `EXPLAIN` 出现 Message 索引 probe + 结果
  与 forward 一致；无 relations / env 关 → 原计划。
- 受影响 TCK：match、match-where、with、multi-label、property-ownership、exists。
- SF1：21 条行值 ON/OFF 一致；c3/c5/c9/c10/c14 时间对照。
- 验收：同二进制交错 A/B（3×5）c3 min 提升 **≥20%**（目标 ~150 ms）；其余无 >2% 回归。

## 8. 风险

- 派生标签不变量由 sidecar + env opt-in 承担；label mutation 后的正确性由后续
  write-path 工作跟进（Issue）。
- inference 可能改变其他带无标签端点变量的计划；21 条 A/B 覆盖，回归 >2% 时收紧
  inference（例如仅当存在覆盖索引且 probe 成本更优）。
- 不做 query/label 特判；不缓存；不移动计时区间。

## 9. 实施结果与限制（2026-12-05）

- SF1 同二进制交错 A/B（3 轮 × warmup 3 + 5，`EUGRAPH_DERIVED_LABEL_PROBE=1` vs 未设置）：
  c3 **1475.0 → 144.5 ms（min −90.2%，10.2×）**，1 行内容一致；21/21 行值一致。
- 计划：`IndexScan(variable=message, label=Message, mode=range, index=idx_Message_creationDate)
  → Expand(message→index_probe_source) → HashJoin(build=anchor friends)`；
  `EUGRAPH_PLAN_DEBUG` 输出 `[PROBE] resolved ...`。
- 其余查询的计划未变化：c4/c11 的 EXPLAIN ON/OFF diff 为空；21 条查询里 c4/c11 的
  1–3 ms 时间差按 1–4 ms 噪声规则处理，不写成回归。
- 父 label 可能不重新声明该属性（Message 的 properties 不含 creationDate；索引在
  Post/Comment 上声明）。R2 解析时 `index_prop=0` 表示交给索引 accessor 自身的属性 id，
  与既有显式 label 路径一致。
- loader：`--relations-out-dir`（导入时写出）与 `--relations-only`（只解析 schema 写出，
  不连 server、不导入；用于已有图迁移）。已用 SF1 schema 验证输出与手工生成文件一致。
- **限制**：默认关闭；sidecar 是 loader 契约，`SET/REMOVE n:Label` 目前不维护派生闭包。
  默认开与 write-path 强制见 [Issue #355](https://github.com/IronsDu/eugraph/issues/355)。
- 测试：`optimizer_tests` 199、`metadata_tests` 23、`query_executor_tests` 712 绿；
  受影响 TCK 子集（features-eugraph + match/match-where/with/with-where +
  existentialSubqueries + pattern）见 PR 记录。
