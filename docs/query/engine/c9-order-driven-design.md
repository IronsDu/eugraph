# c9 order-driven early stop（a4）设计（Phase 0）

> 状态：2026-12-11，**只读可行性/设计（Phase 0）完成，未实现**。
> 关联：[topn-operator.md](topn-operator.md) §9.1.2、
> [optimizer-next-steps.md](optimizer-next-steps.md) §3.2（P9 a4）、P8 index-ordered scan。
>
> 这是计划级改动：改变访问路径/join/早停，必须走 **Memo rule + candidate + cost**，
> 不能作为 post-hoc descriptor。

## 1. 目标与非目标

**目标**：让 c9 不再扫描 916k 条 `HAS_CREATOR` 边。利用
`Message.creationDate` 的有序索引，按 `(creationDate DESC, id ASC)` 流式产出；
对每条 message 查 creator 是否在 friend 集合中；凑够 TopN 的 `limit+offset` 就提前停。

**非目标**：

- 不做 a2b 的 raw scan 运行时边界（已评估 no-go：共享 producer 在 key 物化之后）；
- 不做动态属性读（a3）、复合 key 的 runtime 边界（a7）、通用 dynamic-filter（a8）；
- 不按 query 文本/query id/personId 特判；
- 不在 physical 里根据形状决定访问路径；所有选择由 CBO 的候选 + cost 产生。

## 2. 当前基线（SF1）

c9 现有计划（P9a v1 ON）：

```text
IndexScan(Person.id)
  → VarLenExpand(KNOWS 1..2)
  → Aggregate(collect DISTINCT friend)
  → Unwind(friends)
  → Expand(HAS_CREATOR, IN)
  → Filter(message.creationDate < maxDate)
  → ProjectionExtract / LateMaterialize
  → TopN(creationDate DESC, id ASC, limit=20)
```

P6/P9a profile：

| 算子 | rows/规模 | self |
|---|---:|---:|
| `Expand(HAS_CREATOR)` | 916k 边；120,248 行（date filter 后） | 810ms |
| `ProjectionExtract`（两个） | 120,248 → 11,353 | 294ms |
| TopN | 20 | 6.66ms |
| VarLenExpand(KNOWS) | — | 2.25ms |
| c9 整体（P9a ON） | 20 行 | ~0.81s（OFF ~1.08s） |

P9a 的运行时边界只把 Expand 输出 120,248 → 11,353，**916k 边扫描没有减少**；
a4 要解决的是这 916k。

## 3. Phase 0 数据（只读）

环境：SF1 `eugraph-data-sf1-fix`，personId=933，maxDate=1289908800000；
`Message` 上已有 `idx_Message_creationDate`（ASC）。查询用
`collect(DISTINCT friend)` 复刻 c9 的 friend 集合。

| 指标 | 数值 |
|---|---:|
| 不同 friend 数 | **2,089** |
| top20 第 20 条的 creationDate（B） | **1,289,899,854,684** |
| top20 第 20 条的 message.id | 687,197,580,066 |
| global `creationDate < maxDate` | 400,091 |
| global `[B, maxDate)` | **110** |
| global `creationDate = B` | 1 |
| friend messages `[B, maxDate)`（distinct message） | **20** |
| friend messages `creationDate = B` | 1 |

也就是说：**按 creationDate 倒序只需检查 110 条全局 message，就能覆盖 friend 的 top20**
（当前 Expand 扫 916k 条）。每条候选 message 再做一次 `HAS_CREATOR` creator probe +
friend hash 判定，约 110 次 probe。

复现查询（示意）：

```cypher
MATCH (root:Person {id:933})-[:KNOWS*1..2]-(friend:Person)
WHERE NOT (friend = root)
WITH collect(DISTINCT friend) AS friends
UNWIND friends AS friend
MATCH (friend)<-[:HAS_CREATOR]-(message:Message)
WHERE message.creationDate < $maxDate
RETURN message.creationDate, message.id
ORDER BY message.creationDate DESC, message.id ASC
LIMIT 20;
```

以及全局计数：

```cypher
MATCH (m:Message)
WHERE m.creationDate >= $B AND m.creationDate < $maxDate
RETURN count(*);
```

> 该 110 是数据相关的；SF0.1、不同 person 和不同 maxDate 需要重新测量。它是
> **可行性证据**，不是成本常量。必须配合 cost/fallback，不能假设所有 c9 实例都这样。

