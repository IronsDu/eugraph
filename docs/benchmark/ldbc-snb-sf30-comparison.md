# LDBC SNB Interactive SF30 对照（complex-10/11/14）

> **2026-12-27 最新复测**：`main` 54ea5956（Release），SF30 数据已恢复为 17/17 索引 PUBLIC（见 §1.1），eugraph `eugraph-sf30-opt-data`（graph `sf30`），Neo4j `neo4j-sf30`（Bolt 8689，15 命名索引+2 LOOKUP）；目标 3 条 `verify_ldbc_results.py` **3/3 MATCH**，`bench_ldbc_ab.py --warmup 5 --rounds 10`；当前 eg/neo min：c10 **1.08×**、c11 **1.90×**、c14 **2.81×**。全 21 条（warmup 1 + 2 轮）见 §8。2026-12-26 SF30 结果因 5 个二级索引 ERROR 作废；历史 2026-12-18 PR #400 记录保留在下文。

> 状态：当前。最新复测 2026-12-27（`main` 54ea5956，Release）；SF30 索引恢复后重跑；历史优化分支
> `perf/ldbc-sf30-c10-c11-c14`（2026-12-18，基于 main `88f2e31b`）记录保留在下文。
> 固定参数：`personId=933`、`messageId=3`、`person1Id=933`、`person2Id=1129`。
>
> **2026-12-18 历史进展（§7）**：在首轮优化基础上，已实现 c14 CVP 右锚点 `a.id` 迟物化
> 与 c11 friend 属性迟物化（含实体相等比较的 identity demand 修复）。最终二进制
> 在代码评审修复（LIMIT demand、CVP 成本 guard、状态局部化）后重新复测，与 Neo4j 同机交错 warm 基准
> （warmup 5、rounds 10）的目标 3 条结果 **3/3 MATCH**；
> eugraph/Neo4j 的 min 为 **c10 0.99×、c11 1.63×、c14 3.02×**（此前分别为
> 1.09×、3.12×、9.30×）。本轮没有新增同二进制 A/B 开关，因此这不是同二进制 A/B；
> 首轮的同二进制 A/B 结论仍是：min 收益 **c10 4.19×、c11 8.40×、c14 1.57×**。
>
> 三条查询仍是 **CPU-bound**。剩余差异：
> c10 主要是存储成员点查与执行器开销；c11 计划已与 Neo4j 同形，剩余主要是
> `WORK_AT` Expand 等执行器/物化开销；c14 仍有真实计划差异（整张 Person 的
> CVP anchor，Neo4j 从路径端点的 Person.id 索引种子），迟物化已把 231,990 行的
> `a.id` 提前加载移走，但 Expand 后的端点 Filter 仍有第二次加载。详见 §4/§7。
>
> 上述为 2026-12-18 历史记录；当前目标 3 结果见 §7.2，全 21 条复测见 §8。
> 历史 PR #400 状态以 GitHub 为准；当时全量 21 条语义/EXPLAIN 对照未执行。

> **2026-12-19 历史后续（c3/c5/c9，移除派生/端点 label 探针）**：旧 §8 的
> complex-3/5/9 三行已在本分支重测（eugraph-only，warmup 1 + 2 轮）；
> c3/c5/c9 分别为 66,830.40 / 256,866.70 / 941.80 ms。小数据上的 c5/c9 回退
> 由通用 scale guard 回退到旧计划，SF30 仍保留有序 probe 与 c5 去相关；最终
> 两引擎数据见 [SF1 报告](ldbc-snb-sf1-comparison.md)。

> **2026-12-20 历史后续（移除 import-time property bounds）**：已删除 loader →
> schema-relations sidecar → GraphManager/GraphSchema/Catalog/LogProp 的属性范围统计
> 链路。随后复核 complex-2/3/5/9：计划未变（c9 仍为 ordered-prefix + Message
> creationDate range index，c5 仍为 UnionAll）；未见该统计在当前查询上的可测
> 计划/性能收益，未创建运行时统计 issue。

## 1. 数据与环境

### 1.1 数据

- eugraph 数据目录：`/home/dodo/eugraph-sf30-opt-data`，graph `sf30`。
  2026-12-27 索引恢复：从干净副本 `/home/dodo/eugraph-sf30-opt-data-ab`
  （17/17 PUBLIC；顶点/边计数一致）reflink 复制恢复；2026-12-26 测量所用的原目录
  中有 5 个二级索引 ERROR，原目录保留为
  `/home/dodo/eugraph-sf30-opt-data-indexerror-20261227`。旧数据目录
  `/home/dodo/eugraph-sf30-data` 为历史备份；2026-12-27 诊断时只读检查发现
  8 个 unique v2 索引 ERROR，未用于本轮。
- 计数核验：**88,789,833 顶点 / 540,915,383 边 / 17 个索引 PUBLIC**。
  `SHOW INDEXES` 的 8 个 unique id 索引与 9 个 after_load 索引均 PUBLIC。
