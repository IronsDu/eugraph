# Optimizer 文档

> 状态：当前设计。
> 归属原则见 [../module-responsibilities.md](../module-responsibilities.md)。

| 文档 | 内容 |
|---|---|
| [cascades.md](cascades.md) | Memo/GroupExpr/Task、规则系统、层契约与 Columbia 迁移 |
| [physical-properties.md](physical-properties.md) | PhysProp / order propagation、Sort 双候选、Join 顺序传播 |
| [slots.md](slots.md) | 用户 slot 归属 + shadowed-name slot 身份/PE 布局契约 |
| [pattern-join.md](pattern-join.md) | Pattern join / ScopedSlotResolver 设计（未实现） |
| [statistics-cbo.md](statistics-cbo.md) | 统计 journal、Join CBO 设计（分阶段实现） |
| [ordered-probe-and-count-decorrelation.md](ordered-probe-and-count-decorrelation.md) | ordered-probe join、prefix TopN 与 count-left-join 去相关 |

当前优化器/访问路径待办见 [development/optimizer-roadmap.md](../../../development/optimizer-roadmap.md)。

返回：[engine/README.md](../README.md)。
