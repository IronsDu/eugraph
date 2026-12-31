#include "query/optimizer/rules/logical/generate_reverse_varlen.hpp"
#include "query/optimizer/logical_model/operator_clone.hpp"
#include "query/planner/bound_logical_plan.hpp"

#include "common/config/env_vars.hpp"
#include "query/catalog/catalog.hpp"
#include "query/optimizer/analysis/varlen_direction.hpp"
#include "query/optimizer/analysis/varlen_or_conditions.hpp"
#include "query/planner/bound_expression/bound_binary_op.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_literal.hpp"
#include "query/planner/bound_expression/bound_property_ref.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_label_scan_op.hpp"
#include "query/planner/logical_plan/operator/bound_varlen_expand_op.hpp"

#include <cstdlib>
#include <utility>

namespace eugraph {
namespace optimizer {

namespace {

/// Same-binary A/B switch. Static: the process reads the env once, so a single
/// server can serve both plans across restarts of the flag only by restart.
bool reverseDisabled() {
    static const bool disabled = std::getenv(config::kEnvVleReverseOff) != nullptr;
    return disabled;
}

binder::BoundLogicalOperator makeDestinationScan(const VarlenDirectionFact& fact, const catalog::Catalog* catalog) {
    binder::BoundLabelScanOp scan;
    scan.variable = fact.vle->dst_variable;
    scan.column_index = 0;
    scan.slot_id = fact.dst_slot;
    scan.label_ids = {fact.dst_label};
    if (catalog != nullptr) {
        auto it = catalog->allLabels().find(fact.dst_label);
        if (it != catalog->allLabels().end())
            scan.label_names = {it->second.name};
    }
    return binder::BoundLogicalOperator(std::move(scan));
}

/// Clone the forward descriptor and turn it into the reverse-traversal variant:
/// the traversal start/end swap (src = pattern destination = anchor, dst =
/// pattern source = reached), the direction is reversed, and the reached-end
/// label filter becomes the original source label. The logical output schema
/// stays in binder order because physical lowering emits [reached, anchor].
bool makeAnchoredDescriptor(const binder::BoundLogicalOperator& forward_op, const VarlenDirectionFact& fact,
                            binder::BoundLogicalOperator& out) {
    out = cloneBoundLogicalOperator(forward_op);
    auto* anchored = std::get_if<std::unique_ptr<binder::BoundVarLenExpandOp>>(&out);
    if (anchored == nullptr || !*anchored)
        return false;
    const binder::BoundVarLenExpandOp& forward = *fact.vle;
    auto& reverse = **anchored;
    reverse.src_variable = forward.dst_variable;
    reverse.src_slot_id = forward.dst_slot_id;
    reverse.dst_variable = forward.src_variable;
    reverse.dst_slot_id = forward.src_slot_id;
    reverse.dst_label_ids = {fact.src_label};
    reverse.dst_label_missing = false;
    reverse.direction = reverseVarlenDirection(forward.direction);
    reverse.anchor_at_destination = true;
    return true;
}

/// Rebuild a destination-side conjunct for the anchor child: the property
/// object becomes a column reference to the anchor's local column 0, keeping
/// the binder slot identity. The value side is the original literal.
binder::BoundExpression buildAnchorPredicate(const VarlenAnchorPredicateFact& fact,
                                             const binder::BoundVarLenExpandOp& vle) {
    binder::BoundExpression result;
    bool first = true;
    for (const auto& condition : fact.conditions) {
        if (condition.property_expr == nullptr || condition.value == nullptr)
            continue;
        binder::BoundExpression property_expr = cloneBoundExpression(*condition.property_expr);
        auto* property = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&property_expr);
        if (property == nullptr || !*property)
            continue;

        binder::BoundType object_type = binder::BoundType::VertexRef();
        binder::ScopeId object_scope = binder::INVALID_SCOPE_ID;
        if (const auto* ref = std::get_if<binder::BoundColumnRef>(&(*property)->object)) {
            object_type = ref->type;
            object_scope = ref->scope_id;
        }
        (*property)->object = binder::BoundExpression(
            binder::BoundColumnRef(0, object_type, vle.dst_variable, vle.dst_slot_id, object_scope));

        auto comparison = std::make_unique<binder::BoundBinaryOp>();
        comparison->op = condition.op;
        comparison->left = std::move(property_expr);
        comparison->right = binder::BoundExpression(*condition.value);
        comparison->result_type = binder::BoundType::Bool();
        binder::BoundExpression comparison_expr(std::move(comparison));

        if (first) {
            result = std::move(comparison_expr);
            first = false;
            continue;
        }
        auto conjunction = std::make_unique<binder::BoundBinaryOp>();
        conjunction->op = cypher::BinaryOperator::AND;
        conjunction->left = std::move(result);
        conjunction->right = std::move(comparison_expr);
        conjunction->result_type = binder::BoundType::Bool();
        result = binder::BoundExpression(std::move(conjunction));
    }
    return result;
}

binder::BoundLogicalOperator makeAnchorTree(const binder::BoundVarLenExpandOp& vle, const VarlenDirectionFact& fact,
                                            const VarlenAnchorPredicateFact& predicate,
                                            const catalog::Catalog* catalog) {
    auto filter = std::make_unique<binder::BoundFilterOp>();
    filter->predicate = buildAnchorPredicate(predicate, vle);
    filter->child = makeDestinationScan(fact, catalog);
    return binder::BoundLogicalOperator(std::move(filter));
}

} // namespace

PatternNode GenerateVarLenDestinationAnchorRule::pattern() const {
    return {OptNodeType::VarLenExpand, {{}}};
}

bool GenerateVarLenDestinationAnchorRule::condition(GroupExpr& /*expr*/, Memo& memo) const {
    return !reverseDisabled() && memo.commuteSafe();
}

std::vector<std::unique_ptr<GroupExpr>> GenerateVarLenDestinationAnchorRule::substitute(GroupExpr& expr,
                                                                                        Memo& memo) const {
    const auto* vle = std::get_if<std::unique_ptr<binder::BoundVarLenExpandOp>>(&expr.op);
    if (vle == nullptr || !*vle || (*vle)->anchor_at_destination || expr.child_groups.size() != 1)
        return {};
    Group& child_group = memo.getGroup(expr.child_groups[0]);
    if (child_group.logical_exprs.size() != 1)
        return {};
    const GroupExpr& child_expr = memo.getExpr(child_group.logical_exprs[0]);

    auto fact = analyzeVarlenDirection(**vle, child_expr.op);
    if (!fact)
        return {};

    // The anchor group is a plain label scan; access-path rules may refine it
    // (index scan) independently. Do not choose an index here.
    binder::BoundLogicalOperator anchor_scan = makeDestinationScan(*fact, memo.getCatalog());
    GroupId anchor_group = memo.copyIn(anchor_scan);

    binder::BoundLogicalOperator anchored_op;
    if (!makeAnchoredDescriptor(expr.op, *fact, anchored_op))
        return {};

    std::vector<std::unique_ptr<GroupExpr>> result;
    result.push_back(std::make_unique<GroupExpr>(INVALID_EXPR_ID, expr.group_id, std::move(anchored_op),
                                                 std::vector<GroupId>{anchor_group}));
    return result;
}

PatternNode GenerateVarLenDestinationProbeRule::pattern() const {
    return {OptNodeType::Filter, {{}}};
}

bool GenerateVarLenDestinationProbeRule::condition(GroupExpr& /*expr*/, Memo& memo) const {
    return !reverseDisabled() && memo.commuteSafe();
}

std::vector<std::unique_ptr<GroupExpr>> GenerateVarLenDestinationProbeRule::substitute(GroupExpr& expr,
                                                                                       Memo& memo) const {
    const auto* filter = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&expr.op);
    if (filter == nullptr || !*filter || expr.child_groups.size() != 1)
        return {};