- 数据准备说明：首次全量 loader 在 `dynamic/person_likes_post_0_0.csv` 的
  LIKES post 阶段遇到 server 端 WT `-31800` 回滚，最终错误分类丢失了首个
  WT_ROLLBACK（`Unknown wt_error=22`），loader 没有重试即中止。之后按批核验已提交
  的 LIKES post 行（1..4928、4930、4934..4939），用同一个新 loader 补导缺失的
  18,835,355 行 LIKES post，再补 REPLY_OF/STUDY_AT/WORK_AT 并构建 9 个 after_load
  索引。`MATCH (n) RETURN count(*)`、`LIKES→Post` 计数和 loader 文件日志合计均与
  schema 的 88,789,833 / 540,915,383 一致。这个导入恢复是**数据准备操作**，
  不是本次代码改动；错误分类 bug 仍未修。
- 原始 CSV、旧 Neo4j 参考库和旧数据目录均未覆盖。

### 1.2 环境

- 主机：AMD Ryzen 7 5825U，16 逻辑 CPU，14 GiB RAM，NVMe（btrfs），
  `/home` 可用约 490 GiB；测量时系统有浏览器/桌面负载，未改动这些进程。
- eugraph：Release 构建，8 compute / 4 storage IO，**2 GiB WT cache**，
  `--wt-txn-sync none`；默认 storage dispatch=same；端口 Thrift 9190 / Bolt 7788。
- Neo4j：5.26.33 参考库 `/home/dodo/code/fuck/neo4j-sf30`，Bolt **8689**，
  2 GiB heap / 2 GiB pagecache，auth disabled。旧 7687 未用。
- 基线测量时 1 分钟 load average ≈2.5、swap ≈2 GiB used、可用内存约 8 GiB；
  同二进制 A/B 时 Neo4j 停止、两台 eugraph server 在机（各 2 GiB WT cache），
  可用内存约 6 GiB。测量期间没有其他重型任务。
- 基准前两台引擎均已 warm；首次重启后的冷启动数字不进入基线（见 §3.1 注）。

### 1.3 复现脚本

- 引擎对照/目标查询基线：`scripts/bench_ldbc_ab.py`；
- 语义对照：`scripts/verify_ldbc_results.py`；
- 同二进制 A/B：本次使用临时两 Bolt endpoint 交错 harness（结构同
  `bench_ldbc_ab.py` 的 warmup/round 循环，未入库）；两台 eugraph server
  使用同一二进制、各自 reflink 数据副本和独立 2 GiB WT cache；
- 原始结果、PROFILE/EXPLAIN、CPU/IO 采样保存在
  `/home/dodo/sf30-opt-artifacts/`（见 §6）。

## 2. 测量协议与开关

### 2.1 基线

优化前的 Release 二进制（`main 88f2e31b`，保存副本
`/home/dodo/sf30-opt-artifacts/eugraph-server-88f2e31b`，md5
`bff5395d1850aa3da098147c631a8279`）跑 `bench_ldbc_ab.py`：

```text
--only complex-10,complex-11,complex-14 --warmup 5 --rounds 10
--override messageId=3
```

eugraph/Neo4j 同轮交错，min/p50 见表。第一次 bench run（刚重启、未充分预热）
c10 eugraph min 5.48s；第二次/第三次 run 稳定在 2.87–2.90s，以第二/三次为基线。
冷启动的 `verify_ldbc_results.py` 首次 c10 曾到 28.8s（eugraph）/33.6s（neo4j），
不作为性能基线。

### 2.2 同二进制 A/B

同一优化后二进制启动两台 eugraph server：

- A（优化）：默认行为；
- B（旧行为回退）：环境变量
  `EUGRAPH_LABEL_MEMBERSHIP_PATH=summary`、
  `EUGRAPH_CBO_STATS_FIX_OFF=1`、
  `EUGRAPH_CVP_LEGACY_FALLBACK=1`；

两台 server 均 8 compute / 4 storage IO / 2 GiB WT cache，各用一份 reflink 数据
副本，Bolt 分别 7788 / 7798；A/B 期间 Neo4j 停止，避免内存和 page cache 干扰。
每轮 A、B 各执行一次并交替顺序；5 轮预热 + 10 轮计时，报告 min/p50 和结果行数。
本机两台 server 同时驻留会放大 p50 波动，**优化结论以 min 为主，p50 方向一致**。

### 2.3 优化后对 Neo4j

优化后用与 §2.1 相同的 `bench_ldbc_ab.py`（warmup 5 + rounds 10）重新对照
Neo4j 8689；此时 eugraph 与 Neo4j 同时运行。Neo4j 的 JVM/服务进程 CPU 包含
后台线程，CPU 数字只作量级对照，wall 时间用于主结论。

## 3. 结果

> §3 是首轮优化（label_fwd 成员点查、CBO 统计修正、CVP 溢出回退）的结果。
> 后续 c14 CVP 右锚点 `a.id` 迟物化与 c11 friend 属性迟物化见 §7。

### 3.1 优化前基线（warm，旧二进制，新数据）

| 查询 | eugraph min / p50 (ms) | Neo4j min / p50 (ms) | eugraph/Neo4j (min) |
|---|---:|---:|---:|
| complex-10 | 2868.80 / 2965.29 | 665.99 / 677.81 | 4.31× |
| complex-11 | 653.44 / 662.79 | 21.79 / 22.57 | 29.99× |
| complex-14 | 264.61 / 267.32 | 17.91 / 19.41 | 14.77× |

run3 复核：c10 2895.36/2975.44（eg）、661.08/689.95（neo）；c11
641.67/664.44、21.35/21.81；c14 262.68/271.70、18.16/20.10。两次一致。
行数：c10 10/10、c11 10/10、c14 1/1。

