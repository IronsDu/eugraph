# Pattern comprehension anchor sharing（已删除；规则化待做）

Status: **removed 2026-11-28 (P4)**，**2026-11-30 更正结论**。本文原记录 LDBC complex-14
的 shared-anchor fork 设计（`PatternComprehensionFork` + post-CBO 重写）。重写、
`optimizer/post_cbo/` 与 `PatternComprehensionFork`（logical + physical）均已删除，本文保留
为历史记录，供既有 benchmark 文档的链接与结论回溯。

## 为什么删

该重写是 post-CBO 的唯一策略：把两个 stacked `PatternComprehensionApply` 合成
`Apply(Aggregate(Fork(left, anchor, branches)))`，让 `a <-[:HAS_CREATOR]- comment` 只执行
一次。设计时（2026-11-11）它是 c14 的主要成本：SF1 上每个 comprehension 各自 4,131,230
scanned rows。后来 `CorrelatedVertexProbe` 把 anchor 展开变成按行探针，P4 据此认为共享
anchor 不再有收益，并用 A/B（`EUGRAPH_ANCHOR_SHARE_OFF=1`，c14）得出“0 ms”：

```text
anchor share on  (fork)   781.1 ms   12 行
anchor share off (2 applies) 784.4 ms  12 行
```

**更正**：这个 A/B 是在两个都已退化的变体上测的（fork 与两段 Apply 都 ~780 ms），不能证明
fork 无收益。2026-11-30 用**同机 main** 重测：main（RBO + fork）c14 = **586.7 ms**，
本分支（无 fork、CBO 两段 Apply）= **863.1 ms（1.47×）**，12 行结果逐行一致。因此删除
fork 是真实的性能回退，已记入
[Issue #338](https://github.com/IronsDu/eugraph/issues/338)。

## 现状与修法

- `PatternComprehensionApply` 按普通 CBO 算子执行，不再有 post-CBO 改写阶段；
- `CorrelatedVertexProbe` 的 CBO 候选化（B3）**已完成**，不依赖 fork；
- 正确的修法不是恢复旧 post-CBO 重写（那会重新引入本 PR 删除的物理层计划重写），而是把
  shared-anchor 做成 **optimizer 规则 + 成本候选**（逻辑上产出共享 anchor 的 fork/union
  形状，physical 只 lowering）。见
  [optimizer-next-steps.md](../../../query/engine/optimizer/optimizer-next-steps.md) §3 **R3**。
- 2026-12-02 的进一步 profiling 表明只共享短 anchor 收益不足；新设计把共享前缀延长到端点
  Filter 之后，见 [pattern-comprehension-shared-prefix-design.md](../../../query/engine/operators/pattern-comprehension-shared-prefix-design.md)。
- 2026-12-02：该设计已按规则化方案实现（`optimizer/rules/logical/pattern_comprehension_shared_prefix.cpp`
  + `BoundPatternComprehensionForkOp` + CBO `PatternComprehensionFork` tag），未恢复
  `optimizer/post_cbo/`；实现记录见设计文档 §13。

## 历史内容索引

原文的 Plan/逻辑算子/执行模型/测量章节可从 git 历史取回（本文件删除前的最后一个版本）。
相关：`docs/archive/benchmark/ldbc-plan-quality-analysis.md`、`docs/benchmark/ldbc-snb-sf0.1-comparison.md`
（其中 c14 的 fork 结论是 2026-11 的记录，P4 之后不再成立）。