## 4. 候选计划

```text
TopN(keys=[creationDate DESC, id ASC], limit=20, offset=0, streaming/early stop)
  ← Lookup/SemiJoin: message --HAS_CREATOR--> creator
       creator ∈ friend_set（hash）
       friend 输出 = creator（c9 RETURN 需要 friend 字段）
    ← IndexScan(Message, ordered by (creationDate DESC, id ASC), range: creationDate < maxDate)
```

- friend_set：仍然来自 c9 的 VLE + `collect(DISTINCT friend)`（2,089），构建 hash；
- 索引扫描按 `(creationDate DESC, id ASC)` 产出 message；
- 对每个候选 message，查其 `HAS_CREATOR` creator；若 creator 在 friend_set：
  - 把 message + creator 送入 TopN；creator 即 c9 的 friend；
  - 否则丢弃；
- TopN 的排序键就是索引顺序，因此可以用 **streaming TopN**（P8 `input_ordered` 的
  Skip+Limit），凑够 `limit+offset` 条通过 lookup 的行后就停止拉取；
- Limit 停止 → lookup/索引扫描取消；不需要扫完 110 条之后的日期；
- `creationDate < maxDate` 作为索引 range；`id ASC` 由复合索引/索引 order key 提供；
- 结果与现有 c9 逐行一致：message 唯一的 creator；friend 是 creator；20 行。

### 4.1 tie / 第二排序键

如果索引只有 `creationDate`：

- TopN 的 `id ASC` 只在 creationDate 相等时起作用；
- streaming TopN 不能只取“前 20 条”，因为边界日期的同日期 message 可能改变 id 排名；
- 正确做法：
  - **复合索引/order key** `(creationDate DESC, id ASC)`（首选），或
  - 非 streaming 的 TopN heap + first-key boundary，扫描到 `date < boundary` 才停，
    保留边界日期的所有 tie；
- 本 Phase 0 数据在 B 上只有 1 条 message，tie 风险小，但不能依赖数据分布。

## 5. 前置条件与机制归属

### 5.1 P8：DESC / reverse cursor + 复合 order

P8.1/P8.2 已支持 ASC、索引 key 前缀、等值前缀后排序、`IS NOT NULL` 全索引扫描；
**DESC/reverse cursor 尚未完成**（见 roadmap P8 行）。a4 需要：

- 索引 order 能表达 `(creationDate DESC, id ASC)`；
- `PhysProp.order_keys`/`provided_order` 能在 CBO 里被识别；
- streaming Sort/TopN 的 `input_ordered` candidate 能在 cost 0 下选中；
- 如果只能做 date DESC、id 无序，需要显式的 tie 处理，不能直接 streaming 取前 k。

### 5.2 CBO：rule + candidate + cost

这是新的计划形状（有序 message 索引 + friend lookup + streaming TopN），不是
descriptor。需要在 Memo 里：

- 由规则产生候选：`TopN(sort on message.creationDate) over Expand(HAS_CREATOR) over
  friend set` 的替代，`message` 侧走有序索引，creator 侧做 lookup/semi-join；
- 由 cost 比较现有 Expand 计划与候选；
- cost 需要 friend coverage / message 日期分布（P3 统计，或先启发式 + 回退）；
- 规则不得按 query 文本/personId/query id；只按 logical shape + index/stat 事实。

### 5.3 执行层

- `IndexScanPhysicalOp` 的有序扫描（DESC/复合 order）；
- friend hash / lookup join：message → `HAS_CREATOR` → creator；输出 creator 作为 friend；
- streaming TopN 的 Skip+Limit/早停；Limit 取消上游；
- profile/explain 标记（例如 `order=index`、lookup 的 rows/probes）；
- 纯读计划才能取消；写计划不启用。

## 6. 成本模型（候选）

设：

- `friend_coverage = friend-authored messages / total messages`（在日期范围内）；
- 需要 `limit+offset` 条通过 friend 的 message；
- 期望扫描候选 ≈ `(limit+offset) / friend_coverage`；
- 加 creator probe 成本、friend hash 构建、TopN 成本；
- 与现有 Expand 的 916k 边/属性读成本比较。

在 SF1 数据上，110 candidates / 20 friend matches 的覆盖很高；但其他 person/日期范围
可能覆盖率低，候选扫描会退化。因此：

