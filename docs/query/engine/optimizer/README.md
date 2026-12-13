# Optimizer 文档

> 状态：当前。最后核验：2026-12-13，main `07c82af9`。
> 归属原则见 [../module-responsibilities.md](../module-responsibilities.md)。

| 文档 | 内容 |
|---|---|
| [cascades-optimizer.md](cascades-optimizer.md) | Memo/GroupExpr/Task、规则系统、FilterPushdown |
| [optimizer-architecture.md](optimizer-architecture.md) | binder/analysis/rules/extraction/framework 分层与 Columbia 迁移状态 |
| [optimizer-next-steps.md](optimizer-next-steps.md) | 当前待办与优先级（活文档，定期刷新） |
| [physical-properties.md](physical-properties.md) | PhysProp/order propagation、P8.3/P16 |
| [statistics-and-join-cbo-design.md](statistics-and-join-cbo-design.md) | 统计 journal、Join CBO 设计（分阶段实现） |
| [user-slot-ownership-design.md](user-slot-ownership-design.md) | 用户 slot 归属契约（P1.1） |
| [shadowed-name-slot-identity-design.md](shadowed-name-slot-identity-design.md) | shadowed-name slot 身份与 PE/VLE 布局契约 |
| [pattern-join-planner-design.md](pattern-join-planner-design.md) | Pattern join / ScopedSlotResolver / LabelOrderContext |

已完成的 Columbia 路线图、slot-id 早期设计、physical planner 审计、extraction lowering 落点等
历史记录在 [docs/archive/query](../../../archive/query/)。
