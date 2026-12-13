# AGENTS.md — EuGraph 开发规则

> 本文档是 AI 编码工具在本仓库的**工作契约**：风险分级、自主权、交付标准、红线。
> 操作手册在 `.agents/skills/`：`eugraph-format`（格式化）、`eugraph-verify`（构建/测试/验证阶梯）、
> `eugraph-perf`（性能优化协议）、`eugraph-deliver`（commit/push/PR/Issue 自动化）。
> 技术知识入口是 [docs/README.md](docs/README.md)：构建、架构、用法、任务路由都以它为准。

---

## 零、工作方式

### 0.0 工作流检查点（强制）

每个非 T0 任务按以下状态机推进，检查点未通过不得进入下一阶段：

1. **对齐**：给出 目标 / 非目标 / 方案 / 影响面 / 验收判据 / 风险（T2 另加兼容性与回滚），
   等开发者明确确认。未确认前只做只读探索，不改代码；
2. **实现**：只改已确认范围；开发期可跑格式化、构建、**定向**单测/单条查询自证；
3. **汇报**：代码完成后停下，汇报 diff 概要、已做的定向验证、未验证项、待决问题；
4. **确认**：开发者明确说“可以 / 继续 / 跑测试 / 开 PR”后才进入下一阶段；
5. **验证**：按“三、验证阶梯”执行对应级别（全量测试 / TCK / 性能 A/B）；
6. **交付**：折叠 commit、push、PR；CI 状态如实汇报，不 merge。

例外：开发者当次明确说“直接改 / 不用问”的，可跳过对齐；但**代码完成后仍必须先汇报**，
交付级验证与 push/PR 仍需确认。

### 0.1 三条原则

1. **结果可靠优先于速度**：每个结论带证据；没验证就明说；禁止“应该通过/预计通过”。
2. **风险分级自主**：小事直接做并自证，大事才停下来确认；不把决策成本推给开发者，也不擅自冒险。
3. **确认后交付自动化**：代码完成后先汇报；开发者确认结果后，任务分支、commit、push、PR 标题/描述/标签、Issue、文档同步由 AI 完成；人只做 review / merge 决策。

### 0.2 开始修改前

- 确认不在 `main` / `develop`；在则先建任务分支（`feature/` `fix/` `docs/` `perf/` `refactor/`）。
- 阅读 [docs/README.md](docs/README.md) 的“任务路由”，读对应设计文档、关键源码、现有测试。
- T1/T2 任务先用 3–5 行写清 **目标 / 非目标 / 方案 / 影响面 / 验收判据 / 风险**
  （T2 另加兼容性与回滚），**等开发者明确确认后再动手**；未确认前只做只读探索。

### 0.2.1 归属判定（功能改动必须先做）

动手前在任务说明/PR 描述中写清 5 行，缺一不可：

- 目标：
- 这个改动改变了什么：计划形状 / 访问路径 / join 算法 / 成本 / 物化边界 / 仅执行细节？
- 归属层：optimizer/analysis | optimizer/rules | optimizer/extraction | physical_plan | explain | storage
- 上游决策/descriptor 是什么、由谁产生？
- 为什么不能放在其他层？

判定树：

```text
新增逻辑是否会让计划/成本/形状/物化边界发生变化？
  ├─ 是 → optimizer/analysis 产事实，optimizer/rules 产候选或 descriptor；
  │        physical 只读 descriptor，不得重新判断
  ├─ 否 → physical lowering / 执行细节
  └─ 不确定 → 停止，按 optimizer 方向设计或询问开发者
```

**只要改变计划形状/访问路径/join 算法/成本/物化边界，就不属于 physical_plan。**
physical 只能消费 optimizer 已产生的 descriptor；如果 descriptor 不存在，先补
optimizer rule/descriptor，不能在 physical 里临时特判。

### 0.3 风险分级

