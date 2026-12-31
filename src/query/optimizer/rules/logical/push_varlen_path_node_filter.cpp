#include "query/optimizer/rules/logical/push_varlen_path_node_filter.hpp"
#include "query/optimizer/logical_model/operator_clone.hpp"
#include "query/planner/bound_logical_plan.hpp"

#include "common/config/env_vars.hpp"
#include "query/optimizer/analysis/varlen_direction.hpp"
#include "query/optimizer/analysis/varlen_path_predicate.hpp"
#include "query/optimizer/framework/log_prop.hpp"
#include "query/optimizer/framework/memo.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_varlen_expand_op.hpp"

#include <cstdlib>

namespace eugraph {
namespace optimizer {

PatternNode PushVarlenPathNodeFilterRule::pattern() const {
    return {OptNodeType::Filter, {{}}};
}

std::vector<std::unique_ptr<GroupExpr>> PushVarlenPathNodeFilterRule::substitute(GroupExpr& expr, Memo& memo) const {
    if (std::getenv(config::kEnvVlePathNodeFilterOff) != nullptr)
        return {};

    const auto* filter = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&expr.op);
    if (!filter || !*filter || expr.child_groups.empty())
        return {};

    const GroupExpr* vle_expr = findForwardVarLenExpr(memo, expr.child_groups[0]);
    if (vle_expr == nullptr || vle_expr->child_groups.size() != 1)
        return {};
    const auto* vle = std::get_if<std::unique_ptr<binder::BoundVarLenExpandOp>>(&vle_expr->op);
    if (!vle || !*vle)
        return {};

    auto fact = extractVarlenPathNodeFilter(**filter, **vle);
    if (!fact)
        return {};

    binder::BoundLogicalOperator pruned_op = cloneBoundLogicalOperator(vle_expr->op);
    auto* pruned = std::get_if<std::unique_ptr<binder::BoundVarLenExpandOp>>(&pruned_op);
    if (!pruned || !*pruned)
        return {};

    (*pruned)->path_node_predicate = std::move(fact->predicate);
    (*pruned)->path_node_loop_column = fact->loop_column_index;
    (*pruned)->path_node_intermediate_only = fact->scope == VarlenPathNodeFilter::Scope::IntermediateNodes;

    // The original Filter group's LogProp already carries the predicate's
    // selectivity. The pushed VLE is in that same group, so keep its candidate
    // output cardinality aligned with the Filter it replaces instead of
    // reverting parent costs to the unfiltered path estimate.
    if (memo.getCatalog() != nullptr) {
        const double filtered_card = memo.getGroup(expr.group_id).getLogProp(memo, memo.getCatalog()).cardinality;
        if (filtered_card >= 0.0)
            (*pruned)->cost_cardinality_hint = filtered_card;
    }

    std::vector<std::unique_ptr<GroupExpr>> result;
    result.push_back(std::make_unique<GroupExpr>(INVALID_EXPR_ID, expr.group_id, std::move(pruned_op),
                                                 std::vector<GroupId>{vle_expr->child_groups[0]}));
    return result;
}

} // namespace optimizer
} // namespace eugraph
