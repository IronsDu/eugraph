#pragma once

#include "query/optimizer/framework/memo.hpp"
#include "query/parser/ast.hpp"
#include "query/planner/bound_expression/bound_expression_fwd.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"
#include "query/planner/logical_plan/operator/bound_varlen_expand_op.hpp"
#include "query/planner/slot_id.hpp"

#include <optional>
#include <vector>

namespace eugraph {
namespace optimizer {

/// Read-only facts for a destination-first (reverse) VarLenExpand candidate.
/// Produced by analysis only; no index/access-path decision and no costing.
/// Eligibility (docs: varlen-direction-cbo-design.md §4):
/// - the VLE's child is a single plain single-label LabelScan (no predicate or
///   index may be lost by replacing it);
/// - the pattern has one destination label, no path/edge/prev-edge/bound-edge
///   output, no shortestPath, and no allow-set pruning descriptor;
/// - both endpoint slots are binder-assigned.
struct VarlenDirectionFact {
    const binder::BoundVarLenExpandOp* vle = nullptr;
    LabelId src_label = INVALID_LABEL_ID;
    LabelId dst_label = INVALID_LABEL_ID;
    binder::SlotId src_slot = binder::INVALID_SLOT_ID;
    binder::SlotId dst_slot = binder::INVALID_SLOT_ID;
};

std::optional<VarlenDirectionFact> analyzeVarlenDirection(const binder::BoundVarLenExpandOp& vle,
                                                          const binder::BoundLogicalOperator& child_op);

/// One destination-side conjunct that can be pushed into the anchor child
/// (`dst.prop <op> literal`). The pointers reference the Filter predicate and
/// are stable for the duration of the rule call.
struct VarlenAnchorCondition {
    cypher::BinaryOperator op = cypher::BinaryOperator::EQ; // normalized: property op literal
    /// The whole comparison side holding `dst.prop` (a BoundPropertyRef). Kept
    /// as a BoundExpression so the rule can deep-clone it.
    const binder::BoundExpression* property_expr = nullptr;
    const binder::BoundLiteral* value = nullptr;
};

/// Top-level AND conjuncts of `predicate` that can be evaluated on the anchor
/// child alone. `conjunct_count` is the total number of top-level conjuncts;
/// when it equals `conditions.size()` the whole predicate is consumed by the
/// anchor (the parent Filter is still kept; see I5 in the design doc).
struct VarlenAnchorPredicateFact {
    std::vector<VarlenAnchorCondition> conditions;
    size_t conjunct_count = 0;
};

VarlenAnchorPredicateFact analyzeVarlenAnchorConditions(const binder::BoundExpression& predicate,
                                                        const binder::BoundVarLenExpandOp& vle);

/// Locate the single forward (binder-orientation) VarLenExpand expression of a
/// group. Direction candidates add a second `BoundVarLenExpandOp` to the same
/// group; rules that extend the binder shape (OR split, OR allow-set pruning)
/// must use this helper instead of assuming `logical_exprs.size() == 1`.
const GroupExpr* findForwardVarLenExpr(Memo& memo, GroupId group_id);

} // namespace optimizer
} // namespace eugraph