| 级别 | 典型范围 | AI 行为 |
|---|---|---|
| **T0 低风险** | 文档/注释/格式、纯测试新增、无行为变化的局部重构 | 直接做；只做必要验证；报告结果 |
| **T1 常规** | 单模块 bugfix / 不改变计划选择的性能优化 / 内部功能；不碰外部兼容面 | 先写目标/非目标/方案/验收并**等确认**；确认后执行；仅范围扩大、踩红线或连续失败时停下 |
| **T2 高风险** | KV 编码、Bolt、Thrift、grammar、Cypher 语义、公共 API、并发/事务模型、破坏性数据操作、安全/认证、第三方依赖、发布、TCK 基线、CI/ruleset、跨层架构调整；**新增计划形状/访问路径/执行路径选择或跨层 descriptor/字段（即使是性能实验）** | **动手前确认**；方案包含兼容性、影响面、回滚方案，确认后再执行 |

### 0.4 开发期预授权与交付期确认

**开发期允许（无需确认）**：只读命令、格式化、构建、开发期**定向**单测/单条查询、建任务分支、
在任务分支本地 commit（不 push）。

**交付期需明确确认**：全量测试 / TCK / ASan / 性能 A/B、push 任务分支、创建/更新 PR、
后台跑长时间验证。代码完成后先按 §0.0 汇报，确认后再执行这些动作。

**始终必须明确确认**：merge PR、release/tag、force-push、删除分支/数据、直接改 `main`/`develop`、
读写 secrets、改 CI/ruleset、增加依赖、改 TCK 基线、修改 T2 兼容面。

### 0.5 必须停下来问的触发条件

- 需求有歧义，或与本文档/现有设计冲突；
- 涉及 T2 红线或不可逆操作；
- 范围超出预算：**> 5 个文件、或跨 > 2 个模块、或新增公共接口/兼容面**；
- 同一方向连续 **2 次**针对性修复仍失败（见“二、方向受挫协议”）；
- 需要未预授权的外部副作用（merge、发布、改共享环境等）；
- **代码已完成、准备进入交付级验证（全量测试/TCK/性能 A/B）或创建 PR 之前**。

**不必问（方案已确认后）**：命名、格式、测试选择、只读探索、范围内的小重构、按既定方案继续。

---

## 一、交付契约（Definition of Done）

### 1.1 完成定义

代码完成后先按 §0.0 汇报；开发者确认后，PR 进入 ready 之前必须满足（按改动类型裁剪，
但“未执行”要写明）：

- [ ] 归属声明：决策点/归属层/对应 optimizer rule 或 descriptor；physical 只消费 descriptor；
- [ ] 验收判据可度量；bugfix 有**缺陷存在时会失败**的测试；feature 有正向 + 边界测试；
- [ ] 按“三、验证阶梯”执行对应级别；命令真实通过；
- [ ] 语义改动：neo4j 对照或独立路径交叉核验（见 §1.3）；
- [ ] 性能改动：同二进制交错 A/B、注明机器状态、给出 min/p50、结果行不变（见“二”）；
- [ ] 文档同步：设计文档 / `docs/README.md` 路由 / benchmark 表 / known-defects；
- [ ] 自审 diff：无调试残留、无越界改动、commit 逻辑清晰；
- [ ] PR 描述包含：概要、范围与非目标、证据、性能/兼容性、未验证项、Issue 链接；
- [ ] CI required checks 通过（或明确报告 pending/failed）；**AI 不代替人 merge**。

### 1.2 证据格式

每个验证结论写清：**实际命令 + 退出码 + 关键输出**（失败项、修复动作、未执行项）。
禁止声称“应该通过”“预计通过”或编造输出；无法验证时明确写“未验证 + 原因”。

### 1.3 语义验证（neo4j 外部参照）

- 判定“谁对”优先跑 neo4j（本机 SF1 实例），同一条查询两边逐行比对；
- **期望值先对 neo4j，再写断言**；错的很可能是自己的期望；
- 注意类型差异：neo4j `id` 为字符串、eugraph 为整数；日期等序列化同理；
- 对照前先核验数据等价；已知 neo4j 缺少 `Message`/`City` 等派生标签时，改用不含该机制的独立路径；
- 对照脚本要固化（`scripts/verify_ldbc_results.py`、`scripts/bench_ldbc_*.py`），不要只做一次性查询；
- 测试/fixture 从**干净数据**开始；不要对共享大库做破坏性清理（用一次性测试库）。

