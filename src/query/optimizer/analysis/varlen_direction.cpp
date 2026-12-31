#include "query/optimizer/analysis/varlen_direction.hpp"
#include "query/planner/bound_logical_plan.hpp"

#include "query/planner/bound_expression/bound_binary_op.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_literal.hpp"
#include "query/planner/bound_expression/bound_property_ref.hpp"
#include "query/planner/bound_expression/bound_variable_ref.hpp"
#include "query/planner/logical_plan/operator/bound_label_scan_op.hpp"

#include <string>

namespace eugraph {
namespace optimizer {

namespace {

/// A plain label scan carries no access-path decision and no predicate: it is
/// safe to replace when the traversal starts from the other endpoint. An index
/// scan or a scan-with-hint means a rule already chose a source-side access
/// path, and replacing it would drop that choice (the short-6 regression).
bool isPlainSingleLabelScan(const binder::BoundLabelScanOp& scan) {
    return scan.label_ids.size() == 1 && !scan.index_scan && !scan.index_scan_values && scan.index_id == 0 &&
           scan.index_prop_ids.empty() && scan.index_eq_values.empty() && !scan.index_lower && !scan.index_upper &&
           scan.cost_cardinality_hint < 0.0;
}

std::string objectVariable(const binder::BoundExpression& object) {
    if (const auto* ref = std::get_if<binder::BoundColumnRef>(&object))
        return ref->name;
    if (const auto* var = std::get_if<binder::BoundVariableRef>(&object))
        return var->name;
    return {};
}

std::optional<cypher::BinaryOperator> reverseComparison(cypher::BinaryOperator op) {
    switch (op) {
    case cypher::BinaryOperator::LT:
        return cypher::BinaryOperator::GT;
    case cypher::BinaryOperator::LTE:
        return cypher::BinaryOperator::GTE;
    case cypher::BinaryOperator::GT:
        return cypher::BinaryOperator::LT;
    case cypher::BinaryOperator::GTE:
        return cypher::BinaryOperator::LTE;
    case cypher::BinaryOperator::EQ:
        return cypher::BinaryOperator::EQ;
    default:
        return std::nullopt;
    }
}

bool isIndexableComparison(cypher::BinaryOperator op) {
    switch (op) {
    case cypher::BinaryOperator::EQ:
    case cypher::BinaryOperator::GT:
    case cypher::BinaryOperator::GTE:
    case cypher::BinaryOperator::LT:
    case cypher::BinaryOperator::LTE:
        return true;
    default:
        return false;
    }
}

/// Split a predicate into its top-level AND conjuncts.
void splitConjuncts(const binder::BoundExpression& pred, std::vector<const binder::BoundExpression*>& out) {
    const auto* binop = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&pred);
    if (binop && *binop && (*binop)->op == cypher::BinaryOperator::AND) {
        splitConjuncts((*binop)->left, out);
        splitConjuncts((*binop)->right, out);
        return;
    }
    out.push_back(&pred);
}

/// Property access whose object is the given variable and whose slot (when the
/// binder published one) matches the VLE destination binding.
const binder::BoundPropertyRef* destinationProperty(const binder::BoundExpression& side, const std::string& variable,
                                                    binder::SlotId dst_slot) {
    const auto* prop = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&side);
    if (prop == nullptr || !*prop)
        return nullptr;
    if (objectVariable((*prop)->object) != variable)
        return nullptr;
    if (const auto* ref = std::get_if<binder::BoundColumnRef>(&(*prop)->object);
        ref != nullptr && ref->slot_id != binder::INVALID_SLOT_ID && dst_slot != binder::INVALID_SLOT_ID &&
        ref->slot_id != dst_slot)
        return nullptr;
    return prop->get();
}

} // namespace