- cost 必须能回退到现有 Expand 计划；
- 没有统计时用保守启发式（例如仅当 friend coverage 下界足够高/候选上限有界才选）；
- 不能把 SF1 的 110 写成常量。

P3 统计落地后，friend coverage / 日期直方图可以让 cost 更准；a4 的实现可以在 P3 之前
先用启发式 + 回退，但必须有可观测的 fallback。

## 7. 实施阶段

1. **Phase 1：P8 扩展**
   - DESC/reverse cursor + 复合 order keys；`(creationDate DESC, id ASC)`；
   - streaming Sort/TopN 的 `input_ordered` 路径在有序索引上工作；
   - 测试：顺序、tie、range、offset/limit、取消；无 ORDER BY 的回归。
2. **Phase 2：CBO rule/cost**
   - 规则产生候选（有序 message 索引 + friend lookup）；cost 比较；
   - 不按 query 文本；fallback；EXPLAIN 显示候选选择原因；
   - 测试：c9 形状选择候选/不选；低覆盖率回退。
3. **Phase 3：物理执行**
   - 有序索引扫描；friend hash/lookup join；creator 输出；
   - streaming TopN/early stop；取消；profile/explain；
   - 测试：结果一致、tie、maxDate、limit/offset、提前停。
4. **Phase 4：验证**
   - SF1/SF0.1 c9 21 条语义对照；A/B；
   - fallback 强制（例如 env/保守 cost）；
   - 全量 optimizer/executor/TCK；
   - 同机 A/B，记录 min/p50、候选扫描行数、probe 数。

## 8. 风险、回退与验收

**风险**：

- 数据相关：110 只对 SF1 person 933；其他 person/日期范围可能退化；
- P8 DESC/复合 order 是新的索引/排序能力，影响面大；
- tie/第二 key 的正确性；
- friend 输出需要 creator lookup，不能只做 semi-join 丢列；
- 取消/早停与写计划/副作用；
- cost 依赖统计，P3 之前需要保守回退；
- c9 的 `collect(DISTINCT friend)` 子计划成本仍在；friend 2,089 的 hash 内存小。

**回退**：

- CBO 不选候选 → 现有 Expand 计划；
- 提供强制回退开关（例如 `EUGRAPH_C9_INDEX_EARLY_STOP_OFF=1`）用于 A/B/生产回退；
- 若 P8 DESC 不可用/索引缺失，候选不产生。

**验收**：

- c9 20 行与现有结果逐行一致；21/21 LDBC；
- 候选计划 EXPLAIN 可见、profile 有 candidate rows/probes/early-stop 标记；
- 同机 A/B：c9 明显下降；低覆盖率 shape 回退不慢于现有计划；
- 没有 query 文本/ID 特判；没有 physical 形状决策；
- 无 fallback 时结果正确。

## 9. 未决问题

- 复合索引/ DESC 索引的存储支持与 P8 的 order key 表达；
- c9 的 friend coverage 在其他 person/SF0.1 的分布；
- lookup join 的物理形态（IndexProbeJoin / SemiJoin+lookup / 新算子）；
- cost 在 P3 前的最小可行启发式；
- `id ASC` tie 的处理（复合索引 vs 扫描 tie 日期）；
- 是否能把 friend set 的构建与 message 索引扫描并行/流水；
- c9 之外还有哪些 `TopN over Expand + ordered property` 形状可复用。

## 10. 复现命令

SF1 服务（8 compute / 4 IO / 2048MB WT cache）：

```bash
./build/release/eugraph-server --data-dir /home/dodo/code/fuck/eugraph-data-sf1-fix \
  --bolt-port 7688 --web-port 0 --thrift-port 9091 \
  --compute-threads 8 --storage-io-threads 4 --wt-cache-size-mb 2048 --wt-txn-sync none
```

关键查询见 §3；c9 本体见
`ldbc_snb_interactive_v1_impls/cypher/queries/interactive-complex-9.cypher`，
参数 personId=933、maxDate=1289908800000。

## 11. 结论

Phase 0 数据支持 a4 的可行性：**110 条 message + 110 次 creator probe** 可替代
**916k 条 HAS_CREATOR 边**。但它是计划级改动，依赖 P8 DESC/复合 order、CBO rule+cost、
friend lookup join 和 streaming TopN/早停；必须先做 P8 扩展与 cost/fallback，再实现。
在实现前，不改变任何现有计划或行为。