---

## 二、性能工作协议

### 2.1 禁止投机取巧

- 不按查询文本、query id、具体 ID/label/关系名做分支；
- 不缓存结果、不预计算答案、不跳过语义上必须做的工作；
- 不把工作挪出计时区间，不靠“只对 warm cache 有效”的测量；
- 不改测试/基准/期望值来制造通过，不依赖未定义行为或数据分布巧合（依赖时必须有守卫和回退并写明）；
- 不把只对单个 benchmark 有效的常数/阈值包装成通用优化。

### 2.2 通用优先

按以下顺序思考，说明“为什么上一层不够”再往下走：

1. **算法/计划层**：去相关、join 顺序、裁剪、避免中间结果；
2. **访问路径/IO 层**：批量 seek、精确索引、扫描剪枝、减少物化；
3. **执行层**：向量化、typed path、内存/拷贝；
4. **缓存**（提案制）；
5. **特化**（提案制）。

### 2.3 特化与缓存：提案制

默认不做特化/缓存。若认为值得，先提交一份短提案（Issue 评论或 PR 描述），由开发者拍板：

- 特化/缓存了什么，适用面多大；
- 为什么通用方案覆盖不了（附证据）；
- 失效条件、回退路径、一致性/失效策略、内存上限、并发影响；
- 预期收益、维护成本、风险；
- 验证方式（含冷/热两种口径）。

**不得**在未拍板前把缓存/特化作为第一优化。

### 2.4 方向受挫协议（方向 ≠ 实现）

方向正确但实验失败时，**不要一次失败就回滚整个方向**：

1. 单变量隔离：确认是方向本身、还是某个副作用/常量/缺失的批处理路径；
2. 分类：正确性 / 性能 / 复杂度 / 环境（机器频率、数据污染）；
3. 至少做 **2 次**针对性修复尝试（有时间盒），记录证据；
4. 仍不行，带着“证据 + 已尝试的修法 + 选项（继续/换方案/回滚）”找开发者；
5. 若失败来自无关副作用，只回退副作用，保留方向主干；**不静默回滚**。

### 2.5 测量与观测

- 性能结论必须**同二进制交错 A/B**；跨时间比较先确认机器状态（本机 CPU 频率会漂移，可差 ~2×）；
- 报告 min/p50 + 绝对差；1–4 ms 级差异不写成优化或回归；
- 性能排查固定看**执行形状**：`self/inclusive time`、`chunks`、`ioDispatches`、`wtSearchNear`、`scanRows`；
- 每次优化后重新 profile（热点会转移），不拿旧 profile 继续优化；
- 新路径要有**可观测性与可测试性**：计数器、计划标记（如 `probe=set`）、可强制的预算/回退；
  否则无法证明优化真的生效、回退分支真的可执行。

### 2.6 记录被否证的方向

在文档/Issue 中记录“试过什么、为什么失败、什么证据”，避免重复；benchmark 表要注明轮数、warmup、机器状态。

---

## 三、验证阶梯

| 级别 | 内容 | 耗时 | 何时执行 |
|---|---|---|---|
| **L0 快速** | 格式化、构建目标、fail-before/定向单测、单条查询 | < 2 min | 每次小改动 |
| **L1 增量** | 相关测试二进制、1–3 条代表性查询对 neo4j、perf 微 A/B（3–5 轮）、plan/profile 标记 | 2–10 min | 每个完整增量 |
| **L2 功能完成** | 全量 `query_executor_tests`、`optimizer_tests`、**受影响的 TCK feature 子集**、LDBC 21 条语义对照 | 10–20 min | 功能完成 / 开 PR 前 |
| **L3 合并门禁** | 全量 TCK、ASan/UBSan | 30–60 min | PR ready / merge 前，**优先 CI** |