### 3.2 同二进制 A/B（默认优化 vs 三开关回退）

| 查询 | B（回退）min / p50 (ms) | A（优化）min / p50 (ms) | A/B (min) | min 加速 |
|---|---:|---:|---:|---:|
| complex-10 | 3207.70 / 5983.32 | **766.24 / 820.03** | 0.24× | **4.19×** |
| complex-11 | 654.33 / 681.25 | **77.89 / 79.42** | 0.12× | **8.40×** |
| complex-14 | 259.21 / 263.25 | **165.60 / 167.44** | 0.64× | **1.57×** |

结果行数 A/B 相同（10/10、10/10、1/1）。B 侧 c10 p50 明显高于 min，是两台
server 同机驻留/缓存竞争下的波动；A 侧仍稳定低于 B 侧。此表是优化收益的主证据；
因为它使用同一二进制与交错协议，不依赖跨时间或跨构建的绝对值。

### 3.3 优化后 vs Neo4j

| 查询 | eugraph min / p50 (ms) | Neo4j min / p50 (ms) | eugraph/Neo4j (min) | 相比旧 eugraph 基线 (min) |
|---|---:|---:|---:|---:|
| complex-10 | **752.67 / 804.64** | 687.72 / 696.81 | **1.09×** | 3.81× |
| complex-11 | **70.19 / 71.23** | 22.48 / 22.78 | **3.12×** | 9.31× |
| complex-14 | **167.95 / 172.55** | 18.06 / 20.57 | **9.30×** | 1.58× |

行数：10/10、10/10、1/1。目标 3 条语义对照
`verify_ldbc_results.py`：**3/3 MATCH**。
全量 21 条语义/EXPLAIN 对照本轮未跑；全部 21 条的性能/行数补充表见 §8。

### 3.4 单次 warm PROFILE 的代表值（与 A/B 的 min 分开看）

本轮修改后的 warm PROFILE（`profile_c10_optimized_full.txt` 等）：

| 查询 | wall (ms) | 主要 self 时间（同一轮 PROFILE） |
|---|---:|---|
| complex-10 | 885.3 | `LeftJoin` 315.5 ms；`Expand(friend<-HAS_CREATOR-post, dstLabels=[Post])` 212.9 ms；内层 `Expand(p→tag)` 86.3 ms |
| complex-11 | 82.4 | VLE 后 `ProjectionExtract(friend 物化)` 29.3 ms；`Expand(friend→company WORK_AT)` 17.9 ms；VLE 5.5 ms；`Distinct` 2.4 ms |
| complex-14 | 214.2 | CVP 右子计划 `ProjectionExtract(load=[a.id])` 128.4 ms；`LabelScan(Person)` 18.1 ms；`CorrelatedVertexProbe` self 23.7 ms |

同一二进制不同 PROFILE 轮次的 c10 wall 约 0.83–0.96s、c14 约 0.17–0.21s，
这是正常缓存/调度波动；A/B 的 min 是更稳定的比较口径。

## 4. 计划对照与剩余瓶颈归因

### 4.1 Neo4j 计划对照

**complex-10**（`explain_neo_c10.txt` / `profile_neo_c10.txt`）：

```text
NodeUniqueIndexSeek person:Person(id)
→ VarLengthExpand(person)-[:KNOWS*2]-(friend)
→ Filter NOT person = friend
→ AntiSemiApply(EXISTS friend-[:KNOWS]-person)
→ Expand(friend)-[:IS_LOCATED_IN]->(city) → Filter city:City
→ Projection birthday / Filter birthday
→ Distinct(friend, city, person)
→ OptionalExpand(friend)<-[:HAS_CREATOR]-(post) WHERE post:Post
→ EagerAggregation collect(post)
→ Projection size(posts), size([p IN posts WHERE EXISTS tag/interest])
→ TopN
```

我们的优化后计划（`explain_c10_optimized.txt`）使用同一组索引/展开顺序：
`IndexScan(Person.id)` → `VarLenExpand` → `AntiSemiJoin`/Expand → Expand
`IS_LOCATED_IN` → Filter birthday → Distinct → `LeftJoin`/`PatternComprehensionApply`
→ Expand HAS_CREATOR `dstLabels=[Post]` → 内层 tag/interest 展开 → TopN。

**判断**：c10 的计划形状/join 顺序已与 Neo4j 基本同形，没有发现“选错 join/漏索引”
级别的问题。剩余成本在 CPU：433,561 次 `label_fwd` 成员精确点查（0.21–0.24s）
以及 `LeftJoin`/内层 pattern 的执行器开销（0.25–0.32s + 0.09–0.16s）。

**complex-11**（`explain_neo_c11.txt` / `profile_neo_c11.txt`）：

Neo4j：

```text
NodeUniqueIndexSeek person:Person(id)
→ VarLengthExpand(Pruning,BFS,All)(person)-[:KNOWS*..2]-(friend)  // 5061 行
→ Filter NOT person = friend AND friend:Person
→ Projection friend
→ Expand(friend)-[:WORK_AT]->(company)
→ Filter company:Company AND workFrom < $workFromYear
→ Expand(company)-[:IS_LOCATED_IN]->(country)
→ Filter country.name = $countryName
→ Top
```

