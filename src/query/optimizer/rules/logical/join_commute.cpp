#include "query/optimizer/rules/logical/join_commute.hpp"
#include "query/optimizer/logical_model/operator_clone.hpp"
#include "query/planner/bound_logical_plan.hpp"

#include "query/optimizer/framework/memo.hpp"
#include "query/planner/logical_plan/operator/bound_binary_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_create_edge_op.hpp"
#include "query/planner/logical_plan/operator/bound_create_node_op.hpp"
#include "query/planner/logical_plan/operator/bound_delete_op.hpp"
#include "query/planner/logical_plan/operator/bound_foreach_op.hpp"
#include "query/planner/logical_plan/operator/bound_merge_op.hpp"
#include "query/planner/logical_plan/operator/bound_pattern_comprehension_apply_op.hpp"
#include "query/planner/logical_plan/operator/bound_pattern_comprehension_fork_op.hpp"
#include "query/planner/logical_plan/operator/bound_remove_op.hpp"
#include "query/planner/logical_plan/operator/bound_set_op.hpp"

#include <type_traits>
#include <unordered_set>

namespace eugraph {
namespace optimizer {
namespace {

bool isUnsafeCommuteOp(const binder::BoundLogicalOperator& op) {
    return std::visit(
        [](const auto& v) -> bool {
            using T = std::decay_t<decltype(v)>;
            return std::is_same_v<T, std::unique_ptr<binder::BoundCreateNodeOp>> ||
                   std::is_same_v<T, std::unique_ptr<binder::BoundCreateEdgeOp>> ||
                   std::is_same_v<T, std::unique_ptr<binder::BoundSetOp>> ||
                   std::is_same_v<T, std::unique_ptr<binder::BoundRemoveOp>> ||
                   std::is_same_v<T, std::unique_ptr<binder::BoundDeleteOp>> ||
                   std::is_same_v<T, std::unique_ptr<binder::BoundMergeOp>> ||
                   std::is_same_v<T, std::unique_ptr<binder::BoundForeachOp>> ||
                   std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionApplyOp>> ||
                   std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionForkOp>>;
        },
        op);
}

bool groupSubtreeUnsafeForCommute(Memo& memo, GroupId gid, std::unordered_set<GroupId>& visited) {
    if (!visited.insert(gid).second)
        return false;
    const Group& group = memo.getGroup(gid);
    for (ExprId eid : group.logical_exprs) {
        const GroupExpr& expr = memo.getExpr(eid);
        if (isUnsafeCommuteOp(expr.op))
            return true;
        for (GroupId child : expr.child_groups) {
            if (groupSubtreeUnsafeForCommute(memo, child, visited))
                return true;
        }
    }
    return false;
}

} // namespace

PatternNode JoinCommuteRule::pattern() const {
    return {OptNodeType::BinaryJoin, {{}, {}}};
}

bool JoinCommuteRule::condition(GroupExpr& expr, Memo& memo) const {
    if (!memo.commuteSafe())
        return false;
    auto* join = std::get_if<std::unique_ptr<binder::BoundBinaryJoinOp>>(&expr.op);
    if (!join || !*join || expr.child_groups.size() != 2)
        return false;
    if ((*join)->join_type != binder::JoinType::Cross && (*join)->join_type != binder::JoinType::Inner)
        return false;
    std::unordered_set<GroupId> visited;
    return !groupSubtreeUnsafeForCommute(memo, expr.child_groups[0], visited) &&
           !groupSubtreeUnsafeForCommute(memo, expr.child_groups[1], visited);
}

std::vector<std::unique_ptr<GroupExpr>> JoinCommuteRule::substitute(GroupExpr& expr, Memo& /*memo*/) const {
    auto* join = std::get_if<std::unique_ptr<binder::BoundBinaryJoinOp>>(&expr.op);
    if (!join || !*join || expr.child_groups.size() != 2)
        return {};

    auto swapped = std::make_unique<binder::BoundBinaryJoinOp>();
    swapped->join_type = (*join)->join_type;
    swapped->allow_build_spill = (*join)->allow_build_spill;
    swapped->join_conditions.reserve((*join)->join_conditions.size());
    for (const auto& cond : (*join)->join_conditions)
        swapped->join_conditions.push_back(cloneBoundExpression(cond));

    std::vector<GroupId> children = expr.child_groups;
    std::swap(children[0], children[1]);
    std::vector<std::unique_ptr<GroupExpr>> out;
    out.push_back(std::make_unique<GroupExpr>(INVALID_EXPR_ID, expr.group_id,
                                              binder::BoundLogicalOperator(std::move(swapped)), std::move(children)));
    return out;
}

} // namespace optimizer
} // namespace eugraph