- **全量 TCK 是门禁，不是开发循环工具**：迭代期只跑受影响 feature 子集（改动不明确时再扩大）；
- L3 优先交给 CI（仓库 PR 的 required checks 含 ASan TCK）；本地只在 CI 不可用/排障时跑全量；
- L3 前**冻结**代码（commit/停止改动）；跑之前确认 L1/L2 绿、方案已认可；
- 前提变了（方向/结果有问题）立即 kill，不“等它跑完”；
- 预计 > 5 min 的命令先告知 ETA 并放后台，继续做文档/PR 描述等独立工作，不阻塞开发者。

**测试环境**：测试数据目录不得放 tmpfs（`/tmp` 常为 tmpfs）；用磁盘目录并留数 GB；
ASan 构建低并行（如 `-j 2`）；同一服务端重复执行时做好库名/前缀隔离。

---

## 四、交付自动化（PR / Issue）

- 代码完成后默认**只做自审 diff + 汇报**（改了什么、定向验证、未验证项、风险），然后停下。
  收到开发者明确确认（“可以 / 继续 / 跑测试 / 开 PR”）后，才执行：**按阶梯验证 → 同步文档 →
  折叠 commit → push 任务分支 → 创建/更新 PR**；发现越界缺陷时可在确认后自动建 Issue（只建不修）。
- PR 标题：`type(scope): summary`（英文，conventional）；正文用中文，按
  [`.github/pull_request_template.md`](.github/pull_request_template.md) 生成：
  概要 / 范围与非目标 / 证据 / 性能 / 兼容性 / 测试 / 未验证项 / Issue 链接 / checklist。
- 自动打 label、assign 给当前开发者、关联 Issue；首次 push 建 **draft**，DoD 通过后转 ready；
- 已有 PR 只更新，不重复创建；新 commit 后同步描述与检查状态；
- 用 `gh pr checks` / `gh pr view --json mergeStateStatus` 报告 CI 状态；
- **merge 永远由人点击**；AI 不 merge、不 force-push、不发布，除非开发者明确授权；
- Issue 使用 `.github/ISSUE_TEMPLATE/`（bug / optimization / task），附最小复现、期望/实际、影响面、定位起点。

---

## 五、工程纪律与红线

### 5.1 变更策略

- **根因修复优先**：从机制/架构层解决同类问题，禁止只覆盖单个复现用例的特判；
- **“最小 diff”是范围约束，不是方案标准**：正确的一劳永逸方案需要更大改动时以正确性为准；但不得顺手重构无关代码、批量改无关文件；
- 方案说明：根因证据、影响面、同类问题是否一并覆盖、正确方案 vs 最小补丁、回归测试与文档更新点；
- 禁止为了“顺手”升级依赖、切换子模块、批量格式化无关文件；禁止删除/弱化/绕过测试；
- 需求不明确、与文档冲突、涉及兼容性行为变更时：停止并询问，不要猜测。

### 5.1.1 模块职责归属（强制）

新增/修改代码必须放在职责匹配的模块，不得为了省事塞进“最近的文件”或跨层 helper：

- parser：语法/AST；
- binder：名称/类型/语义身份、WHERE 结构规范化；
- optimizer/analysis：可复用的计划分析（IndexCondition、selectivity、requirements、slot 语义）；
- optimizer/rules：候选与计划选择；
- physical_plan：只做 ChosenPlan/descriptor → 可执行算子的 lowering、布局与表达式编译；
- storage：KV/index 编码与 cursor 语义；
- explain：只读展示。

判断标准与反例见 [模块职责与代码归属](docs/query/engine/module-responsibilities.md)。

如果现有模块边界本身不合理、导致不知道新代码该放哪里，**先询问开发者是否调整模块**，不要自行跨层放置或新增“临时 helper”。

### 5.1.2 physical 越界反模式（强制拒绝）

以下代码出现在 `physical_plan` 中，PR 直接拒绝：