std::optional<VarlenDirectionFact> analyzeVarlenDirection(const binder::BoundVarLenExpandOp& vle,
                                                          const binder::BoundLogicalOperator& child_op) {
    const auto* scan = std::get_if<binder::BoundLabelScanOp>(&child_op);
    if (scan == nullptr || !isPlainSingleLabelScan(*scan))
        return std::nullopt;

    // A direction candidate replaces the source-side label scan. Only the plain
    // binder scan is eligible; anything carrying a source predicate/index would
    // lose it (docs: varlen-direction-cbo-design.md I4).
    if (vle.anchor_at_destination)
        return std::nullopt;
    if (scan->variable != vle.src_variable)
        return std::nullopt;
    if (vle.src_variable.empty() || vle.dst_variable.empty() || vle.src_variable == vle.dst_variable)
        return std::nullopt;

    // Destination label is required: it becomes the anchor label, and the
    // reached-end filter is the original source label.
    if (vle.dst_label_ids.size() != 1 || vle.dst_label_missing)
        return std::nullopt;

    // Outputs that would need reversal support keep the binder orientation.
    if (!vle.edge_variable.empty() || !vle.path_variable.empty() || vle.bound_edge_list || !vle.prev_edge_var.empty() ||
        vle.path_handled_by_varlen || vle.shortest_path || vle.all_shortest_paths)
        return std::nullopt;

    // Allow-set pruning and hint-bearing candidates are OR-split-specific
    // descriptors; do not mix them with the generic direction candidate.
    if (vle.src_filter_index_id != 0 || vle.dst_filter_index_id != 0 || vle.cost_cardinality_hint >= 0.0)
        return std::nullopt;

    VarlenDirectionFact fact;
    fact.vle = &vle;
    fact.src_label = scan->label_ids.front();
    fact.dst_label = vle.dst_label_ids.front();
    fact.src_slot = vle.src_slot_id;
    fact.dst_slot = vle.dst_slot_id;
    return fact;
}

VarlenAnchorPredicateFact analyzeVarlenAnchorConditions(const binder::BoundExpression& predicate,
                                                        const binder::BoundVarLenExpandOp& vle) {
    VarlenAnchorPredicateFact fact;
    std::vector<const binder::BoundExpression*> conjuncts;
    splitConjuncts(predicate, conjuncts);
    fact.conjunct_count = conjuncts.size();

    const binder::SlotId dst_slot = vle.dst_slot_id;
    for (const auto* conjunct : conjuncts) {
        const auto* binop = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(conjunct);
        if (binop == nullptr || !*binop || !isIndexableComparison((*binop)->op))
            continue;

        // `dst.prop <op> literal` or the reversed `literal <op> dst.prop`.
        VarlenAnchorCondition condition;
        condition.op = (*binop)->op;
        const bool left_is_property = destinationProperty((*binop)->left, vle.dst_variable, dst_slot) != nullptr;
        const binder::BoundExpression* property_expr = left_is_property ? &(*binop)->left : &(*binop)->right;
        const binder::BoundExpression* literal_expr = left_is_property ? &(*binop)->right : &(*binop)->left;
        if (destinationProperty(*property_expr, vle.dst_variable, dst_slot) == nullptr)
            continue;
        const auto* literal = std::get_if<binder::BoundLiteral>(literal_expr);
        if (literal == nullptr)
            continue;
        if (!left_is_property) {
            auto reversed = reverseComparison((*binop)->op);
            if (!reversed)
                continue;
            condition.op = *reversed;
        }
        condition.property_expr = property_expr;
        condition.value = literal;
        fact.conditions.push_back(condition);
    }
    return fact;
}

const GroupExpr* findForwardVarLenExpr(Memo& memo, GroupId group_id) {
    const Group& group = memo.getGroup(group_id);
    const GroupExpr* found = nullptr;
    for (ExprId eid : group.logical_exprs) {
        const GroupExpr& expr = memo.getExpr(eid);
        const auto* vle = std::get_if<std::unique_ptr<binder::BoundVarLenExpandOp>>(&expr.op);
        if (vle == nullptr || !*vle || (*vle)->anchor_at_destination)
            continue;
        if (found != nullptr)
            return nullptr; // several forward VLE alternatives: do not pick one
        found = &expr;
    }
    return found;
}

} // namespace optimizer
} // namespace eugraph