我们的优化后计划已从旧 `IndexProbeJoin/HashJoin` 切到 forward plan：
`IndexScan(person.id) → VarLenExpand(dstLabels=[Person]) → Filter NOT person=friend
→ Project → Distinct → Expand WORK_AT dstLabels=[Company] → Filter workFrom
→ Expand IS_LOCATED_IN dstLabels=[Country] → Filter country.name → TopN`。

**判断**：计划选择问题已修好。与 Neo4j 的差异有两处执行/物化语义：

1. Neo4j 的 `VarLengthExpand(Pruning,BFS,All)` 直接返回 **5,061** 个唯一 friend；
   我们的 VLE 枚举路径返回 **6,101** 行，再用 `Distinct` 去重到 5,061（VLE 5.5ms
   + Project/Filter/Distinct 约 3ms，另有下游多出的 1,040 行的处理）。
2. 我们在 VLE 之后、`Distinct`/`Expand WORK_AT` 之前插入
   `ProjectionExtract(materialize=[friend])`，对 6,101 行物化 friend 的标签/顶点
   信息（10,122 次查找、29.3ms）；Neo4j 只做 `Projection friend`，把
   `friend.firstName/lastName` 的 `CacheProperties` 延迟到 Top 之后（10 行/20
   dbHits）。这属于 **执行器/物化边界**，不是 join 顺序或索引选择。

**complex-14**（`explain_neo_c14.txt` / `profile_neo_c14.txt`）：

Neo4j 外层计划把两条 `COLLECT { MATCH ... }` 放在 Projection 子查询里（文本计划
不展开子查询）；外层只显示：

```text
ShortestPath(person1, person2)
→ Unwind/relationships(path)
→ Projection(两个 COLLECT 子查询 + w1/w2)
```

Neo4j PROFILE 的 `Projection@neo4j` 对两条子查询合计 **142,947 dbHits**。
以实际 c14 路径端点 `[933, 2199023267197, 1129]` 参数化同一 inner pattern 单独
EXPLAIN（`explain_neo_c14_inner_pattern.txt`）时，Neo4j 选择：

```text
NodeUniqueIndexSeek b:Person(id) WHERE id IN [三个端点 id]
→ Expand(b)<-[:HAS_CREATOR]-(p) → Filter p:Post
→ Expand(p)<-[:REPLY_OF]-(c) → Filter c:Comment
→ Expand(c)-[:HAS_CREATOR]->(a) + 端点 Filter
```

我们的 optimize 计划（`explain_c14_optimized.txt`）在 PC anchor 上使用
`CorrelatedVertexProbe`，右子计划是 `LabelScan(a, labels=Person)` +
`ProjectionExtract(load=[a.id])`。实际执行：

- 右子计划先做 64K cache 预扫描；到 66,560 行（65 个 1024 行 chunk，入缓存
  65,536 后下一 chunk 超限）时溢出；
- 随后 left-batch fallback 再完整扫描 Person 165,430 行；
- 因此右子计划总计 **231,990 行**，并且 `a.id` 对这 231,990 行都提前物化；
  最后 CVP 只匹配出 **4** 行。

**判断**：c14 的主要剩余差距是**计划/物化边界**：Neo4j 的 inner pattern 在
`b.id = 路径端点` 上能用 `Person.id` 唯一索引，从少量端点 Person 开始向外展开；
我们的 CVP 为了做 PC anchor 选择整张 Person 标签扫描，再把端点 id 当作普通 Filter。
其次才是执行器层面的“对全表提前加载
`a.id`”和“溢出前 66,560 行 cache 预扫描”的浪费。存储在这里不是主导（`LabelScan`
仅 18.1ms；`a.id` 的 128ms 是因为加载了 231k 行而非该属性的存储本身慢）。

### 4.2 CPU / IO 归因

进程级测量（`/proc/<pid>/stat` 与 `/proc/<pid>/io`；warm；每查询 10 次，扣除
2 秒 idle 基线；eugraph 和 Neo4j 分别采）：

| 查询 | eugraph wall / CPU (ms) | CPU/wall | eugraph read_bytes | Neo4j wall / CPU (ms) | Neo4j CPU/wall | Neo4j read_bytes |
|---|---:|---:|---:|---:|---:|---:|
| complex-10 | 784.6 / 785.0 | 1.00 | 73,318 | 700.2 / 758.0 | 1.08 | 0 |
| complex-11 | 72.5 / 72.0 | 0.99 | 410 | 27.6 / 36.0 | 1.31 | 0 |
| complex-14 | 170.4 / 172.2 | 1.01 | 1,229 | 24.5 / 37.9 | 1.55 | 0 |

- 优化后 eugraph 运行期 warm 查询**全部是 CPU-bound**：进程 CPU 时间约等于 wall，
  warm `read_bytes` 为几十 KB 到 1 KB 量级，不存在持续的磁盘 I/O 瓶颈。
- 优化前 c10 的热点是 12 GiB `vertex_summary` 的随机标签读取（gdb 采样落在
  WT block read/checksum，profile 中 Expand self ~2.4s）；改用 215 MB 的
  `label_fwd_Post` 成员精确探测后，查询转为 CPU-bound，随机读与每顶点
  `LabelIdSet` 分配基本消失。
- Neo4j 的进程 CPU/wall 略大于 1，包含 JVM/后台线程/并行度；只说明它也不是
  I/O-bound，不应用该行做精细 CPU 横向比值。

### 4.3 归因结论