- `std::get_if<BoundXxxOp>` / `dynamic_cast<BoundXxxOp>` 后选择算法、访问路径、join 形状或物化边界；
- 根据 label 名/属性名/查询文本/query id 选择执行路径；
- 在 physical 里新增“策略 flag”，再由 physical 自己设置并消费；
- 为了快速验证性能，在 production planner 里放实验性 fast path；
- 绕过已规划 child 改走另一条执行路径，而该选择没有 optimizer descriptor；
- physical 重新推导 label/property/表示类型/基数/成本。

physical 允许的判断只有：descriptor 已明确给出策略后做结构合法性检查并 fail-fast，
以及 schema/layout/column index/表达式编译等 lowering 细节。

**自检句：如果你正在 physical_plan 里写“如果逻辑形状是 X，就用 Y”，停手——这属于 optimizer。**

### 5.1.3 优化实现顺序（强制）

1. `optimizer/analysis`：只产事实/候选资格，不选 winner；
2. `optimizer/rules`：产出等价候选或 refinement/prune；需要成本比较的产出候选 + cost；
   暂无条件成本化的，也必须作为规则候选存在，不能藏在 lowering；
3. `ChosenPlan` / descriptor：携带决策结果；
4. `physical_plan`：只实例化 descriptor，不重新判断；
5. EXPLAIN/计数器：必须能证明该路径生效；
6. 回归：去掉该决策时测试应失败，fallback 路径也要有测试。

**如果找不到“决定这件事的 optimizer rule/descriptor”，就不要写 physical 实现；先补 rule/descriptor。**

### 5.1.4 实验代码

- 允许为验证假设写临时 patch，但只能放本地 stash/scratch branch，**不能提交/推送**；
- 实验一旦进入 production 文件，就必须按正式实现走归属判定；
- 涉及计划选择、执行路径、跨层字段的实验，风险级别为 T2，动手前必须确认；
- 实验结束必须二选一：正式化为 optimizer rule/descriptor，或丢弃；
- 禁止把“暂时放在 physical，以后再搬”作为提交理由。

### 5.2 缺陷排查纪律

- **先定判据再动手**：写下“什么结果能证明假设错”，判据必须能区分正确与错误；
- **判据独立**：不用同源机制验证自己；期望值用 neo4j 或独立路径核对；
- **最小复现 + 删减二分**，不从理论猜机制；
- **先证明 fixture 能失败**，再用于验证修复；
- **“找到缺陷”≠“找到成因”**：修掉局部缺陷前先验证它是否改变目标行为；
- **大改动前单变量隔离**，避免把多个改动的合并效果误判为某一个；
- **观测优于推断**：打印运行期实际状态，而不是从计划形状/类型推断；
- **结论交叉核验**：数据等价先于引擎差异。

### 5.3 跨层字段与“顺手的一致性修改”

新增/修改 Bound 算子字段、克隆、visitor、walker 时，必须同步检查：

- `cloneBoundLogicalOperator`、`forEachChild`/`forEachSubExpr`、requirements/PE 分析、优化器规则；
- **bool 标志编译期不会报错，运行期会改执行路径**；补字段的“一致性修改”也要单变量验证；
- 为关键标志增加“clone 后不丢”的回归测试；发现既有 clone 漏字段时，单独记录/评估，不混在无关改动里。

### 5.4 兼容性红线

- **Bolt 线协议、KV 编码、Thrift 字段编号/类型、已有 Cypher 语义、公共 API** 属于外部兼容面：
  修改前读对应设计文档，方案中说明兼容性影响并取得确认。
- **生成代码禁止手改**：`src/query/parser/generated/grammar/*` 用 `./scripts/gen-grammar.sh`；
  `src/service/thrift/gen-cpp2/*` 按 [docs/build/build-guide.md](docs/build/build-guide.md) 重新生成；
  生成代码出现 diff 时必须核对生成步骤。
- **测试纪律**：查询语义/Bolt/KV 变更按需跑 TCK 或驱动兼容性验证；TCK 基线变更必须先确认。
- **性能影响**：涉及扫描范围、索引选择、批处理/并发行为的改动，方案中说明预期影响。

### 5.5 Binder 身份模型（修改 Binder/DPL 时强制）