    const GroupExpr* vle_expr = findForwardVarLenExpr(memo, expr.child_groups[0]);
    if (vle_expr == nullptr || vle_expr->child_groups.size() != 1)
        return {};
    const auto* vle = std::get_if<std::unique_ptr<binder::BoundVarLenExpandOp>>(&vle_expr->op);
    if (vle == nullptr || !*vle)
        return {};

    Group& scan_group = memo.getGroup(vle_expr->child_groups[0]);
    if (scan_group.logical_exprs.size() != 1)
        return {};
    const GroupExpr& scan_expr = memo.getExpr(scan_group.logical_exprs[0]);

    auto fact = analyzeVarlenDirection(**vle, scan_expr.op);
    if (!fact)
        return {};

    auto predicate = analyzeVarlenAnchorConditions((*filter)->predicate, **vle);
    if (predicate.conditions.empty())
        return {};

    // Build the anchor subtree as a real memo group: Filter(dst conjuncts) over
    // LabelScan(dst). The existing access-path rules optimize this group.
    binder::BoundLogicalOperator anchor_tree = makeAnchorTree(**vle, *fact, predicate, memo.getCatalog());
    binder::BoundLogicalOperator anchored_tree;
    if (!makeAnchoredDescriptor(vle_expr->op, *fact, anchored_tree))
        return {};
    auto* anchored = std::get_if<std::unique_ptr<binder::BoundVarLenExpandOp>>(&anchored_tree);
    (*anchored)->child = std::move(anchor_tree);
    GroupId anchored_group = memo.copyIn(anchored_tree);

    // Keep the original Filter (I5): the anchor child enforces the pushed
    // conjuncts, and the parent still evaluates the complete predicate so no
    // conjunct (or three-valued-logic edge case) can be lost.
    binder::BoundLogicalOperator filter_op = cloneBoundLogicalOperator(expr.op);
    std::vector<std::unique_ptr<GroupExpr>> result;
    result.push_back(std::make_unique<GroupExpr>(INVALID_EXPR_ID, expr.group_id, std::move(filter_op),
                                                 std::vector<GroupId>{anchored_group}));
    return result;
}

} // namespace optimizer
} // namespace eugraph