> 本表是首轮优化后的瓶颈归因。后续迟物化已消除 c11 的 VLE 输出属性物化和
> c14 的 CVP 右子树全量 `a.id` 加载；更新后的归因见 §7。

| 查询 | 计划/算法选择 | 执行器/物化边界 | 存储设计/访问路径 | warm I/O |
|---|---|---|---|---|
| complex-10 | 已与 Neo4j 同形，不是主要问题 | LeftJoin 0.25–0.32s；内层 tag/interest pattern 0.09–0.16s | `label_fwd` 成员点查 433,561 次 ≈0.21–0.24s CPU；可用 label bitmap 缓存进一步降低 | 无（read_bytes 73KB） |
| complex-11 | 已修好；与 Neo4j 都是 forward plan | friend 在 Distinct/Expand 前被提前物化（29ms/10k 查找）；VLE 返回路径行数 + Distinct vs Neo4j BFS/Pruning 唯一节点 | 主要是标签/属性查找，非 join/索引选择；存储分离放大提前物化成本 | 无（read_bytes 410B） |
| complex-14 | **仍是主要问题**：整张 Person 标签 CVP vs Neo4j 路径端点 id 索引种子 | 对 231,990 行提前加载 `a.id`（128ms）；66,560 行已注定溢出的 cache 预扫描 | LabelScan/属性查找本身仅十几到百 ms；存储不是首要原因 | 无（read_bytes 1.2KB） |

因此，不能把这轮剩余差距简单归为“存储 IO 慢”或“执行器全面慢”：

- **计划层**：c11 的旧计划错误已修；c14 仍有真实的计划/物化差异；
- **执行器/代码层**：c10 的 LeftJoin/内层 pattern、c11 的过早 friend 物化与
  VLE 路径枚举、c14 的过早 `a.id` 加载和 doomed cache 预扫描；
- **存储设计层**：c10 仍要为每个候选做 `label_fwd` 点查；这是分离式
  label forward index 的 CPU 成本（不是随机页读），bitmap 缓存能降低它，
  但属于 AGENTS §2.3 的缓存提案；
- **I/O**：优化后的 warm 基准没有 I/O 瓶颈；冷启动/未预热时 c10 仍有明显页缓存
  影响，必须按 warm 口径比较。

## 5. 后续方向（首轮结束时；部分已在 §7 完成）

> 2026-12-18 已完成本节第 1 项的“延迟 `a.id` 物化”和第 2 项的“friend 属性
> 迟物化”（含实体相等比较的 identity demand 修复），见 §7。c14 端点 id
> 索引种子、c11 VLE distinct/BFS、c10 label bitmap/LeftJoin 仍未实现。

1. **complex-14（优先级最高，计划层）**：让 PC anchor 从路径端点/Person.id
   等值约束出发，用 Person.id 唯一索引只取端点 Person，而不是 CVP 全表
   Person LabelScan；同时把 `a.id` 属性物化移到 CVP 匹配之后（只给匹配行加载），
   并在 optimizer/analysis 已知右基数超过 cache 上限时跳过已注定溢出的预扫描。
   预计可把 c14 的 9× 差距大幅缩小，属于 T2 计划/物化边界改动。
2. **complex-11（执行器/物化边界）**：实现/启用 VLE 的 BFS+pruning 唯一语义，
   避免“路径枚举后 Distinct”；评估把 friend 的属性物化延后到 Top 之后；
   确认 VLE 的 `dstLabels=[Person]` 是否已完整替代后续 `friend:Person` Filter，
   避免重复标签检查。
3. **complex-10（存储缓存/执行器）**：label membership bitmap 缓存（按
   AGENTS §2.3 提提案，需说明内存上限、失效策略和回退）；评估 LeftJoin 向
   OptionalExpand 的直接 lowering 或批量 join 优化；内层 tag/interest pattern
   的批量化。
4. **验证**：全量 21 条 LDBC 语义/EXPLAIN 对照、受影响 TCK 子集、目标 A/B 的
   更长轮次；目标 3 条语义已完成，全 21 条性能/行数补充表见 §8。

## 6. 证据与复现

主要证据文件（`/home/dodo/sf30-opt-artifacts/`）：

- 基线：`baseline_ab_run2.json`、`baseline_ab_run3.json`、`baseline_ab.txt`、
  `baseline_verify_targets.txt`、`machine_state_baseline.txt`；
- 同二进制 A/B：`optimized_ab.json`、`optimized_ab.txt`；
- 优化后对 Neo4j：`optimized_vs_neo4j.json`、`optimized_vs_neo4j.txt`、
  `optimized_verify_targets.txt`；
- PROFILE：`profile_c{10,11,14}_optimized_full.txt`、
  `profile_c{10,11,14}_ab_baseline_mode.txt`、`profile_neo_c{10,11,14}.txt`；
- EXPLAIN：`explain_c{10,11,14}_optimized.txt`、
  `explain_neo_c{10,11,14}.txt`、`explain_neo_c14_inner_pattern.txt`；
- CPU/IO：`cpu_io_eugraph_optimized.txt`、`cpu_io_neo4j.txt`；
- 导入核验：`import_verification.txt`、`baseline_summary.md`。

复现要点：

