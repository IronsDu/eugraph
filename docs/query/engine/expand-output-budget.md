# Expand 输出行预算（#354）

> 状态：2026-12-12，**待办（设计/实现未开始）**。
> 关联：[Issue #354](https://github.com/IronsDu/eugraph/issues/354)、
> [#290](https://github.com/IronsDu/eugraph/issues/290)（128 输入上限的来源）、
> 环境变量 [`EUGRAPH_EXPAND_INPUT_ROWS`](../../reference/environment-variables.md)。
> 入口：`src/query/physical_plan/operator/expand_physical_op.*`、下游 PE 批量属性读、
> `src/common/config/env_vars.hpp`。

## 1. 问题

`EUGRAPH_EXPAND_INPUT_ROWS`（默认 128，上限 4096）是 #290 引入的 OOM 守卫：
`ExpandPhysicalOp` 每次调用把整个输入切片（默认 128 行）的输出边收进**一个** DataChunk，
没有 chunk-capacity 上限。结果是：

- 输入切片小 → 下游 `ProjectionExtract` 每个 child chunk 发一次批量属性读 dispatch，
  固定/批量开销被放大。c3 的 op-trace 显示 128 行输入把 914k 行拆成 21 个 chunk，
  每个 chunk 约 9–12 ms 固定开销；放大到 1024 行输入后 c3 同二进制 A/B
  **1302 → 1073 ms**、c5 1816 → 1661 ms、c9 1385 → 1135 ms（#354 issue 的旧基线）。
- 输入切片大 → 单 chunk 输出行数无界；#290 曾在 3-hop walk 看到单 chunk **59M 行 /
  9.16 GB RSS**，所以不能简单把默认 128 调大。固定 1024 输入时 c3 峰值 RSS
  679 → 853 MB、c9 626 → 814 MB。

当前 main 的基线已变化（[benchmark 表](../../benchmark/ldbc-snb-sf1-comparison.md) c3 911 ms），
实施前需重新测量，不能直接沿用 issue 的绝对目标。

## 2. 方案

保留 `EUGRAPH_EXPAND_INPUT_ROWS` 作为**输入上限**；在输出侧加**行预算**：

- 输入仍按可放大的切片扫描；
- 累计 `edges.size()` 达到 `kExpandOutputBudget`（建议 256k 行，env 可覆盖，
  例如 `EUGRAPH_EXPAND_OUTPUT_BUDGET`）时，立即 `co_yield` 当前输出，并从下一输入行继续；
- 单行 degree 超过预算时按单行边界放行（与现状一致，不静默截断）；
- 高 degree / 长链 walk 的峰值 chunk 行数与 RSS 有硬上限；LIMIT 仍可在 chunk 间提前停止；
- 只改执行细节，不改计划形状/访问路径/算子接口。

备选（不推荐）：让 PE 跨多个 child chunk 累积再批量读——同样持有大缓冲，只是把内存风险
从 Expand 搬到 PE。

## 3. 验收

- 输出 chunk 行数 ≤ 预算（单行超预算除外）；峰值 RSS 不高于 1024 输入方案，且明显低于无界现状；
- c3/c5/c9 拿到 1024 输入方案的大部分收益（相对实施前的 main 基线）；21 条 LDBC rows 一致；
- LIMIT 早停、UNDIRECTED 双 pass、dst_bound、label filter 回归；
- `query_executor_tests` / `optimizer_tests` 全量 + 受影响 TCK 子集；
- PROFILE 可见 PE chunk 数/预算命中；env 回退。

## 4. 非目标

- 不改变默认 `EUGRAPH_EXPAND_INPUT_ROWS` 语义（仍是输入上限，不直接调大默认值）；
- 不做每查询并行（P11）、不接 MemoryTracker/spill（P10）；
- 不改计划选择或统计（P3 独立）。

## 5. 关联

- [#290](https://github.com/IronsDu/eugraph/issues/290)：Expand 无界流式修复，128 的来源；
- [#354](https://github.com/IronsDu/eugraph/issues/354)：本项 issue（含旧基线、RSS、高压回归计划）；
- [SF1 benchmark 表](../../benchmark/ldbc-snb-sf1-comparison.md)。
