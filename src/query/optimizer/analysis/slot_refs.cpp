#include "query/optimizer/analysis/slot_refs.hpp"

#include "query/optimizer/analysis/logical_plan_walk.hpp"

namespace eugraph {
namespace optimizer {

void collectExprSlots(const binder::BoundExpression& expr, std::unordered_set<binder::SlotId>& out) {
    std::visit(
        [&](const auto& val) {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, binder::BoundColumnRef>) {
                if (val.slot_id != binder::INVALID_SLOT_ID)
                    out.insert(val.slot_id);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPropertyRef>>) {
                if (val)
                    collectExprSlots(val->object, out);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDynamicPropertyRef>>) {
                if (val)
                    collectExprSlots(val->object, out);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLabelCast>>) {
                if (val)
                    collectExprSlots(val->object, out);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryOp>>) {
                if (val) {
                    collectExprSlots(val->left, out);
                    collectExprSlots(val->right, out);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnaryOp>>) {
                if (val)
                    collectExprSlots(val->operand, out);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFunctionCall>>) {
                if (val)
                    for (const auto& a : val->args)
                        collectExprSlots(a, out);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundList>>) {
                if (val)
                    for (const auto& e : val->elements)
                        collectExprSlots(e, out);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundMap>>) {
                if (val)
                    for (const auto& [k, e] : val->entries) {
                        (void)k;
                        collectExprSlots(e, out);
                    }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCase>>) {
                if (val) {
                    if (val->subject)
                        collectExprSlots(*val->subject, out);
                    for (const auto& [w, t] : val->when_thens) {
                        collectExprSlots(w, out);
                        collectExprSlots(t, out);
                    }
                    if (val->else_expr)
                        collectExprSlots(*val->else_expr, out);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSubscript>>) {
                if (val) {
                    collectExprSlots(val->list, out);
                    collectExprSlots(val->index, out);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSlice>>) {
                if (val) {
                    collectExprSlots(val->list, out);
                    if (val->from)
                        collectExprSlots(*val->from, out);
                    if (val->to)
                        collectExprSlots(*val->to, out);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundListComprehension>>) {
                if (val) {
                    collectExprSlots(val->list_expr, out);
                    if (val->where_pred)
                        collectExprSlots(*val->where_pred, out);
                    collectExprSlots(val->projection, out);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundReduceExpr>>) {
                if (val) {
                    collectExprSlots(val->init, out);
                    collectExprSlots(val->list_expr, out);
                    collectExprSlots(val->expr, out);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundAllExpr>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundAnyExpr>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundNoneExpr>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSingleExpr>>) {
                if (val) {
                    collectExprSlots(val->list_expr, out);
                    if (val->where_pred)
                        collectExprSlots(*val->where_pred, out);
                }
            } else if constexpr (std::is_same_v<T, binder::BoundPatternComprehension>) {
                if (val.output_slot != binder::INVALID_SLOT_ID)
                    out.insert(val.output_slot);
            }
        },
        expr);
}

void collectOpSlots(const binder::BoundLogicalOperator& op, std::unordered_set<binder::SlotId>& out, bool& has_write) {
    std::visit(
        [&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFilterOp>>) {
                if (v) {
                    collectExprSlots(v->predicate, out);
                    collectOpSlots(v->child, out, has_write);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundProjectOp>>) {
                if (v) {
                    for (const auto& item : v->items)
                        collectExprSlots(item.expr, out);
                    collectOpSlots(v->child, out, has_write);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSortOp>>) {
                if (v) {
                    for (const auto& item : v->items)
                        collectExprSlots(item.expr, out);
                    collectOpSlots(v->child, out, has_write);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundAggregateOp>>) {
                if (v) {
                    for (const auto& k : v->group_keys)
                        collectExprSlots(k, out);
                    for (const auto& agg : v->aggregates)
                        for (const auto& a : agg.arguments)
                            collectExprSlots(a, out);
                    collectOpSlots(v->child, out, has_write);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnwindOp>>) {
                if (v) {
                    collectExprSlots(v->list_expr, out);
                    collectOpSlots(v->child, out, has_write);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLimitOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSkipOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundDistinctOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundPathBuildOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundPathCountOp>>) {
                if (v)
                    collectOpSlots(v->child, out, has_write);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSemiJoinOp>>) {
                if (v) {
                    // Correlation slots are resolved from the left layout by the
                    // physical join; a materialization boundary above must not
                    // defer them.
                    for (const auto& [left_slot, right_slot] : v->correlation) {
                        if (left_slot != binder::INVALID_SLOT_ID)
                            out.insert(left_slot);
                        if (right_slot != binder::INVALID_SLOT_ID)
                            out.insert(right_slot);
                    }
                    collectOpSlots(v->left, out, has_write);
                    collectOpSlots(v->right, out, has_write);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLeftJoinOp>>) {
                if (v) {
                    for (const auto& corr : v->correlation) {
                        if (corr.left_slot != binder::INVALID_SLOT_ID)
                            out.insert(corr.left_slot);
                    }
                    collectOpSlots(v->left, out, has_write);
                    collectOpSlots(v->right, out, has_write);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>) {
                if (v) {
                    for (const auto& corr : v->correlation) {
                        if (corr.left_slot != binder::INVALID_SLOT_ID)
                            out.insert(corr.left_slot);
                        if (corr.right_slot != binder::INVALID_SLOT_ID)
                            out.insert(corr.right_slot);
                    }
                    collectOpSlots(v->left, out, has_write);
                    collectOpSlots(v->right, out, has_write);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionForkOp>>) {
                if (v) {
                    for (const auto& corr : v->correlation) {
                        if (corr.left_slot != binder::INVALID_SLOT_ID)
                            out.insert(corr.left_slot);
                        if (corr.right_slot != binder::INVALID_SLOT_ID)
                            out.insert(corr.right_slot);
                    }
                    collectOpSlots(v->left, out, has_write);
                    collectOpSlots(v->anchor, out, has_write);
                    for (const auto& branch : v->branches)
                        collectOpSlots(branch, out, has_write);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeJoinOp>>) {
                // The probe is a descriptor leaf (no slots); only the anchor is
                // a logical subtree that must be walked.
                if (v)
                    collectOpSlots(v->anchor, out, has_write);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryJoinOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundUnionOp>>) {
                if (v) {
                    collectOpSlots(v->left, out, has_write);
                    collectOpSlots(v->right, out, has_write);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                if (v)
                    collectOpSlots(v->child, out, has_write);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSetOp>>) {
                has_write = true;
                if (v) {
                    for (const auto& item : v->items)
                        if (item.value_expr)
                            collectExprSlots(*item.value_expr, out);
                    collectOpSlots(v->child, out, has_write);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundRemoveOp>>) {
                has_write = true;
                if (v)
                    collectOpSlots(v->child, out, has_write);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDeleteOp>>) {
                has_write = true;
                if (v) {
                    for (const auto& t : v->targets)
                        if (t.expr)
                            collectExprSlots(*t.expr, out);
                    collectOpSlots(v->child, out, has_write);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundMergeOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundCreateEdgeOp>>) {
                has_write = true;
                if (v)
                    collectOpSlots(v->child, out, has_write);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundForeachOp>>) {
                if (v) {
                    collectExprSlots(v->list_expr, out);
                    collectOpSlots(v->child, out, has_write);
                    collectOpSlots(v->body, out, has_write);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateNodeOp>>) {
                has_write = true;
                if (v && v->child)
                    collectOpSlots(*v->child, out, has_write);
            }
        },
        op);
}

bool planContainsPatternComprehension(const binder::BoundLogicalOperator& op) {
    bool found = false;
    std::visit(
        [&](const auto& val) {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionApplyOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionForkOp>>) {
                found = static_cast<bool>(val);
            }
        },
        op);
    if (found)
        return true;
    forEachLogicalChild(op, [&](const binder::BoundLogicalOperator& child) {
        if (!found)
            found = planContainsPatternComprehension(child);
    });
    return found;
}

} // namespace optimizer
} // namespace eugraph