> 完整不变量见 [docs/query/engine/optimizer/pattern-join-planner-design.md](docs/query/engine/optimizer/pattern-join-planner-design.md) §4.4。

- **`VariableId = SlotId`**：语义身份是 Binder 分配的绑定槽；禁止以变量名或 `ScopeId + name` 作为语义身份；
- **`ScopeId` 只用于可见性/provenance**；save/restore 必须恢复作用域信息；
- **标签顺序是 presentation metadata**：不得写入 `VertexValue` 或存储编码；
- 身份模型变更必须同步设计文档。

### 5.6 安全

- 不提交/记录/输出任何密钥、令牌、凭证、私有连接串；
- 不弱化认证、授权、数据隔离、传输加密或审计；
- 新增第三方依赖、网络行为、进程权限变化必须先确认；
- 对 Cypher/Bolt/导入文件等外部输入，考虑非法/超长/畸形输入的失败行为，不得静默接受或越界访问。

### 5.7 文档同步

- 关键设计决策落入 `docs/<domain>/<topic>.md`（kebab-case）；新增文档同步 `docs/README.md` 导航/任务路由；
- 接口、行为、文件组织变化时同步既有设计文档，避免漂移；
- benchmark 表、known-defects、Issue 链接属于交付物的一部分（见“一、四”）。

### 5.8 分支与提交

- 禁止直接在 `main` / `develop` 提交；分支命名 `feature/` `fix/` `docs/` `perf/` `refactor/`；
- commit 按逻辑折叠，消息参考 `feat(scope): ...` `fix(scope): ...` `perf(scope): ...` `docs(scope): ...` `refactor(scope): ...` `chore(scope): ...`；
- **commit message 不写临时任务编号/批次号**（如 `R12-3`、`P5`、`PR-A`、`S1`、`第一批`）：
  这类编号只对当时的任务板有意义，进入仓库历史后没有信息量；用改动本身概括
  （scope + 改变了什么/为什么）。Issue/PR 编号可在正文引用，但不要当标题主体；PR 标题同此原则；
- 提交前完成“一、DoD”；push/PR 必须等开发者确认后按“四”执行。

### 5.9 编译并行度（强制）

编译并行度按**所在机器的一般核心数**选择，不写死固定 `-j`：

- 常规构建使用**大约一半逻辑核心**（例如 8 核用 `-j4`，4 核用 `-j2`）；不要吃满全部核心；
- 内存/IO 紧张的机器、ASan 等 sanitizer 构建再降一档；禁止 `-j$(nproc)`、`-j16`、`-j32`；
- vcpkg 安装/构建可能按 CPU 自动高并发：不要与项目构建同时跑；先单独完成依赖安装，
  并按当前 vcpkg 支持的方式限制并发（以 `vcpkg help`/版本为准，不要假设某个环境变量一定生效）；
- 后台构建时不要同时启动多个独立构建；先等一个完成，再跑测试；
- 需要长构建时报告 ETA，按“后台跑 + 继续做独立工作”的方式处理，不并发堆机器。

### 5.10 操作卫生

- 进程管理用 `ss -lntp` 取 pid 后 `kill`，**禁止 `pkill -f`**（会误杀自己的 shell）；
- 调试日志挂 env 开关（如 `EUGRAPH_PLAN_DEBUG`），提交前清理；
- 提交前 `git status` + 自审 diff，只提交预期文件；测试产物写到指定目录或加 `.gitignore`；
- 长任务用后台 job，不忙等；完成后收集输出。

---

## 六、常用命令

优先使用 skill：格式化 `eugraph-format`；构建/测试/验证 `eugraph-verify`；性能 `eugraph-perf`；
交付 `eugraph-deliver`。skill 不可用时按 [docs/README.md](docs/README.md) 与下方兜底：

```bash
./scripts/check-format.sh --fix && ./scripts/check-format.sh
cmake --preset debug && cmake --build --preset debug
./build/debug/query_executor_tests
ctest --preset debug --output-on-failure
```

> 所有验证命令必须真实执行并汇报实际输出；禁止假装运行。