```text
# 基线/优化后对 Neo4j（同名脚本、固定参数）
python3 scripts/bench_ldbc_ab.py \
  --queries-dir /home/dodo/code/fuck/ldbc_snb_interactive_v1_impls/cypher/queries \
  --eg-uri bolt://127.0.0.1:7788 --eg-db sf30 \
  --neo-uri bolt://127.0.0.1:8689 --neo-db neo4j \
  --only complex-10,complex-11,complex-14 \
  --warmup 5 --rounds 10 --override messageId=3

# 同二进制 A/B：第二台 server 使用同一二进制和独立数据副本，设置
# EUGRAPH_LABEL_MEMBERSHIP_PATH=summary
# EUGRAPH_CBO_STATS_FIX_OFF=1
# EUGRAPH_CVP_LEGACY_FALLBACK=1
# 然后用相同的交错 warmup/round 循环对 7788/7798 计时。
```

首轮结束时未执行项：全量 21 条语义/EXPLAIN、全量 A/B、TCK、ASan、全量 ctest；
后续状态见 §7.3/§8 与 PR #400。分支已 push，PR #400（未 merge）；导入错误分类
缺陷另见 [known-defects #16](../development/known-defects.md)。

## 7. 后续：CVP 右锚点与 friend 属性迟物化（2026-12-18）

本节是首轮优化后的增量，不是重新选择首轮目标。改动仍只在
optimizer/extraction 决定边界与需求；physical lowering 只消费
`SplitPEPlans` 的结果，不重新判断计划/物化边界。

### 7.1 改动

1. **c14：CVP 右锚点属性迟物化**
   - `optimizer/extraction/materialization_boundary.cpp` 为标注了
     `endpoint_probe_edge_var` 的 `BoundBinaryJoinOp` 计算
     `SplitPEPlans::endpoint_probe_deferrals`：只收集右 LabelScan anchor 的
     flat/coalesced PE 属性列，不移动 object/labels/type 列。
   - `physical_plan/planner/plan_join_operators.cpp` 只在 CBO 真的选中
     `CorrelatedVertexProbe` 时，把该集合作为右子计划的 deferred set 传入；
     构造 CVP 后立即在上方 `materializeDeferred`。匹配仍使用 LabelScan
     提供的顶点身份列。
   - 结果：CVP 右 LabelScan（231,990 行）不再携带 `a.id` PE；`a.id` 第一次
     加载在 CVP 上方 4 个匹配行。上方 Expand 之后仍有第二次 `a.id` 加载
     （6,825 行，供上层端点 Filter 使用），这是下一步“端点 id 索引种子”的
     范围，不是本边界能消除的。
2. **c11：friend 属性迟物化，以及 identity 比较需求修复**
   - 图实体 `EQ`/`NEQ`（`NOT (person = friend)`）只按身份比较，不再设置
     `need_whole_vertex`。运行时 `valueEquals` 已按实体 id 折叠
     `VertexRef`/`VertexValue` 与 `EdgeKey`/`EdgeValue`。
   - `computeMaterializationBoundaries` 在边界分析期间临时抽出 flat vertex
     property/coalesce 的内部 `__fwd_*` Project items，避免它们被误判为边界
     下方的消费者；分析结束后，只恢复“属性未被上层边界延迟”的转发项。
     object/labels/type 与 edge property 转发不受影响。
   - 结果：VLE 输出不再有 friend 属性的 `ProjectionExtract`；friend 的
     `firstName/lastName` 在 LIMIT 之后的 `LateMaterialize` 加载（10 行），
     `id` 在 LIMIT 前的 Filter 链上方加载（23 行）。
3. **测试**
   - `MaterializationBoundaryTest.EndpointProbeRightPropertiesDeferAboveCvp`
   - `MaterializationBoundaryTest.FilterDefersFlatPropertyCarriedByInternalForwarding`
   - `DemandClassificationTest.VertexEqualityIsIdentityOnly`
   - 既有 `MaterializationBoundaryTest.*` 与 `DemandClassificationTest.*`
     回归通过。

### 7.2 验证（2026-12-27 最新复测；2026-12-18 PR #400 历史数据附后）

- 当前复测（2026-12-27，索引恢复后的 17/17 PUBLIC 数据）：`verify_ldbc_results.py` 目标 3 条 **3/3 MATCH**
  （c10 10 行、c11 10 行、c14 1 行）；`bench_ldbc_ab.py --only complex-10,complex-11,complex-14 --warmup 5 --rounds 10`。
- 历史 2026-12-18 PR #400 最终验证：构建成功；`optimizer_tests` **252/252**、
  `query_executor_tests` **819/819**。当时 eg/neo min 为 c10 0.99×、c11 1.63×、
  c14 3.02×（旧 eg min 651.26/36.67/56.00 ms；Neo4j 656.16/22.44/18.55 ms），
  该轮无新增 A/B 开关；首轮同二进制 A/B 收益为 c10 4.19×、c11 8.40×、c14 1.57×。
  本轮未重跑上述测试及旧二进制 A/B。

| 查询 | rows(eg/neo) | 2026-12-27 eg min / p50 (ms) | Neo4j min / p50 (ms) | eg/neo (min) |
|---|---:|---:|---:|---:|
| complex-10 | 10/10 | 717.85 / 745.40 | 666.00 / 678.65 | **1.08×** |
| complex-11 | 10/10 | 43.26 / 44.86 | 22.81 / 23.83 | **1.90×** |
| complex-14 | 1/1 | 55.58 / 57.50 | 19.76 / 23.43 | **2.81×** |

以下为 2026-12-18 历史 PROFILE/CPU/IO 归因（本轮未重跑，不等价于上表 min/p50）：

单次 warm PROFILE 的 root inclusive：

| 查询 | 首轮 PROFILE | 本轮最终 PROFILE |
|---|---:|---:|
| complex-11 | 82.4 ms | 42.5 ms |
| complex-14 | 214.2 ms | 54.0 ms |
| complex-10 | 704 ms（不同轮次） | 767.6 ms（不同轮次） |

历史 CPU 热点：c11 的 `Expand(friend→company, WORK_AT)` self 约 18.2ms；
c14 的 CVP 右 LabelScan 231,990 行约 14.4ms、CVP self 约 8.2ms，以及 Expand
后的第二次 `a.id`/端点 Filter；c10 主要是 LeftJoin 与内层 tag pattern。
这些仍不是 warm I/O 瓶颈。

进程级 warm CPU/IO（`/proc/<pid>/stat` 与 `/proc/<pid>/io`，每查询 10 次，
idle CPU 均为 0%）：eugraph 的 CPU/wall 为 c10 **1.00**、c11 **0.98**、
c14 **1.01**，read_bytes 均为 0（数据已在 WT cache）；Neo4j 为 **1.00/1.24/1.16**，
read_bytes 约 25KB/45KB/79KB（每查询平均）。两边当前都不是持续的磁盘 I/O 瓶颈，
剩余成本主要在 CPU 侧的 Expand/CVP/LabelScan 与物化。

### 7.3 未执行 / 边界

- 未实现：c14 端点 id 索引种子；c11 VLE 的 BFS/distinct 唯一语义；c10 label
  bitmap 缓存提案（用户已决定先不做）；CVP 预扫描跳过。
- 未执行：同二进制交错 A/B（本轮无开关）、全量 21 条语义/EXPLAIN（全 21
  性能/行数见 §8）、全量 A/B。受影响 TCK 子集与 CI（含 ASan）结果见 PR #400。
- 证据文件（`/home/dodo/sf30-opt-artifacts/`）：
  `optimized_vs_neo4j_late_mat_final.{json,txt}`、
  `optimized_vs_neo4j_final_fix.{json,txt}`、
  `review_fix_vs_neo4j.{json,txt}`、
  `optimized_verify_targets_late_mat_final.txt`、
  `optimized_verify_targets_after_final_fix.txt`、
  `review_fix_verify_targets.txt`、
  `profile_c{10,11,14}_late_mat_final.txt`、
  `profile_c{10,11,14}_after_final_fix.txt`、
  `late_mat_final_build.log`、`review_fix_build.log`、`review_fix_test_optimizer.txt`、
  `review_fix_test_query_executor.txt`、`review_fix_tck.log`、
  `bench_all21_sf30_r2_resume.{json,txt}`；迟物化前二进制保留为
  `eugraph-server-pre-late-mat`。
- 2026-12-27 复测产物：`/home/dodo/ldbc-bench-20261227/sf30/`（`verify_target3.txt`、
  `bench_target3.{json,txt}`、`bench_all21.{json,txt}`）；SF30 索引恢复前旧结果
  仍保留在 `/home/dodo/ldbc-bench-20261226/sf30/`，不作为当前基线。

### 7.4 代码评审发现（2026-12-18）

对未提交 diff 做了只读评审，无 blocker。发现并处理：

- **已修复（性能回归）**：`computeMaterializationBoundaries` 先抽出 flat forwarding
  items，导致 `LIMIT(Project(...))` 的 `limit_deferrals` 不再看到由 `__fwd_*`
  携带的 property。最终修法是在 lifted 树上计算 LIMIT demand，只把 direct Limit
  Project 自己的 lifted items 加回输出，而更深层的 forwarding items 保持透明
  （不能算进 `required_below_limit`；否则 SF1 c11 的 firstName/lastName 会重新
  提前到 LIMIT 之前物化）。新增
  `MaterializationBoundaryTest.LimitKeepsForwardedPropertyDemand` 与
  `MaterializationBoundaryTest.LimitSeesThroughDeeperForwardingItems`。修复后
  `optimizer_tests` 252/252、`query_executor_tests` 819/819 全绿。
- **已处理（成本 guard）**：CVP 右锚点属性迟物化只在右锚点是普通单标签
  LabelScan、且 label 基数超过 CVP cache 预算时生效（catalog 统计 +
  `EUGRAPH_CVP_CACHE_MAX_ROWS`）。小 anchor、index-backed scan、多标签 scan 保留
  右侧属性加载，避免 high-fanout 小 anchor 的每次匹配加载放大。新增
  `MaterializationBoundaryTest.EndpointProbeRightPropertiesStayForCacheFitAnchor`；
  大幅 label 的极端 fanout 仍未做 CBO match-cardinality 建模，作为后续成本项。
- **已处理（minor）**：boundary walk 的 inherited Project 状态改为局部
  `BoundaryWalkContext`，不再放进 `SplitPEPlans` 数据契约。补充了
  `DemandClassificationTest.EdgeEqualityIsIdentityOnly`、
  `VertexEqualityStillCollectsPropertyOperand` 与 CVP guard 单测；CVP physical
  end-to-end/未选中分支与 coalesce forwarding 的专门单测仍未补齐。

## 8. 全 21 条 SF30 性能对比（2026-12-27，索引恢复后重跑，探索性）

§7.2 的目标 3 条仍是正式的 warmup 5 / rounds 10 结果；本节补充**全部 21 条**
（complex-1..14、short-1..7）的 eugraph vs Neo4j 对照。SF30 的 c3/c5/c9 单条
就是分钟级，因此这里使用较短的探索性口径：

- 每个查询 **warmup 1 + 2 轮计时**（脚本 `scripts/bench_ldbc_ab.py`），每条查询
  新建连接；两引擎在同轮交错执行；使用 §文档开头的固定参数；
- eugraph：`main` 54ea5956（Release），数据目录 `/home/dodo/eugraph-sf30-opt-data`
  （2026-12-27 从干净副本恢复，graph `sf30`，**17/17 索引 PUBLIC**），8 compute /
  4 storage IO / 2 GiB WT cache；Neo4j：SF30 实例（Bolt 8689，2 GiB heap / 2 GiB
  pagecache），两引擎均使用同一轮代码/数据；
- 无查询超时；脚本的 `--timeout 900` 仅作连接超时，不设置查询中止时限；
- 运行窗口：2026-12-27 11:37–13:20（约 1h43m）；**21/21 条 rows 一致**；
  complex-12 正常完成（12 行）；此前 2026-12-26 的 20/21 条结果因索引 ERROR 作废；
- 结果文件：`/home/dodo/ldbc-bench-20261227/sf30/bench_all21.{json,txt}`。

命令：

```bash
python3 scripts/bench_ldbc_ab.py \
  --queries-dir /home/dodo/code/fuck/ldbc_snb_interactive_v1_impls/cypher/queries \
  --eg-uri bolt://127.0.0.1:7788 --eg-db sf30 \
  --neo-uri bolt://127.0.0.1:8689 --neo-db neo4j \
  --neo4j-id-type int --warmup 1 --rounds 2 --timeout 900 \
  --json /home/dodo/ldbc-bench-20261227/sf30/bench_all21.json
```

由于只有两轮计时且 warmup 较少，本表会受 JIT/cache 热态影响，不能替代 §7.2
的目标 3 正式结果；目标 3 应以 §7.2 为准。以下 `eugraph`/`Neo4j` 为轮的 min，
`eg/neo` 为 eugraph min / Neo4j min（与 §3/§7 同向；不是脚本 stdout 中的
Neo4j/eugraph ratio）。p50 与完整数据在 JSON 中。

| query | rows | eugraph | Neo4j | eg/neo |
|---|---:|---:|---:|---:|
| complex-1 | 20 | 174.45 | 409.19 | 0.43× |
| complex-10 | 10 | 769.44 | 676.86 | 1.14× |
| complex-11 | 10 | 44.64 | 21.80 | 2.05× |
| complex-12 | 12 | 417.36 | 283.87 | 1.47× |
| complex-13 | 1 | 1.44 | 3.56 | 0.40× |
| complex-14 | 1 | 57.92 | 23.33 | 2.48× |
| complex-2 | 20 | 94.96 | 45.25 | 2.10× |
| complex-3 | 16 | 80233.79 | 563206.54 | 0.14× |
| complex-4 | 10 | 107.86 | 37.15 | 2.90× |
| complex-5 | 20 | 287973.81 | 331442.81 | 0.87× |
| complex-6 | 10 | 2972.73 | 104753.38 | 0.03× |
| complex-7 | 20 | 17.55 | 7.95 | 2.21× |
| complex-8 | 20 | 4.90 | 4.75 | 1.03× |
| complex-9 | 20 | 7001.49 | 555012.63 | 0.01× |
| short-1 | 1 | 3.41 | 3.27 | 1.04× |
| short-2 | 10 | 5.79 | 4.68 | 1.24× |
| short-3 | 13 | 1.98 | 3.82 | 0.52× |
| short-4 | 1 | 1.40 | 2.67 | 0.52× |
| short-5 | 1 | 1.25 | 2.63 | 0.48× |
| short-6 | 1 | 1.65 | 2.54 | 0.65× |
| short-7 | 0 | 2.02 | 2.85 | 0.71× |

> **2026-12-27 结果说明**：数据恢复后全 21 条均正常完成、rows 一致；`complex-12`
> 为 **417.36 vs 283.87 ms（1.47×）**，此前规划失败不再出现。`complex-1` 为
> **174.45 vs 409.19 ms（0.43×）**，与历史 166.68ms 接近；`complex-9` 为
> **7001.49 vs 555012.63 ms（0.01×）**，较 2026-12-26 的 88,256.55ms 大幅恢复，
> 单条 warm 复测中约 1.04s；全 21 轮中仍受 cache/热态影响。complex 合计
> **379,872.33 vs 1,555,929.06 ms（eg/neo 0.24×）**；short 合计
> **17.51 vs 22.46 ms（0.78×）**。complex 合计主要由 eugraph c5 与 Neo4j c3/c9
> 主导，不能当作单一性能指标。目标 3 以 §7.2 的正式表为准。
>
> 2026-12-26 SF30 全 21 表是在 5 个二级索引 ERROR 状态下测得，已作废；原数据目录
> 保留为 `/home/dodo/eugraph-sf30-opt-data-indexerror-20261227`，当前数据由
> `/home/dodo/eugraph-sf30-opt-data-ab` 恢复。本表只核对每查询 rows；全量 21 条
> 逐行语义/EXPLAIN 对照仍未执行。
